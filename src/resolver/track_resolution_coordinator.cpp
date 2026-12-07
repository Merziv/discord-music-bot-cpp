#include "resolver/track_resolution_coordinator.h"

#include "core/cancel_predicate.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace {

constexpr auto MINIMUM_MEDIA_LIFETIME = std::chrono::minutes(5);
constexpr auto MAXIMUM_UNDATED_AGE = std::chrono::minutes(15);
constexpr auto CANCELLATION_POLL_INTERVAL = std::chrono::milliseconds(5);

[[nodiscard]] ExtractorError internalError(std::string message)
{
  return ExtractorError{
    .category = ExtractorErrorCategory::Internal,
    .message = std::move(message),
  };
}

// A foreground retry would repeat a resolve that cannot succeed, or hit the same rate limit or
// sign-in block again instead of letting the caller react to it.
[[nodiscard]] bool isNotWorthRetrying(const ExtractorError& error) noexcept
{
  return error.category == ExtractorErrorCategory::Unavailable
         || error.category == ExtractorErrorCategory::InvalidInput
         || error.category == ExtractorErrorCategory::RateLimited
         || error.category == ExtractorErrorCategory::Authentication;
}

[[nodiscard]] bool
  requestsMatch(const TrackResolutionRequest& left, const TrackResolutionRequest& right) noexcept
{
  return left.itemId == right.itemId && left.query == right.query;
}

}  // namespace

struct TrackResolutionClaim::State
{
  ~State() noexcept
  {
    if (release)
    {
      try
      {
        release();
      }
      catch (...)
      {
        // A destructor must not propagate an exceptional mutex/system error.
      }
    }
  }

  TrackResolutionRequest request;
  std::uint64_t cancellationGeneration{};
  bool prefetchEnabledAtClaim{true};
  std::shared_ptr<void> job;
  std::optional<PreparedTrack> prepared;
  std::atomic<bool> invalidated{false};
  std::atomic<bool> consumed{false};
  std::function<void()> release;
};

struct TrackResolutionCoordinator::Impl : std::enable_shared_from_this<Impl>
{
  enum class JobOrigin : std::uint8_t
  {
    Speculative,
    Foreground,
  };

  enum class JobState : std::uint8_t
  {
    Pending,
    Running,
    Finished,
  };

  struct Job
  {
    TrackResolutionRequest request;
    JobOrigin origin{JobOrigin::Speculative};
    JobState state{JobState::Pending};
    std::atomic<bool> cancelRequested{false};
    std::atomic<bool> cacheAllowed{true};
    std::atomic<bool> invalidated{false};
    std::atomic<size_t> finishedConsumers{};
    bool promotedToForeground{false};
    size_t playbackClaims{};
    size_t foregroundWaiters{};
    std::optional<TrackResolutionPriority> executedPriority;
    std::optional<ResolveResult> result;
  };

  struct CachedTrack
  {
    TrackResolutionRequest request;
    PreparedTrack track;
  };

  ResolveFunction resolve;
  SteadyNowFunction steadyNow;
  SystemNowFunction systemNow;

  std::mutex mutex;
  std::condition_variable cv;
  bool enabled{true};
  bool stopping{false};
  uint64_t cancellationGeneration{};
  std::optional<TrackResolutionRequest> front;
  std::shared_ptr<Job> speculativeJob;
  std::shared_ptr<Job> runningJob;
  std::deque<std::shared_ptr<Job>> foregroundJobs;
  std::unordered_map<uint64_t, CachedTrack> cache;
  std::unordered_map<uint64_t, CachedTrack> repeatReuse;
  std::unordered_multimap<uint64_t, std::weak_ptr<TrackResolutionClaim::State>> claims;
  std::unordered_multimap<uint64_t, std::weak_ptr<Job>> activeJobs;
  std::jthread worker;

  Impl(
    ResolveFunction resolveFunction,
    SteadyNowFunction steadyNowFunction,
    SystemNowFunction systemNowFunction)
    : resolve(std::move(resolveFunction))
    , steadyNow(std::move(steadyNowFunction))
    , systemNow(std::move(systemNowFunction))
  {
    if (!resolve)
    {
      throw std::invalid_argument("TrackResolutionCoordinator requires a resolver");
    }
    if (!steadyNow)
    {
      steadyNow = [] { return std::chrono::steady_clock::now(); };
    }
    if (!systemNow)
    {
      systemNow = [] { return std::chrono::system_clock::now(); };
    }

    worker = std::jthread([this] { workerLoop(); });
  }

