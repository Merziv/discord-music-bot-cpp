#include "resolver/track_resolution_coordinator.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

void require(
  bool condition,
  const char* expression,
  const std::source_location& location = std::source_location::current())
{
  if (!condition)
  {
    std::cerr << "Test assertion failed at " << location.file_name() << ':' << location.line()
              << " in " << location.function_name() << ": " << expression << '\n';
    std::abort();
  }
}

#define REQUIRE(expression) require((expression), #expression)

template<typename Predicate>
void waitUntil(
  Predicate&& predicate,
  std::chrono::milliseconds timeout = 2s,
  const std::source_location& location = std::source_location::current())
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      require(false, "waitUntil predicate", location);
    }
    std::this_thread::sleep_for(1ms);
  }
}

struct FakeClock
{
  std::atomic<int64_t> steadySeconds{1'000};
  std::atomic<int64_t> systemSeconds{10'000};

  [[nodiscard]] std::chrono::steady_clock::time_point steadyNow() const
  {
    return std::chrono::steady_clock::time_point{}
           + std::chrono::seconds(steadySeconds.load(std::memory_order_acquire));
  }

  [[nodiscard]] std::chrono::system_clock::time_point systemNow() const
  {
    return std::chrono::system_clock::time_point{}
           + std::chrono::seconds(systemSeconds.load(std::memory_order_acquire));
  }
};

[[nodiscard]] TrackResolutionRequest request(uint64_t itemId, std::string query = {})
{
  if (query.empty())
  {
    query = "query-" + std::to_string(itemId);
  }
  return TrackResolutionRequest{.itemId = itemId, .query = std::move(query)};
}

[[nodiscard]] PreparedTrack prepared(
  const TrackResolutionRequest& resolutionRequest,
  const FakeClock& clock,
  bool isLive = false,
  std::optional<std::chrono::system_clock::time_point> expiresAt = std::nullopt)
{
  const std::string candidate =
    "https://www.youtube.com/watch?v=" + std::to_string(resolutionRequest.itemId);
  return PreparedTrack{
    .itemId = resolutionRequest.itemId,
    .resolutionEpoch = 0,
    .candidates = {candidate},
    .selectedCandidateIndex = 0,
    .info =
      ExtractedInfo{
        .stream =
          MediaStreamInput{
            .url = "https://media.example/" + std::to_string(resolutionRequest.itemId),
            .httpHeaders = {},
            .formatId = "251",
            .protocol = "https",
          },
        .title = resolutionRequest.query,
        .webpageUrl = candidate,
        .isLive = isLive,
      },
    .resolvedAt = clock.steadyNow(),
    .mediaExpiresAt = expiresAt,
    .searchDuration = 20ms,
    .resolveDuration = 30ms,
  };
}

[[nodiscard]] ExtractorError
  failure(ExtractorErrorCategory category = ExtractorErrorCategory::Network)
{
  return ExtractorError{.category = category, .message = "fixture failure"};
}

void testPrefetchHitUsesNoExtraCall()
{
  FakeClock clock;
  std::atomic<int> calls{};
  std::atomic<TrackResolutionPriority> priority{TrackResolutionPriority::Foreground};
  const auto item = request(1);

  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority invocationPriority,
      const ExtractorCancelPredicate&) {
      priority.store(invocationPriority, std::memory_order_release);
      calls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return calls.load(std::memory_order_acquire) == 1; });
  auto result = coordinator.acquire(item);

  REQUIRE(result.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 1);
  REQUIRE(priority.load(std::memory_order_acquire) == TrackResolutionPriority::Speculative);
  REQUIRE(result->source == PreparedTrackSource::PrefetchHit);
}

void testInitialAcquireRunsForeground()
{
  FakeClock clock;
  std::atomic<int> calls{};
  std::atomic<TrackResolutionPriority> priority{TrackResolutionPriority::Speculative};
  const auto item = request(2);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority invocationPriority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      priority.store(invocationPriority, std::memory_order_release);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  auto result = coordinator.acquire(item);

  REQUIRE(result.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 1);
  REQUIRE(priority.load(std::memory_order_acquire) == TrackResolutionPriority::Foreground);
  REQUIRE(result->source == PreparedTrackSource::Foreground);
}

void testPendingPrefetchPromotesToForeground()
{
  FakeClock clock;
  const auto blocker = request(3);
  const auto item = request(4);
  std::atomic<bool> blockerEntered{false};
  std::atomic<bool> releaseBlocker{false};
  std::atomic<int> cancellationChecks{};
  std::atomic<TrackResolutionPriority> itemPriority{TrackResolutionPriority::Speculative};

  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority invocationPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      if (value.itemId == blocker.itemId)
      {
        blockerEntered.store(true, std::memory_order_release);
        // Keep the sole worker occupied even after this obsolete fixture job
        // is cancelled, so acquire() deterministically promotes the pending
        // next item before it can start.
        while (!releaseBlocker.load(std::memory_order_acquire))
        {
          std::this_thread::sleep_for(1ms);
        }
      }
      else
      {
        itemPriority.store(invocationPriority, std::memory_order_release);
      }
      if (cancelRequested())
      {
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(blocker);
  waitUntil([&] { return blockerEntered.load(std::memory_order_acquire); });
  coordinator.updateFront(item);
  std::optional<TrackResolutionCoordinator::ResolveResult> result;
  std::jthread acquiring([&] {
    result.emplace(coordinator.acquire(item, [&] {
      cancellationChecks.fetch_add(1, std::memory_order_acq_rel);
      return false;
    }));
  });
  waitUntil([&] { return cancellationChecks.load(std::memory_order_acquire) >= 2; });
  releaseBlocker.store(true, std::memory_order_release);
  acquiring.join();

  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  REQUIRE(itemPriority.load(std::memory_order_acquire) == TrackResolutionPriority::Foreground);
  REQUIRE((*result)->source == PreparedTrackSource::PrefetchPromoted);
}

void testFailedPrefetchRetriesOnceInForeground()
{
  FakeClock clock;
  std::atomic<int> calls{};
  std::mutex prioritiesMutex;
  std::vector<TrackResolutionPriority> priorities;
  const auto item = request(5);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority priority,
      const ExtractorCancelPredicate&) {
      {
        std::lock_guard lock(prioritiesMutex);
        priorities.push_back(priority);
      }
      const int invocation = calls.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (invocation == 1)
      {
        return TrackResolutionCoordinator::ResolveResult(std::unexpected(failure()));
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return calls.load(std::memory_order_acquire) == 1; });
  auto result = coordinator.acquire(item);

  REQUIRE(result.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
  REQUIRE(result->source == PreparedTrackSource::PrefetchFailedFallback);
  std::lock_guard lock(prioritiesMutex);
  REQUIRE(priorities.size() == 2);
  REQUIRE(priorities[0] == TrackResolutionPriority::Speculative);
  REQUIRE(priorities[1] == TrackResolutionPriority::Foreground);
}

void testPermanentPrefetchFailureIsNotResolvedAgain()
{
  FakeClock clock;
  std::atomic<int> calls{};
  std::atomic<bool> releaseJoined{false};
  const auto finished = request(7);
  const auto barrier = request(8);
  const auto joined = request(9);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      if (value.itemId == barrier.itemId)
      {
        return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
      }
      if (value.itemId == joined.itemId)
      {
        while (!releaseJoined.load(std::memory_order_acquire))
        {
          std::this_thread::sleep_for(1ms);
        }
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::RateLimited)));
      }
      return TrackResolutionCoordinator::ResolveResult(
        std::unexpected(failure(ExtractorErrorCategory::Unavailable)));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(finished);
  waitUntil([&] { return calls.load(std::memory_order_acquire) == 1; });
  {
    // The pin stops the barrier from preempting the prefetch, and the single worker runs the
    // barrier only after storing the prefetch result, so that result is stored once it returns.
    auto pin = coordinator.claim(finished);
    REQUIRE(coordinator.acquire(barrier).has_value());
  }
  auto stored = coordinator.acquire(finished);
  REQUIRE(!stored.has_value());
  REQUIRE(stored.error().category == ExtractorErrorCategory::Unavailable);
  REQUIRE(calls.load(std::memory_order_acquire) == 2);

  // Joining a still-running prefetch must not retry a rate limit either; the caller reacts to it.
  coordinator.updateFront(joined);
  waitUntil([&] { return calls.load(std::memory_order_acquire) == 3; });
  std::atomic<int> cancellationChecks{};
  std::optional<TrackResolutionCoordinator::ResolveResult> joinedResult;
  std::jthread acquiring([&] {
    joinedResult.emplace(coordinator.acquire(joined, [&] {
      cancellationChecks.fetch_add(1, std::memory_order_acq_rel);
      return false;
    }));
  });
  waitUntil([&] { return cancellationChecks.load(std::memory_order_acquire) >= 2; });
  releaseJoined.store(true, std::memory_order_release);
  acquiring.join();

  REQUIRE(joinedResult.has_value() && !joinedResult->has_value());
  REQUIRE(joinedResult->error().category == ExtractorErrorCategory::RateLimited);
  REQUIRE(calls.load(std::memory_order_acquire) == 3);
}

