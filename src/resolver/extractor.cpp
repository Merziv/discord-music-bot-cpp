#include "resolver/extractor.h"

#include "core/audio_logging.h"
#include "core/cancel_predicate.h"
#include "core/config_manager.h"
#include "core/process_runner.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <rapidjson/document.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace logging = audio::logging;

namespace {

constexpr size_t MAX_RESULTS_LIMIT = 25;
constexpr size_t MAX_PLAYLIST_ENTRIES = 5000;
constexpr size_t PLAYLIST_SENTINEL_ENTRY = MAX_PLAYLIST_ENTRIES + 1;
constexpr size_t MAX_RESOLVE_STDOUT_BYTES = 8U * 1024U * 1024U;
constexpr size_t MAX_PLAYLIST_STDOUT_BYTES = 64U * 1024U * 1024U;
constexpr size_t MAX_RESOLVER_STDERR_BYTES = 512U * 1024U;
constexpr size_t MAX_INPUT_LENGTH = 4096;
constexpr size_t MAX_STREAM_URL_LENGTH = 128U * 1024U;
constexpr size_t MAX_HTTP_HEADERS = 128;
constexpr size_t MAX_HTTP_HEADER_NAME_LENGTH = 256;
constexpr size_t MAX_HTTP_HEADER_VALUE_LENGTH = 16U * 1024U;
constexpr auto RUNTIME_VERSION_TIMEOUT = std::chrono::seconds(30);
constexpr std::string_view YOUTUBE_WATCH_PREFIX = "https://www.youtube.com/watch?v=";

std::mutex resolverProcessMutex;
std::condition_variable resolverProcessChanged;
bool resolverProcessActive{false};
ExtractorRequestPriority activeResolverPriority{ExtractorRequestPriority::Speculative};
std::shared_ptr<std::atomic<bool>> activeResolverPreemption;
std::array<size_t, 3> resolverProcessWaiters{};

[[nodiscard]] constexpr size_t priorityIndex(ExtractorRequestPriority priority) noexcept
{
  return static_cast<size_t>(priority);
}

[[nodiscard]] bool hasHigherPriorityWaiter(ExtractorRequestPriority priority) noexcept
{
  for (size_t index = 0; index < priorityIndex(priority); ++index)
  {
    if (resolverProcessWaiters[index] != 0)
    {
      return true;
    }
  }
  return false;
}

class ResolverProcessLease
{
  bool _held{false};
  std::shared_ptr<std::atomic<bool>> _preemptRequested;

public:
  ResolverProcessLease() noexcept = default;
  explicit ResolverProcessLease(std::shared_ptr<std::atomic<bool>> preemptRequested) noexcept
    : _held(true), _preemptRequested(std::move(preemptRequested))
  {}

  ResolverProcessLease(const ResolverProcessLease&) = delete;
  ResolverProcessLease& operator=(const ResolverProcessLease&) = delete;

  ResolverProcessLease(ResolverProcessLease&& other) noexcept
    : _held(std::exchange(other._held, false))
    , _preemptRequested(std::move(other._preemptRequested))
  {}

  ResolverProcessLease& operator=(ResolverProcessLease&&) = delete;

  ~ResolverProcessLease()
  {
    if (!_held)
    {
      return;
    }
    {
      std::lock_guard lock(resolverProcessMutex);
      resolverProcessActive = false;
      activeResolverPreemption.reset();
    }
    resolverProcessChanged.notify_all();
  }

