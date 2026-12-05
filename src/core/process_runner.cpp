#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "core/process_runner.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <optional>
#include <poll.h>
#include <spawn.h>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace {

class FileDescriptor
{
  int _value{-1};

public:
  FileDescriptor() = default;
  explicit FileDescriptor(int value) noexcept : _value(value)
  {}

  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;

  FileDescriptor(FileDescriptor&& other) noexcept : _value(other.release())
  {}

  FileDescriptor& operator=(FileDescriptor&& other) noexcept
  {
    if (this != &other)
    {
      reset(other.release());
    }
    return *this;
  }

  ~FileDescriptor()
  {
    reset();
  }

  [[nodiscard]] int get() const noexcept
  {
    return _value;
  }

  [[nodiscard]] bool valid() const noexcept
  {
    return _value >= 0;
  }

  [[nodiscard]] int release() noexcept
  {
    const int value = _value;
    _value = -1;
    return value;
  }

  void reset(int value = -1) noexcept
  {
    if (_value >= 0)
    {
      (void)::close(_value);
    }
    _value = value;
  }
};

struct Pipe
{
  FileDescriptor readEnd;
  FileDescriptor writeEnd;
};

[[nodiscard]] std::expected<Pipe, std::string> makePipe()
{
  int fds[2] = {-1, -1};
  if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0)
  {
    return std::unexpected(std::format("pipe2 failed: {}", std::strerror(errno)));
  }

  // A non-blocking child write end would turn temporary pipe pressure into EAGAIN.
  const int flags = ::fcntl(fds[1], F_GETFL);
  if (flags < 0 || ::fcntl(fds[1], F_SETFL, flags & ~O_NONBLOCK) < 0)
  {
    const int error = errno;
    ::close(fds[0]);
    ::close(fds[1]);
    return std::unexpected(std::format("fcntl failed: {}", std::strerror(error)));
  }

  return Pipe{.readEnd = FileDescriptor(fds[0]), .writeEnd = FileDescriptor(fds[1])};
}

[[nodiscard]] bool containsNull(std::string_view value) noexcept
{
  return value.find('\0') != std::string_view::npos;
}

[[nodiscard]] std::expected<void, std::string> validateRequest(const ProcessRunRequest& request)
{
  if (request.executable.empty() || request.executable.front() != '/')
  {
    return std::unexpected("Process executable path must be absolute");
  }
  if (containsNull(request.executable))
  {
    return std::unexpected("Process executable path contains a NUL byte");
  }
  if (request.timeout <= std::chrono::milliseconds::zero())
  {
    return std::unexpected("Process timeout must be positive");
  }
  if (request.terminateGracePeriod < std::chrono::milliseconds::zero())
  {
    return std::unexpected("Process termination grace period cannot be negative");
  }
  if (request.maxStdoutBytes == 0 || request.maxStderrBytes == 0)
  {
    return std::unexpected("Process output limits must be positive");
  }

  for (const auto& argument : request.arguments)
  {
    if (containsNull(argument))
    {
      return std::unexpected("Process argument contains a NUL byte");
    }
  }

  for (const auto& [name, value] : request.environmentOverrides)
  {
    if (name.empty() || name.contains('=') || containsNull(name) || containsNull(value))
    {
      return std::unexpected("Invalid process environment override");
    }
  }

  return {};
}

[[nodiscard]] std::vector<std::string> buildEnvironment(
  const std::vector<std::pair<std::string, std::string>>& overrides)
{
  std::vector<std::string> environment;

  for (const auto& [name, value] : overrides)
  {
    const std::string prefix = name + '=';
    auto existing = std::ranges::find_if(
      environment, [&](const std::string& entry) { return entry.starts_with(prefix); });
    if (existing == environment.end())
    {
      environment.push_back(prefix + value);
    }
    else
    {
      *existing = prefix + value;
    }
  }
  return environment;
}