  [[nodiscard]] bool isReusable(const PreparedTrack& track) const
  {
    if (track.info.isLive)
    {
      return false;
    }

    if (track.mediaExpiresAt)
    {
      return *track.mediaExpiresAt >= systemNow() + MINIMUM_MEDIA_LIFETIME;
    }

    return steadyNow() <= track.resolvedAt + MAXIMUM_UNDATED_AGE;
  }

  [[nodiscard]] static std::optional<ExtractorError>
    validateResult(const TrackResolutionRequest& request, const PreparedTrack& track)
  {
    if (track.itemId != request.itemId)
    {
      return internalError("Resolver returned a prepared track for the wrong queue item");
    }
    if (track.candidates.empty())
    {
      return internalError("Resolver returned an empty candidate list");
    }
    if (track.selectedCandidateIndex >= track.candidates.size())
    {
      return internalError("Resolver returned an invalid selected candidate index");
    }
    return std::nullopt;
  }

  void pruneRepeatReuseLocked()
  {
    std::erase_if(
      repeatReuse, [this](const auto& reuse) { return !isReusable(reuse.second.track); });
  }

  void pruneClaimsLocked()
  {
    std::erase_if(claims, [](const auto& claim) { return claim.second.expired(); });
  }

  void pruneActiveJobsLocked()
  {
    std::erase_if(activeJobs, [](const auto& active) { return active.second.expired(); });
  }

  void invalidateClaimsLocked(std::optional<std::uint64_t> itemId = std::nullopt)
  {
    for (auto claim = claims.begin(); claim != claims.end();)
    {
      // Never lock() a claim this call leaves alone: if its owner drops it meanwhile, our
      // copy becomes the last one and ~State would re-lock this mutex from release().
      if (itemId && claim->first != *itemId)
      {
        claim = claim->second.expired() ? claims.erase(claim) : std::next(claim);
        continue;
      }
      auto state = claim->second.lock();
      if (!state)
      {
        claim = claims.erase(claim);
        continue;
      }

      state->invalidated.store(true, std::memory_order_release);
      if (state->job)
      {
        const auto job = std::static_pointer_cast<Job>(state->job);
        cancelJobLocked(job, false);
        if (state->release)
        {
          // The temporary strong reference above can become the last owner
          // while this mutex is held. Disarm the destructor callback and
          // release the pin directly to avoid recursively locking the mutex.
          state->release = {};
          releasePlaybackClaimLocked(job);
        }
      }
      claim = claims.erase(claim);
    }
  }

  [[nodiscard]] bool bindRepeatReuseLocked(const TrackResolutionRequest& request)
  {
    const auto reuse = repeatReuse.find(request.itemId);
    if (reuse == repeatReuse.end())
    {
      return false;
    }
    if (!requestsMatch(reuse->second.request, request) || !isReusable(reuse->second.track))
    {
      repeatReuse.erase(reuse);
      return false;
    }

    PreparedTrack track = std::move(reuse->second.track);
    repeatReuse.erase(reuse);
    track.itemId = request.itemId;
    track.source = PreparedTrackSource::RepeatReuse;
    cache.insert_or_assign(
      request.itemId, CachedTrack{.request = request, .track = std::move(track)});
    return true;
  }

  void cancelJobLocked(const std::shared_ptr<Job>& job, bool allowJoinedForeground)
  {
    if (!job)
    {
      return;
    }
    job->cacheAllowed.store(false, std::memory_order_release);
    if (
      allowJoinedForeground
      && (job->foregroundWaiters != 0 || job->playbackClaims != 0 || job->finishedConsumers.load(std::memory_order_acquire) != 0))
    {
      return;
    }

    job->invalidated.store(true, std::memory_order_release);
    job->cancelRequested.store(true, std::memory_order_release);
    if (job->state == JobState::Finished)
    {
      return;
    }
    if (job->state == JobState::Pending)
    {
      job->result.emplace(std::unexpected(cancelledError()));
      job->state = JobState::Finished;
    }
  }

