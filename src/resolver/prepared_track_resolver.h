#pragma once

#include "resolver/track_resolution_coordinator.h"

#include <chrono>
#include <expected>
#include <optional>
#include <string_view>

struct CandidateResolutionContext
{
  uint64_t itemId{};
  size_t candidateIndex{};
  size_t candidateCount{};
  TrackResolutionPriority priority{TrackResolutionPriority::Foreground};
};

[[nodiscard]] std::optional<std::chrono::system_clock::time_point>
  parseMediaExpiry(std::string_view mediaUrl) noexcept;

[[nodiscard]] std::expected<ExtractedInfo, ExtractorError> resolveCandidateWithRetry(
  std::string_view videoUrl,
  const CandidateResolutionContext& context,
  const ExtractorCancelPredicate& cancelRequested);

[[nodiscard]] std::expected<PreparedTrack, ExtractorError> resolvePreparedTrack(
  const TrackResolutionRequest& request,
  TrackResolutionPriority priority,
  const ExtractorCancelPredicate& cancelRequested);
