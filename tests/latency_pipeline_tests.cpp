#include "audio/audio_streamer.h"
#include "voice/queue_manager.h"
#include "resolver/track_resolution_coordinator.h"
#include "voice/voice_session_policy.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <semaphore>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

void require(bool condition, const char* expression)
{
  if (!condition)
  {
    std::cerr << "Test assertion failed: " << expression << '\n';
    std::abort();
  }
}

#define REQUIRE(expression) require((expression), #expression)

template<typename Predicate>
void waitUntil(Predicate&& predicate, std::chrono::milliseconds timeout = 2s)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      REQUIRE(false);
    }
    std::this_thread::sleep_for(1ms);
  }
}

[[nodiscard]] audio::PlaybackController
  playbackController(std::function<bool(const uint8_t*, size_t)> send)
{
  return audio::PlaybackController{
    .shouldStop = [] { return false; },
    .isPaused = [] { return false; },
    .waitWhilePaused = [] { return true; },
    .trySendAudioOpus = std::move(send),
    .tryStopAudio = [] {},
    .isReady = [] { return true; },
    .configureVoiceClient = [] {},
    .trySetAudioPaused = [](bool) { return true; },
    .onPlaybackStarted = [] {},
    .getVolumeScale = [] { return 1.0; },
  };
}

[[nodiscard]] QueueItem queueItem(std::string query)
{
  return QueueItem{
    .query = std::move(query),
    .requesterId = dpp::snowflake(1),
    .guildId = dpp::snowflake(2),
    .channelId = dpp::snowflake(3),
    .responseChannelId = dpp::snowflake(4),
    .commandReceivedAt = std::chrono::steady_clock::now(),
  };
}

[[nodiscard]] PreparedTrack prepared(const TrackResolutionRequest& request)
{
  const std::string webpageUrl =
    "https://www.youtube.com/watch?v=" + std::to_string(request.itemId);
  return PreparedTrack{
    .itemId = request.itemId,
    .resolutionEpoch = 0,
    .candidates = {webpageUrl},
    .selectedCandidateIndex = 0,
    .info =
      ExtractedInfo{
        .stream =
          MediaStreamInput{
            .url = "https://media.example/audio",
            .httpHeaders = {},
            .formatId = "251",
            .protocol = "https",
          },
        .title = request.query,
        .webpageUrl = webpageUrl,
        .isLive = false,
      },
    .resolvedAt = std::chrono::steady_clock::now(),
    .mediaExpiresAt = std::chrono::system_clock::now() + 1h,
    .searchDuration = 20ms,
    .resolveDuration = 30ms,
    .source = PreparedTrackSource::Foreground,
  };
}

class FrontBridge
{
  TrackResolutionCoordinator& _coordinator;
  std::mutex _mutex;
  uint64_t _revision{};

public:
  explicit FrontBridge(TrackResolutionCoordinator& coordinator) : _coordinator(coordinator)
  {}

  void publish(const QueueFrontSnapshot& snapshot)
  {
    std::lock_guard lock(_mutex);
    if (snapshot.revision <= _revision)
    {
      return;
    }
    _revision = snapshot.revision;
    if (snapshot.item)
    {
      _coordinator.updateFront(
        TrackResolutionRequest{
          .itemId = snapshot.item->itemId,
          .query = snapshot.item->query,
        });
    }
    else
    {
      _coordinator.updateFront(std::nullopt);
    }
  }
};