void testUndatedStalePrefetchRefreshes()
{
  FakeClock clock;
  std::atomic<int> calls{};
  std::atomic<bool> speculativeEntered{false};
  std::atomic<bool> releaseSpeculative{false};
  const auto item = request(6);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority priority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      auto valuePrepared = prepared(value, clock);
      if (priority == TrackResolutionPriority::Speculative)
      {
        speculativeEntered.store(true, std::memory_order_release);
        while (!releaseSpeculative.load(std::memory_order_acquire))
        {
          std::this_thread::sleep_for(1ms);
        }
      }
      return TrackResolutionCoordinator::ResolveResult(std::move(valuePrepared));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return speculativeEntered.load(std::memory_order_acquire); });
  clock.steadySeconds.fetch_add(16 * 60, std::memory_order_acq_rel);
  releaseSpeculative.store(true, std::memory_order_release);
  auto result = coordinator.acquire(item);

  REQUIRE(result.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
  REQUIRE(result->source == PreparedTrackSource::PrefetchStaleFallback);
}

void testUndatedFreshnessBoundary()
{
  for (const auto& [age, expectedCalls] : {std::pair{900s, 1}, std::pair{901s, 2}})
  {
    FakeClock clock;
    std::atomic<int> calls{};
    std::atomic<bool> speculativeEntered{false};
    std::atomic<bool> releaseSpeculative{false};
    const auto item = request(static_cast<uint64_t>(90 + expectedCalls));
    TrackResolutionCoordinator coordinator(
      [&](
        const TrackResolutionRequest& value,
        TrackResolutionPriority priority,
        const ExtractorCancelPredicate&) {
        calls.fetch_add(1, std::memory_order_acq_rel);
        auto valuePrepared = prepared(value, clock);
        if (priority == TrackResolutionPriority::Speculative)
        {
          speculativeEntered.store(true, std::memory_order_release);
          while (!releaseSpeculative.load(std::memory_order_acquire))
          {
            std::this_thread::sleep_for(1ms);
          }
        }
        return TrackResolutionCoordinator::ResolveResult(std::move(valuePrepared));
      },
      [&] { return clock.steadyNow(); },
      [&] { return clock.systemNow(); });

    coordinator.updateFront(item);
    waitUntil([&] { return speculativeEntered.load(std::memory_order_acquire); });
    clock.steadySeconds.fetch_add(age.count(), std::memory_order_acq_rel);
    releaseSpeculative.store(true, std::memory_order_release);
    auto result = coordinator.acquire(item);

    REQUIRE(result.has_value());
    REQUIRE(calls.load(std::memory_order_acquire) == expectedCalls);
  }
}

void testExpiringAndLivePrefetchesRefresh()
{
  {
    FakeClock clock;
    std::atomic<int> calls{};
    const auto item = request(7);
    TrackResolutionCoordinator coordinator(
      [&](
        const TrackResolutionRequest& value,
        TrackResolutionPriority priority,
        const ExtractorCancelPredicate&) {
        calls.fetch_add(1, std::memory_order_acq_rel);
        const auto expiry = priority == TrackResolutionPriority::Speculative
                              ? clock.systemNow() + 5min - 1s
                              : clock.systemNow() + 1h;
        return TrackResolutionCoordinator::ResolveResult(prepared(value, clock, false, expiry));
      },
      [&] { return clock.steadyNow(); },
      [&] { return clock.systemNow(); });

    coordinator.updateFront(item);
    waitUntil([&] { return calls.load(std::memory_order_acquire) == 1; });
    auto result = coordinator.acquire(item);
    REQUIRE(result.has_value());
    REQUIRE(calls.load(std::memory_order_acquire) == 2);
    REQUIRE(result->source == PreparedTrackSource::PrefetchStaleFallback);
  }

  {
    FakeClock clock;
    std::atomic<int> calls{};
    const auto item = request(70);
    TrackResolutionCoordinator coordinator(
      [&](
        const TrackResolutionRequest& value,
        TrackResolutionPriority,
        const ExtractorCancelPredicate&) {
        calls.fetch_add(1, std::memory_order_acq_rel);
        return TrackResolutionCoordinator::ResolveResult(
          prepared(value, clock, false, clock.systemNow() + 5min));
      },
      [&] { return clock.steadyNow(); },
      [&] { return clock.systemNow(); });

    coordinator.updateFront(item);
    waitUntil([&] { return calls.load(std::memory_order_acquire) == 1; });
    auto result = coordinator.acquire(item);
    REQUIRE(result.has_value());
    REQUIRE(calls.load(std::memory_order_acquire) == 1);
    REQUIRE(result->source == PreparedTrackSource::PrefetchHit);
  }

  {
    FakeClock clock;
    std::atomic<int> calls{};
    const auto item = request(8);
    TrackResolutionCoordinator coordinator(
      [&](
        const TrackResolutionRequest& value,
        TrackResolutionPriority,
        const ExtractorCancelPredicate&) {
        calls.fetch_add(1, std::memory_order_acq_rel);
        return TrackResolutionCoordinator::ResolveResult(prepared(value, clock, true));
      },
      [&] { return clock.steadyNow(); },
      [&] { return clock.systemNow(); });

    coordinator.updateFront(item);
    waitUntil([&] { return calls.load(std::memory_order_acquire) == 1; });
    auto result = coordinator.acquire(item);
    REQUIRE(result.has_value());
    REQUIRE(result->info.isLive);
    REQUIRE(calls.load(std::memory_order_acquire) == 2);
    REQUIRE(result->source == PreparedTrackSource::PrefetchLiveFallback);
  }
}

