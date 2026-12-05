#pragma once

#include "core/cancel_predicate.h"

#include <chrono>
#include <cstddef>
#include <expected>
#include <string>
#include <utility>
#include <vector>

enum class ProcessTermination
{
  Exited,
  Cancelled,
  TimedOut,
  OutputLimitExceeded
};

struct ProcessRunRequest
{
  // Absolute path to the executable
  std::string executable;

  std::vector<std::string> arguments;
  std::vector<std::pair<std::string, std::string>> environmentOverrides;

  std::chrono::milliseconds timeout{std::chrono::seconds(30)};
  std::chrono::milliseconds terminateGracePeriod{std::chrono::milliseconds(750)};

  size_t maxStdoutBytes{64U * 1024U * 1024U};
  size_t maxStderrBytes{512U * 1024U};
  CancelPredicate cancelRequested;
};

struct ProcessRunResult
{
  ProcessTermination termination{ProcessTermination::Exited};
  int exitCode{-1};
  int signalNumber{0};
  std::string stdoutText;
  std::string stderrText;

  [[nodiscard]] bool succeeded() const noexcept
  {
    return termination == ProcessTermination::Exited && exitCode == 0;
  }
};

// Runs a child in a new process group, capturing stdout and stderr concurrently.
// Setup/spawn/wait failures are returned through std::unexpected. Child failures,
// cancellation, timeout and output-limit termination are represented in the result.
[[nodiscard]] std::expected<ProcessRunResult, std::string>
  runProcess(const ProcessRunRequest& request);
