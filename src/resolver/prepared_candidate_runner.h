#pragma once

#include "resolver/track_resolution_coordinator.h"

#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <vector>

enum class CandidatePlaybackOutcome : std::uint8_t
{
  Completed,
  Stopped,
  Failed,
};

struct PreparedCandidateRunResult
{
  CandidatePlaybackOutcome outcome{CandidatePlaybackOutcome::Failed};
  std::optional<ExtractedInfo> playedInfo;
  size_t candidateIndex{};
  bool freshlyResolved{false};
  std::vector<std::string> candidates;
};

using CandidateResolveFunction = std::function<std::expected<ExtractedInfo, ExtractorError>(
  std::string_view videoUrl, size_t candidateIndex, size_t candidateCount)>;
using CandidatePlaybackFunction =
  std::function<std::optional<CandidatePlaybackOutcome>(const ExtractedInfo&)>;
// Invoked at most once, only after every known candidate has failed.
using CandidateExpansionFunction = std::function<std::vector<std::string>()>;

[[nodiscard]] PreparedCandidateRunResult runPreparedCandidates(
  PreparedTrack prepared,
  const CandidateResolveFunction& resolveCandidate,
  const CandidatePlaybackFunction& playCandidate,
  const ExtractorCancelPredicate& cancelRequested,
  const std::function<void()>& invalidatePrepared,
  const CandidateExpansionFunction& expandCandidates = {});