[[nodiscard]] std::expected<bool, std::string> drainPipe(
  FileDescriptor& descriptor,
  std::string& output,
  size_t limit,
  bool& limitExceeded,
  std::optional<size_t> maxBytesPerDrain = 256U * 1024U)
{
  std::array<char, 16384> buffer{};
  size_t drainedBytes = 0;
  while (descriptor.valid())
  {
    const ssize_t bytesRead = ::read(descriptor.get(), buffer.data(), buffer.size());
    if (bytesRead > 0)
    {
      const size_t count = static_cast<size_t>(bytesRead);
      const size_t remaining = output.size() < limit ? limit - output.size() : 0;
      const size_t appendCount = std::min(count, remaining);
      output.append(buffer.data(), appendCount);
      if (appendCount != count)
      {
        limitExceeded = true;
        return false;
      }
      drainedBytes += count;
      if (maxBytesPerDrain && drainedBytes >= *maxBytesPerDrain)
      {
        return false;
      }
      continue;
    }
    if (bytesRead == 0)
    {
      descriptor.reset();
      return true;
    }
    if (errno == EINTR)
    {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK)
    {
      return false;
    }
    const int readError = errno;
    descriptor.reset();
    return std::unexpected(std::format("read from child pipe failed: {}", std::strerror(readError)));
  }
  return true;
}

void signalProcessGroup(pid_t childPid, int signalNumber) noexcept
{
  if (childPid > 0 && ::kill(-childPid, signalNumber) < 0 && errno != ESRCH)
  {
    // The caller will still reap the group leader. There is no useful recovery here.
  }
}

}  // namespace