  void cancelActiveJobsLocked(std::optional<std::uint64_t> itemId = std::nullopt)
  {
    for (auto active = activeJobs.begin(); active != activeJobs.end();)
    {
      auto job = active->second.lock();
      if (!job)
      {
        active = activeJobs.erase(active);
        continue;
      }
      if (!itemId || active->first == *itemId)
      {
        cancelJobLocked(job, false);
      }
      ++active;
    }
  }

  void releasePlaybackClaimLocked(const std::shared_ptr<Job>& job)
  {
    if (!job || job->playbackClaims == 0)
    {
      return;
    }

    --job->playbackClaims;
    const bool canBindAsSpeculation = !speculativeJob || speculativeJob == job;
    const bool stillUsefulSpeculation =
      !stopping && !job->invalidated.load(std::memory_order_acquire)
      && job->origin == JobOrigin::Speculative && enabled && front
      && requestsMatch(job->request, *front) && canBindAsSpeculation;
    if (stillUsefulSpeculation)
    {
      speculativeJob = job;
      job->cacheAllowed.store(true, std::memory_order_release);
    }
    if (
      job->playbackClaims == 0 && job->foregroundWaiters == 0
      && job->finishedConsumers.load(std::memory_order_acquire) == 0 && !stillUsefulSpeculation)
    {
      cancelJobLocked(job, false);
    }
    cv.notify_all();
  }

  void releasePlaybackClaim(const std::shared_ptr<Job>& job)
  {
    std::lock_guard lock(mutex);
    releasePlaybackClaimLocked(job);
  }

  void detachSpeculativeLocked(bool allowJoinedForeground)
  {
    if (!speculativeJob)
    {
      return;
    }
    cancelJobLocked(speculativeJob, allowJoinedForeground);
    speculativeJob.reset();
  }

  [[nodiscard]] std::shared_ptr<Job>
    makeJobLocked(const TrackResolutionRequest& request, JobOrigin origin)
  {
    pruneActiveJobsLocked();
    auto job = std::make_shared<Job>();
    job->request = request;
    job->origin = origin;
    activeJobs.emplace(request.itemId, job);
    if (origin == JobOrigin::Foreground)
    {
      foregroundJobs.push_back(job);
    }
    return job;
  }

  void ensureSpeculativeLocked()
  {
    if (stopping || !front)
    {
      return;
    }
    pruneRepeatReuseLocked();
    if (bindRepeatReuseLocked(*front))
    {
      return;
    }
    if (!enabled)
    {
      return;
    }
    if (
      const auto found = cache.find(front->itemId); found != cache.end()
                                                    && requestsMatch(found->second.request, *front)
                                                    && isReusable(found->second.track))
    {
      return;
    }
    if (
      speculativeJob && speculativeJob->state != JobState::Finished
      && !speculativeJob->cancelRequested.load(std::memory_order_acquire)
      && !speculativeJob->invalidated.load(std::memory_order_acquire)
      && requestsMatch(speculativeJob->request, *front))
    {
      return;
    }
    if (
      runningJob && runningJob->state != JobState::Finished
      && !runningJob->cancelRequested.load(std::memory_order_acquire)
      && !runningJob->invalidated.load(std::memory_order_acquire)
      && requestsMatch(runningJob->request, *front))
    {
      if (runningJob->origin == JobOrigin::Speculative)
      {
        speculativeJob = runningJob;
        runningJob->cacheAllowed.store(true, std::memory_order_release);
      }
      return;
    }
    for (const auto& job : foregroundJobs)
    {
      if (
        job->state != JobState::Finished && !job->invalidated.load(std::memory_order_acquire)
        && requestsMatch(job->request, *front))
      {
        return;
      }
    }

    speculativeJob = makeJobLocked(*front, JobOrigin::Speculative);
  }

  [[nodiscard]] std::shared_ptr<Job>
    findForegroundJobLocked(const TrackResolutionRequest& request) const
  {
    if (
      runningJob && runningJob->state != JobState::Finished
      && !runningJob->cancelRequested.load(std::memory_order_acquire)
      && !runningJob->invalidated.load(std::memory_order_acquire)
      && requestsMatch(runningJob->request, request))
    {
      return runningJob;
    }
    for (const auto& job : foregroundJobs)
    {
      if (
        job->state != JobState::Finished && !job->cancelRequested.load(std::memory_order_acquire)
        && !job->invalidated.load(std::memory_order_acquire)
        && requestsMatch(job->request, request))
      {
        return job;
      }
    }
    return {};
  }

