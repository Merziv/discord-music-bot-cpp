#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "core/config_manager.h"
#include "resolver/extractor.h"
#include "resolver/prepared_track_resolver.h"
#include "core/process_runner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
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

void writeAll(int descriptor, std::string_view value)
{
  while (!value.empty())
  {
    const ssize_t written = ::write(descriptor, value.data(), value.size());
    if (written > 0)
    {
      value.remove_prefix(static_cast<size_t>(written));
      continue;
    }
    if (written < 0 && errno == EINTR)
    {
      continue;
    }
    _exit(71);
  }
}

[[nodiscard]] std::string fixedVideoId(size_t number)
{
  std::ostringstream output;
  output << std::setfill('0') << std::setw(11) << number;
  return output.str();
}

void incrementFixtureCallCount(const char* cacheRootEnv)
{
  if (cacheRootEnv == nullptr)
  {
    return;
  }
  const std::filesystem::path cacheRoot(cacheRootEnv);
  std::error_code ignored;
  std::filesystem::create_directories(cacheRoot, ignored);
  const auto counterPath = cacheRoot / "call-count";
  size_t count = 0;
  {
    std::ifstream input(counterPath);
    if (input >> count)
    {
    }
  }
  std::ofstream output(counterPath, std::ios::trunc);
  output << (count + 1) << '\n';
}

