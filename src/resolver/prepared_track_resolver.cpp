#include "resolver/prepared_track_resolver.h"

#include "core/audio_logging.h"
#include "core/cancel_predicate.h"
#include "core/config_manager.h"
#include "resolver/extractor.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace logging = audio::logging;

namespace {

[[nodiscard]] std::string_view priorityName(TrackResolutionPriority priority) noexcept
{
  return priority == TrackResolutionPriority::Speculative ? "prefetch" : "foreground";
}

[[nodiscard]] ExtractorRequestPriority extractorPriority(TrackResolutionPriority priority) noexcept
{
  return priority == TrackResolutionPriority::Speculative ? ExtractorRequestPriority::Speculative
                                                          : ExtractorRequestPriority::Playback;
}

[[nodiscard]] ExtractorError cancelledError()
{
  return ExtractorError{
    .category = ExtractorErrorCategory::Cancelled,
    .message = "Track resolution cancelled",
  };
}

[[nodiscard]] constexpr bool isTerminalSearchFallbackError(
  ExtractorErrorCategory category) noexcept
{
  switch (category)
  {
    case ExtractorErrorCategory::Cancelled:
    case ExtractorErrorCategory::RateLimited:
    case ExtractorErrorCategory::Authentication:
    case ExtractorErrorCategory::InvalidInput:
      return true;
    case ExtractorErrorCategory::Network:
    case ExtractorErrorCategory::Unavailable:
    case ExtractorErrorCategory::NoPlayableStream:
    case ExtractorErrorCategory::Internal:
      return false;
  }
  return false;
}

[[nodiscard]] bool waitForRetry(int retryNumber, const ExtractorCancelPredicate& cancelRequested)
{
  constexpr auto MAX_RETRY_DELAY = std::chrono::seconds(10);
  const int shift = std::min(retryNumber - 1, 4);
  const auto requestedDelay = config::getConfig().bot().playbackRetryInitialDelay * (1 << shift);
  const auto delay = std::min(
    requestedDelay, std::chrono::duration_cast<std::chrono::milliseconds>(MAX_RETRY_DELAY));
  const auto deadline = std::chrono::steady_clock::now() + delay;
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (isCancelRequested(cancelRequested))
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return !isCancelRequested(cancelRequested);
}

template<typename Operation>
[[nodiscard]] auto retryResolverOperation(
  Operation&& operation,
  const ExtractorCancelPredicate& cancelRequested,
  const std::function<void(const ExtractorError&, int)>& onRetry) -> decltype(operation())
{
  using Result = decltype(operation());
  const int retryAttempts = config::getConfig().bot().playbackRetryAttempts;
  for (int attempt = 0; attempt <= retryAttempts; ++attempt)
  {
    Result result = operation();
    if (result)
    {
      return result;
    }
    const auto& error = result.error();
    if (
      error.category == ExtractorErrorCategory::Cancelled || isCancelRequested(cancelRequested)
      || !error.retryable() || attempt >= retryAttempts)
    {
      return result;
    }

    const int retryNumber = attempt + 1;
    onRetry(error, retryNumber);
    if (!waitForRetry(retryNumber, cancelRequested))
    {
      return Result(std::unexpected(cancelledError()));
    }
  }
  return Result(
    std::unexpected(
      ExtractorError{
        .category = ExtractorErrorCategory::Internal,
        .message = "Resolver retry loop ended unexpectedly",
      }));
}

}  // namespace

std::optional<std::chrono::system_clock::time_point>
  parseMediaExpiry(std::string_view mediaUrl) noexcept
{
  const auto expire = extractUrlQueryParameter(mediaUrl, "expire");
  if (!expire)
  {
    return std::nullopt;
  }
  int64_t unixSeconds{};
  const auto parsed = std::from_chars(expire->data(), expire->data() + expire->size(), unixSeconds);
  if (
    parsed.ec != std::errc{} || parsed.ptr != expire->data() + expire->size() || unixSeconds < 0)
  {
    return std::chrono::system_clock::time_point::min();
  }
  using Seconds = std::chrono::seconds;
  const auto maximumSeconds = std::chrono::duration_cast<Seconds>(
    std::chrono::system_clock::time_point::max().time_since_epoch());
  if (unixSeconds > maximumSeconds.count())
  {
    return std::chrono::system_clock::time_point::min();
  }
  return std::chrono::system_clock::time_point(Seconds(unixSeconds));
}

