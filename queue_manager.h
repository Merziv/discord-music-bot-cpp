#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <dpp/snowflake.h>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

struct QueueItem
{
  std::string query;
  dpp::snowflake requesterId;
  dpp::snowflake guildId;
  dpp::snowflake channelId;
  dpp::snowflake responseChannelId;
  std::uint64_t itemId{0};
  std::chrono::steady_clock::time_point commandReceivedAt{};
  std::chrono::steady_clock::time_point enqueuedAt{};
};

struct QueueFrontSnapshot
{
  std::uint64_t revision{0};
  std::optional<QueueItem> item;
};

enum class RepeatMode : std::uint8_t
{
  Off,
  One,
  All
};

class MusicQueueManager
{
public:
  using FrontChangeCallback = std::function<void(const QueueFrontSnapshot&)>;
  using EnqueueCallback = std::function<void(const QueueItem&)>;
  using RemovalCallback = std::function<void(const std::vector<std::uint64_t>&)>;
  using RepeatPreparationCallback = std::function<void(const QueueItem&)>;
  using BeforeClaimCallback = std::function<void(const QueueItem&)>;
  // Test seam for deterministic ordering. The callback runs under the queue
  // lock and must only reorder items; it must not mutate fields or re-enter
  // this manager.
  using ShuffleFunction = std::function<void(std::span<QueueItem>)>;

private:
  std::deque<QueueItem> _queue;
  mutable std::shared_mutex _mutex;
  std::uint64_t _lastItemId{0};
  std::uint64_t _frontRevision{0};
  std::atomic<std::uint64_t> _publishedFrontRevision{0};
  // Queue mutations may be triggered recursively by callbacks. Serialize
  // revision publication while permitting that same-thread re-entry.
  mutable std::recursive_mutex _frontPublicationMutex;
  mutable std::mutex _frontChangeCallbackMutex;
  FrontChangeCallback _frontChangeCallback;
  mutable std::mutex _enqueueCallbackMutex;
  EnqueueCallback _enqueueCallback;
  mutable std::mutex _removalCallbackMutex;
  RemovalCallback _removalCallback;
  std::condition_variable_any _cv;
  std::condition_variable_any _pauseCv;
  std::atomic<bool> _isPlaying{false};
  std::atomic<bool> _shouldStopCurrent{false};
  std::atomic<std::uint64_t> _skipGeneration{0};
  std::atomic<bool> _isPaused{false};
  std::atomic<bool> _shutdown{false};
  std::atomic<bool> _disconnected{false};
  std::atomic<int> _defaultVolumePercent{100};
  std::atomic<int> _volumePercent{100};
  std::atomic<RepeatMode> _repeatMode{RepeatMode::Off};
  std::chrono::steady_clock::time_point _lastActivity;
  ShuffleFunction _shuffleFunction;

  void prepareForInsertionLocked(QueueItem& item, std::chrono::steady_clock::time_point enqueuedAt)
  {
    if (_lastItemId == std::numeric_limits<std::uint64_t>::max())
    {
      throw std::overflow_error("Queue item identity space exhausted");
    }
    item.itemId = ++_lastItemId;
    item.enqueuedAt = enqueuedAt;
  }

  [[nodiscard]] QueueFrontSnapshot frontSnapshotLocked() const
  {
    return QueueFrontSnapshot{
      .revision = _frontRevision,
      .item = _queue.empty() ? std::nullopt : std::optional<QueueItem>(_queue.front()),
    };
  }

  void advanceFrontRevisionLocked()
  {
    if (_frontRevision == std::numeric_limits<std::uint64_t>::max())
    {
      throw std::overflow_error("Queue front revision space exhausted");
    }
    ++_frontRevision;
  }

  [[nodiscard]] QueueFrontSnapshot advanceAndSnapshotFrontLocked()
  {
    advanceFrontRevisionLocked();
    return frontSnapshotLocked();
  }

  void dispatchFrontChange(const QueueFrontSnapshot& snapshot)
  {
    FrontChangeCallback callback;
    {
      std::lock_guard lock(_frontChangeCallbackMutex);
      callback = _frontChangeCallback;
    }
    if (callback)
    {
      callback(snapshot);
    }
  }

