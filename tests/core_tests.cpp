#include "audio/audio_gain.h"
#include "bot/command_parser.h"
#include "bot/play_request_worker.h"
#include "voice/queue_manager.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

void require(bool condition, const char* expression)
{
  if (!condition)
  {
    std::cerr << "Test assertion failed: " << expression << '\n';
    std::abort();
  }
}

#define REQUIRE(expression) require((expression), #expression)

QueueItem makeItem(std::string query)
{
  return QueueItem{
    .query = std::move(query),
    .requesterId = dpp::snowflake(1),
    .guildId = dpp::snowflake(2),
    .channelId = dpp::snowflake(3),
    .responseChannelId = dpp::snowflake(4),
  };
}

void testGainRamp()
{
  {
    std::array<int16_t, 2> samples{1000, -1000};
    double scale = 1.0;
    audio::applyGainRamp(samples, scale, 1.0);
    REQUIRE((samples == std::array<int16_t, 2>{1000, -1000}));
    REQUIRE(scale == 1.0);
  }
  {
    std::array<int16_t, 2> samples{1000, -1000};
    double scale = 0.0;
    audio::applyGainRamp(samples, scale, 2.0);
    REQUIRE(samples[0] == 1000);
    REQUIRE(samples[1] == -2000);
    REQUIRE(scale == 2.0);
  }
  {
    std::array<int16_t, 1> samples{30000};
    double scale = 2.0;
    audio::applyGainRamp(samples, scale, 2.0);
    REQUIRE(samples[0] == 32767);
  }
  {
    std::array<int16_t, 1> samples{-30000};
    double scale = 2.0;
    audio::applyGainRamp(samples, scale, 2.0);
    REQUIRE(samples[0] == -32768);
  }
  {
    std::array<int16_t, 1> samples{1000};
    double scale = 0.0;
    audio::applyGainRamp(samples, scale, -1.0);
    REQUIRE(samples[0] == 0);
    REQUIRE(scale == 0.0);
  }
}

void testQueueSessionState()
{
  MusicQueueManager queue;
  queue.enqueue(makeItem("first"));
  queue.setDisconnected(true);
  REQUIRE(!queue.waitForItem(std::chrono::milliseconds(0)));
  REQUIRE(queue.size() == 1);

  queue.setDefaultVolumePercent(125);
  queue.setVolumePercent(40);
  queue.setRepeatMode(RepeatMode::All);
  queue.resetForNewSession();

  REQUIRE(queue.volumePercent() == 125);
  REQUIRE(queue.repeatMode() == RepeatMode::Off);
  auto item = queue.waitForItem(std::chrono::milliseconds(0));
  REQUIRE(item && item->query == "first");
}

void testQueueIdentityAndTimestamps()
{
  MusicQueueManager queue;
  auto input = makeItem("first");
  const auto commandReceivedAt = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  input.commandReceivedAt = commandReceivedAt;
  const auto beforeEnqueue = std::chrono::steady_clock::now();

  REQUIRE(input.itemId == 0);
  REQUIRE(input.enqueuedAt == std::chrono::steady_clock::time_point{});
  queue.enqueue(input);
  const auto afterEnqueue = std::chrono::steady_clock::now();

  REQUIRE(input.itemId == 0);
  REQUIRE(input.enqueuedAt == std::chrono::steady_clock::time_point{});
  auto first = queue.dequeue();
  REQUIRE(first.has_value());
  REQUIRE(first->itemId != 0);
  REQUIRE(first->commandReceivedAt == commandReceivedAt);
  REQUIRE(first->enqueuedAt >= beforeEnqueue);
  REQUIRE(first->enqueuedAt <= afterEnqueue);

  const auto firstItemId = first->itemId;
  const auto firstEnqueuedAt = first->enqueuedAt;
  queue.enqueue(*first);
  auto repeated = queue.dequeue();
  REQUIRE(repeated.has_value());
  REQUIRE(repeated->itemId > firstItemId);
  REQUIRE(repeated->commandReceivedAt == commandReceivedAt);
  REQUIRE(repeated->enqueuedAt >= firstEnqueuedAt);

  queue.enqueue(makeItem("tail"));
  queue.enqueueBatchAtFront({makeItem("front-a"), makeItem("front-b")});
  auto frontA = queue.dequeue();
  auto frontB = queue.dequeue();
  auto tail = queue.dequeue();
  REQUIRE(frontA && frontA->query == "front-a");
  REQUIRE(frontB && frontB->query == "front-b");
  REQUIRE(tail && tail->query == "tail");
  REQUIRE(tail->itemId > repeated->itemId);
  REQUIRE(frontA->itemId > tail->itemId);
  REQUIRE(frontB->itemId > frontA->itemId);
  REQUIRE(frontA->enqueuedAt == frontB->enqueuedAt);
}