void testInitialOverlapAndPreparedHandoff()
{
  std::atomic<int> calls{};
  std::atomic<bool> voiceReady{false};
  std::binary_semaphore firstResolutionStarted(0);
  std::binary_semaphore secondResolutionStarted(0);
  std::binary_semaphore releaseSecondResolution(0);
  std::binary_semaphore secondResolverReturning(0);

  TrackResolutionCoordinator coordinator([&](
                                           const TrackResolutionRequest& request,
                                           TrackResolutionPriority,
                                           const ExtractorCancelPredicate& cancelRequested) {
    calls.fetch_add(1, std::memory_order_acq_rel);
    if (request.query == "first")
    {
      firstResolutionStarted.release();
    }
    else
    {
      secondResolutionStarted.release();
      while (!releaseSecondResolution.try_acquire_for(1ms))
      {
        if (cancelRequested())
        {
          return TrackResolutionCoordinator::ResolveResult(
            std::unexpected(
              ExtractorError{
                .category = ExtractorErrorCategory::Cancelled,
                .message = "cancelled",
              }));
        }
      }
      secondResolverReturning.release();
    }
    return TrackResolutionCoordinator::ResolveResult(prepared(request));
  });
  FrontBridge bridge(coordinator);
  MusicQueueManager queue;
  queue.setFrontChangeCallback(
    [&](const QueueFrontSnapshot& snapshot) { bridge.publish(snapshot); });

  queue.enqueue(queueItem("first"));
  firstResolutionStarted.acquire();
  REQUIRE(!voiceReady.load(std::memory_order_acquire));
  queue.enqueue(queueItem("second"));

  voiceReady.store(true, std::memory_order_release);
  REQUIRE(queue.waitForClaimableItem(1s));
  std::optional<TrackResolutionClaim> firstClaim;
  auto first = queue.claimFront([&](const QueueItem& front) {
    firstClaim.emplace(coordinator.claim(
      TrackResolutionRequest{
        .itemId = front.itemId,
        .query = front.query,
      }));
  });
  REQUIRE(first.has_value());
  REQUIRE(firstClaim.has_value());
  auto firstPrepared = coordinator.acquire(std::move(*firstClaim));
  REQUIRE(firstPrepared.has_value());
  REQUIRE(firstPrepared->source == PreparedTrackSource::PrefetchHit);
  REQUIRE(calls.load(std::memory_order_acquire) == 1);

  queue.publishFrontChange();
  secondResolutionStarted.acquire();
  const auto secondFront = queue.frontSnapshot();
  REQUIRE(secondFront.item && secondFront.item->query == "second");
  const TrackResolutionRequest secondRequest{
    .itemId = secondFront.item->itemId,
    .query = secondFront.item->query,
  };

  std::binary_semaphore currentDecoderWaiting(0);
  std::binary_semaphore releaseCurrentDecoder(0);
  std::atomic<size_t> currentSentFrames{};
  auto currentDecode = [&](
                         const MediaStreamInput&,
                         const std::stop_token& stopToken,
                         const std::function<bool(std::span<const int16_t>)>& onSamples)
    -> std::expected<void, std::string> {
    const std::vector<int16_t> frame(static_cast<size_t>(audio::TOTAL_SAMPLES), 100);
    for (size_t index = 0; index < audio::PREBUFFER_FRAMES + 5; ++index)
    {
      if (stopToken.stop_requested() || !onSamples(frame))
      {
        return {};
      }
    }
    currentDecoderWaiting.release();
    releaseCurrentDecoder.acquire();
    for (size_t index = 0; index < 5; ++index)
    {
      if (stopToken.stop_requested() || !onSamples(frame))
      {
        return {};
      }
    }
    return {};
  };
  audio::AudioStreamer currentStreamer(
    firstPrepared->info.stream,
    firstPrepared->info.title,
    false,
    {},
    playbackController([&](const uint8_t*, size_t) {
      currentSentFrames.fetch_add(1, std::memory_order_acq_rel);
      return true;
    }),
    std::move(currentDecode));
  auto currentPlayback = std::async(std::launch::async, [&] { currentStreamer.start(); });
  currentDecoderWaiting.acquire();
  waitUntil([&] { return currentSentFrames.load(std::memory_order_acquire) != 0; });

  REQUIRE(currentPlayback.wait_for(100ms) == std::future_status::timeout);
  REQUIRE(currentStreamer.playedAudio());
  REQUIRE(calls.load(std::memory_order_acquire) == 2);

  REQUIRE(!coordinator.hasPrepared(secondRequest));
  releaseSecondResolution.release();
  secondResolverReturning.acquire();
  waitUntil([&] { return coordinator.hasPrepared(secondRequest); });
  REQUIRE(coordinator.hasPrepared(secondRequest));
  releaseCurrentDecoder.release();
  REQUIRE(currentPlayback.wait_for(2s) == std::future_status::ready);
  currentPlayback.get();
  REQUIRE(currentStreamer.completedNaturally());

  REQUIRE(queue.waitForClaimableItem(1s));
  std::optional<TrackResolutionClaim> secondClaim;
  auto second = queue.claimFront([&](const QueueItem& front) {
    secondClaim.emplace(coordinator.claim(
      TrackResolutionRequest{
        .itemId = front.itemId,
        .query = front.query,
      }));
  });
  REQUIRE(second.has_value());
  REQUIRE(secondClaim.has_value());
  REQUIRE(second->itemId == secondRequest.itemId);
  // A queue mutation in the claim-to-acquire interval must not discard the
  // exact completed preparation that was pinned with this queue item.
  queue.clear();
  const auto handoffStartedAt = std::chrono::steady_clock::now();
  auto secondPrepared = coordinator.acquire(std::move(*secondClaim));

  REQUIRE(secondPrepared.has_value());
  REQUIRE(secondPrepared->source == PreparedTrackSource::PrefetchHit);
  REQUIRE(!coordinator.hasPrepared(secondRequest));
  REQUIRE(calls.load(std::memory_order_acquire) == 2);

  std::promise<std::chrono::steady_clock::time_point> firstOpusPromise;
  auto firstOpus = firstOpusPromise.get_future();
  std::atomic<bool> firstOpusRecorded{false};
  auto handoffDecode = [](
                         const MediaStreamInput&,
                         const std::stop_token& stopToken,
                         const std::function<bool(std::span<const int16_t>)>& onSamples)
    -> std::expected<void, std::string> {
    const std::vector<int16_t> frame(static_cast<size_t>(audio::TOTAL_SAMPLES), 100);
    for (size_t index = 0; index < audio::PREBUFFER_FRAMES; ++index)
    {
      if (stopToken.stop_requested() || !onSamples(frame))
      {
        return {};
      }
    }
    return {};
  };
  audio::AudioStreamer handoffStreamer(
    secondPrepared->info.stream,
    secondPrepared->info.title,
    false,
    {},
    playbackController([&](const uint8_t*, size_t) {
      if (!firstOpusRecorded.exchange(true, std::memory_order_acq_rel))
      {
        firstOpusPromise.set_value(std::chrono::steady_clock::now());
      }
      return true;
    }),
    std::move(handoffDecode));
  handoffStreamer.start();

  REQUIRE(firstOpus.wait_for(0s) == std::future_status::ready);
  REQUIRE(firstOpus.get() - handoffStartedAt < 1s);
  REQUIRE(handoffStreamer.playedAudio());
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
}