  [[nodiscard]] bool preemptRequested() const noexcept
  {
    return _preemptRequested && _preemptRequested->load(std::memory_order_acquire);
  }
};

[[nodiscard]] constexpr bool isAsciiAlphaNumeric(unsigned char value) noexcept
{
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z')
         || (value >= '0' && value <= '9');
}

[[nodiscard]] std::optional<ResolverProcessLease> acquireResolverProcess(
  ExtractorRequestPriority priority, const ExtractorCancelPredicate& cancelRequested)
{
  using namespace std::chrono_literals;

  std::unique_lock lock(resolverProcessMutex);
  ++resolverProcessWaiters[priorityIndex(priority)];
  while (resolverProcessActive || hasHigherPriorityWaiter(priority))
  {
    if (
      resolverProcessActive && priority == ExtractorRequestPriority::Playback
      && activeResolverPriority == ExtractorRequestPriority::Speculative
      && activeResolverPreemption)
    {
      activeResolverPreemption->store(true, std::memory_order_release);
    }
    if (isCancelRequested(cancelRequested))
    {
      --resolverProcessWaiters[priorityIndex(priority)];
      resolverProcessChanged.notify_all();
      return std::nullopt;
    }
    resolverProcessChanged.wait_for(lock, 25ms);
  }
  if (isCancelRequested(cancelRequested))
  {
    --resolverProcessWaiters[priorityIndex(priority)];
    resolverProcessChanged.notify_all();
    return std::nullopt;
  }
  --resolverProcessWaiters[priorityIndex(priority)];
  resolverProcessActive = true;
  activeResolverPriority = priority;
  activeResolverPreemption = std::make_shared<std::atomic<bool>>(false);
  return ResolverProcessLease(activeResolverPreemption);
}

[[nodiscard]] std::string lowercase(std::string_view input)
{
  std::string result(input);
  std::ranges::transform(result, result.begin(), [](unsigned char value) {
    return static_cast<char>(std::tolower(value));
  });
  return result;
}

[[nodiscard]] std::string compactDiagnostic(std::string_view diagnostic)
{
  constexpr size_t MAX_DIAGNOSTIC_LENGTH = 2048;
  std::string result;
  result.reserve(std::min(diagnostic.size(), MAX_DIAGNOSTIC_LENGTH));
  bool lastWasSpace = false;
  for (const unsigned char value : diagnostic)
  {
    if (result.size() >= MAX_DIAGNOSTIC_LENGTH)
    {
      break;
    }
    if (value == '\r' || value == '\n' || value == '\t' || value < 0x20U || value == 0x7fU)
    {
      if (!result.empty() && !lastWasSpace)
      {
        result.push_back(' ');
        lastWasSpace = true;
      }
      continue;
    }
    result.push_back(static_cast<char>(value));
    lastWasSpace = value == ' ';
  }
  while (!result.empty() && result.back() == ' ')
  {
    result.pop_back();
  }
  if (diagnostic.size() > MAX_DIAGNOSTIC_LENGTH)
  {
    result += "...";
  }
  return result;
}

[[nodiscard]] ExtractorError classifyExtractorError(std::string message)
{
  const std::string lower = lowercase(message);
  ExtractorErrorCategory category = ExtractorErrorCategory::Internal;
  if (lower == "cancelled" || lower.contains("was cancelled"))
  {
    category = ExtractorErrorCategory::Cancelled;
  }
  else if (
    lower.contains("http error 429") || lower.contains("http 429")
    || lower.contains("too many requests") || lower.contains("rate limit")
    || lower.contains("rate-limited") || lower.contains("ip is likely being blocked"))
  {
    category = ExtractorErrorCategory::RateLimited;
  }
  else if (
    lower.contains("confirm your age") || lower.contains("private video")
    || lower.contains("members-only"))
  {
    // yt-dlp appends "Sign in"/"--cookies" hints to these; they are per-video, not a login block.
    category = ExtractorErrorCategory::Unavailable;
  }
  else if (
    lower.contains("sign in") || lower.contains("login_required") || lower.contains("not a bot")
    || lower.contains("captcha") || lower.contains("cookies") || lower.contains("http error 403")
    || lower.contains("forbidden"))
  {
    category = ExtractorErrorCategory::Authentication;
  }
  else if (
    lower.contains("timed out") || lower.contains("timeout")
    || lower.contains("unable to download webpage") || lower.contains("unable to download api page")
    || lower.contains("couldn't connect") || lower.contains("could not resolve")
    || lower.contains("connection reset") || lower.contains("remote end closed")
    || lower.contains("http error 500") || lower.contains("http error 502")
    || lower.contains("http error 503") || lower.contains("http error 504"))
  {
    category = ExtractorErrorCategory::Network;
  }
  else if (
    lower.contains("requested format is not available") || lower.contains("no video formats found")
    || lower.contains("no playable stream") || lower.contains("missing media url"))
  {
    category = ExtractorErrorCategory::NoPlayableStream;
  }
  else if (lower.contains("on this app"))
  {
    // "Not available on this app" blames the player client, not the video.
    category = ExtractorErrorCategory::Internal;
  }
  else if (
    lower.contains("video unavailable") || lower.contains("is unavailable")
    || lower.contains("not available") || lower.contains("has been removed")
    || lower.contains("no videos found") || lower.contains("playlist is empty")
    || lower.contains("in your country") || lower.contains("drm protected")
    || lower.contains("live event will begin") || lower.contains("premieres in"))
  {
    category = ExtractorErrorCategory::Unavailable;
  }
  else if (
    lower.contains("unsupported url") || lower.contains("invalid url")
    || lower.contains("invalid youtube") || lower.contains("input is empty")
    || lower.contains("input is too long") || lower.contains("input is invalid"))
  {
    category = ExtractorErrorCategory::InvalidInput;
  }
  return ExtractorError{.category = category, .message = std::move(message)};
}

// yt-dlp names a failed search `query "<user text>" page N: `; that text must not classify.
[[nodiscard]] std::string_view withoutSearchQuery(std::string_view line)
{
  const size_t query = line.find("query \"");
  const size_t page = line.rfind("\" page ");
  if (query == std::string_view::npos || page == std::string_view::npos || page < query)
  {
    return line;
  }
  const size_t colon = line.find(": ", page);
  return colon == std::string_view::npos ? line : line.substr(colon + 2);
}

// yt-dlp prints WARNING lines (often with retried HTTP errors) before the ERROR that ended
// the run; only that last ERROR line describes the failure.
[[nodiscard]] std::string finalErrorLine(std::string_view text)
{
  std::optional<std::string_view> last;
  std::string unlabelled;
  for (const auto part : std::views::split(text, '\n'))
  {
    const std::string_view line(part.begin(), part.end());
    if (line.starts_with("ERROR:"))
    {
      last = withoutSearchQuery(line);
    }
    else if (!line.starts_with("WARNING:"))
    {
      unlabelled += withoutSearchQuery(line);
      unlabelled += '\n';
    }
  }
  // Without an ERROR line (e.g. a Python traceback), WARNINGs such as PO-token 403 hints are noise.
  return last ? std::string(*last) : unlabelled;
}

template<typename Predicate>
[[nodiscard]] std::optional<ExtractorError>
  firstMatchingLine(std::string_view text, const Predicate& accept)
{
  for (const auto part : std::views::split(text, '\n'))
  {
    const std::string_view line(part.begin(), part.end());
    if (auto error = classifyExtractorError(std::string(withoutSearchQuery(line))); accept(error))
    {
      return error;
    }
  }
  return std::nullopt;
}

[[nodiscard]] ExtractorError processFailure(const ProcessRunResult& result)
{
  switch (result.termination)
  {
    case ProcessTermination::Cancelled:
      return classifyExtractorError("Cancelled");
    case ProcessTermination::TimedOut:
      return classifyExtractorError("yt-dlp resolver timed out");
    case ProcessTermination::OutputLimitExceeded:
      return classifyExtractorError("yt-dlp exceeded its bounded output limit");
    case ProcessTermination::Exited:
      break;
  }
  if (result.signalNumber != 0)
  {
    // A killed yt-dlp (OOM, crash) printed no final ERROR, so its WARNING lines prove nothing.
    return ExtractorError{
      .category = ExtractorErrorCategory::Internal,
      .message = std::format(
        "yt-dlp terminated by signal {} (internal resolver failure)", result.signalNumber),
    };
  }

  auto classified = classifyExtractorError(
    result.stderrText.empty() ? std::string("yt-dlp failed") : finalErrorLine(result.stderrText));
  const bool genericFailure =
    classified.category == ExtractorErrorCategory::Internal
    && classified.message.contains("Failed to extract any player response");
  if (genericFailure || classified.category == ExtractorErrorCategory::NoPlayableStream)
  {
    // yt-dlp prints per-client 429s and timeouts it retried only as WARNING lines. A 429 wins,
    // even after a missing format; other WARNINGs (PO-token 403 hints) are noise.
    auto warned = firstMatchingLine(result.stderrText, [](const ExtractorError& line) {
      return line.category == ExtractorErrorCategory::RateLimited;
    });
    if (!warned && genericFailure)
    {
      warned = firstMatchingLine(
        result.stderrText, [](const ExtractorError& line) { return line.retryable(); });
    }
    if (warned)
    {
      classified = std::move(*warned);
    }
  }
  const std::string lower = lowercase(classified.message);
  std::string_view summary = "internal resolver failure";
  switch (classified.category)
  {
    case ExtractorErrorCategory::Cancelled:
      summary = "cancelled";
      break;
    case ExtractorErrorCategory::Network:
      summary = "network failure";
      break;
    case ExtractorErrorCategory::RateLimited:
      summary = "rate limited by upstream";
      break;
    case ExtractorErrorCategory::Authentication:
      summary = lower.contains("not a bot") || lower.contains("captcha") ? BOT_VERIFICATION_REQUIRED
                                                                         : "sign-in required";
      break;
    case ExtractorErrorCategory::Unavailable:
      summary = "media unavailable";
      break;
    case ExtractorErrorCategory::InvalidInput:
      summary = "invalid input";
      break;
    case ExtractorErrorCategory::NoPlayableStream:
      summary = "no playable stream";
      break;
    case ExtractorErrorCategory::Internal:
      break;
  }
  classified.message = std::format("yt-dlp exited with code {} ({})", result.exitCode, summary);
  return classified;
}

enum class ResolverOperation
{
  Resolve,
  Playlist
};

[[nodiscard]] std::vector<std::pair<std::string, std::string>> isolatedResolverEnvironment()
{
  return {
    {"PATH", "/usr/bin:/bin"},
    {"LANG", "C.UTF-8"},
    {"LC_ALL", "C.UTF-8"},
    {"PYTHONNOUSERSITE", "1"},
    {"PYTHONSAFEPATH", "1"},
    {"PYTHONDONTWRITEBYTECODE", "1"},
  };
}

[[nodiscard]] std::expected<ProcessRunResult, ExtractorError> invokeYtDlp(
  std::vector<std::string> taskArguments,
  ResolverOperation operation,
  ExtractorRequestPriority priority,
  const ExtractorCancelPredicate& cancelRequested)
{
  if (isCancelRequested(cancelRequested))
  {
    return std::unexpected(classifyExtractorError("Cancelled"));
  }
  // Flat playlist loads run no Deno or cache writes; leasing would stall the next track's resolve.
  auto processLease = operation == ResolverOperation::Playlist
                        ? std::optional<ResolverProcessLease>(std::in_place)
                        : acquireResolverProcess(priority, cancelRequested);
  if (!processLease)
  {
    return std::unexpected(classifyExtractorError("Cancelled"));
  }
  try
  {
    const auto& resolverConfig = config::youtubeResolverConfig();
    const std::filesystem::path cacheRoot(resolverConfig.cachePath);
    std::vector<std::string> arguments{
      "--ignore-config",
      "--no-plugin-dirs",
      "--no-js-runtimes",
      "--js-runtimes",
      std::format("deno:{}", resolverConfig.denoPath),
      "--no-remote-components",
      "--no-colors",
      "--no-progress",
      "--newline",
      "--socket-timeout",
      "12",
      "--extractor-retries",
      "1",
      "--cache-dir",
      (cacheRoot / "yt-dlp").string(),
    };
    if (resolverConfig.forceIpv4)
    {
      arguments.emplace_back("-4");
    }
    if (!resolverConfig.playerClients.empty())
    {
      arguments.emplace_back("--extractor-args");
      arguments.push_back(std::format("youtube:player_client={}", resolverConfig.playerClients));
    }
    arguments.reserve(arguments.size() + taskArguments.size());
    arguments.insert(
      arguments.end(),
      std::make_move_iterator(taskArguments.begin()),
      std::make_move_iterator(taskArguments.end()));

    auto environment = isolatedResolverEnvironment();
    environment.emplace_back("DENO_DIR", (cacheRoot / "deno").string());
    environment.emplace_back("XDG_CACHE_HOME", cacheRoot.string());

    const ExtractorCancelPredicate effectiveCancellation = [&cancelRequested, &processLease] {
      return processLease->preemptRequested() || isCancelRequested(cancelRequested);
    };
    auto result = runProcess(
      ProcessRunRequest{
        .executable = resolverConfig.ytDlpPath,
        .arguments = std::move(arguments),
        .environmentOverrides = std::move(environment),
        .timeout = operation == ResolverOperation::Playlist ? resolverConfig.playlistTimeout
                                                            : resolverConfig.resolveTimeout,
        .terminateGracePeriod = std::chrono::milliseconds(750),
        .maxStdoutBytes = operation == ResolverOperation::Playlist ? MAX_PLAYLIST_STDOUT_BYTES
                                                                   : MAX_RESOLVE_STDOUT_BYTES,
        .maxStderrBytes = MAX_RESOLVER_STDERR_BYTES,
        .cancelRequested = effectiveCancellation,
      });
    if (!result)
    {
      return std::unexpected(classifyExtractorError(
        std::format("Failed to execute yt-dlp resolver: {}", result.error())));
    }
    return std::move(*result);
  }
  catch (const std::exception& error)
  {
    return std::unexpected(
      classifyExtractorError(std::format("Failed to configure yt-dlp resolver: {}", error.what())));
  }
}

[[nodiscard]] std::optional<std::string> jsonString(const rapidjson::Value& object, const char* key)
{
  if (object.IsObject() && object.HasMember(key) && object[key].IsString())
  {
    return std::string(object[key].GetString(), object[key].GetStringLength());
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<bool> jsonBool(const rapidjson::Value& object, const char* key)
{
  if (object.IsObject() && object.HasMember(key) && object[key].IsBool())
  {
    return object[key].GetBool();
  }
  return std::nullopt;
}

[[nodiscard]] std::expected<rapidjson::Document, std::string> parseJsonObject(std::string_view text)
{
  rapidjson::Document document;
  document.Parse(text.data(), text.size());
  if (document.HasParseError() || !document.IsObject())
  {
    return std::unexpected("yt-dlp returned malformed JSON");
  }
  return document;
}

[[nodiscard]] bool isValidVideoId(std::string_view id) noexcept
{
  return id.size() == 11 && std::ranges::all_of(id, [](unsigned char value) {
           return isAsciiAlphaNumeric(value) || value == '_' || value == '-';
         });
}

[[nodiscard]] std::string percentDecode(std::string_view input)
{
  auto hexDigit = [](char value) -> int {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
  };
  std::string result;
  result.reserve(input.size());
  for (size_t index = 0; index < input.size(); ++index)
  {
    if (input[index] == '%' && index + 2 < input.size())
    {
      const int high = hexDigit(input[index + 1]);
      const int low = hexDigit(input[index + 2]);
      if (high >= 0 && low >= 0)
      {
        result.push_back(static_cast<char>((high << 4) | low));
        index += 2;
        continue;
      }
    }
    result.push_back(input[index] == '+' ? ' ' : input[index]);
  }
  return result;
}

struct ParsedYouTubeUrl
{
  bool shortHost{false};
  std::string_view path;
};

[[nodiscard]] std::optional<ParsedYouTubeUrl> parseYouTubeUrl(std::string_view input)
{
  if (input.starts_with("https://"))
  {
    input.remove_prefix(8);
  }
  else if (input.starts_with("http://"))
  {
    input.remove_prefix(7);
  }

  const size_t authorityEnd = input.find_first_of("/?#");
  std::string_view authority = input.substr(0, authorityEnd);
  if (authority.empty() || authority.contains('@'))
  {
    return std::nullopt;
  }
  if (const size_t port = authority.rfind(':'); port != std::string_view::npos)
  {
    const std::string_view portNumber = authority.substr(port + 1);
    if (portNumber.empty() || !std::ranges::all_of(portNumber, [](unsigned char value) {
          return value >= '0' && value <= '9';
        }))
    {
      return std::nullopt;
    }
    authority = authority.substr(0, port);
  }

  const std::string host = lowercase(authority);
  const bool shortHost = host == "youtu.be" || host == "www.youtu.be";
  const bool youtubeHost = host == "youtube.com" || host.ends_with(".youtube.com")
                           || host == "youtube-nocookie.com"
                           || host.ends_with(".youtube-nocookie.com");
  if (!shortHost && !youtubeHost)
  {
    return std::nullopt;
  }

  std::string_view path;
  if (authorityEnd != std::string_view::npos && input[authorityEnd] == '/')
  {
    path = input.substr(authorityEnd);
    if (const size_t pathEnd = path.find_first_of("?#"); pathEnd != std::string_view::npos)
    {
      path = path.substr(0, pathEnd);
    }
  }
  return ParsedYouTubeUrl{.shortHost = shortHost, .path = path};
}

[[nodiscard]] std::optional<std::string>
  videoIdFromPath(std::string_view path, std::string_view prefix)
{
  if (!path.starts_with(prefix))
  {
    return std::nullopt;
  }
  std::string_view value = path.substr(prefix.size());
  if (const size_t slash = value.find('/'); slash != std::string_view::npos)
  {
    value = value.substr(0, slash);
  }
  const std::string decoded = percentDecode(value);
  return isValidVideoId(decoded) ? std::optional<std::string>(decoded) : std::nullopt;
}

[[nodiscard]] std::optional<std::string> extractVideoId(std::string_view input)
{
  const auto parsed = parseYouTubeUrl(input);
  if (!parsed)
  {
    return std::nullopt;
  }
  if (parsed->shortHost)
  {
    return videoIdFromPath(parsed->path, "/");
  }
  if (parsed->path == "/watch" || parsed->path == "/watch/")
  {
    if (auto id = extractUrlQueryParameter(input, "v"); id && isValidVideoId(*id))
    {
      return id;
    }
  }
  for (const std::string_view prefix : {"/shorts/", "/live/", "/embed/", "/v/"})
  {
    if (auto id = videoIdFromPath(parsed->path, prefix))
    {
      return id;
    }
  }
  return std::nullopt;
}

[[nodiscard]] bool isLikelyUrl(std::string_view input) noexcept
{
  return input.starts_with("http://") || input.starts_with("https://")
         || input.starts_with("www.youtube.com/") || input.starts_with("youtube.com/")
         || input.starts_with("www.youtu.be/") || input.starts_with("youtu.be/");
}

[[nodiscard]] std::optional<std::string> canonicalVideoUrl(std::string_view input)
{
  if (auto id = extractVideoId(input))
  {
    return std::format("{}{}", YOUTUBE_WATCH_PREFIX, *id);
  }
  return std::nullopt;
}

[[nodiscard]] bool isValidPlaylistId(std::string_view id) noexcept
{
  return !id.empty() && id.size() <= 256 && std::ranges::all_of(id, [](unsigned char value) {
    return isAsciiAlphaNumeric(value) || value == '_' || value == '-';
  });
}

[[nodiscard]] std::optional<std::string> extractPlaylistId(std::string_view input)
{
  if (!parseYouTubeUrl(input))
  {
    return std::nullopt;
  }
  auto id = extractUrlQueryParameter(input, "list");
  return id && isValidPlaylistId(*id) ? id : std::nullopt;
}

[[nodiscard]] bool isValidHttpUrl(std::string_view url) noexcept
{
  return !url.empty() && url.size() <= MAX_STREAM_URL_LENGTH
         && (url.starts_with("https://") || url.starts_with("http://"))
         && std::ranges::none_of(
           url, [](unsigned char value) { return value < 0x20U || value == 0x7fU; });
}

[[nodiscard]] bool isHttpTokenCharacter(unsigned char value) noexcept
{
  return isAsciiAlphaNumeric(value)
         || std::string_view("!#$%&'*+-.^_`|~").contains(static_cast<char>(value));
}

[[nodiscard]] std::expected<std::vector<HttpHeader>, std::string>
  parseHttpHeaders(const rapidjson::Value& selected, const rapidjson::Value& root)
{
  const rapidjson::Value* headers = nullptr;
  if (
    selected.IsObject() && selected.HasMember("http_headers")
    && selected["http_headers"].IsObject())
  {
    headers = &selected["http_headers"];
  }
  else if (root.IsObject() && root.HasMember("http_headers") && root["http_headers"].IsObject())
  {
    headers = &root["http_headers"];
  }

  std::vector<HttpHeader> result;
  if (headers == nullptr)
  {
    return result;
  }
  if (headers->MemberCount() > MAX_HTTP_HEADERS)
  {
    return std::unexpected("yt-dlp returned too many HTTP headers");
  }
  result.reserve(headers->MemberCount());
  for (const auto& member : headers->GetObject())
  {
    if (!member.value.IsString())
    {
      return std::unexpected("yt-dlp returned a non-string HTTP header value");
    }
    std::string name(member.name.GetString(), member.name.GetStringLength());
    std::string value(member.value.GetString(), member.value.GetStringLength());
    const bool validName = !name.empty() && name.size() <= MAX_HTTP_HEADER_NAME_LENGTH
                           && std::ranges::all_of(name, isHttpTokenCharacter);
    const bool validValue = value.size() <= MAX_HTTP_HEADER_VALUE_LENGTH
                            && std::ranges::none_of(value, [](unsigned char byte) {
                                 return byte < 0x20U || byte == 0x7fU;
                               });
    if (!validName || !validValue)
    {
      return std::unexpected("yt-dlp returned an unsafe HTTP header");
    }
    result.push_back(HttpHeader{.name = std::move(name), .value = std::move(value)});
  }
  return result;
}

[[nodiscard]] const rapidjson::Value* selectedFormat(const rapidjson::Value& root)
{
  if (root.IsObject() && root.HasMember("url") && root["url"].IsString())
  {
    return &root;
  }
  if (
    root.IsObject() && root.HasMember("requested_downloads")
    && root["requested_downloads"].IsArray())
  {
    for (const auto& format : root["requested_downloads"].GetArray())
    {
      if (format.IsObject() && format.HasMember("url") && format["url"].IsString())
      {
        return &format;
      }
    }
  }
  return nullptr;
}

[[nodiscard]] std::expected<ExtractedInfo, ExtractorError>
  parseVideoValue(const rapidjson::Value& root, std::string_view fallbackWebpageUrl)
{
  const rapidjson::Value* format = selectedFormat(root);
  if (format == nullptr)
  {
    return std::unexpected(classifyExtractorError("yt-dlp returned no playable stream"));
  }
  auto url = jsonString(*format, "url");
  if (!url || !isValidHttpUrl(*url))
  {
    return std::unexpected(
      classifyExtractorError("yt-dlp returned an invalid or missing media URL"));
  }
  auto headers = parseHttpHeaders(*format, root);
  if (!headers)
  {
    return std::unexpected(classifyExtractorError(headers.error()));
  }

  ExtractedInfo info;
  info.stream.url = std::move(*url);
  info.stream.httpHeaders = std::move(*headers);
  info.stream.formatId = jsonString(*format, "format_id")
                           .or_else([&] { return jsonString(root, "format_id"); })
                           .value_or("");
  info.stream.protocol = jsonString(*format, "protocol")
                           .or_else([&] { return jsonString(root, "protocol"); })
                           .value_or("");
  info.title = jsonString(root, "title").value_or("YouTube video");
  info.webpageUrl = jsonString(root, "webpage_url")
                      .or_else([&] { return jsonString(root, "original_url"); })
                      .value_or(std::string(fallbackWebpageUrl));
  if (!isValidHttpUrl(info.webpageUrl))
  {
    info.webpageUrl = std::string(fallbackWebpageUrl);
  }
  info.isLive = jsonBool(root, "is_live").value_or(false)
                || jsonString(root, "live_status").value_or("") == "is_live";
  return info;
}

[[nodiscard]] std::expected<ExtractedInfo, ExtractorError>
  parseVideoResult(std::string_view json, std::string_view fallbackWebpageUrl)
{
  auto document = parseJsonObject(json);
  if (!document)
  {
    return std::unexpected(classifyExtractorError(document.error()));
  }
  return parseVideoValue(*document, fallbackWebpageUrl);
}

[[nodiscard]] std::optional<std::string> entryVideoUrl(const rapidjson::Value& entry)
{
  if (!entry.IsObject())
  {
    return std::nullopt;
  }
  if (auto id = jsonString(entry, "id"); id && isValidVideoId(*id))
  {
    return std::format("{}{}", YOUTUBE_WATCH_PREFIX, *id);
  }
  for (const char* key : {"webpage_url", "original_url", "url"})
  {
    if (auto value = jsonString(entry, key))
    {
      if (auto url = canonicalVideoUrl(*value))
      {
        return url;
      }
      if (isValidVideoId(*value))
      {
        return std::format("{}{}", YOUTUBE_WATCH_PREFIX, *value);
      }
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::expected<std::vector<std::string>, ExtractorError>
  parseSearchResult(std::string_view json, size_t maxResults)
{
  auto document = parseJsonObject(json);
  if (!document)
  {
    return std::unexpected(classifyExtractorError(document.error()));
  }
  if (!document->HasMember("entries") || !(*document)["entries"].IsArray())
  {
    return std::unexpected(classifyExtractorError("yt-dlp search JSON is missing entries"));
  }
  std::vector<std::string> urls;
  urls.reserve(maxResults);
  std::unordered_set<std::string> seen;
  seen.reserve(maxResults * 2);
  for (const auto& entry : (*document)["entries"].GetArray())
  {
    if (auto url = entryVideoUrl(entry); url && seen.insert(*url).second)
    {
      urls.push_back(std::move(*url));
      if (urls.size() >= maxResults)
      {
        break;
      }
    }
  }
  return urls;
}

// `ytsearch1:` wraps the fully extracted video in a single-entry playlist.
[[nodiscard]] std::expected<ExtractedInfo, ExtractorError>
  parseSearchVideoResult(std::string_view json)
{
  auto document = parseJsonObject(json);
  if (!document)
  {
    return std::unexpected(classifyExtractorError(document.error()));
  }
  if (!document->HasMember("entries") || !(*document)["entries"].IsArray())
  {
    return parseVideoValue(*document, "");
  }

  std::optional<ExtractorError> lastError;
  for (const auto& entry : (*document)["entries"].GetArray())
  {
    if (!entry.IsObject())
    {
      continue;
    }
    auto info = parseVideoValue(entry, entryVideoUrl(entry).value_or(std::string{}));
    if (info)
    {
      return info;
    }
    lastError = std::move(info.error());
  }
  return std::unexpected(
    lastError.value_or(classifyExtractorError("yt-dlp search returned no playable entries")));
}

struct ParsedPlaylist
{
  PlaylistInfo info;
  bool malformedLine{false};
};

[[nodiscard]] ParsedPlaylist parsePlaylistOutput(std::string_view output)
{
  ParsedPlaylist parsed;
  parsed.info.playlistTitle = "YouTube Playlist";
  size_t outputEntries = 0;
  size_t position = 0;
  while (position < output.size())
  {
    const size_t newline = output.find('\n', position);
    std::string_view line = output.substr(
      position, newline == std::string_view::npos ? std::string_view::npos : newline - position);
    if (!line.empty() && line.back() == '\r')
    {
      line.remove_suffix(1);
    }
    position = newline == std::string_view::npos ? output.size() : newline + 1;
    if (line.empty())
    {
      continue;
    }
    auto entry = parseJsonObject(line);
    if (!entry)
    {
      parsed.malformedLine = true;
      continue;
    }
    ++outputEntries;
    if (parsed.info.playlistTitle == "YouTube Playlist")
    {
      parsed.info.playlistTitle = jsonString(*entry, "playlist_title")
                                    .or_else([&] { return jsonString(*entry, "playlist"); })
                                    .value_or(parsed.info.playlistTitle);
    }
    // Repeated entries stay: a playlist may list the same track twice on purpose.
    if (
      auto url = entryVideoUrl(*entry); url && parsed.info.videoUrls.size() < MAX_PLAYLIST_ENTRIES)
    {
      parsed.info.videoUrls.push_back(std::move(*url));
    }
  }
  parsed.info.partial = outputEntries >= PLAYLIST_SENTINEL_ENTRY;
  return parsed;
}

[[nodiscard]] std::expected<void, ExtractorError> validateInput(std::string_view input)
{
  if (input.empty())
  {
    return std::unexpected(classifyExtractorError("Resolver input is empty"));
  }
  if (input.size() > MAX_INPUT_LENGTH)
  {
    return std::unexpected(classifyExtractorError("Resolver input is too long"));
  }
  if (input.find('\0') != std::string_view::npos)
  {
    return std::unexpected(classifyExtractorError("Resolver input is invalid"));
  }
  return {};
}

[[nodiscard]] std::optional<std::array<int, 3>>
  parseVersionTriple(std::string_view output, std::string_view prefix)
{
  const size_t prefixPosition = output.find(prefix);
  if (prefixPosition == std::string_view::npos)
  {
    return std::nullopt;
  }
  size_t position = prefixPosition + prefix.size();
  std::array<int, 3> version{};
  for (size_t component = 0; component < version.size(); ++component)
  {
    if (position >= output.size() || output[position] < '0' || output[position] > '9')
    {
      return std::nullopt;
    }
    int value = 0;
    while (position < output.size() && output[position] >= '0' && output[position] <= '9')
    {
      const int digit = output[position] - '0';
      if (value > 100000 || value > (std::numeric_limits<int>::max() - digit) / 10)
      {
        return std::nullopt;
      }
      value = value * 10 + digit;
      ++position;
    }
    version[component] = value;
    if (component + 1 < version.size())
    {
      if (position >= output.size() || output[position] != '.')
      {
        return std::nullopt;
      }
      ++position;
    }
  }
  return version;
}

[[nodiscard]] std::expected<void, ExtractorError>
  verifyCacheDirectory(const std::filesystem::path& cacheRoot)
{
  std::error_code error;
  std::filesystem::create_directories(cacheRoot / "yt-dlp", error);
  if (error)
  {
    return std::unexpected(classifyExtractorError(
      std::format(
        "Failed to create resolver cache directory '{}': {}",
        cacheRoot.string(),
        error.message())));
  }
  std::filesystem::create_directories(cacheRoot / "deno", error);
  if (error)
  {
    return std::unexpected(classifyExtractorError(
      std::format(
        "Failed to create Deno cache directory '{}': {}", cacheRoot.string(), error.message())));
  }

  const std::filesystem::path probe =
    cacheRoot
    / std::format(
      ".write-probe-{}-{}",
      ::getpid(),
      std::chrono::steady_clock::now().time_since_epoch().count());
  const int descriptor = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (descriptor < 0)
  {
    return std::unexpected(classifyExtractorError(
      std::format(
        "Resolver cache directory '{}' is not writable: {}",
        cacheRoot.string(),
        std::strerror(errno))));
  }
  (void)::close(descriptor);
  if (::unlink(probe.c_str()) < 0)
  {
    return std::unexpected(classifyExtractorError(
      std::format(
        "Failed to remove resolver cache write probe '{}': {}",
        probe.string(),
        std::strerror(errno))));
  }
  return {};
}

[[nodiscard]] std::expected<ProcessRunResult, ExtractorError> runVersionCommand(
  std::string executable, std::string_view runtimeName, std::vector<std::string> arguments)
{
  auto result = runProcess(
    ProcessRunRequest{
      .executable = std::move(executable),
      .arguments = std::move(arguments),
      .environmentOverrides = isolatedResolverEnvironment(),
      .timeout = RUNTIME_VERSION_TIMEOUT,
      .terminateGracePeriod = std::chrono::milliseconds(500),
      .maxStdoutBytes = 64U * 1024U,
      .maxStderrBytes = 64U * 1024U,
      .cancelRequested = {},
    });
  if (!result)
  {
    return std::unexpected(classifyExtractorError(
      std::format("{} version check failed: {}", runtimeName, result.error())));
  }
  if (!result->succeeded())
  {
    auto error = processFailure(*result);
    error.message = std::format("{} version check failed: {}", runtimeName, error.message);
    return std::unexpected(std::move(error));
  }
  return std::move(*result);
}

}  // namespace

std::expected<void, ExtractorError> validateResolverRuntime()
{
  try
  {
    const auto& resolverConfig = config::youtubeResolverConfig();
    if (auto cache = verifyCacheDirectory(resolverConfig.cachePath); !cache)
    {
      return std::unexpected(cache.error());
    }

    auto ytDlp = runVersionCommand(
      resolverConfig.ytDlpPath, "yt-dlp", {"--ignore-config", "--no-plugin-dirs", "--version"});
    if (!ytDlp)
    {
      return std::unexpected(ytDlp.error());
    }
    const auto ytDlpVersion = parseVersionTriple(ytDlp->stdoutText, "");
    if (!ytDlpVersion || *ytDlpVersion < std::array<int, 3>{2026, 8, 19})
    {
      return std::unexpected(classifyExtractorError(
        std::format(
          "yt-dlp 2026.08.19 or newer is required; found '{}'",
          compactDiagnostic(ytDlp->stdoutText))));
    }

    auto deno = runVersionCommand(resolverConfig.denoPath, "Deno", {"--version"});
    if (!deno)
    {
      return std::unexpected(deno.error());
    }
    const auto denoVersion = parseVersionTriple(deno->stdoutText, "deno ");
    if (!denoVersion || *denoVersion < std::array<int, 3>{2, 3, 0})
    {
      return std::unexpected(classifyExtractorError(
        std::format(
          "Deno 2.3 or newer is required; found '{}'", compactDiagnostic(deno->stdoutText))));
    }
    logging::info(
      "YouTube resolver runtime validated: yt-dlp {}, Deno {}",
      compactDiagnostic(ytDlp->stdoutText),
      compactDiagnostic(deno->stdoutText.substr(0, deno->stdoutText.find('\n'))));
    return {};
  }
  catch (const std::exception& error)
  {
    return std::unexpected(
      classifyExtractorError(std::format("Failed to validate resolver runtime: {}", error.what())));
  }
}

std::expected<std::vector<std::string>, ExtractorError> searchCandidateUrls(
  std::string_view query,
  const ExtractorCancelPredicate& cancelRequested,
  size_t maxResults,
  ExtractorRequestPriority priority)
{
  if (auto valid = validateInput(query); !valid)
  {
    return std::unexpected(valid.error());
  }
  if (isCancelRequested(cancelRequested))
  {
    return std::unexpected(classifyExtractorError("Cancelled"));
  }
  if (maxResults == 0)
  {
    return std::vector<std::string>{};
  }
  if (maxResults > MAX_RESULTS_LIMIT)
  {
    logging::debug("maxResults {} clamped to {}", maxResults, MAX_RESULTS_LIMIT);
    maxResults = MAX_RESULTS_LIMIT;
  }
  if (auto directUrl = canonicalVideoUrl(query))
  {
    return std::vector<std::string>{std::move(*directUrl)};
  }
  if (isLikelyUrl(query))
  {
    return std::unexpected(classifyExtractorError("Invalid YouTube video URL"));
  }

  auto process = invokeYtDlp(
    {"--flat-playlist",
     "--playlist-end",
     std::to_string(maxResults),
     "--dump-single-json",
     "--skip-download",
     "--",
     std::format("ytsearch{}:{}", maxResults, query)},
    ResolverOperation::Resolve,
    priority,
    cancelRequested);
  if (!process)
  {
    return std::unexpected(process.error());
  }
  if (!process->succeeded())
  {
    return std::unexpected(processFailure(*process));
  }
  auto urls = parseSearchResult(process->stdoutText, maxResults);
  if (!urls)
  {
    return std::unexpected(urls.error());
  }
  logging::info("Search returned {} candidate URLs", urls->size());
  return urls;
}

std::optional<std::string>
  extractUrlQueryParameter(std::string_view input, std::string_view name)
{
  const size_t questionMark = input.find('?');
  const size_t fragment = input.find('#');
  if (
    questionMark == std::string_view::npos
    || (fragment != std::string_view::npos && fragment < questionMark))
  {
    return std::nullopt;
  }
  const std::string_view query = input.substr(
    questionMark + 1,
    fragment == std::string_view::npos ? std::string_view::npos : fragment - questionMark - 1);
  size_t position = 0;
  while (position <= query.size())
  {
    const size_t ampersand = query.find('&', position);
    const std::string_view field = query.substr(
      position,
      ampersand == std::string_view::npos ? std::string_view::npos : ampersand - position);
    const size_t equals = field.find('=');
    if (field.substr(0, equals) == name)
    {
      return equals == std::string_view::npos
               ? std::optional<std::string>(std::string{})
               : std::optional<std::string>(percentDecode(field.substr(equals + 1)));
    }
    if (ampersand == std::string_view::npos)
    {
      break;
    }
    position = ampersand + 1;
  }
  return std::nullopt;
}

bool isSearchQuery(std::string_view query)
{
  return !canonicalVideoUrl(query).has_value() && !isLikelyUrl(query);
}

std::expected<ExtractedInfo, ExtractorError> resolveSearchQueryDirect(
  std::string_view query,
  const ExtractorCancelPredicate& cancelRequested,
  ExtractorRequestPriority priority)
{
  if (auto valid = validateInput(query); !valid)
  {
    return std::unexpected(valid.error());
  }
  if (isCancelRequested(cancelRequested))
  {
    return std::unexpected(classifyExtractorError("Cancelled"));
  }
  if (!isSearchQuery(query))
  {
    return std::unexpected(classifyExtractorError("Invalid YouTube search query"));
  }

  auto process = invokeYtDlp(
    {"--format",
     "bestaudio/best",
     "--dump-single-json",
     "--skip-download",
     "--",
     std::format("ytsearch1:{}", query)},
    ResolverOperation::Resolve,
    priority,
    cancelRequested);
  if (!process)
  {
    return std::unexpected(process.error());
  }
  if (!process->succeeded())
  {
    return std::unexpected(processFailure(*process));
  }
  auto info = parseSearchVideoResult(process->stdoutText);
  if (!info)
  {
    return std::unexpected(info.error());
  }
  if (!isValidHttpUrl(info->webpageUrl))
  {
    return std::unexpected(
      classifyExtractorError("yt-dlp search result is missing a usable video URL"));
  }
  logging::info(
    "Search resolved '{}' in one pass to format '{}' (protocol '{}'). Title: {}",
    query,
    info->stream.formatId,
    info->stream.protocol,
    info->title);
  return info;
}

std::expected<ExtractedInfo, ExtractorError> extractStreamInfo(
  std::string_view videoUrl,
  const ExtractorCancelPredicate& cancelRequested,
  ExtractorRequestPriority priority)
{
  if (auto valid = validateInput(videoUrl); !valid)
  {
    return std::unexpected(valid.error());
  }
  if (isCancelRequested(cancelRequested))
  {
    return std::unexpected(classifyExtractorError("Cancelled"));
  }

  const std::optional<std::string> target = canonicalVideoUrl(videoUrl);
  if (!target)
  {
    return std::unexpected(classifyExtractorError("Invalid YouTube video URL"));
  }

  auto process = invokeYtDlp(
    {"--no-playlist",
     "--format",
     "bestaudio/best",
     "--dump-single-json",
     "--skip-download",
     "--",
     *target},
    ResolverOperation::Resolve,
    priority,
    cancelRequested);
  if (!process)
  {
    return std::unexpected(process.error());
  }
  if (!process->succeeded())
  {
    return std::unexpected(processFailure(*process));
  }
  auto info = parseVideoResult(process->stdoutText, *target);
  if (!info)
  {
    return std::unexpected(info.error());
  }
  logging::info(
    "Selected yt-dlp format '{}' (protocol '{}'). Title: {}",
    info->stream.formatId,
    info->stream.protocol,
    info->title);
  return info;
}

std::expected<std::optional<PlaylistInfo>, ExtractorError>
  extractPlaylistInfo(std::string_view query, const ExtractorCancelPredicate& cancelRequested)
{
  if (auto valid = validateInput(query); !valid)
  {
    return std::unexpected(valid.error());
  }
  auto playlistId = extractPlaylistId(query);
  if (!playlistId)
  {
    return std::optional<PlaylistInfo>{};
  }
  if (canonicalVideoUrl(query))
  {
    return std::optional<PlaylistInfo>{};
  }
  if (isCancelRequested(cancelRequested))
  {
    return std::unexpected(classifyExtractorError("Cancelled"));
  }

  logging::info("Detected playlist URL, extracting entries with yt-dlp...");
  const std::string playlistUrl =
    std::format("https://www.youtube.com/playlist?list={}", *playlistId);
  auto process = invokeYtDlp(
    {"--flat-playlist",
     "--lazy-playlist",
     "--ignore-errors",
     "--playlist-end",
     std::to_string(PLAYLIST_SENTINEL_ENTRY),
     "--dump-json",
     "--skip-download",
     "--",
     playlistUrl},
    ResolverOperation::Playlist,
    ExtractorRequestPriority::Command,
    cancelRequested);
  if (!process)
  {
    return std::unexpected(process.error());
  }
  if (
    process->termination == ProcessTermination::Cancelled
    || process->termination == ProcessTermination::OutputLimitExceeded)
  {
    return std::unexpected(processFailure(*process));
  }

  ParsedPlaylist parsed = parsePlaylistOutput(process->stdoutText);
  if (parsed.malformedLine && process->succeeded())
  {
    return std::unexpected(classifyExtractorError("yt-dlp returned malformed playlist JSON"));
  }
  if (parsed.info.videoUrls.empty())
  {
    if (!process->succeeded())
    {
      return std::unexpected(processFailure(*process));
    }
    return std::unexpected(
      ExtractorError{
        .category = ExtractorErrorCategory::Unavailable,
        .message = "Playlist is empty or unavailable",
      });
  }
  if (!process->succeeded())
  {
    parsed.info.partial = true;
    logging::warn(
      "Playlist resolver stopped after {} usable entries: {}",
      parsed.info.videoUrls.size(),
      processFailure(*process).message);
  }
  logging::info(
    "Extracted {} playlist entries from '{}'{}",
    parsed.info.videoUrls.size(),
    parsed.info.playlistTitle,
    parsed.info.partial ? " (partial)" : "");
  return std::optional<PlaylistInfo>{std::move(parsed.info)};
}