  void dispatchEnqueued(const QueueItem& item) noexcept
  {
    EnqueueCallback callback;
    {
      std::lock_guard lock(_enqueueCallbackMutex);
      callback = _enqueueCallback;
    }
    if (callback)
    {
      try
      {
        callback(item);
      }
      catch (...)
      {}
    }
  }

  void dispatchRemoved(const std::vector<std::uint64_t>& itemIds) noexcept
  {
    if (itemIds.empty())
    {
      return;
    }
    RemovalCallback callback;
    {
      std::lock_guard lock(_removalCallbackMutex);
      callback = _removalCallback;
    }
    if (callback)
    {
      try
      {
        callback(itemIds);
      }
      catch (...)
      {}
    }
  }

  void markFrontChangePublished(std::uint64_t revision) noexcept
  {
    {
      std::unique_lock lock(_mutex);
      auto published = _publishedFrontRevision.load(std::memory_order_acquire);
      while (published < revision
             && !_publishedFrontRevision.compare_exchange_weak(
               published, revision, std::memory_order_release, std::memory_order_acquire))
      {
      }
    }
    _cv.notify_all();
  }

  void dispatchAndPublishFrontChange(const QueueFrontSnapshot& snapshot)
  {
    {
      std::shared_lock queueLock(_mutex);
      if (snapshot.revision < _frontRevision)
      {
        markFrontChangePublished(snapshot.revision);
        return;
      }
    }
    try
    {
      dispatchFrontChange(snapshot);
    }
    catch (...)
    {
      markFrontChangePublished(snapshot.revision);
      throw;
    }
    markFrontChangePublished(snapshot.revision);
  }

  void dispatchFrontChangeBeforeRemoval(
    const QueueFrontSnapshot& snapshot, const std::vector<std::uint64_t>& removedItemIds)
  {
    // Publishing the newer revision first prevents a delayed callback for an
    // older insertion from restarting preparation for an item already removed.
    try
    {
      dispatchAndPublishFrontChange(snapshot);
    }
    catch (...)
    {
      dispatchRemoved(removedItemIds);
      throw;
    }
    dispatchRemoved(removedItemIds);
  }

public:
  explicit MusicQueueManager(ShuffleFunction shuffleFunction = {})
    : _lastActivity(std::chrono::steady_clock::now()), _shuffleFunction(std::move(shuffleFunction))
  {}

  void resetForNewSession()
  {
    {
      std::unique_lock lock(_mutex);
      _disconnected.store(false, std::memory_order_release);
      _shouldStopCurrent.store(false, std::memory_order_release);
      _isPaused.store(false, std::memory_order_release);
      _volumePercent.store(
        _defaultVolumePercent.load(std::memory_order_acquire), std::memory_order_release);
      _repeatMode.store(RepeatMode::Off, std::memory_order_release);
    }
    _cv.notify_all();
    _pauseCv.notify_all();
  }

  void enqueue(QueueItem item)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    QueueItem insertedItem;
    {
      std::unique_lock lock(_mutex);
      const auto now = std::chrono::steady_clock::now();
      prepareForInsertionLocked(item, now);
      insertedItem = item;
      _queue.push_back(std::move(item));
      _lastActivity = now;
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchEnqueued(insertedItem);
    dispatchAndPublishFrontChange(snapshot);
  }

  [[nodiscard]] std::optional<QueueItem> dequeue()
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    std::optional<QueueItem> item;
    {
      std::unique_lock lock(_mutex);
      if (_queue.empty())
      {
        return std::nullopt;
      }
      item.emplace(std::move(_queue.front()));
      _queue.pop_front();
      _lastActivity = std::chrono::steady_clock::now();
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchAndPublishFrontChange(snapshot);
    return item;
  }

