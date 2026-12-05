#include "resolver/prepared_candidate_runner.h"

#include "core/cancel_predicate.h"

#include <algorithm>
#include <utility>

namespace {

[[nodiscard]] std::optional<PreparedCandidateRunResult> attempt(
  const ExtractedInfo& info,
  size_t candidateIndex,
  bool freshlyResolved,
  std::vector<std::string>& candidates,
  const CandidatePlaybackFunction& playCandidate)
{
  auto outcome = playCandidate(info);
  if (!outcome)
  {
    return std::nullopt;
  }
  return PreparedCandidateRunResult{
    .outcome = *outcome,
    .playedInfo = info,
    .candidateIndex = candidateIndex,
    .freshlyResolved = freshlyResolved,
    .candidates = std::move(candidates),
  };
}

[[nodiscard]] std::optional<CandidatePlaybackOutcome>
  outcomeForResolutionFailure(ExtractorErrorCategory category) noexcept
{
  switch (category)
  {
    case ExtractorErrorCategory::Cancelled:
      return CandidatePlaybackOutcome::Stopped;
    case ExtractorErrorCategory::RateLimited:
    case ExtractorErrorCategory::Authentication:
    case ExtractorErrorCategory::InvalidInput:
      return CandidatePlaybackOutcome::Failed;
    case ExtractorErrorCategory::Network:
    case ExtractorErrorCategory::Unavailable:
    case ExtractorErrorCategory::NoPlayableStream:
    case ExtractorErrorCategory::Internal:
      return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

PreparedCandidateRunResult runPreparedCandidates(
  PreparedTrack prepared,
  const CandidateResolveFunction& resolveCandidate,
  const CandidatePlaybackFunction& playCandidate,
  const ExtractorCancelPredicate& cancelRequested,
  const std::function<void()>& invalidatePrepared,
  const CandidateExpansionFunction& expandCandidates)
{
  if (
    prepared.candidates.empty() || prepared.selectedCandidateIndex >= prepared.candidates.size()
    || !resolveCandidate || !playCandidate)
  {
    return {};
  }

  auto emptyResult = [](CandidatePlaybackOutcome outcome) {
    return PreparedCandidateRunResult{
      .outcome = outcome,
      .playedInfo = std::nullopt,
      .candidateIndex = 0,
      .freshlyResolved = false,
      .candidates = {},
    };
  };
  auto stopped = [&] { return emptyResult(CandidatePlaybackOutcome::Stopped); };
  if (isCancelRequested(cancelRequested))
  {
    return stopped();
  }

  const size_t selected = prepared.selectedCandidateIndex;
  if (auto result = attempt(prepared.info, selected, false, prepared.candidates, playCandidate))
  {
    return std::move(*result);
  }
  if (isCancelRequested(cancelRequested))
  {
    return stopped();
  }

  if (invalidatePrepared)
  {
    invalidatePrepared();
  }
  auto refreshed =
    resolveCandidate(prepared.candidates[selected], selected, prepared.candidates.size());
  if (!refreshed)
  {
    if (isCancelRequested(cancelRequested))
    {
      return stopped();
    }
    if (auto failureOutcome = outcomeForResolutionFailure(refreshed.error().category))
    {
      return emptyResult(*failureOutcome);
    }
  }
  else
  {
    if (isCancelRequested(cancelRequested))
    {
      return stopped();
    }
    if (auto result = attempt(*refreshed, selected, true, prepared.candidates, playCandidate))
    {
      return std::move(*result);
    }
  }

  bool expansionAttempted = false;
  for (size_t candidateIndex = selected + 1; !isCancelRequested(cancelRequested); ++candidateIndex)
  {
    if (candidateIndex >= prepared.candidates.size())
    {
      if (expansionAttempted || !expandCandidates)
      {
        break;
      }
      expansionAttempted = true;
      for (auto& url : expandCandidates())
      {
        if (std::ranges::find(prepared.candidates, url) == prepared.candidates.end())
        {
          prepared.candidates.push_back(std::move(url));
        }
      }
      if (isCancelRequested(cancelRequested))
      {
        return stopped();
      }
      if (candidateIndex >= prepared.candidates.size())
      {
        break;
      }
    }

    auto resolved = resolveCandidate(
      prepared.candidates[candidateIndex], candidateIndex, prepared.candidates.size());
    if (!resolved)
    {
      if (isCancelRequested(cancelRequested))
      {
        return stopped();
      }
      if (auto failureOutcome = outcomeForResolutionFailure(resolved.error().category))
      {
        return emptyResult(*failureOutcome);
      }
      continue;
    }
    if (isCancelRequested(cancelRequested))
    {
      return stopped();
    }
    if (auto result = attempt(*resolved, candidateIndex, true, prepared.candidates, playCandidate))
    {
      return std::move(*result);
    }
  }

  return emptyResult(
    isCancelRequested(cancelRequested) ? CandidatePlaybackOutcome::Stopped
                                       : CandidatePlaybackOutcome::Failed);
}