void testQueueIdentitySurvivesReordering()
{
  MusicQueueManager queue;
  queue.enqueueBatch({makeItem("a"), makeItem("b"), makeItem("c")});

  const auto a = queue.frontSnapshot();
  REQUIRE(a.item && a.item->query == "a");
  REQUIRE(queue.move(2, 1));
  const auto b = queue.frontSnapshot();
  REQUIRE(b.item && b.item->query == "b");
  REQUIRE(queue.move(2, 1));
  REQUIRE(queue.frontSnapshot().item->itemId == a.item->itemId);
  REQUIRE(queue.move(3, 1));
  const auto c = queue.frontSnapshot();
  REQUIRE(c.item && c.item->query == "c");
  REQUIRE(a.item->itemId < b.item->itemId);
  REQUIRE(b.item->itemId < c.item->itemId);
  REQUIRE(queue.move(1, 3));

  queue.shuffle();
  for (size_t index = 0; index < 3; ++index)
  {
    auto item = queue.dequeue();
    REQUIRE(item.has_value());
    if (item->query == "a")
    {
      REQUIRE(item->itemId == a.item->itemId);
    }
    else if (item->query == "b")
    {
      REQUIRE(item->itemId == b.item->itemId);
    }
    else
    {
      REQUIRE(item->query == "c");
      REQUIRE(item->itemId == c.item->itemId);
    }
  }
}

void testQueueFrontNotifications()
{
  MusicQueueManager populatedQueue;
  populatedQueue.enqueue(makeItem("already-present"));
  std::optional<QueueFrontSnapshot> registrationSnapshot;
  populatedQueue.setFrontChangeCallback(
    [&](const QueueFrontSnapshot& snapshot) { registrationSnapshot = snapshot; });
  REQUIRE(registrationSnapshot && registrationSnapshot->item);
  REQUIRE(registrationSnapshot->item->query == "already-present");
  REQUIRE(registrationSnapshot->revision == populatedQueue.frontSnapshot().revision);

  MusicQueueManager queue;
  std::vector<QueueFrontSnapshot> snapshots;
  queue.setFrontChangeCallback(
    [&](const QueueFrontSnapshot& snapshot) { snapshots.push_back(snapshot); });

  REQUIRE(snapshots.size() == 1);
  REQUIRE(snapshots.back().revision == 0);
  REQUIRE(!snapshots.back().item);

  queue.enqueue(makeItem("first"));
  const auto firstItemId = snapshots.back().item->itemId;
  queue.enqueue(makeItem("second"));
  REQUIRE(snapshots.back().item->itemId == firstItemId);
  queue.enqueueAtFront(makeItem("front"));
  REQUIRE(snapshots.back().item->query == "front");
  REQUIRE(queue.remove(1));
  REQUIRE(snapshots.back().item->itemId == firstItemId);
  REQUIRE(queue.move(2, 1));
  REQUIRE(snapshots.back().item->query == "second");
  queue.shuffle();
  REQUIRE(queue.removeRange(1, queue.size()) == 2);
  REQUIRE(!snapshots.back().item);
  queue.clear();
  REQUIRE(!snapshots.back().item);

  for (size_t index = 1; index < snapshots.size(); ++index)
  {
    REQUIRE(snapshots[index].revision > snapshots[index - 1].revision);
  }

  const auto notificationCount = snapshots.size();
  REQUIRE(!queue.remove(1));
  REQUIRE(queue.removeRange(1, 2) == 0);
  REQUIRE(!queue.move(1, 2));
  queue.enqueueBatch({});
  queue.enqueueBatchAtFront({});
  queue.shuffle();
  REQUIRE(snapshots.size() == notificationCount);
}