void testVoiceReadyPolicyPreservesInitialAndCompletedSessionPrefetch()
{
  REQUIRE(!voice_session::replacesActiveSession({
    .connected = false,
    .sameConnection = false,
  }));
  REQUIRE(
    voice_session::replacesActiveSession({
      .connected = true,
      .sameConnection = false,
    }));
  REQUIRE(!voice_session::replacesActiveSession({
    .connected = true,
    .sameConnection = true,
  }));

  REQUIRE(voice_session::mayPublish(false, 4, 4));
  REQUIRE(!voice_session::mayPublish(false, 5, 4));
  REQUIRE(!voice_session::mayPublish(true, 4, 4));

  REQUIRE(
    voice_session::shouldRestoreUnstartedTrack({
      .playbackStopped = true,
      .audioStarted = false,
      .shuttingDown = false,
      .playbackSessionGeneration = 7,
      .currentSessionGeneration = 8,
      .playbackSkipGeneration = 11,
      .currentSkipGeneration = 12,
    }));
  REQUIRE(!voice_session::shouldRestoreUnstartedTrack({
    .playbackStopped = true,
    .audioStarted = true,
    .shuttingDown = false,
    .playbackSessionGeneration = 7,
    .currentSessionGeneration = 8,
    .playbackSkipGeneration = 11,
    .currentSkipGeneration = 12,
  }));
  REQUIRE(!voice_session::shouldRestoreUnstartedTrack({
    .playbackStopped = true,
    .audioStarted = false,
    .shuttingDown = false,
    .playbackSessionGeneration = 7,
    .currentSessionGeneration = 8,
    .playbackSkipGeneration = 11,
    .currentSkipGeneration = 13,
  }));
  REQUIRE(!voice_session::shouldRestoreUnstartedTrack({
    .playbackStopped = true,
    .audioStarted = false,
    .shuttingDown = true,
    .playbackSessionGeneration = 7,
    .currentSessionGeneration = 8,
    .playbackSkipGeneration = 11,
    .currentSkipGeneration = 12,
  }));
  REQUIRE(voice_session::readyIsExpected(true, false));
  REQUIRE(voice_session::readyIsExpected(false, true));
  REQUIRE(!voice_session::readyIsExpected(false, false));

  using voice_session::GatewayReadyRecoveryAction;
  REQUIRE(
    voice_session::gatewayReadyRecoveryAction({.connected = true, .pending = false})
    == GatewayReadyRecoveryAction::InvalidateConnected);
  REQUIRE(
    voice_session::gatewayReadyRecoveryAction({
      .connected = false,
      .pending = true,
      .retryCount = 1,
      .maxRetries = 2,
    })
    == GatewayReadyRecoveryAction::RetryPending);
  REQUIRE(
    voice_session::gatewayReadyRecoveryAction({
      .connected = false,
      .pending = true,
      .retryCount = 2,
      .maxRetries = 2,
    })
    == GatewayReadyRecoveryAction::PendingExhausted);
  REQUIRE(
    voice_session::gatewayReadyRecoveryAction({.connected = false, .pending = false})
    == GatewayReadyRecoveryAction::Ignore);

  const voice_session::Identity active{.guildId = 42, .sessionId = "current-session"};
  REQUIRE(voice_session::identitiesMatch(active, active));
  REQUIRE(!voice_session::identitiesMatch(
    active, voice_session::Identity{.guildId = 42, .sessionId = "old-session"}));
  REQUIRE(!voice_session::identitiesMatch(
    active, voice_session::Identity{.guildId = 43, .sessionId = "current-session"}));
  REQUIRE(!voice_session::identitiesMatch(
    active, voice_session::Identity{.guildId = 42, .sessionId = {}}));

  using voice_session::PendingDisconnectAction;
  const voice_session::PendingDisconnectState failedPending{
    .connected = false,
    .pending = true,
    .currentDppConnectionPresent = false,
    .currentGuildId = 42,
    .retryCount = 0,
    .maxRetries = 2,
  };
  REQUIRE(
    voice_session::pendingDisconnectAction(42, failedPending) == PendingDisconnectAction::Retry);
  auto newerAttempt = failedPending;
  newerAttempt.currentDppConnectionPresent = true;
  REQUIRE(
    voice_session::pendingDisconnectAction(42, newerAttempt) == PendingDisconnectAction::Ignore);
  auto exhausted = failedPending;
  exhausted.retryCount = exhausted.maxRetries;
  REQUIRE(
    voice_session::pendingDisconnectAction(42, exhausted) == PendingDisconnectAction::Exhausted);
  REQUIRE(
    voice_session::pendingDisconnectAction(43, failedPending) == PendingDisconnectAction::Ignore);
}