void testCallerCancellationStopsForegroundWork()
{
  FakeClock clock;
  std::atomic<bool> entered{false};
  std::atomic<bool> cancel{false};
  const auto item = request(9);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest&,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      entered.store(true, std::memory_order_release);
      while (!cancelRequested())
      {
        std::this_thread::sleep_for(1ms);
      }
      return TrackResolutionCoordinator::ResolveResult(
        std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  std::optional<TrackResolutionCoordinator::ResolveResult> result;
  std::jthread acquiring([&] {
    result.emplace(
      coordinator.acquire(item, [&] { return cancel.load(std::memory_order_acquire); }));
  });
  waitUntil([&] { return entered.load(std::memory_order_acquire); });
  cancel.store(true, std::memory_order_release);
  acquiring.join();

  REQUIRE(result.has_value());
  REQUIRE(!result->has_value());
  REQUIRE(result->error().category == ExtractorErrorCategory::Cancelled);
}

void testFrontChangeCancelsObsoleteSpeculation()
{
  FakeClock clock;
  const auto first = request(10);
  const auto second = request(11);
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> firstCancelled{false};
  std::atomic<int> secondCalls{};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      if (value.itemId == first.itemId)
      {
        firstEntered.store(true, std::memory_order_release);
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        firstCancelled.store(true, std::memory_order_release);
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      secondCalls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  coordinator.updateFront(second);
  waitUntil([&] {
    return firstCancelled.load(std::memory_order_acquire)
           && secondCalls.load(std::memory_order_acquire) == 1;
  });
  auto result = coordinator.acquire(second);

  REQUIRE(result.has_value());
  REQUIRE(result->source == PreparedTrackSource::PrefetchHit);
  REQUIRE(secondCalls.load(std::memory_order_acquire) == 1);
}

void testInvalidateForcesFreshForegroundResolution()
{
  FakeClock clock;
  std::atomic<int> calls{};
  const auto item = request(12);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return calls.load(std::memory_order_acquire) == 1; });
  std::this_thread::sleep_for(10ms);
  coordinator.invalidate(item.itemId);
  auto result = coordinator.acquire(item);

  REQUIRE(result.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
  REQUIRE(result->source != PreparedTrackSource::PrefetchHit);
}

void testFrontMutationPrunesObsoletePreparedValue()
{
  FakeClock clock;
  std::atomic<int> firstCalls{};
  std::atomic<int> secondCalls{};
  const auto first = request(13);
  const auto second = request(14);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      (value.itemId == first.itemId ? firstCalls : secondCalls)
        .fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstCalls.load(std::memory_order_acquire) == 1; });
  std::this_thread::sleep_for(10ms);
  coordinator.updateFront(second);
  waitUntil([&] { return secondCalls.load(std::memory_order_acquire) == 1; });
  std::this_thread::sleep_for(10ms);
  coordinator.updateFront(first);
  waitUntil([&] { return firstCalls.load(std::memory_order_acquire) == 2; });
  auto result = coordinator.acquire(first);

  REQUIRE(result.has_value());
  REQUIRE(firstCalls.load(std::memory_order_acquire) == 2);
}

void testClaimedPreparedValueSurvivesFrontMutation()
{
  FakeClock clock;
  std::atomic<int> firstCalls{};
  std::atomic<int> secondCalls{};
  const auto first = request(91);
  const auto second = request(92);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      (value.itemId == first.itemId ? firstCalls : secondCalls)
        .fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return coordinator.hasPrepared(first); });
  auto claim = coordinator.claim(first);
  REQUIRE(static_cast<bool>(claim));

  coordinator.updateFront(second);
  auto result = coordinator.acquire(std::move(claim));

  REQUIRE(result.has_value());
  REQUIRE(result->itemId == first.itemId);
  REQUIRE(result->source == PreparedTrackSource::PrefetchHit);
  REQUIRE(firstCalls.load(std::memory_order_acquire) == 1);
}