[[nodiscard]] int runFixture(int argc, char** argv)
{
  const std::vector<std::string_view> arguments(argv + 1, argv + argc);
  if (arguments.empty())
  {
    return -1;
  }

  if (arguments.front() == "--fixture-io")
  {
    const char* environment = std::getenv("RESOLVER_FIXTURE_ENV");
    const char* inherited = std::getenv("RESOLVER_INHERITED_SENTINEL");
    writeAll(STDOUT_FILENO, std::format("ENV={}\n", environment == nullptr ? "" : environment));
    writeAll(STDOUT_FILENO, std::format("INHERITED={}\n", inherited == nullptr ? "" : inherited));
    writeAll(STDOUT_FILENO, std::string(128U * 1024U, 'o'));
    writeAll(STDERR_FILENO, std::string(128U * 1024U, 'e'));
    return 0;
  }
  if (arguments.front() == "--fixture-check-fd" && arguments.size() == 2)
  {
    const int descriptor = std::stoi(std::string(arguments[1]));
    writeAll(
      STDOUT_FILENO, ::fcntl(descriptor, F_GETFD) < 0 && errno == EBADF ? "closed\n" : "open\n");
    return 0;
  }
  if (arguments.front() == "--fixture-output-limit")
  {
    const int targetDescriptor =
      (arguments.size() >= 2 && arguments[1] == "stderr") ? STDERR_FILENO : STDOUT_FILENO;
    writeAll(targetDescriptor, std::string(2U * 1024U * 1024U, 'x'));
    return 0;
  }
  if (arguments.front() == "--fixture-large-fast")
  {
    (void)::fcntl(STDOUT_FILENO, F_SETPIPE_SZ, 512 * 1024);
    writeAll(STDOUT_FILENO, std::string(300U * 1024U, 'x'));
    return 0;
  }
  if (arguments.front() == "--fixture-lingering-writer")
  {
    std::signal(SIGTERM, SIG_IGN);
    const pid_t descendant = ::fork();
    if (descendant < 0)
    {
      return 72;
    }
    if (descendant == 0)
    {
      for (;;)
      {
        ::pause();
      }
    }
    if (arguments.size() >= 2)
    {
      const int pidDescriptor = ::open(
        std::string(arguments[1]).c_str(),
        O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC,
        S_IRUSR | S_IWUSR);
      if (pidDescriptor < 0)
      {
        (void)::kill(descendant, SIGKILL);
        return 73;
      }
      writeAll(pidDescriptor, std::format("{}\n", descendant));
      (void)::close(pidDescriptor);
    }
    writeAll(STDOUT_FILENO, "parent-done\n");
    return 0;
  }
  if (arguments.front() == "--fixture-sleep")
  {
    for (;;)
    {
      ::pause();
    }
  }
  if (arguments.front() == "--fixture-group")
  {
    const pid_t descendant = ::fork();
    if (descendant < 0)
    {
      return 72;
    }
    if (descendant == 0)
    {
      for (;;)
      {
        ::pause();
      }
    }
    writeAll(STDOUT_FILENO, std::format("{}\n", descendant));
    for (;;)
    {
      ::pause();
    }
  }

  const auto environmentEquals = [](const char* name, std::string_view expected) {
    const char* value = std::getenv(name);
    return value != nullptr && value == expected;
  };
  const bool hasIsolatedEnvironment =
    environmentEquals("PATH", "/usr/bin:/bin") && environmentEquals("LANG", "C.UTF-8")
    && environmentEquals("LC_ALL", "C.UTF-8") && environmentEquals("PYTHONNOUSERSITE", "1")
    && environmentEquals("PYTHONSAFEPATH", "1") && environmentEquals("PYTHONDONTWRITEBYTECODE", "1")
    && std::getenv("RESOLVER_INHERITED_SENTINEL") == nullptr;

  if (std::ranges::find(arguments, "--version") != arguments.end())
  {
    if (!hasIsolatedEnvironment)
    {
      writeAll(STDERR_FILENO, "unsafe runtime version environment\n");
      return 65;
    }
    const bool isYtDlpCheck = std::ranges::find(arguments, "--ignore-config") != arguments.end();
    if (isYtDlpCheck && std::ranges::find(arguments, "--no-plugin-dirs") == arguments.end())
    {
      writeAll(STDERR_FILENO, "yt-dlp version check did not disable plugins\n");
      return 64;
    }
    writeAll(STDOUT_FILENO, isYtDlpCheck ? "2026.08.19\n" : "deno 2.9.5 (stable)\n");
    return 0;
  }
  if (std::ranges::find(arguments, "--ignore-config") == arguments.end())
  {
    return -1;
  }

  constexpr std::array requiredArguments{
    std::string_view("--ignore-config"),
    std::string_view("--no-plugin-dirs"),
    std::string_view("--no-js-runtimes"),
    std::string_view("--js-runtimes"),
    std::string_view("--no-remote-components"),
    std::string_view("--no-colors"),
    std::string_view("--no-progress"),
    std::string_view("--socket-timeout"),
    std::string_view("--extractor-retries"),
  };
  auto argumentPosition = arguments.begin();
  for (const auto required : requiredArguments)
  {
    argumentPosition = std::find(argumentPosition, arguments.end(), required);
    if (argumentPosition == arguments.end())
    {
      writeAll(STDERR_FILENO, std::format("missing required argument {}\n", required));
      return 64;
    }
    ++argumentPosition;
  }

  if (
    !hasIsolatedEnvironment || std::getenv("DENO_DIR") == nullptr
    || std::getenv("XDG_CACHE_HOME") == nullptr)
  {
    writeAll(STDERR_FILENO, "unsafe or incomplete resolver environment\n");
    return 65;
  }

  const std::string_view target = arguments.back();
  std::optional<std::string_view> resolverLeaseRole;
  if (target.contains("resolver-lease-speculative"))
  {
    resolverLeaseRole = "speculative";
  }
  else if (target.contains("resolver-lease-playback"))
  {
    resolverLeaseRole = "playback";
  }
  else if (target.contains("resolver-lease-command"))
  {
    resolverLeaseRole = "command";
  }

  if (resolverLeaseRole)
  {
    const char* cacheRoot = std::getenv("XDG_CACHE_HOME");
    if (cacheRoot == nullptr)
    {
      return 66;
    }
    const auto lockPath = std::filesystem::path(cacheRoot) / "resolver-lease.lock";
    const auto eventPath = std::filesystem::path(cacheRoot) / "resolver-lease-events";
    const int lockDescriptor =
      ::open(lockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (lockDescriptor < 0)
    {
      return 67;
    }

    const bool acquired = ::flock(lockDescriptor, LOCK_EX | LOCK_NB) == 0;
    const int eventDescriptor =
      ::open(eventPath.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (eventDescriptor < 0)
    {
      (void)::close(lockDescriptor);
      return 68;
    }
    writeAll(
      eventDescriptor,
      acquired ? std::format("{}\n", *resolverLeaseRole)
               : std::format("overlap-{}\n", *resolverLeaseRole));
    (void)::close(eventDescriptor);
    if (!acquired)
    {
      (void)::close(lockDescriptor);
      return 69;
    }

    if (*resolverLeaseRole == "speculative")
    {
      for (;;)
      {
        ::pause();
      }
    }

    writeAll(STDOUT_FILENO, R"({"entries":[{"id":"AAAAAAAAAAA"}]})");
    writeAll(STDOUT_FILENO, "\n");
    (void)::flock(lockDescriptor, LOCK_UN);
    (void)::close(lockDescriptor);
    return 0;
  }

  if (target == "ytsearch1:Soundgarden")
  {
    writeAll(
      STDOUT_FILENO,
      R"({"entries":[{"id":"vpy9X4PtAPg","url":"https://media.example/audio?token=fixture","webpage_url":"https://www.youtube.com/watch?v=vpy9X4PtAPg","title":"Soundgarden"}]})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }
  if (target.contains("RATE_LIMIT_QUERY"))
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(STDERR_FILENO, "ERROR: HTTP Error 429: Too Many Requests\n");
    return 1;
  }
  if (target.contains("AUTH_BLOCK_QUERY"))
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(STDERR_FILENO, "ERROR: Sign in to confirm you're not a bot\n");
    return 1;
  }
  if (target.contains("WARNED_429_QUERY"))
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(
      STDERR_FILENO,
      "WARNING: [youtube] AAAAAAAAAAA: Unable to download API page: HTTP Error 429: Too Many "
      "Requests\n"
      "ERROR: [youtube] AAAAAAAAAAA: Failed to extract any player response; please report this "
      "issue on https://github.com/yt-dlp/yt-dlp/issues\n");
    return 1;
  }
  if (target.contains("HYPHEN_RATE_QUERY"))
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(
      STDERR_FILENO,
      "ERROR: [youtube] AAAAAAAAAAA: This content isn't available, try again later. The current "
      "session has been rate-limited by YouTube for up to an hour.\n");
    return 1;
  }
  if (target == "ytsearch1:AGE_RESTRICTED_FALLBACK" || target.contains("AGEBLOCK001"))
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(
      STDERR_FILENO,
      "WARNING: [youtube] HTTP Error 429: Too Many Requests. Retrying (1/3)...\n"
      "ERROR: [youtube] AGEBLOCK001: Sign in to confirm your age. This video may be "
      "inappropriate for some users. Use --cookies-from-browser or --cookies for the "
      "authentication.\n");
    return 1;
  }
  if (target == "ytsearch10:AGE_RESTRICTED_FALLBACK")
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(STDOUT_FILENO, R"({"entries":[{"id":"AGEBLOCK001"},{"id":"vpy9X4PtAPg"}]})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }
  if (target == "ytsearch1:COUNTRY_BLOCKED_FALLBACK" || target.contains("GEOBLOCK001"))
  {
    writeAll(
      STDERR_FILENO,
      "WARNING: [youtube] HTTP Error 429: Too Many Requests. Retrying (1/3)...\n"
      "ERROR: [youtube] GEOBLOCK001: The uploader has not made this video available in your "
      "country\n");
    return 1;
  }
  if (target == "ytsearch10:COUNTRY_BLOCKED_FALLBACK")
  {
    writeAll(STDOUT_FILENO, R"({"entries":[{"id":"GEOBLOCK001"},{"id":"vpy9X4PtAPg"}]})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }
  if (target == "ytsearch1:LAST_ERROR_QUERY")
  {
    writeAll(STDERR_FILENO, "ERROR: Requested format is not available\n");
    return 1;
  }
  if (target == "ytsearch10:LAST_ERROR_QUERY")
  {
    writeAll(STDOUT_FILENO, R"({"entries":[{"id":"FORMATERR01"},{"id":"PRIVATEVID1"}]})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }
  if (target == "ytsearch1:CANDIDATE_AUTH_FALLBACK")
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(STDERR_FILENO, "ERROR: Requested format is not available\n");
    return 1;
  }
  if (target == "ytsearch10:CANDIDATE_AUTH_FALLBACK")
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(
      STDOUT_FILENO,
      R"({"entries":[{"id":"LEAKERROR01"},{"id":"vpy9X4PtAPg"}]})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }
  if (target.contains("SEARCH_TIMEOUT"))
  {
    writeAll(
      STDERR_FILENO,
      std::format(
        "ERROR: [youtube:search] query \"{}\" page 1: Unable to download API page: The read "
        "operation timed out\n",
        target.substr(target.find(':') + 1)));
    return 1;
  }
  if (target.starts_with("ytsearch"))
  {
    writeAll(
      STDOUT_FILENO,
      R"({"entries":[{"id":"AAAAAAAAAAA"},{"id":"AAAAAAAAAAA"},{"url":"BBBBBBBBBBB"},{"id":"bad"}]})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }
  if (
    target.contains("PL_REPEAT") || target.contains("PL_PARTIAL")
    || target.contains("PL_MALFORMED"))
  {
    writeAll(STDOUT_FILENO, "{\"id\":\"AAAAAAAAAAA\"}\n{\"id\":\"BBBBBBBBBBB\"}\n");
    if (target.contains("PL_REPEAT"))
    {
      writeAll(STDOUT_FILENO, "{\"id\":\"AAAAAAAAAAA\"}\n");
    }
    if (target.contains("PL_MALFORMED"))
    {
      writeAll(STDOUT_FILENO, "not json\n");
    }
    return target.contains("PL_PARTIAL") ? 1 : 0;
  }
  if (target.contains("PL_EMPTY"))
  {
    return 0;
  }
  if (target.contains("playlist?list="))
  {
    for (size_t index = 0; index < 5001; ++index)
    {
      writeAll(
        STDOUT_FILENO,
        std::format(
          "{{\"id\":\"{}\",\"playlist_title\":\"Fixture playlist\"}}\n", fixedVideoId(index)));
    }
    return 0;
  }
  if (target.contains("RATEERROR01"))
  {
    writeAll(STDERR_FILENO, "ERROR: HTTP Error 429: Too Many Requests\n");
    return 1;
  }
  if (target.contains("LEAKERROR01"))
  {
    incrementFixtureCallCount(std::getenv("XDG_CACHE_HOME"));
    writeAll(
      STDERR_FILENO,
      "ERROR: HTTP Error 403 for https://media.example/audio?token=super-secret; "
      "Cookie: session=super-secret\n");
    return 1;
  }
  if (target.contains("FORMATERR01"))
  {
    writeAll(STDERR_FILENO, "ERROR: Requested format is not available\n");
    return 1;
  }
  if (target.contains("POTOKEN4031"))
  {
    writeAll(
      STDERR_FILENO,
      "WARNING: [youtube] POTOKEN4031: Some web client https formats require a PO Token. They "
      "will be skipped as they may yield HTTP Error 403.\n"
      "ERROR: [youtube] POTOKEN4031: Failed to extract any player response; please report this "
      "issue on https://github.com/yt-dlp/yt-dlp/issues\n");
    return 1;
  }
  if (target.contains("SIGNALLED01") || target.contains("TRACEBACK01"))
  {
    writeAll(
      STDERR_FILENO,
      "WARNING: [youtube] Some formats will be skipped as they may yield HTTP Error 403.\n");
    if (target.contains("SIGNALLED01"))
    {
      (void)std::raise(SIGKILL);
    }
    writeAll(STDERR_FILENO, "Traceback (most recent call last):\nMemoryError\n");
    return 1;
  }
  if (target.contains("FORMAT42901"))
  {
    writeAll(
      STDERR_FILENO,
      "WARNING: [youtube] FORMAT42901: Unable to download API page: HTTP Error 429: Too Many "
      "Requests\n"
      "ERROR: [youtube] FORMAT42901: Requested format is not available\n");
    return 1;
  }
  if (target.contains("IPBLOCKED01"))
  {
    writeAll(
      STDERR_FILENO,
      "ERROR: [youtube] IPBLOCKED01: All player responses are invalid. Your IP is likely being "
      "blocked by Youtube\n");
    return 1;
  }
  if (target.contains("LATE429WARN"))
  {
    writeAll(
      STDERR_FILENO,
      "WARNING: [youtube] LATE429WARN: Unable to download API page: The read operation timed "
      "out\n"
      "WARNING: [youtube] LATE429WARN: Unable to download API page: HTTP Error 429: Too Many "
      "Requests\n"
      "ERROR: [youtube] LATE429WARN: Failed to extract any player response\n");
    return 1;
  }
  if (target.contains("ONTHISAPP01"))
  {
    writeAll(
      STDERR_FILENO,
      "ERROR: [youtube] ONTHISAPP01: The following content is not available on this app.\n");
    return 1;
  }
  if (target.contains("MIXEDWARN01"))
  {
    writeAll(
      STDERR_FILENO,
      "WARNING: [youtube] Some formats will be skipped as they may yield HTTP Error 403.\n"
      "WARNING: [youtube] MIXEDWARN01: Unable to download API page: The read operation timed "
      "out\n"
      "ERROR: [youtube] MIXEDWARN01: Failed to extract any player response\n");
    return 1;
  }
  if (target.contains("CAPTCHAVID1"))
  {
    writeAll(
      STDERR_FILENO,
      "ERROR: [youtube] CAPTCHAVID1: Video unavailable. YouTube is requiring a captcha challenge "
      "before playback\n");
    return 1;
  }
  if (target.contains("MEMBERSONL1"))
  {
    writeAll(
      STDERR_FILENO,
      "ERROR: [youtube] MEMBERSONL1: Join this channel to get access to members-only content "
      "like this video, and other exclusive perks.\n");
    return 1;
  }
  if (target.contains("PRIVATEVID1"))
  {
    writeAll(
      STDERR_FILENO,
      "ERROR: [youtube] PRIVATEVID1: Private video. Sign in if you've been granted access to "
      "this video. Use --cookies-from-browser or --cookies for the authentication.\n");
    return 1;
  }
  if (target.contains("BADHEADER01"))
  {
    writeAll(
      STDOUT_FILENO,
      R"({"url":"https://media.example/audio","http_headers":{"User-Agent":"safe\r\nInjected: yes"},"format_id":"251","protocol":"https","title":"unsafe"})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }
  if (target.contains("CONTROLHDR1"))
  {
    writeAll(
      STDOUT_FILENO,
      R"({"url":"https://media.example/audio","http_headers":{"X-Test":"safe\u0001unsafe"},"format_id":"251","protocol":"https","title":"unsafe"})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }
  if (target.contains("EXPIRYTEST1"))
  {
    writeAll(
      STDOUT_FILENO,
      R"({"url":"https://media.example/audio?token=fixture&expire=2000000000","http_headers":{"User-Agent":"fixture-agent"},"format_id":"251","protocol":"https","title":"Expiry fixture","webpage_url":"https://www.youtube.com/watch?v=EXPIRYTEST1","is_live":false,"duration":180})");
    writeAll(STDOUT_FILENO, "\n");
    return 0;
  }

  writeAll(
    STDOUT_FILENO,
    R"({"url":"https://media.example/audio?token=fixture","http_headers":{"User-Agent":"fixture-agent","Referer":"https://www.youtube.com/"},"format_id":"251","protocol":"https","title":"Fixture title","webpage_url":"https://www.youtube.com/watch?v=vpy9X4PtAPg","is_live":false,"duration":123.75})");
  writeAll(STDOUT_FILENO, "\n");
  return 0;
}

class TemporaryDirectory
{
  std::filesystem::path _path;

public:
  TemporaryDirectory()
  {
    std::string pattern =
      (std::filesystem::temp_directory_path() / "music-bot-resolver-test-XXXXXX").string();
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    char* result = ::mkdtemp(writable.data());
    if (result == nullptr)
    {
      throw std::runtime_error("mkdtemp failed");
    }
    _path = result;
  }

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  ~TemporaryDirectory()
  {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept
  {
    return _path;
  }
};

[[nodiscard]] std::string executablePath()
{
  return std::filesystem::canonical("/proc/self/exe").string();
}

void configureResolver(
  const std::filesystem::path& directory,
  int playbackRetryAttempts = 2,
  int playbackRetryInitialDelayMs = 1000,
  int resolveTimeoutSeconds = 3)
{
  const std::filesystem::path configPath = directory / "config.json";
  std::ofstream configFile(configPath);
  configFile << std::format(
    R"({{
      "bot": {{
        "token":"test",
        "command_channel_ids":[1],
        "playback_retry_attempts":{},
        "playback_retry_initial_delay_ms":{}
      }},
      "youtube_resolver": {{
        "yt_dlp_path":"{}",
        "deno_path":"{}",
        "cache_path":"{}",
        "resolve_timeout_seconds":{},
        "playlist_timeout_seconds":10
      }}
    }})",
    playbackRetryAttempts,
    playbackRetryInitialDelayMs,
    executablePath(),
    executablePath(),
    (directory / "cache").string(),
    resolveTimeoutSeconds);
  configFile.close();
  auto manager = config::ConfigManager::loadFromFile(configPath.string());
  REQUIRE(manager.has_value());
  config::setGlobalConfig(std::move(*manager));
}

[[nodiscard]] ProcessRunRequest fixtureRequest(std::string argument)
{
  return ProcessRunRequest{
    .executable = executablePath(),
    .arguments = {std::move(argument)},
    .environmentOverrides = {},
    .timeout = std::chrono::seconds(3),
    .terminateGracePeriod = std::chrono::milliseconds(100),
    .maxStdoutBytes = 512U * 1024U,
    .maxStderrBytes = 512U * 1024U,
    .cancelRequested = {},
  };
}

void testProcessValidationAndConcurrentCapture()
{
  auto invalidRequest = fixtureRequest("--fixture-io");
  invalidRequest.executable = "relative/path";
  REQUIRE(!runProcess(invalidRequest).has_value());

  auto request = fixtureRequest("--fixture-io");
  REQUIRE(::setenv("RESOLVER_INHERITED_SENTINEL", "must-not-leak", 1) == 0);
  request.environmentOverrides = {{"RESOLVER_FIXTURE_ENV", "preserved value"}};
  auto result = runProcess(request);
  REQUIRE(::unsetenv("RESOLVER_INHERITED_SENTINEL") == 0);
  REQUIRE(result.has_value());
  REQUIRE(result->succeeded());
  REQUIRE(result->stdoutText.starts_with("ENV=preserved value\n"));
  REQUIRE(result->stdoutText.contains("INHERITED=\n"));
  REQUIRE(result->stdoutText.size() > 128U * 1024U);
  REQUIRE(result->stderrText.size() == 128U * 1024U);
}

void testProcessClosesInheritedFileDescriptors()
{
  const int descriptor = ::open("/dev/null", O_RDONLY);
  REQUIRE(descriptor >= STDERR_FILENO + 1);
  REQUIRE(::fcntl(descriptor, F_SETFD, 0) == 0);

  auto request = fixtureRequest("--fixture-check-fd");
  request.arguments.push_back(std::to_string(descriptor));
  auto result = runProcess(request);
  REQUIRE(::close(descriptor) == 0);
  REQUIRE(result.has_value());
  REQUIRE(result->succeeded());
  REQUIRE(result->stdoutText == "closed\n");
}

void testProcessOutputLimitAndCancellation()
{
  auto limitedRequest = fixtureRequest("--fixture-output-limit");
  limitedRequest.maxStdoutBytes = 1024;
  auto limited = runProcess(limitedRequest);
  REQUIRE(limited.has_value());
  REQUIRE(limited->termination == ProcessTermination::OutputLimitExceeded);
  REQUIRE(limited->stdoutText.size() == 1024);

  auto limitedStderrRequest = fixtureRequest("--fixture-output-limit");
  limitedStderrRequest.arguments.push_back("stderr");
  limitedStderrRequest.maxStderrBytes = 1024;
  auto limitedStderr = runProcess(limitedStderrRequest);
  REQUIRE(limitedStderr.has_value());
  REQUIRE(limitedStderr->termination == ProcessTermination::OutputLimitExceeded);
  REQUIRE(limitedStderr->stderrText.size() == 1024);

  std::atomic<bool> cancel{false};
  auto cancelledRequest = fixtureRequest("--fixture-sleep");
  cancelledRequest.cancelRequested = [&] { return cancel.load(std::memory_order_acquire); };
  std::jthread cancelThread([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(75));
    cancel.store(true, std::memory_order_release);
  });
  auto cancelled = runProcess(cancelledRequest);
  REQUIRE(cancelled.has_value());
  REQUIRE(cancelled->termination == ProcessTermination::Cancelled);
}

[[nodiscard]] std::string readFile(std::filesystem::path path)
{
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

[[nodiscard]] bool waitForProcessGoneOrZombie(pid_t pid)
{
  for (int attempt = 0; attempt < 20; ++attempt)
  {
    std::ifstream status(std::format("/proc/{}/stat", pid));
    std::string line;
    if (!std::getline(status, line))
    {
      return true;
    }
    const size_t commandEnd = line.rfind(')');
    if (
      commandEnd != std::string::npos && commandEnd + 2 < line.size()
      && line[commandEnd + 2] == 'Z')
    {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return false;
}

void testProcessGroupTermination()
{
  auto request = fixtureRequest("--fixture-group");
  request.timeout = std::chrono::milliseconds(100);
  auto result = runProcess(request);
  REQUIRE(result.has_value());
  REQUIRE(result->termination == ProcessTermination::TimedOut);
  const pid_t descendant = static_cast<pid_t>(std::stol(result->stdoutText));
  REQUIRE(waitForProcessGoneOrZombie(descendant));
}

void testProcessZeroGraceLargeOutputCapturesAll()
{
  for (int attempt = 0; attempt < 3; ++attempt)
  {
    auto request = fixtureRequest("--fixture-large-fast");
    request.terminateGracePeriod = std::chrono::milliseconds(0);
    request.maxStdoutBytes = 1024U * 1024U;
    auto result = runProcess(request);
    REQUIRE(result.has_value());
    REQUIRE(result->succeeded());
    REQUIRE(result->stdoutText.size() == 300U * 1024U);
    REQUIRE(std::ranges::all_of(result->stdoutText, [](char ch) { return ch == 'x'; }));
  }
}

void testProcessLingeringPipeDoesNotReturnSilentSuccess()
{
  TemporaryDirectory tempDir;
  const auto pidFile = tempDir.path() / "lingering-descendant.pid";

  auto request = fixtureRequest("--fixture-lingering-writer");
  request.arguments.push_back(pidFile.string());
  request.terminateGracePeriod = std::chrono::milliseconds(50);
  auto result = runProcess(request);

  const std::string pidText = readFile(pidFile);
  REQUIRE(!pidText.empty());
  const pid_t descendant = static_cast<pid_t>(std::stol(pidText));
  const bool terminated = waitForProcessGoneOrZombie(descendant);
  if (!terminated)
  {
    (void)::kill(descendant, SIGKILL);
  }
  REQUIRE(!result.has_value());
  REQUIRE(result.error() == "Child process group kept output pipes open after exit");
  REQUIRE(terminated);
}

template<typename Predicate>
[[nodiscard]] bool waitUntil(Predicate&& predicate, std::chrono::milliseconds timeout)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

void testResolverProcessPriorityAndSerialization(const std::filesystem::path& directory)
{
  using namespace std::chrono_literals;

  const auto cacheRoot = directory / "cache";
  std::filesystem::create_directories(cacheRoot);
  const auto eventPath = cacheRoot / "resolver-lease-events";
  const auto lockPath = cacheRoot / "resolver-lease.lock";
  std::error_code ignored;
  std::filesystem::remove(eventPath, ignored);
  std::filesystem::remove(lockPath, ignored);

  std::atomic<bool> abortAll{false};
  auto speculative = std::async(std::launch::async, [&] {
    return searchCandidateUrls(
      "resolver-lease-speculative",
      [&] { return abortAll.load(std::memory_order_acquire); },
      1,
      ExtractorRequestPriority::Speculative);
  });

  const bool speculativeStarted =
    waitUntil([&] { return readFile(eventPath) == "speculative\n"; }, 2s);
  if (!speculativeStarted)
  {
    abortAll.store(true, std::memory_order_release);
    (void)speculative.get();
    REQUIRE(speculativeStarted);
  }

  std::atomic<size_t> commandCancellationChecks{0};
  auto command = std::async(std::launch::async, [&] {
    return searchCandidateUrls(
      "resolver-lease-command",
      [&] {
        commandCancellationChecks.fetch_add(1, std::memory_order_acq_rel);
        return abortAll.load(std::memory_order_acquire);
      },
      1,
      ExtractorRequestPriority::Command);
  });

  // searchCandidateUrls and invokeYtDlp each perform an initial cancellation
  // check. A third check proves that Command has registered as a lease waiter.
  const bool commandQueued =
    waitUntil([&] { return commandCancellationChecks.load(std::memory_order_acquire) >= 3; }, 2s);
  if (!commandQueued)
  {
    abortAll.store(true, std::memory_order_release);
    (void)command.get();
    (void)speculative.get();
    REQUIRE(commandQueued);
  }

  auto playback = std::async(std::launch::async, [&] {
    return searchCandidateUrls(
      "resolver-lease-playback",
      [&] { return abortAll.load(std::memory_order_acquire); },
      1,
      ExtractorRequestPriority::Playback);
  });

  const bool playbackFinished = playback.wait_for(5s) == std::future_status::ready;
  const bool commandFinished = command.wait_for(5s) == std::future_status::ready;
  const bool speculativeFinished = speculative.wait_for(5s) == std::future_status::ready;
  if (!playbackFinished || !commandFinished || !speculativeFinished)
  {
    abortAll.store(true, std::memory_order_release);
  }

  auto playbackResult = playback.get();
  auto commandResult = command.get();
  auto speculativeResult = speculative.get();

  REQUIRE(playbackFinished);
  REQUIRE(commandFinished);
  REQUIRE(speculativeFinished);
  REQUIRE(playbackResult.has_value());
  REQUIRE(commandResult.has_value());
  REQUIRE(!speculativeResult.has_value());
  REQUIRE(speculativeResult.error().category == ExtractorErrorCategory::Cancelled);
  REQUIRE(readFile(eventPath) == "speculative\nplayback\ncommand\n");
}

void testPlaylistLoadSkipsResolverLease(const std::filesystem::path& restoreDirectory)
{
  using namespace std::chrono_literals;

  // A long resolve timeout keeps the lease held on a loaded box; cancellation ends it early.
  TemporaryDirectory testDir;
  configureResolver(testDir.path(), 2, 1000, 15);
  std::filesystem::create_directories(testDir.path() / "cache");
  const auto eventPath = testDir.path() / "cache" / "resolver-lease-events";

  std::atomic<bool> abortAll{false};
  const auto cancel = [&] { return abortAll.load(std::memory_order_acquire); };
  auto speculative = std::async(std::launch::async, [&] {
    return searchCandidateUrls(
      "resolver-lease-speculative", cancel, 1, ExtractorRequestPriority::Speculative);
  });
  const bool leaseHeld = waitUntil([&] { return readFile(eventPath) == "speculative\n"; }, 10s);

  auto playlist = extractPlaylistInfo("https://www.youtube.com/playlist?list=PL_REPEAT", cancel);
  // The speculative fixture holds the lease until cancelled or timed out.
  const bool finishedWhileLeaseHeld = speculative.wait_for(0s) == std::future_status::timeout;
  abortAll.store(true, std::memory_order_release);
  (void)speculative.get();

  REQUIRE(leaseHeld);
  REQUIRE(finishedWhileLeaseHeld);
  REQUIRE(playlist.has_value() && playlist->has_value());
  configureResolver(restoreDirectory);
}

void testRuntimeValidationAndVideoParsing()
{
  REQUIRE(::setenv("RESOLVER_INHERITED_SENTINEL", "must-not-leak", 1) == 0);
  auto runtime = validateResolverRuntime();
  REQUIRE(::unsetenv("RESOLVER_INHERITED_SENTINEL") == 0);
  REQUIRE(runtime.has_value());

  auto direct = searchCandidateUrls("https://youtu.be/vpy9X4PtAPg", [] { return false; });
  REQUIRE(direct.has_value());
  REQUIRE(direct->size() == 1);
  REQUIRE(direct->front() == "https://www.youtube.com/watch?v=vpy9X4PtAPg");

  auto stream =
    extractStreamInfo("https://www.youtube.com/watch?v=vpy9X4PtAPg", [] { return false; });
  REQUIRE(stream.has_value());
  REQUIRE(stream->stream.url == "https://media.example/audio?token=fixture");
  REQUIRE(stream->stream.formatId == "251");
  REQUIRE(stream->stream.protocol == "https");
  REQUIRE(stream->stream.httpHeaders.size() == 2);
  REQUIRE(stream->stream.httpHeaders.front().name == "User-Agent");
  REQUIRE(!stream->isLive);
}

void testSearchErrorsAndHeaderValidation()
{
  auto search = searchCandidateUrls("rhapsody of fire dawn of victory", [] { return false; }, 3);
  REQUIRE(search.has_value());
  REQUIRE(search->size() == 2);
  REQUIRE((*search)[0] == "https://www.youtube.com/watch?v=AAAAAAAAAAA");
  REQUIRE((*search)[1] == "https://www.youtube.com/watch?v=BBBBBBBBBBB");

  auto unsafe =
    extractStreamInfo("https://www.youtube.com/watch?v=BADHEADER01", [] { return false; });
  REQUIRE(!unsafe.has_value());
  REQUIRE(unsafe.error().category == ExtractorErrorCategory::Internal);

  auto controlByte =
    extractStreamInfo("https://www.youtube.com/watch?v=CONTROLHDR1", [] { return false; });
  REQUIRE(!controlByte.has_value());
  REQUIRE(controlByte.error().category == ExtractorErrorCategory::Internal);

  auto rateLimited =
    extractStreamInfo("https://www.youtube.com/watch?v=RATEERROR01", [] { return false; });
  REQUIRE(!rateLimited.has_value());
  REQUIRE(rateLimited.error().category == ExtractorErrorCategory::RateLimited);
  REQUIRE(rateLimited.error().retryable());

  auto redacted =
    extractStreamInfo("https://www.youtube.com/watch?v=LEAKERROR01", [] { return false; });
  REQUIRE(!redacted.has_value());
  REQUIRE(redacted.error().category == ExtractorErrorCategory::Authentication);
  REQUIRE(!redacted.error().message.contains(BOT_VERIFICATION_REQUIRED));
  REQUIRE(!redacted.error().message.contains("https://"));
  REQUIRE(!redacted.error().message.contains("token"));
  REQUIRE(!redacted.error().message.contains("Cookie"));
  REQUIRE(!redacted.error().message.contains("super-secret"));

  auto cancelled = searchCandidateUrls("query", [] { return true; });
  REQUIRE(!cancelled.has_value());
  REQUIRE(cancelled.error().category == ExtractorErrorCategory::Cancelled);
}

void testPlaylistSentinelAndNonPlaylist()
{
  auto notPlaylist =
    extractPlaylistInfo("https://www.youtube.com/watch?v=vpy9X4PtAPg", [] { return false; });
  REQUIRE(notPlaylist.has_value());
  REQUIRE(!notPlaylist->has_value());

  constexpr std::array videoUrlsWithPlaylistContext{
    std::string_view("https://youtu.be/h4abd6m71hk?list=RDh4abd6m71hk&t=170"),
    std::string_view("https://www.youtube.com/watch?v=h4abd6m71hk&list=PL_FIXTURE&index=2&t=170"),
    std::string_view("https://www.youtube.com/watch?list=PL_FIXTURE&index=2&t=170&v=h4abd6m71hk"),
    std::string_view("https://www.youtube.com/shorts/h4abd6m71hk?list=PL_FIXTURE&start=170"),
    std::string_view("https://www.youtube.com/live/h4abd6m71hk?list=PL_FIXTURE"),
    std::string_view("https://www.youtube.com/embed/h4abd6m71hk?list=PL_FIXTURE"),
    std::string_view("https://www.youtube.com/v/h4abd6m71hk?list=PL_FIXTURE"),
    std::string_view("https://YOUTU.BE:443/h4abd6m71hk?list=PL_FIXTURE"),
    std::string_view("YOUTU.BE:443/h4abd6m71hk?list=PL_FIXTURE"),
  };
  for (const auto url : videoUrlsWithPlaylistContext)
  {
    auto video = extractPlaylistInfo(url, [] { return false; });
    REQUIRE(video.has_value());
    REQUIRE(!video->has_value());

    auto candidate = searchCandidateUrls(url, [] { return false; });
    REQUIRE(candidate.has_value());
    REQUIRE(candidate->size() == 1);
    REQUIRE(candidate->front() == "https://www.youtube.com/watch?v=h4abd6m71hk");
  }

  auto lookalikeHost = extractPlaylistInfo(
    "https://example.com/watch?v=h4abd6m71hk&list=PL_FIXTURE", [] { return false; });
  REQUIRE(lookalikeHost.has_value());
  REQUIRE(!lookalikeHost->has_value());

  auto invalidDirect =
    searchCandidateUrls("https://example.com/watch?v=h4abd6m71hk", [] { return false; });
  REQUIRE(!invalidDirect.has_value());
  REQUIRE(invalidDirect.error().category == ExtractorErrorCategory::InvalidInput);

  for (const std::string_view misleadingVideoText : {
         "https://www.youtube.com/playlist?list=PL_FIXTURE#youtu.be/h4abd6m71hk",
         "https://www.youtube.com/playlist?list=PL_FIXTURE&redirect=/shorts/h4abd6m71hk",
         "https://www.youtube.com/playlist?list=PL_FIXTURE#?v=h4abd6m71hk",
       })
  {
    auto stillPlaylist = extractPlaylistInfo(misleadingVideoText, [] { return true; });
    REQUIRE(!stillPlaylist.has_value());
    REQUIRE(stillPlaylist.error().category == ExtractorErrorCategory::Cancelled);
  }

  auto playlist = extractPlaylistInfo(
    "https://www.youtube.com/playlist?list=PL_FIXTURE&t=170", [] { return false; });
  REQUIRE(playlist.has_value());
  REQUIRE(playlist->has_value());
  REQUIRE((*playlist)->playlistTitle == "Fixture playlist");
  REQUIRE((*playlist)->videoUrls.size() == 5000);
  REQUIRE((*playlist)->partial);
  REQUIRE((*playlist)->videoUrls.front() == "https://www.youtube.com/watch?v=00000000000");
  REQUIRE((*playlist)->videoUrls.back() == "https://www.youtube.com/watch?v=00000004999");

  auto malformedVideo = extractPlaylistInfo(
    "https://www.youtube.com/watch?v=too-short&list=PL_FIXTURE", [] { return false; });
  REQUIRE(malformedVideo.has_value());
  REQUIRE(malformedVideo->has_value());
}

void testMediaExpiryParsing()
{
  using namespace std::chrono;

  REQUIRE(!parseMediaExpiry("https://media.example/audio?token=fixture"));
  REQUIRE(!parseMediaExpiry("https://media.example/audio#fragment?expire=2000000000"));
  const auto parsed = parseMediaExpiry(
    "https://media.example/audio?token=fixture&expire=2000000000&other=value#fragment");
  REQUIRE(parsed.has_value());
  REQUIRE(duration_cast<seconds>(parsed->time_since_epoch()).count() == 2000000000);

  const auto malformed = parseMediaExpiry("https://media.example/audio?expire=not-a-timestamp");
  REQUIRE(malformed.has_value());
  REQUIRE(*malformed == system_clock::time_point::min());

  const auto overflow =
    parseMediaExpiry("https://media.example/audio?expire=999999999999999999999999999999999999");
  REQUIRE(overflow.has_value());
  REQUIRE(*overflow == system_clock::time_point::min());
}

void testPreparedResolutionPopulatesExpiryCandidatesAndTimings()
{
  using namespace std::chrono;

  const TrackResolutionRequest request{
    .itemId = 82,
    .query = "https://www.youtube.com/watch?v=EXPIRYTEST1",
  };
  auto result =
    resolvePreparedTrack(request, TrackResolutionPriority::Foreground, [] { return false; });

  REQUIRE(result.has_value());
  REQUIRE(result->itemId == request.itemId);
  REQUIRE(result->candidates.size() == 1);
  REQUIRE(result->candidates.front() == request.query);
  REQUIRE(result->selectedCandidateIndex == 0);
  REQUIRE(result->info.title == "Expiry fixture");
  REQUIRE(result->mediaExpiresAt.has_value());
  REQUIRE(duration_cast<seconds>(result->mediaExpiresAt->time_since_epoch()).count() == 2000000000);
  REQUIRE(result->resolvedAt != steady_clock::time_point{});
  REQUIRE(result->searchDuration >= steady_clock::duration::zero());
  REQUIRE(result->resolveDuration >= steady_clock::duration::zero());
}

void testCancelledPlaylistExtractionDoesNotPublishData()
{
  auto result =
    extractPlaylistInfo("https://www.youtube.com/playlist?list=PL_FIXTURE", [] { return true; });
  REQUIRE(!result.has_value());
  REQUIRE(result.error().category == ExtractorErrorCategory::Cancelled);
}

void testBareElevenCharWordsSearchAndNonYouTubePlaylistIgnored()
{
  const auto neverCancel = [] { return false; };

  REQUIRE(isSearchQuery("Soundgarden"));
  REQUIRE(isSearchQuery("DragonForce"));
  REQUIRE(isSearchQuery("Radioactive"));

  auto direct = resolveSearchQueryDirect("Soundgarden", neverCancel);
  REQUIRE(direct.has_value());
  REQUIRE(direct->title == "Soundgarden");

  auto nonYouTubeQuery = extractPlaylistInfo("why?list=1", neverCancel);
  REQUIRE(nonYouTubeQuery.has_value());
  REQUIRE(!nonYouTubeQuery->has_value());

  auto nonYouTubeUrl =
    extractPlaylistInfo("https://example.com/watch?v=h4abd6m71hk&list=PL_FIXTURE", neverCancel);
  REQUIRE(nonYouTubeUrl.has_value());
  REQUIRE(!nonYouTubeUrl->has_value());

  auto search = searchCandidateUrls("rhapsody of fire dawn of victory", neverCancel, 3);
  REQUIRE(search.has_value());
  REQUIRE(search->size() == 2);
  REQUIRE((*search)[0] == "https://www.youtube.com/watch?v=AAAAAAAAAAA");
  REQUIRE((*search)[1] == "https://www.youtube.com/watch?v=BBBBBBBBBBB");
}

void testRequestedFormatUnavailableClassifiesAsNoPlayableStream()
{
  auto result =
    extractStreamInfo("https://www.youtube.com/watch?v=FORMATERR01", [] { return false; });
  REQUIRE(!result.has_value());
  REQUIRE(result.error().category == ExtractorErrorCategory::NoPlayableStream);
}

void testResolvePreparedTrackStopsFallbackOnRateLimitAndAuth(
  const std::filesystem::path& restoreDirectory)
{
  TemporaryDirectory testDir;
  configureResolver(testDir.path(), 1, 100);
  const auto cacheRoot = testDir.path() / "cache";
  std::filesystem::create_directories(cacheRoot);
  const auto counterPath = cacheRoot / "call-count";
  const auto neverCancel = [] { return false; };

  std::error_code ignored;
  std::filesystem::remove(counterPath, ignored);
  auto rateLimited =
    resolvePreparedTrack({1, "RATE_LIMIT_QUERY"}, TrackResolutionPriority::Foreground, neverCancel);
  REQUIRE(!rateLimited.has_value());
  REQUIRE(rateLimited.error().category == ExtractorErrorCategory::RateLimited);
  REQUIRE(readFile(counterPath) == "2\n");

  std::filesystem::remove(counterPath, ignored);
  auto authBlocked =
    resolvePreparedTrack({2, "AUTH_BLOCK_QUERY"}, TrackResolutionPriority::Foreground, neverCancel);
  REQUIRE(!authBlocked.has_value());
  REQUIRE(authBlocked.error().category == ExtractorErrorCategory::Authentication);
  REQUIRE(authBlocked.error().message.contains(BOT_VERIFICATION_REQUIRED));
  REQUIRE(readFile(counterPath) == "1\n");

  std::filesystem::remove(counterPath, ignored);
  auto candidateAuthBlocked = resolvePreparedTrack(
    {3, "CANDIDATE_AUTH_FALLBACK"}, TrackResolutionPriority::Foreground, neverCancel);
  REQUIRE(!candidateAuthBlocked.has_value());
  REQUIRE(candidateAuthBlocked.error().category == ExtractorErrorCategory::Authentication);
  REQUIRE(readFile(counterPath) == "3\n");

  configureResolver(restoreDirectory);
}

void testRateLimitedTextAndAgeRestrictedTopHitClassification(
  const std::filesystem::path& restoreDirectory)
{
  TemporaryDirectory testDir;
  configureResolver(testDir.path(), 1, 100);
  const auto cacheRoot = testDir.path() / "cache";
  std::filesystem::create_directories(cacheRoot);
  const auto counterPath = cacheRoot / "call-count";
  const auto neverCancel = [] { return false; };
  std::error_code ignored;

  // yt-dlp's "rate-limited ... try again later" must stop the candidate fallback like HTTP 429.
  std::filesystem::remove(counterPath, ignored);
  auto rateLimited = resolvePreparedTrack(
    {4, "HYPHEN_RATE_QUERY"}, TrackResolutionPriority::Foreground, neverCancel);
  REQUIRE(!rateLimited.has_value());
  REQUIRE(rateLimited.error().category == ExtractorErrorCategory::RateLimited);
  REQUIRE(readFile(counterPath) == "2\n");

  // A generic final ERROR must not hide the per-client 429s yt-dlp printed as WARNINGs.
  std::filesystem::remove(counterPath, ignored);
  auto warnedRateLimit = resolvePreparedTrack(
    {6, "WARNED_429_QUERY"}, TrackResolutionPriority::Foreground, neverCancel);
  REQUIRE(!warnedRateLimit.has_value());
  REQUIRE(warnedRateLimit.error().category == ExtractorErrorCategory::RateLimited);
  REQUIRE(readFile(counterPath) == "2\n");

  // An age-restricted top hit is per-video, so the next candidate must still play. The
  // earlier 429 WARNING line must not decide the category either.
  std::filesystem::remove(counterPath, ignored);
  auto ageRestricted = resolvePreparedTrack(
    {5, "AGE_RESTRICTED_FALLBACK"}, TrackResolutionPriority::Foreground, neverCancel);
  REQUIRE(ageRestricted.has_value());
  REQUIRE(ageRestricted->info.webpageUrl == "https://www.youtube.com/watch?v=vpy9X4PtAPg");

  // Same for a country-blocked top hit: only a generic final ERROR may defer to WARNING lines.
  auto countryBlocked = resolvePreparedTrack(
    {7, "COUNTRY_BLOCKED_FALLBACK"}, TrackResolutionPriority::Foreground, neverCancel);
  REQUIRE(countryBlocked.has_value());
  REQUIRE(countryBlocked->info.webpageUrl == "https://www.youtube.com/watch?v=vpy9X4PtAPg");
  auto geoBlocked = extractStreamInfo("https://www.youtube.com/watch?v=GEOBLOCK001", neverCancel);
  REQUIRE(!geoBlocked.has_value());
  REQUIRE(geoBlocked.error().category == ExtractorErrorCategory::Unavailable);

  // A non-transient WARNING (PO-token 403 hint) must not turn a generic failure into a login block.
  auto poTokenWarning =
    extractStreamInfo("https://www.youtube.com/watch?v=POTOKEN4031", neverCancel);
  REQUIRE(!poTokenWarning.has_value());
  REQUIRE(poTokenWarning.error().category == ExtractorErrorCategory::Internal);

  configureResolver(restoreDirectory);
}

void testPlaylistOutputEdgeCasesAndPrivateVideo()
{
  const auto neverCancel = [] { return false; };
  const auto playlist = [&](std::string_view id) {
    return extractPlaylistInfo(
      std::format("https://www.youtube.com/playlist?list={}", id), neverCancel);
  };

  auto repeated = playlist("PL_REPEAT");
  REQUIRE(repeated.has_value() && repeated->has_value());
  const auto& urls = (*repeated)->videoUrls;
  REQUIRE(urls.size() == 3);
  REQUIRE(urls[0] == "https://www.youtube.com/watch?v=AAAAAAAAAAA");
  REQUIRE(urls[1] == "https://www.youtube.com/watch?v=BBBBBBBBBBB");
  REQUIRE(urls[2] == urls[0]);
  REQUIRE(!(*repeated)->partial);

  auto empty = playlist("PL_EMPTY");
  REQUIRE(!empty.has_value());
  REQUIRE(empty.error().category == ExtractorErrorCategory::Unavailable);

  auto partial = playlist("PL_PARTIAL");
  REQUIRE(partial.has_value() && partial->has_value());
  REQUIRE((*partial)->videoUrls.size() == 2);
  REQUIRE((*partial)->partial);

  auto malformed = playlist("PL_MALFORMED");
  REQUIRE(!malformed.has_value());
  REQUIRE(malformed.error().category == ExtractorErrorCategory::Internal);

  // yt-dlp appends "Sign in"/"--cookies" hints to private videos; that is not a login block.
  auto privateVideo = extractStreamInfo("https://www.youtube.com/watch?v=PRIVATEVID1", neverCancel);
  REQUIRE(!privateVideo.has_value());
  REQUIRE(privateVideo.error().category == ExtractorErrorCategory::Unavailable);
}

void testStderrClassificationEdgeCases()
{
  const auto neverCancel = [] { return false; };
  const auto failureOf = [&](std::string_view videoId) {
    auto result =
      extractStreamInfo(std::format("https://www.youtube.com/watch?v={}", videoId), neverCancel);
    REQUIRE(!result.has_value());
    return result.error();
  };

  // No final ERROR line: a PO-token 403 WARNING must not turn a crash into a login block.
  const auto signalled = failureOf("SIGNALLED01");
  REQUIRE(signalled.category == ExtractorErrorCategory::Internal);
  REQUIRE(signalled.message.contains("signal"));
  REQUIRE(failureOf("TRACEBACK01").category == ExtractorErrorCategory::Internal);

  // A missing format after per-client 429s is a rate limit, not a reason to try more candidates.
  REQUIRE(failureOf("FORMAT42901").category == ExtractorErrorCategory::RateLimited);
  // The first transient WARNING decides a generic failure, skipping the PO-token 403 hint.
  REQUIRE(failureOf("MIXEDWARN01").category == ExtractorErrorCategory::Network);

  const auto captcha = failureOf("CAPTCHAVID1");
  REQUIRE(captcha.category == ExtractorErrorCategory::Authentication);
  REQUIRE(captcha.message.contains(BOT_VERIFICATION_REQUIRED));
  REQUIRE(failureOf("MEMBERSONL1").category == ExtractorErrorCategory::Unavailable);
  REQUIRE(failureOf("IPBLOCKED01").category == ExtractorErrorCategory::RateLimited);
  // A later 429 WARNING outranks an earlier timeout WARNING.
  REQUIRE(failureOf("LATE429WARN").category == ExtractorErrorCategory::RateLimited);
  REQUIRE(failureOf("ONTHISAPP01").category == ExtractorErrorCategory::Internal);

  // The user's search text is echoed in yt-dlp's error and must not decide the category.
  auto search = searchCandidateUrls(R"(captcha" page 1: not a bot SEARCH_TIMEOUT)", neverCancel, 3);
  REQUIRE(!search.has_value());
  REQUIRE(search.error().category == ExtractorErrorCategory::Network);
  REQUIRE(!search.error().message.contains(BOT_VERIFICATION_REQUIRED));

  // A later Unavailable candidate must not hide an earlier non-permanent failure.
  auto mixed =
    resolvePreparedTrack({8, "LAST_ERROR_QUERY"}, TrackResolutionPriority::Foreground, neverCancel);
  REQUIRE(!mixed.has_value());
  REQUIRE(mixed.error().category == ExtractorErrorCategory::NoPlayableStream);
}

}  // namespace

int main(int argc, char** argv)
{
  const int fixtureResult = runFixture(argc, argv);
  if (fixtureResult >= 0)
  {
    return fixtureResult;
  }

  TemporaryDirectory temporaryDirectory;
  configureResolver(temporaryDirectory.path());
  testProcessValidationAndConcurrentCapture();
  testProcessClosesInheritedFileDescriptors();
  testProcessOutputLimitAndCancellation();
  testProcessGroupTermination();
  testProcessZeroGraceLargeOutputCapturesAll();
  testProcessLingeringPipeDoesNotReturnSilentSuccess();
  testResolverProcessPriorityAndSerialization(temporaryDirectory.path());
  testPlaylistLoadSkipsResolverLease(temporaryDirectory.path());
  testRuntimeValidationAndVideoParsing();
  testSearchErrorsAndHeaderValidation();
  testPlaylistSentinelAndNonPlaylist();
  testMediaExpiryParsing();
  testPreparedResolutionPopulatesExpiryCandidatesAndTimings();
  testCancelledPlaylistExtractionDoesNotPublishData();
  testBareElevenCharWordsSearchAndNonYouTubePlaylistIgnored();
  testRequestedFormatUnavailableClassifiesAsNoPlayableStream();
  testResolvePreparedTrackStopsFallbackOnRateLimitAndAuth(temporaryDirectory.path());
  testRateLimitedTextAndAgeRestrictedTopHitClassification(temporaryDirectory.path());
  testPlaylistOutputEdgeCasesAndPrivateVideo();
  testStderrClassificationEdgeCases();
  return 0;
}