void testPerItemEnqueueNotifications()
{
  MusicQueueManager queue;
  std::vector<QueueItem> enqueued;
  queue.setEnqueueCallback([&](const QueueItem& item) {
    REQUIRE(queue.size() >= 1);
    enqueued.push_back(item);
  });

  auto single = makeItem("single");
  single.commandReceivedAt = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  queue.enqueue(single);
  queue.enqueueAtFront(makeItem("front"));
  queue.enqueueBatch({makeItem("batch-a"), makeItem("batch-b")});
  queue.enqueueBatchAtFront({makeItem("front-a"), makeItem("front-b")});

  REQUIRE(enqueued.size() == 6);
  for (size_t index = 0; index < enqueued.size(); ++index)
  {
    REQUIRE(enqueued[index].itemId == index + 1);
    REQUIRE(enqueued[index].enqueuedAt != std::chrono::steady_clock::time_point{});
  }
  REQUIRE(enqueued.front().commandReceivedAt == single.commandReceivedAt);

  queue.setEnqueueCallback({});
  queue.enqueue(makeItem("unobserved"));
  REQUIRE(enqueued.size() == 6);
}

void testQueueRemovalNotificationsAndRepeatSkipGeneration()
{
  MusicQueueManager queue;
  std::vector<QueueItem> enqueued;
  std::vector<std::uint64_t> removed;
  queue.setEnqueueCallback([&](const QueueItem& item) { enqueued.push_back(item); });
  queue.setRemovalCallback([&](const std::vector<std::uint64_t>& itemIds) {
    REQUIRE(queue.size() <= 3);
    removed.insert(removed.end(), itemIds.begin(), itemIds.end());
  });

  queue.enqueueBatch({makeItem("a"), makeItem("b"), makeItem("c")});
  REQUIRE(enqueued.size() == 3);
  REQUIRE(queue.remove(2));
  REQUIRE((removed == std::vector<std::uint64_t>{enqueued[1].itemId}));
  REQUIRE(queue.removeRange(1, 1) == 1);
  queue.clear();
  REQUIRE(
    (removed
     == std::vector<std::uint64_t>{
       enqueued[1].itemId,
       enqueued[0].itemId,
       enqueued[2].itemId,
     }));

  const auto playbackSkipGeneration = queue.skipGeneration();
  queue.setPlaying(true);
  queue.requestSkip();
  queue.setPlaying(false);
  REQUIRE(
    !queue.enqueueRepeatIfUnskipped(makeItem("skipped-repeat"), true, playbackSkipGeneration));

  const auto previousLastItemId = enqueued.back().itemId;
  auto repeated =
    queue.enqueueRepeatIfUnskipped(makeItem("fresh-repeat"), true, queue.skipGeneration());
  REQUIRE(repeated.has_value());
  REQUIRE(repeated->query == "fresh-repeat");
  REQUIRE(repeated->itemId > previousLastItemId);
  REQUIRE(repeated->itemId == enqueued.back().itemId);

  MusicQueueManager orderedQueue;
  bool preparedBeforePublication = false;
  bool frontObservedPreparation = false;
  orderedQueue.setFrontChangeCallback([&](const QueueFrontSnapshot& snapshot) {
    if (snapshot.item)
    {
      frontObservedPreparation = preparedBeforePublication;
    }
  });
  auto orderedRepeat = orderedQueue.enqueueRepeatIfUnskipped(
    makeItem("ordered-repeat"),
    true,
    orderedQueue.skipGeneration(),
    [&](const QueueItem& inserted) {
      REQUIRE(inserted.itemId != 0);
      preparedBeforePublication = true;
    });
  REQUIRE(orderedRepeat.has_value());
  REQUIRE(frontObservedPreparation);

  auto fallbackRepeat = orderedQueue.enqueueRepeatIfUnskipped(
    makeItem("preparation-fallback"), false, orderedQueue.skipGeneration(), [](const QueueItem&) {
      throw std::runtime_error("expected preparation failure");
    });
  REQUIRE(fallbackRepeat.has_value());
  REQUIRE(orderedQueue.size() == 2);
}