void testClaimedRunningPrefetchSurvivesFrontMutation()
{
  FakeClock clock;
  const auto first = request(93);
  const auto second = request(94);
  std::atomic<int> firstCalls{};
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> releaseFirst{false};
  std::atomic<bool> firstCancelled{false};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      if (value.itemId == first.itemId)
      {
        firstCalls.fetch_add(1, std::memory_order_acq_rel);
        firstEntered.store(true, std::memory_order_release);
        while (!releaseFirst.load(std::memory_order_acquire))
        {
          firstCancelled.store(cancelRequested(), std::memory_order_release);
          std::this_thread::sleep_for(1ms);
        }
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  auto claim = coordinator.claim(first);
  REQUIRE(static_cast<bool>(claim));
  coordinator.updateFront(second);

  std::optional<TrackResolutionCoordinator::ResolveResult> result;
  std::jthread acquiring([&] { result.emplace(coordinator.acquire(std::move(claim))); });
  std::this_thread::sleep_for(20ms);
  REQUIRE(!firstCancelled.load(std::memory_order_acquire));
  releaseFirst.store(true, std::memory_order_release);
  acquiring.join();

  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  REQUIRE((*result)->itemId == first.itemId);
  REQUIRE(firstCalls.load(std::memory_order_acquire) == 1);
}

void testDroppedClaimReleasesObsoleteRunningPrefetch()
{
  FakeClock clock;
  const auto first = request(97);
  const auto second = request(98);
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> firstCancelled{false};
  std::atomic<int> secondCalls{};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      if (value.itemId == first.itemId)
      {
        firstEntered.store(true, std::memory_order_release);
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        firstCancelled.store(true, std::memory_order_release);
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      REQUIRE(value.itemId == second.itemId);
      secondCalls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  auto claim = coordinator.claim(first);
  REQUIRE(static_cast<bool>(claim));

  // The front mutation must preserve a live playback claim. Destroying that
  // claim afterwards must release its pin and unblock the sole worker.
  coordinator.updateFront(second);
  REQUIRE(!firstCancelled.load(std::memory_order_acquire));
  claim = TrackResolutionClaim{};

  waitUntil([&] {
    return firstCancelled.load(std::memory_order_acquire)
           && secondCalls.load(std::memory_order_acquire) == 1;
  });
  auto result = coordinator.acquire(second);
  REQUIRE(result.has_value());
  REQUIRE(result->itemId == second.itemId);
}

void testImmediatelyCancelledClaimDoesNotPinObsoletePrefetch()
{
  FakeClock clock;
  const auto first = request(99);
  const auto second = request(100);
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> firstCancelled{false};
  std::atomic<int> secondCalls{};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      if (value.itemId == first.itemId)
      {
        firstEntered.store(true, std::memory_order_release);
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        firstCancelled.store(true, std::memory_order_release);
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      REQUIRE(value.itemId == second.itemId);
      secondCalls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  auto claim = coordinator.claim(first);
  auto cancelled = coordinator.acquire(std::move(claim), [] { return true; });
  REQUIRE(!cancelled.has_value());
  REQUIRE(cancelled.error().category == ExtractorErrorCategory::Cancelled);

  coordinator.updateFront(second);
  waitUntil([&] {
    return firstCancelled.load(std::memory_order_acquire)
           && secondCalls.load(std::memory_order_acquire) == 1;
  });
  auto result = coordinator.acquire(second);
  REQUIRE(result.has_value());
  REQUIRE(result->itemId == second.itemId);
}

void testDroppedClaimDoesNotInvalidateJoinedFinishedResult()
{
  FakeClock clock;
  const auto first = request(103);
  std::atomic<int> firstCalls{};
  std::atomic<int> cancellationChecks{};
  std::atomic<int> freshnessChecks{};
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> releaseFirst{false};
  std::atomic<bool> freshnessEntered{false};
  std::atomic<bool> releaseFreshness{false};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      if (value.itemId == first.itemId)
      {
        firstCalls.fetch_add(1, std::memory_order_acq_rel);
        firstEntered.store(true, std::memory_order_release);
        while (!releaseFirst.load(std::memory_order_acquire))
        {
          std::this_thread::sleep_for(1ms);
        }
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] {
      if (freshnessChecks.fetch_add(1, std::memory_order_acq_rel) == 0)
      {
        freshnessEntered.store(true, std::memory_order_release);
        while (!releaseFreshness.load(std::memory_order_acquire))
        {
          std::this_thread::sleep_for(1ms);
        }
      }
      return clock.steadyNow();
    },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  auto claim = coordinator.claim(first);
  coordinator.updateFront(std::nullopt);

  std::optional<TrackResolutionCoordinator::ResolveResult> result;
  std::jthread acquiring([&] {
    result.emplace(coordinator.acquire(first, [&] {
      cancellationChecks.fetch_add(1, std::memory_order_acq_rel);
      return false;
    }));
  });
  waitUntil([&] { return cancellationChecks.load(std::memory_order_acquire) >= 2; });
  releaseFirst.store(true, std::memory_order_release);
  waitUntil([&] { return freshnessEntered.load(std::memory_order_acquire); });

  claim = TrackResolutionClaim{};
  releaseFreshness.store(true, std::memory_order_release);
  acquiring.join();

  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  REQUIRE((*result)->itemId == first.itemId);
  REQUIRE(firstCalls.load(std::memory_order_acquire) == 1);
}

void testReturningToClaimedFrontRearmsRunningPrefetch()
{
  FakeClock clock;
  const auto first = request(105);
  const auto second = request(106);
  std::atomic<int> firstCalls{};
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> firstCancelled{false};
  std::atomic<bool> releaseFirst{false};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      if (value.itemId == first.itemId)
      {
        firstCalls.fetch_add(1, std::memory_order_acq_rel);
        firstEntered.store(true, std::memory_order_release);
        while (!releaseFirst.load(std::memory_order_acquire))
        {
          firstCancelled.store(cancelRequested(), std::memory_order_release);
          std::this_thread::sleep_for(1ms);
        }
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  auto claim = coordinator.claim(first);
  coordinator.updateFront(second);
  coordinator.updateFront(first);
  claim = TrackResolutionClaim{};
  REQUIRE(!firstCancelled.load(std::memory_order_acquire));

  releaseFirst.store(true, std::memory_order_release);
  waitUntil([&] { return coordinator.hasPrepared(first); });
  auto result = coordinator.acquire(first);

  REQUIRE(result.has_value());
  REQUIRE(result->itemId == first.itemId);
  REQUIRE(firstCalls.load(std::memory_order_acquire) == 1);
}

void testCancelledClaimedAcquirePreservesOtherClaim()
{
  FakeClock clock;
  const auto first = request(107);
  const auto second = request(108);
  std::atomic<int> firstCalls{};
  std::atomic<int> firstCancellationChecks{};
  std::atomic<int> secondCancellationChecks{};
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> cancelFirstCaller{false};
  std::atomic<bool> resolverSawCancellation{false};
  std::atomic<bool> releaseFirst{false};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      if (value.itemId == first.itemId)
      {
        firstCalls.fetch_add(1, std::memory_order_acq_rel);
        firstEntered.store(true, std::memory_order_release);
        while (!releaseFirst.load(std::memory_order_acquire))
        {
          if (cancelRequested())
          {
            resolverSawCancellation.store(true, std::memory_order_release);
            return TrackResolutionCoordinator::ResolveResult(
              std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
          }
          std::this_thread::sleep_for(1ms);
        }
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  auto firstClaim = coordinator.claim(first);
  auto secondClaim = coordinator.claim(first);
  coordinator.updateFront(second);

  std::optional<TrackResolutionCoordinator::ResolveResult> firstResult;
  std::jthread firstAcquire([&] {
    firstResult.emplace(coordinator.acquire(std::move(firstClaim), [&] {
      firstCancellationChecks.fetch_add(1, std::memory_order_acq_rel);
      return cancelFirstCaller.load(std::memory_order_acquire);
    }));
  });
  waitUntil([&] { return firstCancellationChecks.load(std::memory_order_acquire) >= 2; });
  cancelFirstCaller.store(true, std::memory_order_release);
  firstAcquire.join();
  REQUIRE(firstResult.has_value());
  REQUIRE(!firstResult->has_value());
  REQUIRE(!resolverSawCancellation.load(std::memory_order_acquire));

  std::optional<TrackResolutionCoordinator::ResolveResult> secondResult;
  std::jthread secondAcquire([&] {
    secondResult.emplace(coordinator.acquire(std::move(secondClaim), [&] {
      secondCancellationChecks.fetch_add(1, std::memory_order_acq_rel);
      return false;
    }));
  });
  waitUntil([&] { return secondCancellationChecks.load(std::memory_order_acquire) >= 2; });
  releaseFirst.store(true, std::memory_order_release);
  secondAcquire.join();

  REQUIRE(secondResult.has_value());
  REQUIRE(secondResult->has_value());
  REQUIRE((*secondResult)->itemId == first.itemId);
  REQUIRE(firstCalls.load(std::memory_order_acquire) == 1);
}

void testInvalidatedClaimCannotPublishPreparedValue()
{
  FakeClock clock;
  const auto item = request(95);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return coordinator.hasPrepared(item); });
  auto claim = coordinator.claim(item);
  coordinator.cancelAll();
  auto result = coordinator.acquire(std::move(claim));

  REQUIRE(!result.has_value());
  REQUIRE(result.error().category == ExtractorErrorCategory::Cancelled);
}

void testCancelledForegroundJobIsNotRejoined()
{
  FakeClock clock;
  const auto item = request(96);
  std::atomic<int> calls{};
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> cancelFirstCaller{false};
  std::atomic<bool> firstCancellationObserved{false};
  std::atomic<bool> releaseFirst{false};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      const int invocation = calls.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (invocation == 1)
      {
        firstEntered.store(true, std::memory_order_release);
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        firstCancellationObserved.store(true, std::memory_order_release);
        while (!releaseFirst.load(std::memory_order_acquire))
        {
          std::this_thread::sleep_for(1ms);
        }
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });
  coordinator.setEnabled(false);

  std::optional<TrackResolutionCoordinator::ResolveResult> firstResult;
  std::jthread firstCaller([&] {
    firstResult.emplace(
      coordinator.acquire(item, [&] { return cancelFirstCaller.load(std::memory_order_acquire); }));
  });
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  cancelFirstCaller.store(true, std::memory_order_release);
  waitUntil([&] { return firstCancellationObserved.load(std::memory_order_acquire); });

  std::optional<TrackResolutionCoordinator::ResolveResult> secondResult;
  std::jthread secondCaller([&] { secondResult.emplace(coordinator.acquire(item)); });
  releaseFirst.store(true, std::memory_order_release);
  firstCaller.join();
  secondCaller.join();

  REQUIRE(firstResult.has_value());
  REQUIRE(!firstResult->has_value());
  REQUIRE(secondResult.has_value());
  REQUIRE(secondResult->has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
}

void testResolverConcurrencyNeverExceedsOne()
{
  FakeClock clock;
  const auto speculative = request(15);
  const auto foreground = request(16);
  std::atomic<int> active{};
  std::atomic<int> maximumActive{};
  std::atomic<bool> speculativeEntered{false};

  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      const int current = active.fetch_add(1, std::memory_order_acq_rel) + 1;
      int observedMaximum = maximumActive.load(std::memory_order_acquire);
      while (current > observedMaximum
             && !maximumActive.compare_exchange_weak(
               observedMaximum, current, std::memory_order_acq_rel))
      {
      }

      if (value.itemId == speculative.itemId)
      {
        speculativeEntered.store(true, std::memory_order_release);
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        std::this_thread::sleep_for(20ms);
      }
      active.fetch_sub(1, std::memory_order_acq_rel);
      if (cancelRequested())
      {
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(speculative);
  waitUntil([&] { return speculativeEntered.load(std::memory_order_acquire); });
  auto result = coordinator.acquire(foreground);

  REQUIRE(result.has_value());
  REQUIRE(maximumActive.load(std::memory_order_acquire) == 1);
  REQUIRE(result->source != PreparedTrackSource::PrefetchHit);
}

void testPromotedPrefetchPreservesForegroundFifo()
{
  FakeClock clock;
  const auto blocker = request(82);
  const auto olderForeground = request(83);
  const auto promotedPrefetch = request(84);
  std::atomic<bool> blockerEntered{false};
  std::atomic<bool> blockerCancellationObserved{false};
  std::atomic<bool> releaseBlocker{false};
  std::atomic<bool> olderCallerStarted{false};
  std::atomic<bool> newerCallerStarted{false};
  std::mutex orderMutex;
  std::vector<uint64_t> executionOrder;

  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      if (value.itemId == blocker.itemId)
      {
        blockerEntered.store(true, std::memory_order_release);
        while (!releaseBlocker.load(std::memory_order_acquire))
        {
          if (cancelRequested())
          {
            blockerCancellationObserved.store(true, std::memory_order_release);
          }
          std::this_thread::sleep_for(1ms);
        }
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      {
        std::lock_guard lock(orderMutex);
        executionOrder.push_back(value.itemId);
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(blocker);
  waitUntil([&] { return blockerEntered.load(std::memory_order_acquire); });

  std::optional<TrackResolutionCoordinator::ResolveResult> olderResult;
  std::jthread olderCaller([&] {
    olderCallerStarted.store(true, std::memory_order_release);
    olderResult.emplace(coordinator.acquire(olderForeground));
  });
  waitUntil([&] { return olderCallerStarted.load(std::memory_order_acquire); });
  waitUntil([&] { return blockerCancellationObserved.load(std::memory_order_acquire); });
  std::this_thread::sleep_for(10ms);

  coordinator.updateFront(promotedPrefetch);
  std::optional<TrackResolutionCoordinator::ResolveResult> newerResult;
  std::jthread newerCaller([&] {
    newerCallerStarted.store(true, std::memory_order_release);
    newerResult.emplace(coordinator.acquire(promotedPrefetch));
  });
  waitUntil([&] { return newerCallerStarted.load(std::memory_order_acquire); });
  std::this_thread::sleep_for(10ms);

  releaseBlocker.store(true, std::memory_order_release);
  olderCaller.join();
  newerCaller.join();

  REQUIRE(olderResult.has_value());
  REQUIRE(olderResult->has_value());
  REQUIRE(newerResult.has_value());
  REQUIRE(newerResult->has_value());
  REQUIRE(
    (executionOrder == std::vector<uint64_t>{olderForeground.itemId, promotedPrefetch.itemId}));
}

void testDisabledModeAndCancelAll()
{
  FakeClock clock;
  std::atomic<int> calls{};
  const auto item = request(17);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority priority,
      const ExtractorCancelPredicate&) {
      REQUIRE(priority == TrackResolutionPriority::Foreground);
      calls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.setEnabled(false);
  coordinator.updateFront(item);
  std::this_thread::sleep_for(10ms);
  REQUIRE(calls.load(std::memory_order_acquire) == 0);
  auto result = coordinator.acquire(item);
  REQUIRE(result.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 1);
  REQUIRE(result->source == PreparedTrackSource::PrefetchDisabled);
  coordinator.cancelAll();
}

void testFreshRepeatReuseAvoidsResolverCall()
{
  FakeClock clock;
  std::atomic<int> calls{};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  const auto first = request(71, "repeat-query");
  auto firstResult = coordinator.acquire(first);
  REQUIRE(firstResult.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 1);

  const auto repeated = request(72, first.query);
  coordinator.stageRepeatReuse(repeated, *firstResult);
  coordinator.updateFront(repeated);
  auto repeatedResult = coordinator.acquire(repeated);
  REQUIRE(repeatedResult.has_value());
  REQUIRE(repeatedResult->itemId == repeated.itemId);
  REQUIRE(repeatedResult->source == PreparedTrackSource::RepeatReuse);
  REQUIRE(calls.load(std::memory_order_acquire) == 1);

  clock.steadySeconds.fetch_add(16 * 60, std::memory_order_acq_rel);
  const auto staleRepeat = request(73, repeated.query);
  coordinator.stageRepeatReuse(staleRepeat, *repeatedResult);
  coordinator.updateFront(staleRepeat);
  auto staleResult = coordinator.acquire(staleRepeat);
  REQUIRE(staleResult.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
  REQUIRE(staleResult->source != PreparedTrackSource::RepeatReuse);
}

void testCancelAllBetweenSpeculativeAndForegroundRetryDoesNotRestart()
{
  FakeClock clock;
  const auto item = request(19);
  std::atomic<int> calls{};
  std::atomic<int> cancellationChecks{};
  std::atomic<int> freshnessChecks{};
  std::atomic<bool> speculativeEntered{false};
  TrackResolutionCoordinator* coordinatorPointer = nullptr;

  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority priority,
      const ExtractorCancelPredicate&) {
      const int invocation = calls.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (invocation == 1)
      {
        REQUIRE(priority == TrackResolutionPriority::Speculative);
        speculativeEntered.store(true, std::memory_order_release);
        // The second caller-cancellation check occurs only after acquire() has
        // joined this running job and entered its wait loop.
        waitUntil([&] { return cancellationChecks.load(std::memory_order_acquire) >= 2; });
        auto stale = prepared(value, clock);
        stale.resolvedAt -= 16min;
        return TrackResolutionCoordinator::ResolveResult(std::move(stale));
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] {
      const int check = freshnessChecks.fetch_add(1, std::memory_order_acq_rel) + 1;
      // A joined speculative job is deliberately not cached, so this is
      // acquire() checking the stale result immediately before its retry.
      if (check == 1)
      {
        REQUIRE(coordinatorPointer != nullptr);
        coordinatorPointer->cancelAll();
      }
      return clock.steadyNow();
    },
    [&] { return clock.systemNow(); });
  coordinatorPointer = &coordinator;

  coordinator.updateFront(item);
  waitUntil([&] { return speculativeEntered.load(std::memory_order_acquire); });
  auto result = coordinator.acquire(item, [&] {
    cancellationChecks.fetch_add(1, std::memory_order_acq_rel);
    return false;
  });

  REQUIRE(!result.has_value());
  REQUIRE(result.error().category == ExtractorErrorCategory::Cancelled);
  REQUIRE(calls.load(std::memory_order_acquire) == 1);
  REQUIRE(freshnessChecks.load(std::memory_order_acquire) == 1);
}

void testReturningToCancelledFrontRearmsPrefetch()
{
  FakeClock clock;
  const auto first = request(74);
  const auto other = request(75);
  std::atomic<int> calls{};
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> firstSawCancellation{false};
  std::atomic<bool> releaseFirst{false};

  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority priority,
      const ExtractorCancelPredicate& cancelRequested) {
      const int invocation = calls.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (value.itemId == first.itemId && invocation == 1)
      {
        REQUIRE(priority == TrackResolutionPriority::Speculative);
        firstEntered.store(true, std::memory_order_release);
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        firstSawCancellation.store(true, std::memory_order_release);
        while (!releaseFirst.load(std::memory_order_acquire))
        {
          std::this_thread::sleep_for(1ms);
        }
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      REQUIRE(value.itemId == first.itemId);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(first);
  waitUntil([&] { return firstEntered.load(std::memory_order_acquire); });
  coordinator.updateFront(other);
  waitUntil([&] { return firstSawCancellation.load(std::memory_order_acquire); });
  coordinator.updateFront(first);
  releaseFirst.store(true, std::memory_order_release);

  waitUntil([&] { return calls.load(std::memory_order_acquire) == 2; });
  auto result = coordinator.acquire(first);
  REQUIRE(result.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
  REQUIRE(result->source == PreparedTrackSource::PrefetchHit);
}

void testInvalidatedLateSuccessRefreshesInForeground()
{
  FakeClock clock;
  const auto item = request(76);
  std::atomic<int> calls{};
  std::atomic<int> cancellationChecks{};
  std::atomic<bool> speculativeEntered{false};

  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority priority,
      const ExtractorCancelPredicate& cancelRequested) {
      const int invocation = calls.fetch_add(1, std::memory_order_acq_rel) + 1;
      auto result = prepared(value, clock);
      if (invocation == 1)
      {
        REQUIRE(priority == TrackResolutionPriority::Speculative);
        speculativeEntered.store(true, std::memory_order_release);
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        result.info.title = "invalidated-late-success";
      }
      else
      {
        REQUIRE(priority == TrackResolutionPriority::Foreground);
        result.info.title = "fresh-foreground";
      }
      return TrackResolutionCoordinator::ResolveResult(std::move(result));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return speculativeEntered.load(std::memory_order_acquire); });
  std::jthread invalidating([&] {
    waitUntil([&] { return cancellationChecks.load(std::memory_order_acquire) >= 2; });
    coordinator.invalidate(item.itemId);
  });
  auto result = coordinator.acquire(item, [&] {
    cancellationChecks.fetch_add(1, std::memory_order_acq_rel);
    return false;
  });
  invalidating.join();

  REQUIRE(result.has_value());
  REQUIRE(result->info.title == "fresh-foreground");
  REQUIRE(result->source == PreparedTrackSource::PrefetchCancelledFallback);
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
}

void runFinishedResultCancellationBarrierTest(bool cancelEverything)
{
  FakeClock clock;
  const auto item = request(cancelEverything ? 101 : 102);
  std::atomic<int> calls{};
  std::atomic<int> cancellationChecks{};
  std::atomic<bool> resolverEntered{false};
  std::atomic<bool> releaseResolver{false};
  std::atomic<bool> freshnessCheckEntered{false};
  std::atomic<bool> releaseFreshnessCheck{false};

  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority priority,
      const ExtractorCancelPredicate&) {
      REQUIRE(priority == TrackResolutionPriority::Speculative);
      calls.fetch_add(1, std::memory_order_acq_rel);
      resolverEntered.store(true, std::memory_order_release);
      while (!releaseResolver.load(std::memory_order_acquire))
      {
        std::this_thread::sleep_for(1ms);
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] {
      freshnessCheckEntered.store(true, std::memory_order_release);
      while (!releaseFreshnessCheck.load(std::memory_order_acquire))
      {
        std::this_thread::sleep_for(1ms);
      }
      return clock.steadyNow();
    },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return resolverEntered.load(std::memory_order_acquire); });

  std::optional<TrackResolutionCoordinator::ResolveResult> result;
  std::jthread acquiring([&] {
    result.emplace(coordinator.acquire(item, [&] {
      cancellationChecks.fetch_add(1, std::memory_order_acq_rel);
      return false;
    }));
  });
  waitUntil([&] { return cancellationChecks.load(std::memory_order_acquire) >= 2; });
  releaseResolver.store(true, std::memory_order_release);
  waitUntil([&] { return freshnessCheckEntered.load(std::memory_order_acquire); });

  // acquire() has copied a finished success and is outside the coordinator
  // mutex. Cancellation must still linearize before any success is returned.
  if (cancelEverything)
  {
    coordinator.cancelAll();
  }
  else
  {
    coordinator.invalidate(item.itemId);
  }
  releaseFreshnessCheck.store(true, std::memory_order_release);
  acquiring.join();

  REQUIRE(result.has_value());
  REQUIRE(!result->has_value());
  REQUIRE(result->error().category == ExtractorErrorCategory::Cancelled);
  REQUIRE(calls.load(std::memory_order_acquire) == 1);
}

void testCancelAllIsFinishedResultPublicationBarrier()
{
  runFinishedResultCancellationBarrierTest(true);
}

void testInvalidateIsFinishedResultPublicationBarrier()
{
  runFinishedResultCancellationBarrierTest(false);
}

void testCallerCancellationDuringFreshnessRejectsFinishedResult()
{
  FakeClock clock;
  const auto item = request(109);
  std::atomic<int> cancellationChecks{};
  std::atomic<bool> resolverEntered{false};
  std::atomic<bool> releaseResolver{false};
  std::atomic<bool> freshnessEntered{false};
  std::atomic<bool> releaseFreshness{false};
  std::atomic<bool> callerCancelled{false};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      resolverEntered.store(true, std::memory_order_release);
      while (!releaseResolver.load(std::memory_order_acquire))
      {
        std::this_thread::sleep_for(1ms);
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] {
      freshnessEntered.store(true, std::memory_order_release);
      while (!releaseFreshness.load(std::memory_order_acquire))
      {
        std::this_thread::sleep_for(1ms);
      }
      return clock.steadyNow();
    },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return resolverEntered.load(std::memory_order_acquire); });
  std::optional<TrackResolutionCoordinator::ResolveResult> result;
  std::jthread acquiring([&] {
    result.emplace(coordinator.acquire(item, [&] {
      cancellationChecks.fetch_add(1, std::memory_order_acq_rel);
      return callerCancelled.load(std::memory_order_acquire);
    }));
  });
  waitUntil([&] { return cancellationChecks.load(std::memory_order_acquire) >= 2; });
  releaseResolver.store(true, std::memory_order_release);
  waitUntil([&] { return freshnessEntered.load(std::memory_order_acquire); });

  callerCancelled.store(true, std::memory_order_release);
  releaseFreshness.store(true, std::memory_order_release);
  acquiring.join();

  REQUIRE(result.has_value());
  REQUIRE(!result->has_value());
  REQUIRE(result->error().category == ExtractorErrorCategory::Cancelled);
}

void testCancelledEpochRejectsLateRepeatReuse()
{
  FakeClock clock;
  std::atomic<int> calls{};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  const auto first = request(77, "epoch-repeat");
  auto firstResult = coordinator.acquire(first);
  REQUIRE(firstResult.has_value());
  coordinator.cancelAll();

  const auto repeated = request(78, first.query);
  coordinator.stageRepeatReuse(repeated, *firstResult);
  coordinator.updateFront(repeated);
  auto repeatedResult = coordinator.acquire(repeated);
  REQUIRE(repeatedResult.has_value());
  REQUIRE(repeatedResult->source != PreparedTrackSource::RepeatReuse);
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
}

void testRepeatOneSameQueryBindsFreshIdentity()
{
  FakeClock clock;
  std::atomic<int> calls{};
  std::atomic<bool> existingEntered{false};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      if (value.itemId == 80)
      {
        existingEntered.store(true, std::memory_order_release);
        while (!cancelRequested())
        {
          std::this_thread::sleep_for(1ms);
        }
        return TrackResolutionCoordinator::ResolveResult(
          std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
      }
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  const auto current = request(79, "same-repeat-query");
  auto currentResult = coordinator.acquire(current);
  REQUIRE(currentResult.has_value());

  const auto existingFront = request(80, current.query);
  coordinator.updateFront(existingFront);
  waitUntil([&] { return existingEntered.load(std::memory_order_acquire); });

  const auto repeatedFront = request(81, current.query);
  coordinator.stageRepeatReuse(repeatedFront, *currentResult);
  coordinator.updateFront(repeatedFront);
  auto repeatedResult = coordinator.acquire(repeatedFront);

  REQUIRE(repeatedResult.has_value());
  REQUIRE(repeatedResult->itemId == repeatedFront.itemId);
  REQUIRE(repeatedResult->source == PreparedTrackSource::RepeatReuse);
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
}

void testRepeatReuseCannotBeConsumedByUnrelatedSameQueryItem()
{
  FakeClock clock;
  std::atomic<int> calls{};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });
  coordinator.setEnabled(false);

  const auto current = request(85, "duplicate-query");
  auto currentResult = coordinator.acquire(current);
  REQUIRE(currentResult.has_value());

  const auto repeatTarget = request(87, current.query);
  coordinator.stageRepeatReuse(repeatTarget, *currentResult);

  const auto unrelated = request(86, current.query);
  auto unrelatedResult = coordinator.acquire(unrelated);
  REQUIRE(unrelatedResult.has_value());
  REQUIRE(unrelatedResult->source != PreparedTrackSource::RepeatReuse);

  auto repeatResult = coordinator.acquire(repeatTarget);
  REQUIRE(repeatResult.has_value());
  REQUIRE(repeatResult->itemId == repeatTarget.itemId);
  REQUIRE(repeatResult->source == PreparedTrackSource::RepeatReuse);
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
}

void testRepeatReuseSurvivesFrontReprioritization()
{
  FakeClock clock;
  std::atomic<int> calls{};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });
  coordinator.setEnabled(false);

  const auto completed = request(88, "repeat-after-front-insert");
  auto completedResult = coordinator.acquire(completed);
  REQUIRE(completedResult.has_value());

  const auto repeatTarget = request(89, completed.query);
  coordinator.stageRepeatReuse(repeatTarget, *completedResult);
  coordinator.updateFront(repeatTarget);

  const auto insertedFront = request(90, "inserted-front");
  coordinator.updateFront(insertedFront);
  auto insertedResult = coordinator.acquire(insertedFront);
  REQUIRE(insertedResult.has_value());

  coordinator.updateFront(std::nullopt);
  coordinator.updateFront(repeatTarget);
  auto repeatResult = coordinator.acquire(repeatTarget);
  REQUIRE(repeatResult.has_value());
  REQUIRE(repeatResult->source == PreparedTrackSource::RepeatReuse);
  REQUIRE(calls.load(std::memory_order_acquire) == 2);
}