void testOnlyResolverBlocksStopTheQueue()
{
  using enum ExtractorErrorCategory;
  const std::string botCheck = std::format("YouTube {}", BOT_VERIFICATION_REQUIRED);
  REQUIRE(voice_session::blocksAllLookups({.category = RateLimited, .message = "rate limited"}));
  REQUIRE(voice_session::blocksAllLookups({.category = Authentication, .message = botCheck}));
  REQUIRE(!voice_session::blocksAllLookups({.category = Authentication, .message = "sign in"}));
  REQUIRE(!voice_session::blocksAllLookups({.category = Network, .message = botCheck}));
}

void testRepeatPreparationPrecedesFrontPublication()
{
  std::atomic<int> calls{};
  TrackResolutionCoordinator coordinator([&](
                                           const TrackResolutionRequest& request,
                                           TrackResolutionPriority,
                                           const ExtractorCancelPredicate&) {
    calls.fetch_add(1, std::memory_order_acq_rel);
    return TrackResolutionCoordinator::ResolveResult(prepared(request));
  });
  FrontBridge bridge(coordinator);
  MusicQueueManager queue;
  queue.setFrontChangeCallback(
    [&](const QueueFrontSnapshot& snapshot) { bridge.publish(snapshot); });
  queue.setRemovalCallback([&](const std::vector<std::uint64_t>& itemIds) {
    for (const auto itemId : itemIds)
    {
      coordinator.invalidate(itemId);
    }
  });

  const TrackResolutionRequest completed{.itemId = 100, .query = "repeat"};
  auto completedTrack = coordinator.acquire(completed);
  REQUIRE(completedTrack.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 1);

  auto repeated = queue.enqueueRepeatIfUnskipped(
    queueItem(completed.query), true, queue.skipGeneration(), [&](const QueueItem& inserted) {
      coordinator.stageRepeatReuse(
        TrackResolutionRequest{.itemId = inserted.itemId, .query = inserted.query},
        *completedTrack);
    });
  REQUIRE(repeated.has_value());

  auto repeatedTrack = coordinator.acquire(
    TrackResolutionRequest{.itemId = repeated->itemId, .query = repeated->query});
  REQUIRE(repeatedTrack.has_value());
  REQUIRE(repeatedTrack->source == PreparedTrackSource::RepeatReuse);
  REQUIRE(calls.load(std::memory_order_acquire) == 1);
}

