#pragma once

#include "core/cancel_predicate.h"
#include "audio/media_stream_input.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct ExtractedInfo
{
  MediaStreamInput stream;
  std::string title;
  std::string webpageUrl;
  bool isLive{false};
};

struct PlaylistInfo
{
  std::string playlistTitle;
  std::vector<std::string> videoUrls;
  bool partial{false};
};

// Part of an Authentication error message when YouTube asks for a bot check (captcha,
// "confirm you're not a bot") rather than a plain sign-in.
inline constexpr std::string_view BOT_VERIFICATION_REQUIRED = "bot verification required";

enum class ExtractorErrorCategory : std::uint8_t
{
  Cancelled,
  Network,
  RateLimited,
  Authentication,
  Unavailable,
  InvalidInput,
  NoPlayableStream,
  Internal
};

struct ExtractorError
{
  ExtractorErrorCategory category{ExtractorErrorCategory::Internal};
  std::string message;

  [[nodiscard]] bool retryable() const noexcept
  {
    return category == ExtractorErrorCategory::Network
           || category == ExtractorErrorCategory::RateLimited;
  }

  // Trying the next search candidate cannot fix these.
  [[nodiscard]] bool terminal() const noexcept
  {
    return category == ExtractorErrorCategory::Cancelled
           || category == ExtractorErrorCategory::RateLimited
           || category == ExtractorErrorCategory::Authentication
           || category == ExtractorErrorCategory::InvalidInput;
  }
};

using ExtractorCancelPredicate = CancelPredicate;

enum class ExtractorRequestPriority : std::uint8_t
{
  Playback,
  Command,
  Speculative,
};

[[nodiscard]] std::expected<void, ExtractorError> validateResolverRuntime();

// True when the query must go through YouTube search instead of a direct video URL.
[[nodiscard]] bool isSearchQuery(std::string_view query);

// Extracts and percent-decodes query parameter `name` from `input`, ignoring `#` fragments.
[[nodiscard]] std::optional<std::string>
  extractUrlQueryParameter(std::string_view input, std::string_view name);

// Resolves a text query straight to a playable stream in a single yt-dlp invocation,
// skipping the separate candidate-search pass.
[[nodiscard]] std::expected<ExtractedInfo, ExtractorError> resolveSearchQueryDirect(
  std::string_view query,
  const ExtractorCancelPredicate& cancelRequested,
  ExtractorRequestPriority priority = ExtractorRequestPriority::Playback);

[[nodiscard]] std::expected<ExtractedInfo, ExtractorError> extractStreamInfo(
  std::string_view videoUrl,
  const ExtractorCancelPredicate& cancelRequested,
  ExtractorRequestPriority priority = ExtractorRequestPriority::Playback);

// @note Values of @p maxResults above 25 are silently clamped to 25.
[[nodiscard]] std::expected<std::vector<std::string>, ExtractorError> searchCandidateUrls(
  std::string_view query,
  const ExtractorCancelPredicate& cancelRequested,
  size_t maxResults = 10,
  ExtractorRequestPriority priority = ExtractorRequestPriority::Playback);

[[nodiscard]] std::expected<std::optional<PlaylistInfo>, ExtractorError>
  extractPlaylistInfo(std::string_view query, const ExtractorCancelPredicate& cancelRequested);