  [[nodiscard]] std::optional<QueueItem>
    restoreAtFrontIfSkipGeneration(QueueItem item, std::uint64_t expectedSkipGeneration)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    QueueItem insertedItem;
    {
      std::unique_lock lock(_mutex);
      if (
        _shutdown.load(std::memory_order_acquire)
        || _skipGeneration.load(std::memory_order_acquire) != expectedSkipGeneration)
      {
        return std::nullopt;
      }
      const auto now = std::chrono::steady_clock::now();
      prepareForInsertionLocked(item, now);
      insertedItem = item;
      _queue.push_front(std::move(item));
      _lastActivity = now;
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchEnqueued(insertedItem);
    dispatchAndPublishFrontChange(snapshot);
    return insertedItem;
  }

  [[nodiscard]] std::optional<QueueItem> waitForItem(std::chrono::milliseconds timeout)
  {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;)
    {
      const auto now = std::chrono::steady_clock::now();
      const auto remaining =
        now < deadline ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                       : std::chrono::milliseconds::zero();
      if (!waitForClaimableItem(remaining))
      {
        return std::nullopt;
      }
      if (auto item = claimFront())
      {
        return item;
      }
      if (std::chrono::steady_clock::now() >= deadline)
      {
        return std::nullopt;
      }
    }
  }

  [[nodiscard]] bool waitForClaimableItem(std::chrono::milliseconds timeout)
  {
    std::unique_lock lock(_mutex);
    const bool ready = _cv.wait_for(lock, timeout, [this] {
      return (!_queue.empty()
              && _publishedFrontRevision.load(std::memory_order_acquire) >= _frontRevision)
             || _shutdown.load(std::memory_order_acquire)
             || _disconnected.load(std::memory_order_acquire);
    });
    return ready && !_shutdown.load(std::memory_order_acquire)
           && !_disconnected.load(std::memory_order_acquire) && !_queue.empty()
           && _publishedFrontRevision.load(std::memory_order_acquire) >= _frontRevision;
  }

  [[nodiscard]] std::optional<QueueItem> claimFront(const BeforeClaimCallback& beforeClaim = {})
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    std::unique_lock lock(_mutex);
    if (
      _shutdown.load(std::memory_order_acquire) || _disconnected.load(std::memory_order_acquire)
      || _queue.empty() || _publishedFrontRevision.load(std::memory_order_acquire) < _frontRevision)
    {
      return std::nullopt;
    }

    // Pin external preparation while this exact front is still protected from
    // queue mutation. The callback must be non-blocking and must not re-enter
    // this queue manager. If it throws, the queue item remains unclaimed.
    if (beforeClaim)
    {
      beforeClaim(_queue.front());
    }
    auto item = std::move(_queue.front());
    _queue.pop_front();
    _lastActivity = std::chrono::steady_clock::now();
    advanceFrontRevisionLocked();
    _isPlaying.store(true, std::memory_order_release);
    _shouldStopCurrent.store(false, std::memory_order_release);
    return item;
  }

  [[nodiscard]] bool hasItems() const
  {
    std::shared_lock lock(_mutex);
    return !_queue.empty();
  }

  [[nodiscard]] size_t size() const
  {
    std::shared_lock lock(_mutex);
    return _queue.size();
  }

  void clear()
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    std::vector<std::uint64_t> removedItemIds;
    {
      std::unique_lock lock(_mutex);
      removedItemIds.reserve(_queue.size());
      for (const auto& item : _queue)
      {
        removedItemIds.push_back(item.itemId);
      }
      _queue.clear();
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchFrontChangeBeforeRemoval(snapshot, removedItemIds);
  }

  void enqueueAtFront(QueueItem item)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    QueueItem insertedItem;
    {
      std::unique_lock lock(_mutex);
      const auto now = std::chrono::steady_clock::now();
      prepareForInsertionLocked(item, now);
      insertedItem = item;
      _queue.push_front(std::move(item));
      _lastActivity = now;
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchEnqueued(insertedItem);
    dispatchAndPublishFrontChange(snapshot);
  }

  [[nodiscard]] std::optional<QueueItem> enqueueRepeatIfUnskipped(
    QueueItem item,
    bool atFront,
    std::uint64_t expectedSkipGeneration,
    const RepeatPreparationCallback& prepareForPublication = {})
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    QueueItem insertedItem;
    {
      std::unique_lock lock(_mutex);
      if (
        _skipGeneration.load(std::memory_order_acquire) != expectedSkipGeneration
        || _shouldStopCurrent.load(std::memory_order_acquire)
        || _shutdown.load(std::memory_order_acquire)
        || _disconnected.load(std::memory_order_acquire))
      {
        return std::nullopt;
      }
      const auto now = std::chrono::steady_clock::now();
      prepareForInsertionLocked(item, now);
      insertedItem = item;
      if (atFront)
      {
        _queue.push_front(std::move(item));
      }
      else
      {
        _queue.push_back(std::move(item));
      }
      _lastActivity = now;
      snapshot = advanceAndSnapshotFrontLocked();

      // The repeat identity must be prepared before it can become the queue
      // front. This callback runs while queue mutations are excluded; it must
      // not call back into this MusicQueueManager. Preparation is advisory, so
      // failure preserves the normal foreground-resolution fallback.
      if (prepareForPublication)
      {
        try
        {
          prepareForPublication(insertedItem);
        }
        catch (...)
        {}
      }
    }
    dispatchEnqueued(insertedItem);
    dispatchAndPublishFrontChange(snapshot);
    return insertedItem;
  }

  void enqueueBatch(std::vector<QueueItem> items)
  {
    if (items.empty())
    {
      return;
    }

    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    std::vector<QueueItem> insertedItems;
    {
      std::unique_lock lock(_mutex);
      const auto now = std::chrono::steady_clock::now();
      insertedItems.reserve(items.size());
      for (auto& item : items)
      {
        prepareForInsertionLocked(item, now);
        insertedItems.push_back(item);
        _queue.push_back(std::move(item));
      }
      _lastActivity = now;
      snapshot = advanceAndSnapshotFrontLocked();
    }
    for (const auto& item : insertedItems)
    {
      dispatchEnqueued(item);
    }
    dispatchAndPublishFrontChange(snapshot);
  }

  void enqueueBatchAtFront(std::vector<QueueItem> items)
  {
    if (items.empty())
    {
      return;
    }

    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    std::vector<QueueItem> insertedItems;
    {
      std::unique_lock lock(_mutex);
      const auto now = std::chrono::steady_clock::now();
      insertedItems.reserve(items.size());
      for (auto& item : items)
      {
        prepareForInsertionLocked(item, now);
        insertedItems.push_back(item);
      }
      for (auto it = items.rbegin(); it != items.rend(); ++it)  // NOLINT(modernize-loop-convert)
      {
        _queue.push_front(std::move(*it));
      }
      _lastActivity = now;
      snapshot = advanceAndSnapshotFrontLocked();
    }
    for (const auto& item : insertedItems)
    {
      dispatchEnqueued(item);
    }
    dispatchAndPublishFrontChange(snapshot);
  }

  void shuffle()
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    {
      std::unique_lock lock(_mutex);
      if (_queue.size() <= 1)
      {
        return;
      }
      // Copy first so an injected deterministic shuffler throwing cannot
      // leave the live queue full of moved-from entries.
      std::vector<QueueItem> vec(_queue.begin(), _queue.end());
      if (_shuffleFunction)
      {
        _shuffleFunction(vec);
      }
      else
      {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::ranges::shuffle(vec, gen);
      }
      _queue.assign(std::make_move_iterator(vec.begin()), std::make_move_iterator(vec.end()));
      _lastActivity = std::chrono::steady_clock::now();
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchAndPublishFrontChange(snapshot);
  }

  [[nodiscard]] std::pair<std::vector<std::string>, size_t>
    getQueuePage(size_t page, size_t itemsPerPage = 10) const
  {
    std::shared_lock lock(_mutex);
    std::vector<std::string> items;
    if (itemsPerPage == 0)
    {
      return {items, 0};
    }
    const size_t totalPages = _queue.empty() ? 0 : ((_queue.size() - 1) / itemsPerPage) + 1;

    if (page < 1 || page > totalPages || _queue.empty())
    {
      return {items, totalPages};
    }

    const size_t startIdx = (page - 1) * itemsPerPage;
    const size_t endIdx = std::min(startIdx + itemsPerPage, _queue.size());

    items.reserve(endIdx - startIdx);
    for (size_t i = startIdx; i < endIdx; ++i)
    {
      items.push_back(_queue[i].query);
    }

    return {items, totalPages};
  }

  [[nodiscard]] bool remove(size_t position)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    std::vector<std::uint64_t> removedItemIds;
    {
      std::unique_lock lock(_mutex);
      if (position < 1 || position > _queue.size())
      {
        return false;
      }
      const auto item = _queue.begin() + static_cast<std::ptrdiff_t>(position - 1);
      removedItemIds.push_back(item->itemId);
      _queue.erase(item);
      _lastActivity = std::chrono::steady_clock::now();
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchFrontChangeBeforeRemoval(snapshot, removedItemIds);
    return true;
  }

  [[nodiscard]] size_t removeRange(size_t startPos, size_t endPos)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    size_t count = 0;
    std::vector<std::uint64_t> removedItemIds;
    {
      std::unique_lock lock(_mutex);
      if (startPos < 1 || startPos > _queue.size() || endPos < startPos)
      {
        return 0;
      }
      endPos = std::min(endPos, _queue.size());
      count = endPos - startPos + 1;
      auto startIt = _queue.begin() + static_cast<std::ptrdiff_t>(startPos - 1);
      auto endIt = _queue.begin() + static_cast<std::ptrdiff_t>(endPos);
      removedItemIds.reserve(count);
      for (auto item = startIt; item != endIt; ++item)
      {
        removedItemIds.push_back(item->itemId);
      }
      _queue.erase(startIt, endIt);
      _lastActivity = std::chrono::steady_clock::now();
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchFrontChangeBeforeRemoval(snapshot, removedItemIds);
    return count;
  }

  [[nodiscard]] bool move(size_t srcPos, size_t destPos)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    QueueFrontSnapshot snapshot;
    {
      std::unique_lock lock(_mutex);
      if (
        srcPos < 1 || srcPos > _queue.size() || destPos < 1 || destPos > _queue.size()
        || srcPos == destPos)
      {
        return false;
      }

      const size_t srcIdx = srcPos - 1;
      const size_t destIdx = destPos - 1;

      QueueItem item = std::move(_queue[srcIdx]);
      _queue.erase(_queue.begin() + static_cast<std::ptrdiff_t>(srcIdx));
      _queue.insert(_queue.begin() + static_cast<std::ptrdiff_t>(destIdx), std::move(item));
      _lastActivity = std::chrono::steady_clock::now();
      snapshot = advanceAndSnapshotFrontLocked();
    }
    dispatchAndPublishFrontChange(snapshot);
    return true;
  }

  [[nodiscard]] QueueFrontSnapshot frontSnapshot() const
  {
    std::shared_lock lock(_mutex);
    return frontSnapshotLocked();
  }

  void publishFrontChange()
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    dispatchAndPublishFrontChange(frontSnapshot());
  }

  void setFrontChangeCallback(FrontChangeCallback callback)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    FrontChangeCallback callbackToPublish;
    QueueFrontSnapshot snapshot;
    {
      std::lock_guard callbackLock(_frontChangeCallbackMutex);
      _frontChangeCallback = std::move(callback);
      callbackToPublish = _frontChangeCallback;
      if (callbackToPublish)
      {
        std::shared_lock queueLock(_mutex);
        snapshot = frontSnapshotLocked();
      }
    }
    if (callbackToPublish)
    {
      callbackToPublish(snapshot);
      markFrontChangePublished(snapshot.revision);
    }
  }

  void setEnqueueCallback(EnqueueCallback callback)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    std::lock_guard lock(_enqueueCallbackMutex);
    _enqueueCallback = std::move(callback);
  }

  void setRemovalCallback(RemovalCallback callback)
  {
    std::lock_guard publicationLock(_frontPublicationMutex);
    std::lock_guard lock(_removalCallbackMutex);
    _removalCallback = std::move(callback);
  }

  void setPlaying(bool playing)
  {
    bool notifyPause = false;
    {
      std::unique_lock lock(_mutex);
      _isPlaying.store(playing, std::memory_order_release);
      if (!playing)
      {
        _lastActivity = std::chrono::steady_clock::now();
        _shouldStopCurrent.store(false, std::memory_order_release);
        _isPaused.store(false, std::memory_order_release);
        notifyPause = true;
      }
    }
    if (notifyPause)
    {
      _pauseCv.notify_all();
    }
  }

  [[nodiscard]] bool isPlaying() const
  {
    return _isPlaying.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool isIdle() const
  {
    std::shared_lock lock(_mutex);
    return _queue.empty() && !_isPlaying.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::chrono::steady_clock::time_point lastActivityTime() const
  {
    std::shared_lock lock(_mutex);
    return _lastActivity;
  }

  void updateActivity()
  {
    std::unique_lock lock(_mutex);
    _lastActivity = std::chrono::steady_clock::now();
  }

  void shutdown()
  {
    {
      std::unique_lock lock(_mutex);
      _shutdown.store(true, std::memory_order_release);
    }
    _cv.notify_all();
    _pauseCv.notify_all();
  }

  void setDisconnected(bool disconnected)
  {
    {
      std::unique_lock lock(_mutex);
      _disconnected.store(disconnected, std::memory_order_release);
    }
    _cv.notify_all();
    _pauseCv.notify_all();
  }

  void requestSkip()
  {
    {
      std::unique_lock lock(_mutex);
      _skipGeneration.fetch_add(1, std::memory_order_acq_rel);
      if (_isPlaying.load(std::memory_order_acquire))
      {
        _shouldStopCurrent.store(true, std::memory_order_release);
      }
      _isPaused.store(false, std::memory_order_release);
    }
    _pauseCv.notify_all();
  }

  [[nodiscard]] std::uint64_t skipGeneration() const noexcept
  {
    return _skipGeneration.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool shouldStop() const
  {
    return _shouldStopCurrent.load(std::memory_order_acquire);
  }

  void setPaused(bool paused)
  {
    {
      std::unique_lock lock(_mutex);
      _isPaused.store(paused, std::memory_order_release);
      _lastActivity = std::chrono::steady_clock::now();
    }
    if (!paused)
    {
      _pauseCv.notify_all();
    }
  }

  [[nodiscard]] bool isPaused() const noexcept
  {
    return _isPaused.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool waitWhilePaused()
  {
    if (!_isPaused.load(std::memory_order_acquire))
    {
      return !_shouldStopCurrent.load(std::memory_order_acquire)
             && !_shutdown.load(std::memory_order_acquire)
             && !_disconnected.load(std::memory_order_acquire);
    }
    std::shared_lock lock(_mutex);
    _pauseCv.wait(lock, [this] {
      return !_isPaused.load(std::memory_order_acquire)
             || _shouldStopCurrent.load(std::memory_order_acquire)
             || _shutdown.load(std::memory_order_acquire)
             || _disconnected.load(std::memory_order_acquire);
    });
    return !_shouldStopCurrent.load(std::memory_order_acquire)
           && !_shutdown.load(std::memory_order_acquire)
           && !_disconnected.load(std::memory_order_acquire);
  }

  void setDefaultVolumePercent(int percent) noexcept
  {
    const int clamped = std::clamp(percent, 0, 200);
    _defaultVolumePercent.store(clamped, std::memory_order_release);
    _volumePercent.store(clamped, std::memory_order_release);
  }

  void setVolumePercent(int percent) noexcept
  {
    _volumePercent.store(std::clamp(percent, 0, 200), std::memory_order_release);
  }

  [[nodiscard]] int volumePercent() const noexcept
  {
    return _volumePercent.load(std::memory_order_acquire);
  }

  void setRepeatMode(RepeatMode mode) noexcept
  {
    _repeatMode.store(mode, std::memory_order_release);
  }

  [[nodiscard]] RepeatMode repeatMode() const noexcept
  {
    return _repeatMode.load(std::memory_order_acquire);
  }
};