void testQueueCallbackReentryAndSilentClaims()
{
  MusicQueueManager queue;
  size_t callbackCount = 0;
  bool removeFromCallback = false;
  queue.setFrontChangeCallback([&](const QueueFrontSnapshot& snapshot) {
    ++callbackCount;
    const auto current = queue.frontSnapshot();
    REQUIRE(current.revision >= snapshot.revision);
    if (removeFromCallback && snapshot.item)
    {
      removeFromCallback = false;
      REQUIRE(queue.remove(1));
    }
  });

  REQUIRE(callbackCount == 1);
  removeFromCallback = true;
  queue.enqueue(makeItem("reentrant"));
  REQUIRE(callbackCount == 3);
  REQUIRE(!queue.hasItems());

  std::vector<QueueFrontSnapshot> claims;
  MusicQueueManager claimQueue;
  claimQueue.setFrontChangeCallback(
    [&](const QueueFrontSnapshot& snapshot) { claims.push_back(snapshot); });
  claimQueue.enqueue(makeItem("dequeue"));
  const auto notificationsBeforeDequeue = claims.size();
  const auto revisionBeforeDequeue = claims.back().revision;
  REQUIRE(claimQueue.dequeue().has_value());
  REQUIRE(claims.size() == notificationsBeforeDequeue + 1);
  const auto afterDequeue = claimQueue.frontSnapshot();
  REQUIRE(afterDequeue.revision > revisionBeforeDequeue);
  REQUIRE(!afterDequeue.item);
  REQUIRE(claims.back().revision == afterDequeue.revision);
  REQUIRE(!claims.back().item);

  claimQueue.enqueue(makeItem("wait"));
  const auto notificationsBeforeWait = claims.size();
  const auto revisionBeforeWait = claims.back().revision;
  REQUIRE(claimQueue.waitForItem(std::chrono::milliseconds(0)).has_value());
  REQUIRE(claims.size() == notificationsBeforeWait);
  REQUIRE(claimQueue.frontSnapshot().revision > revisionBeforeWait);
  claimQueue.publishFrontChange();
  REQUIRE(claims.size() == notificationsBeforeWait + 1);
  REQUIRE(!claims.back().item);

  claimQueue.setFrontChangeCallback({});
  const auto notificationsAfterUnregister = claims.size();
  claimQueue.enqueue(makeItem("unobserved"));
  REQUIRE(claims.size() == notificationsAfterUnregister);
}

void testQueueClaimWaitsForFrontPublication()
{
  using namespace std::chrono_literals;

  MusicQueueManager queue;
  std::binary_semaphore callbackEntered(0);
  std::binary_semaphore releaseCallback(0);
  std::atomic<bool> claimed{false};
  queue.setFrontChangeCallback([&](const QueueFrontSnapshot& snapshot) {
    if (snapshot.item && snapshot.item->query == "guarded")
    {
      callbackEntered.release();
      releaseCallback.acquire();
    }
  });

  auto waiter = std::async(std::launch::async, [&] {
    auto item = queue.waitForItem(2s);
    claimed.store(item && item->query == "guarded", std::memory_order_release);
  });
  auto enqueuer = std::async(std::launch::async, [&] { queue.enqueue(makeItem("guarded")); });

  callbackEntered.acquire();
  std::this_thread::sleep_for(30ms);
  REQUIRE(!claimed.load(std::memory_order_acquire));
  releaseCallback.release();

  REQUIRE(enqueuer.wait_for(1s) == std::future_status::ready);
  enqueuer.get();
  REQUIRE(waiter.wait_for(1s) == std::future_status::ready);
  waiter.get();
  REQUIRE(claimed.load(std::memory_order_acquire));
}

void testDisconnectAndQueueClaimAreSerialized()
{
  using namespace std::chrono_literals;

  {
    MusicQueueManager queue;
    queue.enqueue(makeItem("disconnect-wins"));
    std::mutex lifecycleMutex;
    std::unique_lock lifecycleOwner(lifecycleMutex);
    auto claimant = std::async(std::launch::async, [&] {
      std::lock_guard lifecycleLock(lifecycleMutex);
      return queue.claimFront();
    });

    queue.setDisconnected(true);
    lifecycleOwner.unlock();
    REQUIRE(claimant.wait_for(1s) == std::future_status::ready);
    REQUIRE(!claimant.get());
    REQUIRE(queue.size() == 1);
  }

  {
    MusicQueueManager queue;
    queue.enqueue(makeItem("claim-wins"));
    std::binary_semaphore claimEntered(0);
    std::binary_semaphore releaseClaim(0);
    auto claimant = std::async(std::launch::async, [&] {
      return queue.claimFront([&](const QueueItem&) {
        claimEntered.release();
        releaseClaim.acquire();
      });
    });
    claimEntered.acquire();

    auto disconnect = std::async(std::launch::async, [&] { queue.setDisconnected(true); });
    REQUIRE(disconnect.wait_for(30ms) == std::future_status::timeout);
    releaseClaim.release();

    REQUIRE(claimant.wait_for(1s) == std::future_status::ready);
    REQUIRE(claimant.get().has_value());
    REQUIRE(disconnect.wait_for(1s) == std::future_status::ready);
    disconnect.get();
    REQUIRE(queue.size() == 0);
  }
}

