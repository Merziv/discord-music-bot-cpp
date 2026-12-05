#include "resolver/prepared_candidate_runner.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>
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

[[nodiscard]] ExtractedInfo info(std::string title)
{
  return ExtractedInfo{
    .stream =
      MediaStreamInput{
        .url = "https://media.example/" + title,
        .httpHeaders = {},
        .formatId = "251",
        .protocol = "https",
      },
    .title = std::move(title),
    .webpageUrl = "https://www.youtube.com/watch?v=AAAAAAAAAAA",
    .isLive = false,
  };
}

[[nodiscard]] PreparedTrack prepared()
{
  return PreparedTrack{
    .itemId = 1,
    .resolutionEpoch = 0,
    .candidates = {"candidate-0", "candidate-1"},
    .selectedCandidateIndex = 0,
    .info = info("prepared"),
    .resolvedAt = std::chrono::steady_clock::now(),
    .mediaExpiresAt = std::nullopt,
  };
}

void testPreparedFailureRefreshesSameCandidateBeforeRemainingCandidates()
{
  std::vector<size_t> resolvedIndexes;
  std::vector<std::string> playedTitles;
  size_t invalidations = 0;
  auto result = runPreparedCandidates(
    prepared(),
    [&](std::string_view, size_t candidateIndex, size_t) {
      resolvedIndexes.push_back(candidateIndex);
      return std::expected<ExtractedInfo, ExtractorError>(
        info(candidateIndex == 0 ? "refreshed" : "remaining"));
    },
    [&](const ExtractedInfo& candidate) -> std::optional<CandidatePlaybackOutcome> {
      playedTitles.push_back(candidate.title);
      if (candidate.title == "remaining")
      {
        return CandidatePlaybackOutcome::Completed;
      }
      return std::nullopt;
    },
    [] { return false; },
    [&] { ++invalidations; });

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Completed);
  REQUIRE(result.playedInfo && result.playedInfo->title == "remaining");
  REQUIRE(result.candidateIndex == 1);
  REQUIRE(result.freshlyResolved);
  REQUIRE(invalidations == 1);
  REQUIRE((resolvedIndexes == std::vector<size_t>{0, 1}));
  REQUIRE((playedTitles == std::vector<std::string>{"prepared", "refreshed", "remaining"}));
}

void testZeroAudioRefreshCanRecoverSameCandidate()
{
  size_t resolverCalls = 0;
  size_t playbackCalls = 0;
  auto result = runPreparedCandidates(
    prepared(),
    [&](std::string_view, size_t candidateIndex, size_t) {
      ++resolverCalls;
      REQUIRE(candidateIndex == 0);
      return std::expected<ExtractedInfo, ExtractorError>(info("fresh-success"));
    },
    [&](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> {
      ++playbackCalls;
      return playbackCalls == 1 ? std::nullopt : std::optional(CandidatePlaybackOutcome::Completed);
    },
    [] { return false; },
    [] {});

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Completed);
  REQUIRE(result.candidateIndex == 0);
  REQUIRE(result.freshlyResolved);
  REQUIRE(resolverCalls == 1);
  REQUIRE(playbackCalls == 2);
}

void testFailedSameCandidateResolutionContinuesWithRemainingCandidate()
{
  std::vector<size_t> resolvedIndexes;
  auto result = runPreparedCandidates(
    prepared(),
    [&](std::string_view, size_t candidateIndex, size_t) {
      resolvedIndexes.push_back(candidateIndex);
      if (candidateIndex == 0)
      {
        return std::expected<ExtractedInfo, ExtractorError>(std::unexpected(
          ExtractorError{
            .category = ExtractorErrorCategory::Network,
            .message = "fixture failure",
          }));
      }
      return std::expected<ExtractedInfo, ExtractorError>(info("remaining-success"));
    },
    [](const ExtractedInfo& candidate) -> std::optional<CandidatePlaybackOutcome> {
      return candidate.title == "remaining-success"
               ? std::optional(CandidatePlaybackOutcome::Completed)
               : std::nullopt;
    },
    [] { return false; },
    [] {});

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Completed);
  REQUIRE(result.playedInfo && result.playedInfo->title == "remaining-success");
  REQUIRE((resolvedIndexes == std::vector<size_t>{0, 1}));
}