void testStageRepeatReuseRejectsOutOfRangeCandidateIndex()
{
  FakeClock clock;
  std::atomic<int> calls{};
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest& value,
      TrackResolutionPriority,
      const ExtractorCancelPredicate&) {
      calls.fetch_add(1, std::memory_order_acq_rel);
      return TrackResolutionCoordinator::ResolveResult(prepared(value, clock));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  const auto first = request(94, "invalid-repeat-index");
  auto firstResult = coordinator.acquire(first);
  REQUIRE(firstResult.has_value());
  REQUIRE(calls.load(std::memory_order_acquire) == 1);

  auto outOfRangeTrack = *firstResult;
  REQUIRE(outOfRangeTrack.candidates.size() == 1);
  outOfRangeTrack.selectedCandidateIndex = 1;

  const auto repeated = request(95, first.query);
  coordinator.stageRepeatReuse(repeated, outOfRangeTrack);
  coordinator.updateFront(repeated);
  auto repeatedResult = coordinator.acquire(repeated);
  REQUIRE(repeatedResult.has_value());
  REQUIRE(repeatedResult->source != PreparedTrackSource::RepeatReuse);
  REQUIRE(calls.load(std::memory_order_acquire) == 2);

  auto emptyCandidatesTrack = *firstResult;
  emptyCandidatesTrack.candidates.clear();

  const auto emptyRepeated = request(96, first.query);
  coordinator.stageRepeatReuse(emptyRepeated, emptyCandidatesTrack);
  coordinator.updateFront(emptyRepeated);
  auto emptyRepeatedResult = coordinator.acquire(emptyRepeated);
  REQUIRE(emptyRepeatedResult.has_value());
  REQUIRE(emptyRepeatedResult->source != PreparedTrackSource::RepeatReuse);
  REQUIRE(calls.load(std::memory_order_acquire) == 3);
}