  void prioritizeForegroundLocked(const std::shared_ptr<Job>& job)
  {
    if (
      job->state == JobState::Pending && !job->promotedToForeground
      && job->origin == JobOrigin::Speculative)
    {
      foregroundJobs.push_back(job);
      job->promotedToForeground = true;
      cv.notify_all();
    }
  }

  void preemptUnrelatedSpeculationLocked(const TrackResolutionRequest& request)
  {
    if (
      runningJob && runningJob->origin == JobOrigin::Speculative
      && !requestsMatch(runningJob->request, request) && runningJob->foregroundWaiters == 0
      && runningJob->playbackClaims == 0)
    {
      runningJob->cacheAllowed.store(false, std::memory_order_release);
      runningJob->cancelRequested.store(true, std::memory_order_release);
      if (speculativeJob == runningJob)
      {
        speculativeJob.reset();
        ensureSpeculativeLocked();
      }
    }
  }

  [[nodiscard]] std::shared_ptr<Job> nextPendingJobLocked()
  {
    while (!foregroundJobs.empty())
    {
      auto job = foregroundJobs.front();
      foregroundJobs.pop_front();
      if (job->state == JobState::Pending)
      {
        return job;
      }
    }
    if (speculativeJob && speculativeJob->state == JobState::Pending)
    {
      return speculativeJob;
    }
    return {};
  }

  [[nodiscard]] bool hasPendingJobLocked() const
  {
    return !foregroundJobs.empty()
           || (speculativeJob && speculativeJob->state == JobState::Pending);
  }

  void workerLoop()
  {
    for (;;)
    {
      std::shared_ptr<Job> job;
      {
        std::unique_lock lock(mutex);
        cv.wait(lock, [this] { return stopping || hasPendingJobLocked(); });
        if (stopping)
        {
          return;
        }
        job = nextPendingJobLocked();
        if (!job)
        {
          continue;
        }
        job->state = JobState::Running;
        job->executedPriority = job->origin == JobOrigin::Speculative && !job->promotedToForeground
                                  ? TrackResolutionPriority::Speculative
                                  : TrackResolutionPriority::Foreground;
        runningJob = job;
      }

      ResolveResult result = std::unexpected(cancelledError());
      if (!job->cancelRequested.load(std::memory_order_acquire))
      {
        try
        {
          const ExtractorCancelPredicate cancelRequested = [job] {
            return job->cancelRequested.load(std::memory_order_acquire);
          };
          result = resolve(job->request, *job->executedPriority, cancelRequested);
          if (result)
          {
            if (auto validationError = validateResult(job->request, *result))
            {
              result = std::unexpected(std::move(*validationError));
            }
          }
        }
        catch (const std::exception& error)
        {
          result = std::unexpected(
            internalError(std::string("Track resolver threw an exception: ") + error.what()));
        }
        catch (...)
        {
          result = std::unexpected(internalError("Track resolver threw an unknown exception"));
        }
      }

      {
        std::lock_guard lock(mutex);
        job->result.emplace(std::move(result));
        job->state = JobState::Finished;
        if (runningJob == job)
        {
          runningJob.reset();
        }
        if (
          job->executedPriority == TrackResolutionPriority::Speculative && *job->result
          && job->foregroundWaiters == 0 && job->playbackClaims == 0
          && job->finishedConsumers.load(std::memory_order_acquire) == 0
          && !job->invalidated.load(std::memory_order_acquire)
          && job->cacheAllowed.load(std::memory_order_acquire) && isReusable(**job->result))
        {
          cache.insert_or_assign(
            job->request.itemId, CachedTrack{.request = job->request, .track = **job->result});
        }
        cv.notify_all();
      }
    }
  }