void testClearCancelsDelayedPreparation()
{
  std::atomic<int> calls{};
  std::binary_semaphore resolutionStarted(0);
  std::binary_semaphore resolutionCancelled(0);
  TrackResolutionCoordinator coordinator([&](
                                           const TrackResolutionRequest&,
                                           TrackResolutionPriority,
                                           const ExtractorCancelPredicate& cancelRequested) {
    calls.fetch_add(1, std::memory_order_acq_rel);
    resolutionStarted.release();
    while (!cancelRequested())
    {
      std::this_thread::sleep_for(1ms);
    }
    resolutionCancelled.release();
    return TrackResolutionCoordinator::ResolveResult(
      std::unexpected(
        ExtractorError{
          .category = ExtractorErrorCategory::Cancelled,
          .message = "cancelled",
        }));
  });
  FrontBridge bridge(coordinator);
  MusicQueueManager queue;
  queue.setFrontChangeCallback(
    [&](const QueueFrontSnapshot& snapshot) { bridge.publish(snapshot); });

  queue.enqueue(queueItem("clear-me"));
  resolutionStarted.acquire();
  queue.clear();
  REQUIRE(resolutionCancelled.try_acquire_for(1s));
  std::this_thread::sleep_for(20ms);
  REQUIRE(calls.load(std::memory_order_acquire) == 1);
  REQUIRE(!queue.frontSnapshot().item);
}

enum class FrontMutation
{
  AddFront,
  Remove,
  Move,
  BatchFront,
  Shuffle,
  Clear,
};