void testInterruptedRestoreHonorsSkipGeneration()
{
  using namespace std::chrono_literals;

  MusicQueueManager queue;
  queue.enqueue(makeItem("interrupted"));
  const auto original = queue.waitForItem(0ms);
  REQUIRE(original.has_value());
  const auto originalId = original->itemId;
  const auto playbackSkipGeneration = queue.skipGeneration();

  queue.setDisconnected(true);
  queue.requestSkip();
  auto restored =
    queue.restoreAtFrontIfSkipGeneration(*original, playbackSkipGeneration + std::uint64_t{1});
  REQUIRE(restored.has_value());
  REQUIRE(restored->itemId != originalId);
  REQUIRE(queue.size() == 1);

  auto claimedAgain = queue.dequeue();
  REQUIRE(claimedAgain.has_value());
  queue.requestSkip();
  REQUIRE(!queue.restoreAtFrontIfSkipGeneration(
    *claimedAgain, playbackSkipGeneration + std::uint64_t{1}));
  REQUIRE(queue.size() == 0);

  queue.shutdown();
  REQUIRE(!queue.restoreAtFrontIfSkipGeneration(*claimedAgain, queue.skipGeneration()));
}

void testRemovalPublishesNewerFrontBeforeInvalidation()
{
  using namespace std::chrono_literals;

  MusicQueueManager queue;
  std::binary_semaphore staleFrontEntered(0);
  std::binary_semaphore releaseStaleFront(0);
  std::atomic<std::uint64_t> latestPublishedRevision{};
  std::atomic<bool> removalObserved{false};

  queue.setFrontChangeCallback([&](const QueueFrontSnapshot& snapshot) {
    if (snapshot.item && snapshot.item->query == "repeat-race")
    {
      staleFrontEntered.release();
      releaseStaleFront.acquire();
    }
    auto published = latestPublishedRevision.load(std::memory_order_acquire);
    while (published < snapshot.revision
           && !latestPublishedRevision.compare_exchange_weak(
             published, snapshot.revision, std::memory_order_release, std::memory_order_acquire))
    {
    }
  });
  queue.setRemovalCallback([&](const std::vector<std::uint64_t>& itemIds) {
    REQUIRE(itemIds.size() == 1);
    REQUIRE(
      latestPublishedRevision.load(std::memory_order_acquire) >= queue.frontSnapshot().revision);
    removalObserved.store(true, std::memory_order_release);
  });

  auto enqueuer = std::async(std::launch::async, [&] {
    return queue.enqueueRepeatIfUnskipped(
      makeItem("repeat-race"), true, queue.skipGeneration(), [](const QueueItem&) {});
  });
  staleFrontEntered.acquire();

  auto clearer = std::async(std::launch::async, [&] { queue.clear(); });
  REQUIRE(clearer.wait_for(30ms) == std::future_status::timeout);
  REQUIRE(!removalObserved.load(std::memory_order_acquire));

  releaseStaleFront.release();
  REQUIRE(enqueuer.wait_for(1s) == std::future_status::ready);
  REQUIRE(enqueuer.get().has_value());
  REQUIRE(clearer.wait_for(1s) == std::future_status::ready);
  clearer.get();
  REQUIRE(removalObserved.load(std::memory_order_acquire));
}