  [[nodiscard]] std::shared_ptr<TrackResolutionClaim::State>
    claim(const TrackResolutionRequest& request)
  {
    std::lock_guard lock(mutex);
    if (stopping)
    {
      return {};
    }

    pruneClaimsLocked();
    pruneRepeatReuseLocked();
    (void)bindRepeatReuseLocked(request);

    auto claimState = std::make_shared<TrackResolutionClaim::State>();
    claimState->request = request;
    claimState->cancellationGeneration = cancellationGeneration;
    claimState->prefetchEnabledAtClaim = enabled;

    if (const auto found = cache.find(request.itemId); found != cache.end())
    {
      if (requestsMatch(found->second.request, request))
      {
        claimState->prepared.emplace(std::move(found->second.track));
      }
      cache.erase(found);
    }

    bool registered = false;
    if (!claimState->prepared)
    {
      std::shared_ptr<Job> job;
      if (
        speculativeJob && requestsMatch(speculativeJob->request, request)
        && !speculativeJob->invalidated.load(std::memory_order_acquire)
        && (speculativeJob->state == JobState::Finished || !speculativeJob->cancelRequested.load(std::memory_order_acquire)))
      {
        job = speculativeJob;
      }
      if (!job)
      {
        job = findForegroundJobLocked(request);
      }
      if (job)
      {
        std::function<void()> release = [weakImpl = weak_from_this(),
                                         weakJob = std::weak_ptr<Job>(job)] {
          const auto impl = weakImpl.lock();
          const auto claimedJob = weakJob.lock();
          if (impl && claimedJob)
          {
            impl->releasePlaybackClaim(claimedJob);
          }
        };
        prioritizeForegroundLocked(job);
        ++job->playbackClaims;
        claimState->job = job;
        try
        {
          claims.emplace(request.itemId, claimState);
        }
        catch (...)
        {
          releasePlaybackClaimLocked(job);
          throw;
        }
        claimState->release = std::move(release);
        registered = true;
      }
    }

    if (!registered)
    {
      claims.emplace(request.itemId, claimState);
    }
    cv.notify_all();
    return claimState;
  }