void testShutdownCancelsWorkAndIsIdempotent()
{
  FakeClock clock;
  std::atomic<bool> entered{false};
  const auto item = request(18);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest&,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      entered.store(true, std::memory_order_release);
      while (!cancelRequested())
      {
        std::this_thread::sleep_for(1ms);
      }
      return TrackResolutionCoordinator::ResolveResult(
        std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(item);
  waitUntil([&] { return entered.load(std::memory_order_acquire); });
  const auto startedAt = std::chrono::steady_clock::now();
  coordinator.shutdown();
  coordinator.shutdown();

  REQUIRE(std::chrono::steady_clock::now() - startedAt < 1s);
  auto result = coordinator.acquire(item);
  REQUIRE(!result.has_value());
  REQUIRE(result.error().category == ExtractorErrorCategory::Cancelled);
}

void testInvalidatingOtherItemWhileClaimDropsDoesNotDeadlock()
{
  FakeClock clock;
  std::atomic<bool> entered{false};
  const auto held = request(301);
  TrackResolutionCoordinator coordinator(
    [&](
      const TrackResolutionRequest&,
      TrackResolutionPriority,
      const ExtractorCancelPredicate& cancelRequested) {
      entered.store(true, std::memory_order_release);
      while (!cancelRequested())
      {
        std::this_thread::sleep_for(1ms);
      }
      return TrackResolutionCoordinator::ResolveResult(
        std::unexpected(failure(ExtractorErrorCategory::Cancelled)));
    },
    [&] { return clock.steadyNow(); },
    [&] { return clock.systemNow(); });

  coordinator.updateFront(held);
  waitUntil([&] { return entered.load(std::memory_order_acquire); });

  // One thread keeps claiming and dropping the front item (last owner each time) while
  // another invalidates an unrelated item, as !stop/!clear/!remove do on the queue.
  std::atomic<bool> stop{false};
  std::atomic<int> finished{0};
  std::thread dropper([&] {
    while (!stop.load(std::memory_order_acquire))
    {
      auto claim = coordinator.claim(held);
      REQUIRE(static_cast<bool>(claim));
    }
    finished.fetch_add(1, std::memory_order_acq_rel);
  });
  std::thread invalidator([&] {
    while (!stop.load(std::memory_order_acquire))
    {
      coordinator.invalidate(999);
    }
    finished.fetch_add(1, std::memory_order_acq_rel);
  });

  std::this_thread::sleep_for(1500ms);
  stop.store(true, std::memory_order_release);
  // A self-deadlocked thread never finishes; abort instead of hanging the test run.
  waitUntil([&] { return finished.load(std::memory_order_acquire) == 2; }, 5s);
  dropper.join();
  invalidator.join();
}

}  // namespace