void testCallbackUnregistrationWaitsWithoutLockInversion()
{
  using namespace std::chrono_literals;

  MusicQueueManager queue;
  std::mutex bridgeMutex;
  std::unique_lock bridgeOwner(bridgeMutex);
  std::binary_semaphore callbackEntered(0);
  queue.setFrontChangeCallback([&](const QueueFrontSnapshot& snapshot) {
    if (snapshot.item)
    {
      callbackEntered.release();
      std::lock_guard bridgeLock(bridgeMutex);
    }
  });

  auto enqueuer = std::async(std::launch::async, [&] { queue.enqueue(makeItem("shutdown-race")); });
  callbackEntered.acquire();
  auto unregister = std::async(std::launch::async, [&] { queue.setFrontChangeCallback({}); });

  REQUIRE(unregister.wait_for(30ms) == std::future_status::timeout);
  bridgeOwner.unlock();
  REQUIRE(enqueuer.wait_for(1s) == std::future_status::ready);
  enqueuer.get();
  REQUIRE(unregister.wait_for(1s) == std::future_status::ready);
  unregister.get();
}

void testItemCallbackUnregistrationWaitsForInvocation()
{
  using namespace std::chrono_literals;

  {
    MusicQueueManager queue;
    std::binary_semaphore callbackEntered(0);
    std::binary_semaphore releaseCallback(0);
    std::atomic<int> invocations{};
    queue.setEnqueueCallback([&](const QueueItem&) {
      invocations.fetch_add(1, std::memory_order_acq_rel);
      callbackEntered.release();
      releaseCallback.acquire();
    });

    auto enqueuer = std::async(std::launch::async, [&] { queue.enqueue(makeItem("callback")); });
    callbackEntered.acquire();
    auto unregister = std::async(std::launch::async, [&] { queue.setEnqueueCallback({}); });
    REQUIRE(unregister.wait_for(30ms) == std::future_status::timeout);
    releaseCallback.release();
    REQUIRE(enqueuer.wait_for(1s) == std::future_status::ready);
    enqueuer.get();
    REQUIRE(unregister.wait_for(1s) == std::future_status::ready);
    unregister.get();

    queue.enqueue(makeItem("after-unregister"));
    REQUIRE(invocations.load(std::memory_order_acquire) == 1);
  }

  {
    MusicQueueManager queue;
    queue.enqueue(makeItem("remove-callback"));
    std::binary_semaphore callbackEntered(0);
    std::binary_semaphore releaseCallback(0);
    std::atomic<int> invocations{};
    queue.setRemovalCallback([&](const std::vector<std::uint64_t>&) {
      invocations.fetch_add(1, std::memory_order_acq_rel);
      callbackEntered.release();
      releaseCallback.acquire();
    });

    auto remover = std::async(std::launch::async, [&] { return queue.remove(1); });
    callbackEntered.acquire();
    auto unregister = std::async(std::launch::async, [&] { queue.setRemovalCallback({}); });
    REQUIRE(unregister.wait_for(30ms) == std::future_status::timeout);
    releaseCallback.release();
    REQUIRE(remover.wait_for(1s) == std::future_status::ready);
    REQUIRE(remover.get());
    REQUIRE(unregister.wait_for(1s) == std::future_status::ready);
    unregister.get();

    queue.enqueue(makeItem("after-unregister"));
    REQUIRE(queue.remove(1));
    REQUIRE(invocations.load(std::memory_order_acquire) == 1);
  }
}

void testWorkerCancellationPreventsCommit()
{
  PlayRequestWorker worker(2);
  std::binary_semaphore started(0);
  std::binary_semaphore releaseTask(0);
  std::binary_semaphore finished(0);
  std::atomic<bool> committed{false};
  std::atomic<bool> pendingRan{false};

  REQUIRE(worker.submit([&](const std::stop_token&, uint64_t generation) {
    started.release();
    releaseTask.acquire();
    committed.store(worker.commit(generation, [] {}), std::memory_order_release);
    finished.release();
  }));
  REQUIRE(worker.submit(
    [&](const std::stop_token&, uint64_t) { pendingRan.store(true, std::memory_order_release); }));

  started.acquire();
  worker.cancelPending();
  releaseTask.release();
  finished.acquire();
  worker.shutdown();

  REQUIRE(!committed.load(std::memory_order_acquire));
  REQUIRE(!pendingRan.load(std::memory_order_acquire));
}

void testWorkerSurvivesTaskException()
{
  std::binary_semaphore errorReported(0);
  std::binary_semaphore nextTaskRan(0);
  PlayRequestWorker worker(2, [&](std::exception_ptr) { errorReported.release(); });

  REQUIRE(worker.submit(
    [](const std::stop_token&, uint64_t) { throw std::runtime_error("expected test failure"); }));
  REQUIRE(worker.submit([&](const std::stop_token&, uint64_t) { nextTaskRan.release(); }));

  errorReported.acquire();
  nextTaskRan.acquire();
  worker.shutdown();
}