  [[nodiscard]] ResolveResult acquire(
    const TrackResolutionRequest& request,
    const ExtractorCancelPredicate& cancelRequested,
    std::shared_ptr<TrackResolutionClaim::State> claimState = {})
  {
    bool retriedSpeculativeResult = false;
    std::optional<PreparedTrackSource> fallbackSource;
    uint64_t acquireCancellationGeneration = 0;
    bool prefetchEnabledAtAcquire = true;
    std::shared_ptr<Job> claimedJob;
    std::optional<PreparedTrack> claimedPrepared;
    {
      std::lock_guard lock(mutex);
      if (stopping)
      {
        return std::unexpected(cancelledError("Track resolution coordinator is shut down"));
      }
      if (claimState)
      {
        if (
          claimState->consumed.exchange(true, std::memory_order_acq_rel)
          || !requestsMatch(claimState->request, request))
        {
          return std::unexpected(internalError("Track resolution claim is invalid"));
        }
        if (
          claimState->invalidated.load(std::memory_order_acquire)
          || claimState->cancellationGeneration != cancellationGeneration)
        {
          return std::unexpected(cancelledError("Track resolution claim was invalidated"));
        }
        acquireCancellationGeneration = claimState->cancellationGeneration;
        prefetchEnabledAtAcquire = claimState->prefetchEnabledAtClaim;
        if (claimState->job)
        {
          claimedJob = std::static_pointer_cast<Job>(claimState->job);
        }
        if (claimState->prepared)
        {
          claimedPrepared.emplace(std::move(*claimState->prepared));
          claimState->prepared.reset();
        }
      }
      else
      {
        acquireCancellationGeneration = cancellationGeneration;
        prefetchEnabledAtAcquire = enabled;
      }
    }

    for (;;)
    {
      if (isCancelRequested(cancelRequested))
      {
        return std::unexpected(cancelledError());
      }

      std::unique_lock lock(mutex);
      if (stopping)
      {
        return std::unexpected(cancelledError("Track resolution coordinator is shut down"));
      }
      if (cancellationGeneration != acquireCancellationGeneration)
      {
        return std::unexpected(cancelledError());
      }
      if (claimState && claimState->invalidated.load(std::memory_order_acquire))
      {
        return std::unexpected(cancelledError("Track resolution claim was invalidated"));
      }

      pruneRepeatReuseLocked();
      (void)bindRepeatReuseLocked(request);

      if (claimedPrepared)
      {
        PreparedTrack prepared = std::move(*claimedPrepared);
        claimedPrepared.reset();
        if (isReusable(prepared))
        {
          if (prepared.source != PreparedTrackSource::RepeatReuse)
          {
            prepared.source = PreparedTrackSource::PrefetchHit;
          }
          prepared.resolutionEpoch = acquireCancellationGeneration;
          return prepared;
        }
        fallbackSource = prepared.info.isLive ? PreparedTrackSource::PrefetchLiveFallback
                                              : PreparedTrackSource::PrefetchStaleFallback;
        retriedSpeculativeResult = true;
      }

      if (const auto found = cache.find(request.itemId); found != cache.end())
      {
        if (requestsMatch(found->second.request, request) && isReusable(found->second.track))
        {
          PreparedTrack prepared = std::move(found->second.track);
          if (prepared.source != PreparedTrackSource::RepeatReuse)
          {
            prepared.source = PreparedTrackSource::PrefetchHit;
          }
          cache.erase(found);
          if (
            speculativeJob && speculativeJob->state == JobState::Finished
            && requestsMatch(speculativeJob->request, request))
          {
            speculativeJob.reset();
          }
          prepared.resolutionEpoch = acquireCancellationGeneration;
          return prepared;
        }
        cache.erase(found);
      }

      std::shared_ptr<Job> job = std::move(claimedJob);
      if (
        !job && speculativeJob && requestsMatch(speculativeJob->request, request)
        && !speculativeJob->invalidated.load(std::memory_order_acquire)
        && (speculativeJob->state == JobState::Finished || !speculativeJob->cancelRequested.load(std::memory_order_acquire)))
      {
        job = speculativeJob;
        if (job->state == JobState::Finished)
        {
          if (*job->result && isReusable(**job->result))
          {
            PreparedTrack prepared = **job->result;
            prepared.source = job->executedPriority == TrackResolutionPriority::Speculative
                                ? PreparedTrackSource::PrefetchHit
                                : PreparedTrackSource::PrefetchPromoted;
            speculativeJob.reset();
            prepared.resolutionEpoch = acquireCancellationGeneration;
            return prepared;
          }
          if (*job->result)
          {
            fallbackSource = (**job->result).info.isLive
                               ? PreparedTrackSource::PrefetchLiveFallback
                               : PreparedTrackSource::PrefetchStaleFallback;
          }
          // A finished prefetch's rate-limit or sign-in error may be minutes old; only a
          // permanent failure skips the fresh foreground try.
          else if (
            job->result->error().category == ExtractorErrorCategory::Unavailable
            || job->result->error().category == ExtractorErrorCategory::InvalidInput)
          {
            speculativeJob.reset();
            return *job->result;
          }
          else
          {
            fallbackSource = job->result->error().category == ExtractorErrorCategory::Cancelled
                               ? PreparedTrackSource::PrefetchCancelledFallback
                               : PreparedTrackSource::PrefetchFailedFallback;
          }
          speculativeJob.reset();
          retriedSpeculativeResult = true;
          job.reset();
        }
      }
      if (!job)
      {
        job = findForegroundJobLocked(request);
      }
      if (!job)
      {
        preemptUnrelatedSpeculationLocked(request);
        job = makeJobLocked(request, JobOrigin::Foreground);
        cv.notify_all();
      }
      else
      {
        prioritizeForegroundLocked(job);
      }

      ++job->foregroundWaiters;
      while (job->state != JobState::Finished)
      {
        cv.wait_for(lock, CANCELLATION_POLL_INTERVAL);

        lock.unlock();
        const bool cancelledByCaller = isCancelRequested(cancelRequested);
        lock.lock();

        if (
          cancelledByCaller || stopping || cancellationGeneration != acquireCancellationGeneration
          || (claimState && claimState->invalidated.load(std::memory_order_acquire)))
        {
          --job->foregroundWaiters;
          const bool stillUsefulSpeculation = job->origin == JobOrigin::Speculative && enabled
                                              && front && requestsMatch(job->request, *front);
          if (job->foregroundWaiters == 0 && job->playbackClaims == 0 && !stillUsefulSpeculation)
          {
            cancelJobLocked(job, false);
          }
          return std::unexpected(cancelledError());
        }
      }

      --job->foregroundWaiters;
      ResolveResult result = *job->result;
      job->finishedConsumers.fetch_add(1, std::memory_order_acq_rel);
      struct FinishedConsumerLease
      {
        std::shared_ptr<Job> job;

        ~FinishedConsumerLease()
        {
          job->finishedConsumers.fetch_sub(1, std::memory_order_acq_rel);
        }
      } finishedConsumer{job};
      const bool wasSpeculativeExecution =
        job->executedPriority == TrackResolutionPriority::Speculative;
      const bool wasPrefetchJob = job->origin == JobOrigin::Speculative;
      const bool cancellationWasRequested =
        cancellationGeneration != acquireCancellationGeneration || stopping
        || (claimState && claimState->invalidated.load(std::memory_order_acquire));
      if (
        speculativeJob == job && job->state == JobState::Finished
        && (result || retriedSpeculativeResult || isNotWorthRetrying(result.error())))
      {
        speculativeJob.reset();
      }
      lock.unlock();

      if (cancellationWasRequested)
      {
        return std::unexpected(cancelledError());
      }
      if (isCancelRequested(cancelRequested))
      {
        return std::unexpected(cancelledError());
      }

      if (job->cancelRequested.load(std::memory_order_acquire))
      {
        result = std::unexpected(cancelledError("Track resolution job was invalidated"));
      }

      if (!result)
      {
        if (
          wasSpeculativeExecution && !retriedSpeculativeResult
          && !isNotWorthRetrying(result.error()))
        {
          fallbackSource = result.error().category == ExtractorErrorCategory::Cancelled
                             ? PreparedTrackSource::PrefetchCancelledFallback
                             : PreparedTrackSource::PrefetchFailedFallback;
          retriedSpeculativeResult = true;
          continue;
        }
        return result;
      }
      if (wasSpeculativeExecution && !isReusable(*result))
      {
        if (!retriedSpeculativeResult)
        {
          fallbackSource = result->info.isLive ? PreparedTrackSource::PrefetchLiveFallback
                                               : PreparedTrackSource::PrefetchStaleFallback;
          retriedSpeculativeResult = true;
          continue;
        }
        return std::unexpected(
          internalError("Speculative resolver returned media that was already stale"));
      }
      if (wasSpeculativeExecution)
      {
        result->source = PreparedTrackSource::PrefetchHit;
      }
      else if (fallbackSource)
      {
        result->source = *fallbackSource;
      }
      else if (wasPrefetchJob)
      {
        result->source = PreparedTrackSource::PrefetchPromoted;
      }
      else
      {
        result->source = prefetchEnabledAtAcquire ? PreparedTrackSource::Foreground
                                                  : PreparedTrackSource::PrefetchDisabled;
      }
      if (isCancelRequested(cancelRequested))
      {
        return std::unexpected(cancelledError());
      }
      std::lock_guard completionLock(mutex);
      if (
        stopping || cancellationGeneration != acquireCancellationGeneration
        || job->invalidated.load(std::memory_order_acquire)
        || (claimState && claimState->invalidated.load(std::memory_order_acquire)))
      {
        return std::unexpected(cancelledError("Track resolution result was invalidated"));
      }
      result->resolutionEpoch = acquireCancellationGeneration;
      return result;
    }
  }

