#pragma once

#include "resolver/extractor.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct TrackResolutionRequest
{
  uint64_t itemId{};
  std::string query;
};

enum class TrackResolutionPriority : std::uint8_t
{
  Foreground,
  Speculative,
};

enum class PreparedTrackSource : std::uint8_t
{
  Foreground,
  PrefetchDisabled,
  PrefetchPromoted,
  PrefetchHit,
  PrefetchFailedFallback,
  PrefetchCancelledFallback,
  PrefetchStaleFallback,
  PrefetchLiveFallback,
  RepeatReuse,
};

struct PreparedTrack
{
  uint64_t itemId{};
  uint64_t resolutionEpoch{};
  std::vector<std::string> candidates;
  size_t selectedCandidateIndex{};
  ExtractedInfo info;
  std::chrono::steady_clock::time_point resolvedAt;
  std::optional<std::chrono::system_clock::time_point> mediaExpiresAt;
  std::chrono::steady_clock::duration searchDuration{};
  std::chrono::steady_clock::duration resolveDuration{};
  PreparedTrackSource source{PreparedTrackSource::Foreground};
};

[[nodiscard]] inline ExtractorError
  cancelledError(std::string message = "Track resolution cancelled")
{
  return ExtractorError{
    .category = ExtractorErrorCategory::Cancelled,
    .message = std::move(message),
  };
}

class TrackResolutionClaim
{
public:
  struct State;

  TrackResolutionClaim() = default;
  TrackResolutionClaim(const TrackResolutionClaim&) = delete;
  TrackResolutionClaim& operator=(const TrackResolutionClaim&) = delete;
  TrackResolutionClaim(TrackResolutionClaim&&) noexcept = default;
  TrackResolutionClaim& operator=(TrackResolutionClaim&&) noexcept = default;

  [[nodiscard]] explicit operator bool() const noexcept
  {
    return static_cast<bool>(_state);
  }

private:
  explicit TrackResolutionClaim(std::shared_ptr<State> state) : _state(std::move(state))
  {}

  std::shared_ptr<State> _state;

  friend class TrackResolutionCoordinator;
};

class TrackResolutionCoordinator
{
public:
  using ResolveResult = std::expected<PreparedTrack, ExtractorError>;
  // Invoked only by the coordinator's worker. Implementations must observe the
  // cancellation predicate promptly because shutdown waits for the call to end.
  using ResolveFunction = std::function<ResolveResult(
    const TrackResolutionRequest&, TrackResolutionPriority, const ExtractorCancelPredicate&)>;
  using SteadyNowFunction = std::function<std::chrono::steady_clock::time_point()>;
  using SystemNowFunction = std::function<std::chrono::system_clock::time_point()>;

  explicit TrackResolutionCoordinator(
    ResolveFunction resolve, SteadyNowFunction steadyNow = {}, SystemNowFunction systemNow = {});
  ~TrackResolutionCoordinator();

  TrackResolutionCoordinator(const TrackResolutionCoordinator&) = delete;
  TrackResolutionCoordinator& operator=(const TrackResolutionCoordinator&) = delete;
  TrackResolutionCoordinator(TrackResolutionCoordinator&&) = delete;
  TrackResolutionCoordinator& operator=(TrackResolutionCoordinator&&) = delete;

  // Disabling only turns off speculative resolution. acquire() continues to
  // perform foreground resolution so this can be used as a safe rollback flag.
  void setEnabled(bool enabled);

  // Replaces the queue-front hint. Obsolete speculative work is cancelled, but
  // work already joined by acquire() is allowed to finish for that caller.
  void updateFront(std::optional<TrackResolutionRequest> request);

  // Reports only a completed, reusable cache entry for this exact queue
  // identity. Running and merely finished-but-unpublished jobs do not count.
  [[nodiscard]] bool hasPrepared(const TrackResolutionRequest& request);

  // Pins the exact work/cache entry associated with a queue-front claim. This
  // is deliberately non-blocking so it can be called while the queue claim is
  // serialized; later front mutations cannot cancel or discard the result.
  [[nodiscard]] TrackResolutionClaim claim(const TrackResolutionRequest& request);

  // Returns a fresh prepared value, joining matching speculative work when
  // possible. A failed or unusable speculative result is retried once with
  // foreground priority, unless it failed as Unavailable, InvalidInput, RateLimited or
  // Authentication.
  [[nodiscard]] ResolveResult acquire(
    const TrackResolutionRequest& request, const ExtractorCancelPredicate& cancelRequested = {});

  // Consumes a claim made atomically with removal from the playback queue.
  // Invalidated/stale/failed speculative work retains the normal one-time
  // foreground fallback behavior.
  [[nodiscard]] ResolveResult
    acquire(TrackResolutionClaim claim, const ExtractorCancelPredicate& cancelRequested = {});

  // Makes a completed track available only to the fresh queue identity
  // created for that repeat operation. Live/stale media is rejected at
  // consumption time.
  void stageRepeatReuse(TrackResolutionRequest request, PreparedTrack track);

  void invalidate(uint64_t itemId);
  void cancelAll();
  void shutdown() noexcept;

private:
  struct Impl;
  std::shared_ptr<Impl> _impl;
};