void testCommandParserRejectsNegativeAndJunk()
{
  REQUIRE(!parsePositivePosition("-1"));
  REQUIRE(!parsePositivePosition("0"));
  REQUIRE(!parsePositivePosition("1abc"));
  REQUIRE(!parsePositivePosition(""));
  REQUIRE(!parsePositivePosition("+2"));
  REQUIRE(parsePositivePosition("42") == 42);
  REQUIRE(parsePositivePosition(" 42 ") == 42);

  REQUIRE(!parseRemoveArgs("1 -1"));
  REQUIRE(!parseRemoveArgs("1abc 2"));
  REQUIRE(!parseRemoveArgs("1 2 3"));
  REQUIRE(!parseRemoveArgs(""));
  REQUIRE(parseRemoveArgs("1  3") == (RemoveCommandArgs{1, 3}));
  REQUIRE(parseRemoveArgs("2") == (RemoveCommandArgs{2, std::nullopt}));

  REQUIRE(!parseMoveArgs("1 -2"));
  REQUIRE(!parseMoveArgs("1"));
  REQUIRE(!parseMoveArgs("1 2 3"));
  REQUIRE(parseMoveArgs("2  5") == (std::pair<size_t, size_t>{2, 5}));

  REQUIRE(parseRepeatModeArg("  one ") == RepeatMode::One);
  REQUIRE(parseRepeatModeArg("all") == RepeatMode::All);
  REQUIRE(parseRepeatModeArg("off") == RepeatMode::Off);
  REQUIRE(!parseRepeatModeArg("two"));
  REQUIRE(!parseRepeatModeArg(""));

  REQUIRE(parseVolumePercentArg(" 75 ") == 75);
  REQUIRE(parseVolumePercentArg("0") == 0);
  REQUIRE(parseVolumePercentArg("200") == 200);
  REQUIRE(!parseVolumePercentArg("201"));
  REQUIRE(!parseVolumePercentArg("-1"));
  REQUIRE(!parseVolumePercentArg("-0"));
  REQUIRE(!parseVolumePercentArg("50abc"));

  const auto split = splitCommandMessage("!remove   1  -1");
  REQUIRE(split.command == "!remove");
  REQUIRE(split.args == "1  -1");

  REQUIRE(splitCommandMessage("!skip   ").args.empty());
  REQUIRE(!sanitizeQuery("  ", "!").has_value());
  REQUIRE(!sanitizeQuery("-flag", "!").has_value());
  REQUIRE(!sanitizeQuery("file:///etc/passwd", "!").has_value());
  REQUIRE(sanitizeQuery("  never gonna give you up ", "!") == "never gonna give you up");
  REQUIRE(formatDuration(std::chrono::seconds(5)) == "5s");
  REQUIRE(formatDuration(std::chrono::seconds(65)) == "1m 5s");
  REQUIRE(formatDuration(std::chrono::seconds(3665)) == "1h 1m 5s");
}

void testQueueIdleStopAndPauseSkipAndZeroPage()
{
  // Idle !stop must not drop the next !play.
  {
    MusicQueueManager queue;
    queue.requestSkip();
    queue.enqueue(makeItem("next"));
    auto claimed = queue.claimFront();
    REQUIRE(claimed.has_value());
    REQUIRE(claimed->query == "next");
    REQUIRE(queue.isPlaying());
    REQUIRE(!queue.shouldStop());
  }

  // !stop immediately after claimFront() must still cancel that claimed track.
  {
    MusicQueueManager queue;
    queue.enqueue(makeItem("claimed"));
    auto claimed = queue.claimFront();
    REQUIRE(claimed.has_value());
    REQUIRE(queue.isPlaying());
    REQUIRE(!queue.shouldStop());
    queue.requestSkip();
    REQUIRE(queue.shouldStop());
    queue.setPlaying(false);
    REQUIRE(!queue.isPlaying());
    REQUIRE(!queue.shouldStop());
  }

  // !pause + !skip and !pause + setPlaying(false) must clear paused state.
  {
    MusicQueueManager queue;
    queue.setPlaying(true);
    queue.setPaused(true);
    REQUIRE(queue.isPaused());
    queue.requestSkip();
    REQUIRE(!queue.isPaused());
    REQUIRE(queue.shouldStop());
    queue.setPlaying(false);
    REQUIRE(!queue.shouldStop());

    queue.setPlaying(true);
    queue.setPaused(true);
    REQUIRE(queue.isPaused());
    queue.setPlaying(false);
    REQUIRE(!queue.isPaused());
  }

  // getQueuePage(..., 0) must not divide by zero.
  {
    MusicQueueManager queue;
    queue.enqueue(makeItem("item"));
    const auto [items, totalPages] = queue.getQueuePage(1, 0);
    REQUIRE(items.empty());
    REQUIRE(totalPages == 0);
  }
}