void testFrontMutationsDiscardLateObsoleteSuccess()
{
  for (const FrontMutation mutation : {
         FrontMutation::AddFront,
         FrontMutation::Remove,
         FrontMutation::Move,
         FrontMutation::BatchFront,
         FrontMutation::Shuffle,
         FrontMutation::Clear,
       })
  {
    std::atomic<int> calls{};
    std::binary_semaphore obsoleteStarted(0);
    std::binary_semaphore obsoleteSawCancellation(0);
    std::binary_semaphore releaseObsolete(0);

    TrackResolutionCoordinator coordinator([&](
                                             const TrackResolutionRequest& request,
                                             TrackResolutionPriority,
                                             const ExtractorCancelPredicate& cancelRequested) {
      const int invocation = calls.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (invocation == 1)
      {
        REQUIRE(request.query == "obsolete");
        obsoleteStarted.release();
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        obsoleteSawCancellation.release();
        releaseObsolete.acquire();
        // Deliberately ignore cancellation and return a late success. It
        // must never become consumable after the front mutation.
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(request));
    });
    FrontBridge bridge(coordinator);
    MusicQueueManager::ShuffleFunction shuffleFunction;
    bool injectedShuffleRan = false;
    if (mutation == FrontMutation::Shuffle)
    {
      shuffleFunction = [&](std::span<QueueItem> items) {
        REQUIRE(items.size() == 2);
        injectedShuffleRan = true;
        std::ranges::rotate(items, items.begin() + 1);
      };
    }
    MusicQueueManager queue(std::move(shuffleFunction));
    queue.setFrontChangeCallback(
      [&](const QueueFrontSnapshot& snapshot) { bridge.publish(snapshot); });

    queue.enqueue(queueItem("obsolete"));
    obsoleteStarted.acquire();

    if (mutation == FrontMutation::AddFront)
    {
      queue.enqueueAtFront(queueItem("replacement"));
    }
    else if (mutation == FrontMutation::BatchFront)
    {
      queue.enqueueBatchAtFront({queueItem("replacement")});
    }
    else if (mutation == FrontMutation::Clear)
    {
      queue.clear();
    }
    else
    {
      queue.enqueue(queueItem("replacement"));
      if (mutation == FrontMutation::Remove)
      {
        REQUIRE(queue.remove(1));
      }
      else if (mutation == FrontMutation::Move)
      {
        REQUIRE(queue.move(1, 2));
      }
      else
      {
        REQUIRE(mutation == FrontMutation::Shuffle);
        queue.shuffle();
        REQUIRE(injectedShuffleRan);
        REQUIRE(queue.frontSnapshot().item->query == "replacement");
      }
    }

    REQUIRE(obsoleteSawCancellation.try_acquire_for(1s));
    releaseObsolete.release();

    if (mutation == FrontMutation::Clear)
    {
      const auto obsolete = queue.frontSnapshot();
      REQUIRE(!obsolete.item);
      auto result = coordinator.acquire(TrackResolutionRequest{.itemId = 1, .query = "obsolete"});
      REQUIRE(result.has_value());
      REQUIRE(result->source != PreparedTrackSource::PrefetchHit);
    }
    else
    {
      auto replacement = queue.waitForClaimableItem(2s) ? queue.claimFront() : std::nullopt;
      REQUIRE(replacement.has_value());
      REQUIRE(replacement->query == "replacement");
      auto result = coordinator.acquire(
        TrackResolutionRequest{
          .itemId = replacement->itemId,
          .query = replacement->query,
        });
      REQUIRE(result.has_value());
      REQUIRE(result->itemId == replacement->itemId);
      REQUIRE(result->info.title == "replacement");
    }
    REQUIRE(calls.load(std::memory_order_acquire) == 2);
  }
}

}  // namespace

int main()
{
  testInitialOverlapAndPreparedHandoff();
  testVoiceReadyPolicyPreservesInitialAndCompletedSessionPrefetch();
  testOnlyResolverBlocksStopTheQueue();
  testRepeatPreparationPrecedesFrontPublication();
  testClearCancelsDelayedPreparation();
  testFrontMutationsDiscardLateObsoleteSuccess();
  return 0;
}