void testCancellationAfterPreparedFailureDoesNotResolve()
{
  bool cancelled = false;
  size_t resolverCalls = 0;
  size_t playbackCalls = 0;
  auto result = runPreparedCandidates(
    prepared(),
    [&](std::string_view, size_t, size_t) {
      ++resolverCalls;
      return std::expected<ExtractedInfo, ExtractorError>(info("unexpected"));
    },
    [&](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> {
      ++playbackCalls;
      cancelled = true;
      return std::nullopt;
    },
    [&] { return cancelled; },
    [] {});

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Stopped);
  REQUIRE(!result.playedInfo);
  REQUIRE(playbackCalls == 1);
  REQUIRE(resolverCalls == 0);
}

void testPreCancelledBeforeFirstAttemptDoesNotPlay()
{
  size_t resolverCalls = 0;
  size_t playbackCalls = 0;
  auto result = runPreparedCandidates(
    prepared(),
    [&](std::string_view, size_t, size_t) {
      ++resolverCalls;
      return std::expected<ExtractedInfo, ExtractorError>(info("unexpected"));
    },
    [&](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> {
      ++playbackCalls;
      return std::nullopt;
    },
    [] { return true; },
    [] {});

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Stopped);
  REQUIRE(!result.playedInfo);
  REQUIRE(resolverCalls == 0);
  REQUIRE(playbackCalls == 0);
}

void testStoppedPlaybackDoesNotRetryCandidate()
{
  size_t resolverCalls = 0;
  size_t playbackCalls = 0;
  auto result = runPreparedCandidates(
    prepared(),
    [&](std::string_view, size_t, size_t) {
      ++resolverCalls;
      return std::expected<ExtractedInfo, ExtractorError>(info("unexpected"));
    },
    [&](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> {
      ++playbackCalls;
      return CandidatePlaybackOutcome::Stopped;
    },
    [] { return false; },
    [] {});

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Stopped);
  REQUIRE(result.playedInfo.has_value());
  REQUIRE(resolverCalls == 0);
  REQUIRE(playbackCalls == 1);
}

void testCancellationDuringRefreshDoesNotPlayResolvedMedia()
{
  bool cancelled = false;
  size_t resolverCalls = 0;
  size_t playbackCalls = 0;
  auto result = runPreparedCandidates(
    prepared(),
    [&](std::string_view, size_t, size_t) {
      ++resolverCalls;
      cancelled = true;
      return std::expected<ExtractedInfo, ExtractorError>(info("resolved-after-cancel"));
    },
    [&](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> {
      ++playbackCalls;
      return std::nullopt;
    },
    [&] { return cancelled; },
    [] {});

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Stopped);
  REQUIRE(!result.playedInfo);
  REQUIRE(resolverCalls == 1);
  REQUIRE(playbackCalls == 1);
}