std::expected<ProcessRunResult, std::string> runProcess(const ProcessRunRequest& request)
{
  if (auto valid = validateRequest(request); !valid)
  {
    return std::unexpected(valid.error());
  }

  auto stdoutPipeResult = makePipe();
  if (!stdoutPipeResult)
  {
    return std::unexpected(stdoutPipeResult.error());
  }
  auto stderrPipeResult = makePipe();
  if (!stderrPipeResult)
  {
    return std::unexpected(stderrPipeResult.error());
  }
  Pipe stdoutPipe = std::move(*stdoutPipeResult);
  Pipe stderrPipe = std::move(*stderrPipeResult);

  posix_spawn_file_actions_t actions{};
  int setupResult = ::posix_spawn_file_actions_init(&actions);
  if (setupResult != 0)
  {
    return std::unexpected(
      std::format("posix_spawn_file_actions_init failed: {}", std::strerror(setupResult)));
  }
  struct ActionsGuard
  {
    posix_spawn_file_actions_t* actions;
    ~ActionsGuard()
    {
      ::posix_spawn_file_actions_destroy(actions);
    }
  } actionsGuard{&actions};

  auto addAction = [&](int result, std::string_view name) -> std::expected<void, std::string> {
    if (result != 0)
    {
      return std::unexpected(std::format("{} failed: {}", name, std::strerror(result)));
    }
    return {};
  };

  if (
    auto result = addAction(
      ::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0),
      "posix_spawn_file_actions_addopen");
    !result)
  {
    return std::unexpected(result.error());
  }
  for (const auto& [source, destination] :
       {std::pair{stdoutPipe.writeEnd.get(), STDOUT_FILENO},
        std::pair{stderrPipe.writeEnd.get(), STDERR_FILENO}})
  {
    if (
      auto result = addAction(
        ::posix_spawn_file_actions_adddup2(&actions, source, destination),
        "posix_spawn_file_actions_adddup2");
      !result)
    {
      return std::unexpected(result.error());
    }
  }
  if (
    auto result = addAction(
      ::posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1),
      "posix_spawn_file_actions_addclosefrom_np");
    !result)
  {
    return std::unexpected(result.error());
  }

  posix_spawnattr_t attributes{};
  setupResult = ::posix_spawnattr_init(&attributes);
  if (setupResult != 0)
  {
    return std::unexpected(
      std::format("posix_spawnattr_init failed: {}", std::strerror(setupResult)));
  }
  struct AttributesGuard
  {
    posix_spawnattr_t* attributes;
    ~AttributesGuard()
    {
      ::posix_spawnattr_destroy(attributes);
    }
  } attributesGuard{&attributes};

  sigset_t emptyMask{};
  sigset_t defaultSignals{};
  ::sigemptyset(&emptyMask);
  ::sigemptyset(&defaultSignals);
  ::sigaddset(&defaultSignals, SIGCHLD);
  ::sigaddset(&defaultSignals, SIGINT);
  ::sigaddset(&defaultSignals, SIGPIPE);
  ::sigaddset(&defaultSignals, SIGTERM);

  const short spawnFlags =
    static_cast<short>(POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
  for (const auto& [result, name] :
       {std::pair{::posix_spawnattr_setpgroup(&attributes, 0), "posix_spawnattr_setpgroup"},
        std::pair{
          ::posix_spawnattr_setsigdefault(&attributes, &defaultSignals),
          "posix_spawnattr_setsigdefault"},
        std::pair{
          ::posix_spawnattr_setsigmask(&attributes, &emptyMask), "posix_spawnattr_setsigmask"},
        std::pair{::posix_spawnattr_setflags(&attributes, spawnFlags), "posix_spawnattr_setflags"}})
  {
    if (result != 0)
    {
      return std::unexpected(std::format("{} failed: {}", name, std::strerror(result)));
    }
  }

  std::vector<std::string> arguments;
  arguments.reserve(request.arguments.size() + 1);
  arguments.push_back(request.executable);
  arguments.insert(arguments.end(), request.arguments.begin(), request.arguments.end());
  std::vector<char*> argumentPointers;
  argumentPointers.reserve(arguments.size() + 1);
  for (auto& argument : arguments)
  {
    argumentPointers.push_back(argument.data());
  }
  argumentPointers.push_back(nullptr);

  auto environment = buildEnvironment(request.environmentOverrides);
  std::vector<char*> environmentPointers;
  environmentPointers.reserve(environment.size() + 1);
  for (auto& entry : environment)
  {
    environmentPointers.push_back(entry.data());
  }
  environmentPointers.push_back(nullptr);

  pid_t childPid = -1;
  const int spawnResult = ::posix_spawn(
    &childPid,
    request.executable.c_str(),
    &actions,
    &attributes,
    argumentPointers.data(),
    environmentPointers.data());
  if (spawnResult != 0)
  {
    return std::unexpected(
      std::format("Failed to start '{}': {}", request.executable, std::strerror(spawnResult)));
  }

  stdoutPipe.writeEnd.reset();
  stderrPipe.writeEnd.reset();

  ProcessRunResult result;
  const auto startedAt = std::chrono::steady_clock::now();
  const auto timeoutAt = startedAt + request.timeout;
  std::optional<std::chrono::steady_clock::time_point> terminateAt;
  std::optional<std::chrono::steady_clock::time_point> lingeringGroupKillAt;
  bool sentKill = false;
  bool childReaped = false;
  bool waitpidFailed = false;
  bool stdoutLimitExceeded = false;
  bool stderrLimitExceeded = false;
  int childStatus = 0;
  std::optional<std::string> fatalError;

  auto pipesClosed = [&] {
    return !stdoutPipe.readEnd.valid() && !stderrPipe.readEnd.valid();
  };

  auto beginTermination = [&](ProcessTermination termination) {
    if (!terminateAt)
    {
      result.termination = termination;
      if (!(childReaped && pipesClosed()))
      {
        signalProcessGroup(childPid, SIGTERM);
      }
      terminateAt = std::chrono::steady_clock::now() + request.terminateGracePeriod;
    }
  };

  auto drainPipes = [&](std::optional<size_t> maxBytesPerDrain) {
    auto stdoutDrain = drainPipe(
      stdoutPipe.readEnd,
      result.stdoutText,
      request.maxStdoutBytes,
      stdoutLimitExceeded,
      maxBytesPerDrain);
    auto stderrDrain = drainPipe(
      stderrPipe.readEnd,
      result.stderrText,
      request.maxStderrBytes,
      stderrLimitExceeded,
      maxBytesPerDrain);
    if (!stdoutDrain)
    {
      stdoutPipe.readEnd.reset();
      if (!fatalError)
      {
        fatalError = stdoutDrain.error();
      }
      beginTermination(ProcessTermination::OutputLimitExceeded);
    }
    if (!stderrDrain)
    {
      stderrPipe.readEnd.reset();
      if (!fatalError)
      {
        fatalError = stderrDrain.error();
      }
      beginTermination(ProcessTermination::OutputLimitExceeded);
    }
    if (stdoutLimitExceeded || stderrLimitExceeded)
    {
      stdoutPipe.readEnd.reset();
      stderrPipe.readEnd.reset();
      beginTermination(ProcessTermination::OutputLimitExceeded);
    }
  };

  while (true)
  {
    const auto now = std::chrono::steady_clock::now();
    if (!terminateAt && isCancelRequested(request.cancelRequested))
    {
      beginTermination(ProcessTermination::Cancelled);
    }
    else if (!terminateAt && now >= timeoutAt)
    {
      beginTermination(ProcessTermination::TimedOut);
    }

    drainPipes(256U * 1024U);

    if (!childReaped && !waitpidFailed)
    {
      const pid_t waitResult = ::waitpid(childPid, &childStatus, WNOHANG);
      if (waitResult == childPid)
      {
        childReaped = true;
        if (!terminateAt)
        {
          result.termination = ProcessTermination::Exited;
        }
        // Drain any remaining buffered output without the per-pass cap before evaluating EOF.
        drainPipes(std::nullopt);
      }
      else if (waitResult < 0 && errno != EINTR)
      {
        const int waitError = errno;
        if (!fatalError)
        {
          fatalError = std::format("waitpid failed: {}", std::strerror(waitError));
        }
        signalProcessGroup(childPid, SIGKILL);
        while (true)
        {
          const pid_t blockingWait = ::waitpid(childPid, &childStatus, 0);
          if (blockingWait == childPid)
          {
            childReaped = true;
            break;
          }
          if (blockingWait < 0 && errno == EINTR)
          {
            continue;
          }
          if (blockingWait < 0 && errno == ECHILD)
          {
            // The process is no longer waitable, so it cannot remain our zombie.
            childReaped = true;
            break;
          }
          waitpidFailed = true;
          fatalError = std::format(
            "waitpid failed and blocking reap also failed: {}",
            blockingWait < 0 ? std::strerror(errno) : "unexpected status");
          break;
        }
        stdoutPipe.readEnd.reset();
        stderrPipe.readEnd.reset();
        break;
      }
    }

    if (childReaped && pipesClosed())
    {
      break;
    }

    if (terminateAt && !sentKill && std::chrono::steady_clock::now() >= *terminateAt)
    {
      signalProcessGroup(childPid, SIGKILL);
      sentKill = true;
    }

    if (childReaped && !pipesClosed() && !lingeringGroupKillAt)
    {
      // A descendant inherited a capture descriptor. Do not let it outlive the request.
      signalProcessGroup(childPid, SIGTERM);
      lingeringGroupKillAt = std::chrono::steady_clock::now() + request.terminateGracePeriod;
    }
    if (
      !pipesClosed() && lingeringGroupKillAt
      && std::chrono::steady_clock::now() >= *lingeringGroupKillAt)
    {
      drainPipes(std::nullopt);
      if (childReaped && pipesClosed())
      {
        break;
      }
      signalProcessGroup(childPid, SIGKILL);
      stdoutPipe.readEnd.reset();
      stderrPipe.readEnd.reset();
      if (!fatalError)
      {
        fatalError = "Child process group kept output pipes open after exit";
      }
      break;
    }

    std::array<pollfd, 2> pollDescriptors{{
      pollfd{.fd = stdoutPipe.readEnd.get(), .events = POLLIN, .revents = 0},
      pollfd{.fd = stderrPipe.readEnd.get(), .events = POLLIN, .revents = 0},
    }};
    const int pollResult = ::poll(pollDescriptors.data(), pollDescriptors.size(), 25);
    if (pollResult < 0 && errno != EINTR)
    {
      const int pollError = errno;
      if (!fatalError)
      {
        fatalError = std::format("poll failed: {}", std::strerror(pollError));
      }
      signalProcessGroup(childPid, SIGKILL);
      stdoutPipe.readEnd.reset();
      stderrPipe.readEnd.reset();
      break;
    }
  }

  if (!childReaped && !waitpidFailed)
  {
    signalProcessGroup(childPid, SIGKILL);
    while (::waitpid(childPid, &childStatus, 0) < 0)
    {
      if (errno == EINTR)
      {
        continue;
      }
      return std::unexpected(
        fatalError ? std::move(*fatalError)
                   : std::format("waitpid failed: {}", std::strerror(errno)));
    }
    childReaped = true;
  }

  if (fatalError)
  {
    return std::unexpected(std::move(*fatalError));
  }

  if (WIFEXITED(childStatus))
  {
    result.exitCode = WEXITSTATUS(childStatus);
  }
  else if (WIFSIGNALED(childStatus))
  {
    result.signalNumber = WTERMSIG(childStatus);
  }

  return result;
}