  void setEnabled(bool value)
  {
    std::lock_guard lock(mutex);
    if (stopping || enabled == value)
    {
      return;
    }
    enabled = value;
    if (!enabled)
    {
      detachSpeculativeLocked(true);
    }
    else
    {
      ensureSpeculativeLocked();
    }
    cv.notify_all();
  }

  void updateFront(std::optional<TrackResolutionRequest> request)
  {
    std::lock_guard lock(mutex);
    if (stopping)
    {
      return;
    }
    if (front && request && requestsMatch(*front, *request))
    {
      return;
    }

    for (auto cached = cache.begin(); cached != cache.end();)
    {
      if (request && requestsMatch(cached->second.request, *request))
      {
        ++cached;
        continue;
      }

      CachedTrack displaced = std::move(cached->second);
      cached = cache.erase(cached);
      if (displaced.track.source == PreparedTrackSource::RepeatReuse && isReusable(displaced.track))
      {
        const auto itemId = displaced.request.itemId;
        repeatReuse.insert_or_assign(itemId, std::move(displaced));
      }
    }
    front = std::move(request);
    pruneRepeatReuseLocked();
    if (speculativeJob && (!front || !requestsMatch(speculativeJob->request, *front)))
    {
      detachSpeculativeLocked(true);
    }
    ensureSpeculativeLocked();
    cv.notify_all();
  }