void testExpansionReturnsExpandedCandidatesForRepeat()
{
  PreparedTrack initial{
    .itemId = 1,
    .resolutionEpoch = 0,
    .candidates = {"candidate-0"},
    .selectedCandidateIndex = 0,
    .info = info("prepared"),
    .resolvedAt = std::chrono::steady_clock::now(),
    .mediaExpiresAt = std::nullopt,
  };

  auto result = runPreparedCandidates(
    initial,
    [&](std::string_view videoUrl, size_t, size_t) {
      return std::expected<ExtractedInfo, ExtractorError>(info(std::string(videoUrl)));
    },
    [&](const ExtractedInfo& candidate) -> std::optional<CandidatePlaybackOutcome> {
      return candidate.title == "candidate-1"
               ? std::optional(CandidatePlaybackOutcome::Completed)
               : std::nullopt;
    },
    [] { return false; },
    [] {},
    [] { return std::vector<std::string>{"candidate-0", "candidate-1", "candidate-2"}; });

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Completed);
  REQUIRE(result.candidateIndex == 1);
  REQUIRE(result.freshlyResolved);
  REQUIRE(result.playedInfo && result.playedInfo->title == "candidate-1");
  REQUIRE((result.candidates == std::vector<std::string>{"candidate-0", "candidate-1", "candidate-2"}));

  PreparedTrack repeated{
    .itemId = 2,
    .resolutionEpoch = 0,
    .candidates = result.candidates,
    .selectedCandidateIndex = result.candidateIndex,
    .info = *result.playedInfo,
    .resolvedAt = std::chrono::steady_clock::now(),
    .mediaExpiresAt = std::nullopt,
  };
  size_t repeatResolverCalls = 0;
  std::vector<std::string> repeatPlayedTitles;
  auto repeatResult = runPreparedCandidates(
    repeated,
    [&](std::string_view, size_t, size_t) {
      ++repeatResolverCalls;
      return std::expected<ExtractedInfo, ExtractorError>(info("unexpected"));
    },
    [&](const ExtractedInfo& candidate) -> std::optional<CandidatePlaybackOutcome> {
      repeatPlayedTitles.push_back(candidate.title);
      return CandidatePlaybackOutcome::Completed;
    },
    [] { return false; },
    [] {},
    []() -> std::vector<std::string> {
      REQUIRE(false);
      return {};
    });

  REQUIRE(repeatResult.outcome == CandidatePlaybackOutcome::Completed);
  REQUIRE(repeatResult.candidateIndex == 1);
  REQUIRE(!repeatResult.freshlyResolved);
  REQUIRE(repeatResolverCalls == 0);
  REQUIRE((repeatPlayedTitles == std::vector<std::string>{"candidate-1"}));
  REQUIRE(
    (repeatResult.candidates == std::vector<std::string>{"candidate-0", "candidate-1", "candidate-2"}));
}

void testCancellationDuringExpansionDoesNotResolveExpandedCandidate()
{
  PreparedTrack initial{
    .itemId = 1,
    .resolutionEpoch = 0,
    .candidates = {"candidate-0"},
    .selectedCandidateIndex = 0,
    .info = info("prepared"),
    .resolvedAt = std::chrono::steady_clock::now(),
    .mediaExpiresAt = std::nullopt,
  };

  bool cancelled = false;
  size_t resolverCalls = 0;
  auto result = runPreparedCandidates(
    initial,
    [&](std::string_view, size_t, size_t) {
      ++resolverCalls;
      return std::expected<ExtractedInfo, ExtractorError>(std::unexpected(
        ExtractorError{
          .category = ExtractorErrorCategory::Network,
          .message = "fixture failure",
        }));
    },
    [&](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> { return std::nullopt; },
    [&] { return cancelled; },
    [] {},
    [&] {
      cancelled = true;
      return std::vector<std::string>{"candidate-0", "candidate-1"};
    });

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Stopped);
  REQUIRE(!result.playedInfo);
  REQUIRE(resolverCalls == 1);
}