std::expected<ExtractedInfo, ExtractorError> resolveCandidateWithRetry(
  std::string_view videoUrl,
  const CandidateResolutionContext& context,
  const ExtractorCancelPredicate& cancelRequested)
{
  return retryResolverOperation(
    [&] {
      return extractStreamInfo(videoUrl, cancelRequested, extractorPriority(context.priority));
    },
    cancelRequested,
    [&](const ExtractorError& error, int retryNumber) {
      logging::warn(
        "Resolution stage: item={} priority={} candidate={}/{} transient_failure='{}' retry={}/{}",
        context.itemId,
        priorityName(context.priority),
        context.candidateIndex + 1,
        context.candidateCount,
        error.message,
        retryNumber,
        config::getConfig().bot().playbackRetryAttempts);
    });
}

std::expected<PreparedTrack, ExtractorError> resolvePreparedTrack(
  const TrackResolutionRequest& request,
  TrackResolutionPriority priority,
  const ExtractorCancelPredicate& cancelRequested)
{
  using Clock = std::chrono::steady_clock;

  // One yt-dlp process resolves search + media; the wider candidate list is only
  // needed when this candidate turns out to be unplayable.
  if (isSearchQuery(request.query))
  {
    const auto directStartedAt = Clock::now();
    logging::info(
      "Resolution stage: item={} priority={} direct_search_started",
      request.itemId,
      priorityName(priority));
    auto info = retryResolverOperation(
      [&] {
        return resolveSearchQueryDirect(request.query, cancelRequested, extractorPriority(priority));
      },
      cancelRequested,
      [&](const ExtractorError& error, int retryNumber) {
        logging::warn(
          "Resolution stage: item={} priority={} direct_search_transient_failure='{}' retry={}/{}",
          request.itemId,
          priorityName(priority),
          error.message,
          retryNumber,
          config::getConfig().bot().playbackRetryAttempts);
      });
    if (info)
    {
      const auto resolvedAt = Clock::now();
      const auto mediaExpiry = parseMediaExpiry(info->stream.url);
      logging::info(
        "Resolution stage: item={} priority={} direct_search_completed duration_ms={} live={} "
        "explicit_expiry={}",
        request.itemId,
        priorityName(priority),
        std::chrono::duration_cast<std::chrono::milliseconds>(resolvedAt - directStartedAt).count(),
        info->isLive,
        mediaExpiry.has_value());
      std::vector<std::string> candidates{info->webpageUrl};
      return PreparedTrack{
        .itemId = request.itemId,
        .resolutionEpoch = 0,
        .candidates = std::move(candidates),
        .selectedCandidateIndex = 0,
        .info = std::move(*info),
        .resolvedAt = resolvedAt,
        .mediaExpiresAt = mediaExpiry,
        .searchDuration = Clock::duration::zero(),
        .resolveDuration = resolvedAt - directStartedAt,
        .source = PreparedTrackSource::Foreground,
      };
    }
    if (
      info.error().category == ExtractorErrorCategory::Cancelled
      || isCancelRequested(cancelRequested))
    {
      // A transient failure that races cancellation must still be reported as
      // cancelled, otherwise the caller announces a playback error for a
      // request the user already withdrew.
      return std::unexpected(
        info.error().category == ExtractorErrorCategory::Cancelled ? info.error()
                                                                   : cancelledError());
    }
    if (isTerminalSearchFallbackError(info.error().category))
    {
      logging::warn(
        "Resolution stage: item={} priority={} direct_search_terminal_failure='{}'",
        request.itemId,
        priorityName(priority),
        info.error().message);
      return std::unexpected(info.error());
    }
    logging::warn(
      "Resolution stage: item={} priority={} direct_search_failed='{}'; falling back to candidate "
      "search",
      request.itemId,
      priorityName(priority),
      info.error().message);
  }

  const auto searchStartedAt = Clock::now();
  logging::info(
    "Resolution stage: item={} priority={} search_started", request.itemId, priorityName(priority));
  auto candidates = retryResolverOperation(
    [&] {
      return searchCandidateUrls(request.query, cancelRequested, 10, extractorPriority(priority));
    },
    cancelRequested,
    [&](const ExtractorError& error, int retryNumber) {
      logging::warn(
        "Resolution stage: item={} priority={} search_transient_failure='{}' retry={}/{}",
        request.itemId,
        priorityName(priority),
        error.message,
        retryNumber,
        config::getConfig().bot().playbackRetryAttempts);
    });
  const auto searchCompletedAt = Clock::now();
  if (!candidates)
  {
    logging::warn(
      "Resolution stage: item={} priority={} search_failed='{}' duration_ms={}",
      request.itemId,
      priorityName(priority),
      candidates.error().message,
      std::chrono::duration_cast<std::chrono::milliseconds>(searchCompletedAt - searchStartedAt)
        .count());
    return std::unexpected(candidates.error());
  }
  logging::info(
    "Resolution stage: item={} priority={} search_completed duration_ms={} candidates={}",
    request.itemId,
    priorityName(priority),
    std::chrono::duration_cast<std::chrono::milliseconds>(searchCompletedAt - searchStartedAt)
      .count(),
    candidates->size());

  if (candidates->empty())
  {
    return std::unexpected(
      ExtractorError{
        .category = ExtractorErrorCategory::NoPlayableStream,
        .message = "Search returned no playable candidates",
      });
  }

  const auto mediaResolutionStartedAt = Clock::now();
  std::optional<ExtractorError> lastError;
  for (size_t candidateIndex = 0; candidateIndex < candidates->size(); ++candidateIndex)
  {
    if (isCancelRequested(cancelRequested))
    {
      return std::unexpected(cancelledError());
    }
    auto info = resolveCandidateWithRetry(
      (*candidates)[candidateIndex],
      CandidateResolutionContext{
        .itemId = request.itemId,
        .candidateIndex = candidateIndex,
        .candidateCount = candidates->size(),
        .priority = priority,
      },
      cancelRequested);
    if (!info)
    {
      lastError = info.error();
      if (
        info.error().category == ExtractorErrorCategory::Cancelled
        || isCancelRequested(cancelRequested))
      {
        logging::info(
          "Resolution stage: item={} priority={} media_cancelled duration_ms={} candidate={}/{}",
          request.itemId,
          priorityName(priority),
          std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - mediaResolutionStartedAt)
            .count(),
          candidateIndex + 1,
          candidates->size());
        return std::unexpected(
          info.error().category == ExtractorErrorCategory::Cancelled ? info.error()
                                                                     : cancelledError());
      }
      if (isTerminalSearchFallbackError(info.error().category))
      {
        logging::warn(
          "Resolution stage: item={} priority={} candidate={}/{} terminal_failure='{}'",
          request.itemId,
          priorityName(priority),
          candidateIndex + 1,
          candidates->size(),
          info.error().message);
        return std::unexpected(info.error());
      }
      logging::warn(
        "Resolution stage: item={} priority={} candidate={}/{} failed='{}'",
        request.itemId,
        priorityName(priority),
        candidateIndex + 1,
        candidates->size(),
        info.error().message);
      continue;
    }

    const auto resolvedAt = Clock::now();
    const auto mediaExpiry = parseMediaExpiry(info->stream.url);
    logging::info(
      "Resolution stage: item={} priority={} media_completed duration_ms={} candidate={}/{} "
      "live={} explicit_expiry={}",
      request.itemId,
      priorityName(priority),
      std::chrono::duration_cast<std::chrono::milliseconds>(resolvedAt - mediaResolutionStartedAt)
        .count(),
      candidateIndex + 1,
      candidates->size(),
      info->isLive,
      mediaExpiry.has_value());
    return PreparedTrack{
      .itemId = request.itemId,
      .resolutionEpoch = 0,
      .candidates = std::move(*candidates),
      .selectedCandidateIndex = candidateIndex,
      .info = std::move(*info),
      .resolvedAt = resolvedAt,
      .mediaExpiresAt = mediaExpiry,
      .searchDuration = searchCompletedAt - searchStartedAt,
      .resolveDuration = resolvedAt - mediaResolutionStartedAt,
      .source = PreparedTrackSource::Foreground,
    };
  }

  if (lastError)
  {
    return std::unexpected(std::move(*lastError));
  }
  return std::unexpected(
    ExtractorError{
      .category = ExtractorErrorCategory::NoPlayableStream,
      .message = "No playable candidate could be resolved",
    });
}