  [[nodiscard]] bool hasPrepared(const TrackResolutionRequest& request)
  {
    std::lock_guard lock(mutex);
    const auto prepared = cache.find(request.itemId);
    return prepared != cache.end() && requestsMatch(prepared->second.request, request)
           && isReusable(prepared->second.track);
  }

  void stageRepeatReuse(TrackResolutionRequest request, PreparedTrack track)
  {
    std::lock_guard lock(mutex);
    if (
      stopping || request.itemId == 0 || request.query.empty()
      || track.resolutionEpoch != cancellationGeneration || track.candidates.empty()
      || track.selectedCandidateIndex >= track.candidates.size() || !isReusable(track))
    {
      return;
    }
    track.itemId = request.itemId;
    track.source = PreparedTrackSource::RepeatReuse;
    cache.erase(request.itemId);
    cancelActiveJobsLocked(request.itemId);
    if (speculativeJob && speculativeJob->request.itemId == request.itemId)
    {
      speculativeJob.reset();
    }
    repeatReuse.insert_or_assign(
      request.itemId, CachedTrack{.request = std::move(request), .track = std::move(track)});
    pruneRepeatReuseLocked();
    cv.notify_all();
  }

  void invalidate(uint64_t itemId)
  {
    std::lock_guard lock(mutex);
    invalidateClaimsLocked(itemId);
    cache.erase(itemId);
    repeatReuse.erase(itemId);
    cancelActiveJobsLocked(itemId);
    if (speculativeJob && speculativeJob->request.itemId == itemId)
    {
      speculativeJob.reset();
    }
    cv.notify_all();
  }

  void cancelEverythingLocked()
  {
    ++cancellationGeneration;
    invalidateClaimsLocked();
    front.reset();
    cache.clear();
    repeatReuse.clear();
    cancelActiveJobsLocked();
    speculativeJob.reset();
    cv.notify_all();
  }

  void cancelAll()
  {
    std::lock_guard lock(mutex);
    cancelEverythingLocked();
  }

  void shutdown() noexcept
  {
    {
      std::lock_guard lock(mutex);
      if (stopping)
      {
        return;
      }
      stopping = true;
      cancelEverythingLocked();
    }
    if (worker.joinable())
    {
      worker.join();
    }
  }
};

TrackResolutionCoordinator::TrackResolutionCoordinator(
  ResolveFunction resolve, SteadyNowFunction steadyNow, SystemNowFunction systemNow)
  : _impl(std::make_shared<Impl>(std::move(resolve), std::move(steadyNow), std::move(systemNow)))
{}

TrackResolutionCoordinator::~TrackResolutionCoordinator()
{
  shutdown();
}

void TrackResolutionCoordinator::setEnabled(bool enabled)
{
  _impl->setEnabled(enabled);
}

void TrackResolutionCoordinator::updateFront(std::optional<TrackResolutionRequest> request)
{
  _impl->updateFront(std::move(request));
}

bool TrackResolutionCoordinator::hasPrepared(const TrackResolutionRequest& request)
{
  return _impl->hasPrepared(request);
}

TrackResolutionClaim TrackResolutionCoordinator::claim(const TrackResolutionRequest& request)
{
  return TrackResolutionClaim(_impl->claim(request));
}

TrackResolutionCoordinator::ResolveResult TrackResolutionCoordinator::acquire(
  const TrackResolutionRequest& request, const ExtractorCancelPredicate& cancelRequested)
{
  return _impl->acquire(request, cancelRequested);
}

TrackResolutionCoordinator::ResolveResult TrackResolutionCoordinator::acquire(
  TrackResolutionClaim claim, const ExtractorCancelPredicate& cancelRequested)
{
  if (!claim._state)
  {
    return std::unexpected(cancelledError("Track resolution claim is unavailable"));
  }
  const TrackResolutionRequest request = claim._state->request;
  return _impl->acquire(request, cancelRequested, std::move(claim._state));
}

void TrackResolutionCoordinator::invalidate(uint64_t itemId)
{
  _impl->invalidate(itemId);
}

void TrackResolutionCoordinator::stageRepeatReuse(
  TrackResolutionRequest request, PreparedTrack track)
{
  _impl->stageRepeatReuse(std::move(request), std::move(track));
}

void TrackResolutionCoordinator::cancelAll()
{
  _impl->cancelAll();
}

void TrackResolutionCoordinator::shutdown() noexcept
{
  if (_impl)
  {
    _impl->shutdown();
  }
}