int main()
{
  testPrefetchHitUsesNoExtraCall();
  testInitialAcquireRunsForeground();
  testPendingPrefetchPromotesToForeground();
  testFailedPrefetchRetriesOnceInForeground();
  testPermanentPrefetchFailureIsNotResolvedAgain();
  testUndatedStalePrefetchRefreshes();
  testUndatedFreshnessBoundary();
  testExpiringAndLivePrefetchesRefresh();
  testCallerCancellationStopsForegroundWork();
  testFrontChangeCancelsObsoleteSpeculation();
  testInvalidateForcesFreshForegroundResolution();
  testFrontMutationPrunesObsoletePreparedValue();
  testClaimedPreparedValueSurvivesFrontMutation();
  testClaimedRunningPrefetchSurvivesFrontMutation();
  testDroppedClaimReleasesObsoleteRunningPrefetch();
  testImmediatelyCancelledClaimDoesNotPinObsoletePrefetch();
  testDroppedClaimDoesNotInvalidateJoinedFinishedResult();
  testReturningToClaimedFrontRearmsRunningPrefetch();
  testCancelledClaimedAcquirePreservesOtherClaim();
  testInvalidatedClaimCannotPublishPreparedValue();
  testCancelledForegroundJobIsNotRejoined();
  testResolverConcurrencyNeverExceedsOne();
  testPromotedPrefetchPreservesForegroundFifo();
  testDisabledModeAndCancelAll();
  testFreshRepeatReuseAvoidsResolverCall();
  testCancelAllBetweenSpeculativeAndForegroundRetryDoesNotRestart();
  testReturningToCancelledFrontRearmsPrefetch();
  testInvalidatedLateSuccessRefreshesInForeground();
  testCancelAllIsFinishedResultPublicationBarrier();
  testInvalidateIsFinishedResultPublicationBarrier();
  testCallerCancellationDuringFreshnessRejectsFinishedResult();
  testCancelledEpochRejectsLateRepeatReuse();
  testRepeatOneSameQueryBindsFreshIdentity();
  testRepeatReuseCannotBeConsumedByUnrelatedSameQueryItem();
  testRepeatReuseSurvivesFrontReprioritization();
  testStageRepeatReuseRejectsOutOfRangeCandidateIndex();
  testShutdownCancelsWorkAndIsIdempotent();
  testInvalidatingOtherItemWhileClaimDropsDoesNotDeadlock();

  std::cout << "All track resolution coordinator tests passed\n";
  return 0;
}