void testTerminalRefreshErrorStopsWithoutExpandingOrTryingNextCandidate()
{
  for (const auto category : {
         ExtractorErrorCategory::RateLimited,
         ExtractorErrorCategory::Authentication,
         ExtractorErrorCategory::InvalidInput,
       })
  {
    std::vector<size_t> resolvedIndexes;
    size_t expandCalls = 0;
    auto result = runPreparedCandidates(
      prepared(),
      [&](std::string_view, size_t candidateIndex, size_t) {
        resolvedIndexes.push_back(candidateIndex);
        return std::expected<ExtractedInfo, ExtractorError>(std::unexpected(
          ExtractorError{
            .category = category,
            .message = "terminal refresh error",
          }));
      },
      [](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> { return std::nullopt; },
      [] { return false; },
      [] {},
      [&] {
        ++expandCalls;
        return std::vector<std::string>{"candidate-2"};
      });

    REQUIRE(result.outcome == CandidatePlaybackOutcome::Failed);
    REQUIRE(!result.playedInfo);
    REQUIRE((resolvedIndexes == std::vector<size_t>{0}));
    REQUIRE(expandCalls == 0);
  }
}

void testCancelledRefreshErrorReturnsStoppedWithoutTryingNextCandidate()
{
  std::vector<size_t> resolvedIndexes;
  size_t expandCalls = 0;
  auto result = runPreparedCandidates(
    prepared(),
    [&](std::string_view, size_t candidateIndex, size_t) {
      resolvedIndexes.push_back(candidateIndex);
      return std::expected<ExtractedInfo, ExtractorError>(std::unexpected(
        ExtractorError{
          .category = ExtractorErrorCategory::Cancelled,
          .message = "cancelled during refresh",
        }));
    },
    [](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> { return std::nullopt; },
    [] { return false; },
    [] {},
    [&] {
      ++expandCalls;
      return std::vector<std::string>{"candidate-2"};
    });

  REQUIRE(result.outcome == CandidatePlaybackOutcome::Stopped);
  REQUIRE(!result.playedInfo);
  REQUIRE((resolvedIndexes == std::vector<size_t>{0}));
  REQUIRE(expandCalls == 0);
}

void testTerminalCandidateLoopErrorStopsWithoutTryingLaterCandidates()
{
  for (const auto category : {
         ExtractorErrorCategory::RateLimited,
         ExtractorErrorCategory::Authentication,
         ExtractorErrorCategory::InvalidInput,
       })
  {
    PreparedTrack threeCandidates{
      .itemId = 1,
      .resolutionEpoch = 0,
      .candidates = {"candidate-0", "candidate-1", "candidate-2"},
      .selectedCandidateIndex = 0,
      .info = info("prepared"),
      .resolvedAt = std::chrono::steady_clock::now(),
      .mediaExpiresAt = std::nullopt,
    };

    std::vector<size_t> resolvedIndexes;
    size_t expandCalls = 0;
    auto result = runPreparedCandidates(
      threeCandidates,
      [&](std::string_view, size_t candidateIndex, size_t) {
        resolvedIndexes.push_back(candidateIndex);
        if (candidateIndex == 0)
        {
          return std::expected<ExtractedInfo, ExtractorError>(std::unexpected(
            ExtractorError{
              .category = ExtractorErrorCategory::Network,
              .message = "transient refresh error",
            }));
        }
        return std::expected<ExtractedInfo, ExtractorError>(std::unexpected(
          ExtractorError{
            .category = category,
            .message = "terminal candidate error",
          }));
      },
      [](const ExtractedInfo&) -> std::optional<CandidatePlaybackOutcome> { return std::nullopt; },
      [] { return false; },
      [] {},
      [&] {
        ++expandCalls;
        return std::vector<std::string>{"candidate-3"};
      });

    REQUIRE(result.outcome == CandidatePlaybackOutcome::Failed);
    REQUIRE(!result.playedInfo);
    REQUIRE((resolvedIndexes == std::vector<size_t>{0, 1}));
    REQUIRE(expandCalls == 0);
  }
}

}  // namespace

int main()
{
  testPreparedFailureRefreshesSameCandidateBeforeRemainingCandidates();
  testZeroAudioRefreshCanRecoverSameCandidate();
  testFailedSameCandidateResolutionContinuesWithRemainingCandidate();
  testCancellationAfterPreparedFailureDoesNotResolve();
  testPreCancelledBeforeFirstAttemptDoesNotPlay();
  testStoppedPlaybackDoesNotRetryCandidate();
  testCancellationDuringRefreshDoesNotPlayResolvedMedia();
  testExpansionReturnsExpandedCandidatesForRepeat();
  testCancellationDuringExpansionDoesNotResolveExpandedCandidate();
  testTerminalRefreshErrorStopsWithoutExpandingOrTryingNextCandidate();
  testCancelledRefreshErrorReturnsStoppedWithoutTryingNextCandidate();
  testTerminalCandidateLoopErrorStopsWithoutTryingLaterCandidates();
  return 0;
}