void testQueueResumeAndFrontPublishHaveNoLostWakeup()
{
  using namespace std::chrono_literals;

  // Concurrent setPaused(false) vs waitWhilePaused() stress test.
  {
    MusicQueueManager queue;
    queue.setPlaying(true);
    std::atomic<int> phase{0};
    std::atomic<bool> stopWorker{false};
    constexpr int ITERATIONS = 200;

    std::jthread resumer([&] {
      for (int i = 1; i <= ITERATIONS; ++i)
      {
        while (phase.load(std::memory_order_acquire) != i)
        {
          if (stopWorker.load(std::memory_order_acquire))
          {
            return;
          }
          std::this_thread::yield();
        }
        queue.setPaused(false);
      }
    });

    auto waiter = std::async(std::launch::async, [&] {
      for (int i = 1; i <= ITERATIONS; ++i)
      {
        queue.setPaused(true);
        phase.store(i, std::memory_order_release);
        REQUIRE(queue.waitWhilePaused());
      }
    });

    if (waiter.wait_for(2s) != std::future_status::ready)
    {
      stopWorker.store(true, std::memory_order_release);
      queue.shutdown();
      waiter.wait();
      REQUIRE(false);
    }
    waiter.get();
  }

  // Concurrent markFrontChangePublished() vs waitForClaimableItem(5s) stress test.
  {
    MusicQueueManager queue;
    std::atomic<int> enqueuedCount{0};
    queue.setFrontChangeCallback([](const QueueFrontSnapshot&) {});
    queue.setEnqueueCallback(
      [&](const QueueItem&) { enqueuedCount.fetch_add(1, std::memory_order_release); });

    constexpr int ITERATIONS = 50;
    const auto startedAt = std::chrono::steady_clock::now();

    std::jthread producer([&] {
      for (int i = 1; i <= ITERATIONS; ++i)
      {
        queue.enqueue(makeItem("item-" + std::to_string(i)));
        while (queue.hasItems())
        {
          std::this_thread::yield();
        }
      }
    });

    for (int i = 1; i <= ITERATIONS; ++i)
    {
      while (enqueuedCount.load(std::memory_order_acquire) < i)
      {
        std::this_thread::yield();
      }
      REQUIRE(queue.waitForClaimableItem(5s));
      auto claimed = queue.claimFront();
      REQUIRE(claimed.has_value());
      queue.setPlaying(false);
    }

    producer.join();
    const auto elapsed = std::chrono::steady_clock::now() - startedAt;
    REQUIRE(elapsed < 2s);
  }
}

}  // namespace

int main()
{
  testGainRamp();
  testQueueSessionState();
  testQueueIdentityAndTimestamps();
  testQueueIdentitySurvivesReordering();
  testQueueFrontNotifications();
  testPerItemEnqueueNotifications();
  testQueueRemovalNotificationsAndRepeatSkipGeneration();
  testQueueCallbackReentryAndSilentClaims();
  testQueueClaimWaitsForFrontPublication();
  testDisconnectAndQueueClaimAreSerialized();
  testInterruptedRestoreHonorsSkipGeneration();
  testRemovalPublishesNewerFrontBeforeInvalidation();
  testCallbackUnregistrationWaitsWithoutLockInversion();
  testItemCallbackUnregistrationWaitsForInvocation();
  testWorkerCancellationPreventsCommit();
  testWorkerSurvivesTaskException();
  testCommandParserRejectsNegativeAndJunk();
  testQueueIdleStopAndPauseSkipAndZeroPage();
  testQueueResumeAndFrontPublishHaveNoLostWakeup();
  return 0;
}
