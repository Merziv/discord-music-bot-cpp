#include "core/config_manager.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

class TemporaryConfigFile
{
  std::filesystem::path _path;

public:
  explicit TemporaryConfigFile(std::string_view content)
    : _path(
        std::filesystem::temp_directory_path()
        / std::format(
          "music-bot-config-test-{}.json",
          std::chrono::steady_clock::now().time_since_epoch().count()))
  {
    std::ofstream output{_path, std::ios::binary};
    if (!output)
    {
      throw std::runtime_error(std::format("failed to create {}", _path.string()));
    }
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!output)
    {
      throw std::runtime_error(std::format("failed to write {}", _path.string()));
    }
  }

  TemporaryConfigFile(const TemporaryConfigFile&) = delete;
  TemporaryConfigFile& operator=(const TemporaryConfigFile&) = delete;

  ~TemporaryConfigFile()
  {
    std::error_code ignored;
    std::filesystem::remove(_path, ignored);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept
  {
    return _path;
  }
};

[[nodiscard]] std::string configJson(
  std::string_view resolverSection, std::string_view botFields = {})
{
  const std::string additionalBotFields =
    botFields.empty() ? "" : std::format(",\n        {}", botFields);
  return std::format(
    R"({{
      "bot": {{
        "token": "test-token",
        "command_channel_ids": [123]{}
      }},
      {}
    }})",
    additionalBotFields,
    resolverSection);
}

[[nodiscard]] std::expected<config::ConfigManager, std::string> loadConfig(std::string_view content)
{
  TemporaryConfigFile file{content};
  return config::ConfigManager::loadFromFile(file.path().string());
}

void require(bool condition, std::string_view message)
{
  if (!condition)
  {
    throw std::runtime_error(std::string(message));
  }
}

void requireErrorContains(std::string_view content, std::string_view expectedText)
{
  auto result = loadConfig(content);
  require(!result.has_value(), "expected configuration loading to fail");
  require(
    result.error().find(expectedText) != std::string::npos,
    std::format("expected error containing '{}', got '{}'", expectedText, result.error()));
}

void testValidResolverConfigAndGlobalAccessor()
{
  auto result = loadConfig(configJson(R"("youtube_resolver": {
      "yt_dlp_path": "/srv/music-bot/.runtime/current/yt-dlp",
      "deno_path": "/srv/music-bot/.runtime/current/deno",
      "cache_path": "/var/cache/music-bot/resolver",
      "resolve_timeout_seconds": 17,
      "playlist_timeout_seconds": 91
    })"));
  require(result.has_value(), result ? "" : result.error());

  const auto& resolver = result->youtubeResolver();
  require(
    resolver.ytDlpPath == "/srv/music-bot/.runtime/current/yt-dlp", "yt-dlp path was not loaded");
  require(resolver.denoPath == "/srv/music-bot/.runtime/current/deno", "Deno path was not loaded");
  require(resolver.cachePath == "/var/cache/music-bot/resolver", "cache path was not loaded");
  require(resolver.resolveTimeout == std::chrono::seconds{17}, "resolve timeout was not loaded");
  require(resolver.playlistTimeout == std::chrono::seconds{91}, "playlist timeout was not loaded");

  config::setGlobalConfig(std::move(*result));
  require(
    &config::youtubeResolverConfig() == &config::getConfig().youtubeResolver(),
    "global resolver accessor did not return the loaded resolver configuration");
}

void testTimeoutDefaults()
{
  auto result = loadConfig(configJson(R"("youtube_resolver": {
      "yt_dlp_path": "/opt/music-bot/yt-dlp",
      "deno_path": "/opt/music-bot/deno",
      "cache_path": "/var/cache/music-bot"
    })"));
  require(result.has_value(), result ? "" : result.error());
  require(
    result->youtubeResolver().resolveTimeout == std::chrono::seconds{60},
    "default resolve timeout changed");
  require(
    result->youtubeResolver().playlistTimeout == std::chrono::seconds{60},
    "default playlist timeout changed");
  require(result->youtubeResolver().prefetchEnabled, "prefetch should default to enabled");
  require(result->bot().opusBitrate == 96000, "default Opus bitrate changed");
  require(result->bot().opusComplexity == 5, "default Opus complexity changed");
}

void testOpusConfiguration()
{
  auto result = loadConfig(configJson(
    R"("youtube_resolver": {
      "yt_dlp_path": "/opt/music-bot/yt-dlp",
      "deno_path": "/opt/music-bot/deno",
      "cache_path": "/var/cache/music-bot"
    })",
    R"("opus_bitrate": 128000, "opus_complexity": 7)"));
  require(result.has_value(), result ? "" : result.error());
  require(result->bot().opusBitrate == 128000, "configured Opus bitrate was not loaded");
  require(result->bot().opusComplexity == 7, "configured Opus complexity was not loaded");

  requireErrorContains(
    configJson(
      R"("youtube_resolver": {
        "yt_dlp_path": "/opt/yt-dlp", "deno_path": "/opt/deno", "cache_path": "/var/cache"
      })",
      R"("opus_bitrate": "96000")"),
    "Field bot.opus_bitrate must be an integer");
  requireErrorContains(
    configJson(
      R"("youtube_resolver": {
        "yt_dlp_path": "/opt/yt-dlp", "deno_path": "/opt/deno", "cache_path": "/var/cache"
      })",
      R"("opus_bitrate": 5000000)"),
    "Field bot.opus_bitrate must be between 6000 and 512000");
  requireErrorContains(
    configJson(
      R"("youtube_resolver": {
        "yt_dlp_path": "/opt/yt-dlp", "deno_path": "/opt/deno", "cache_path": "/var/cache"
      })",
      R"("opus_complexity": 11)"),
    "Field bot.opus_complexity must be between 0 and 10");
}

void testPrefetchCanBeDisabled()
{
  auto result = loadConfig(configJson(R"("youtube_resolver": {
      "yt_dlp_path": "/opt/music-bot/yt-dlp",
      "deno_path": "/opt/music-bot/deno",
      "cache_path": "/var/cache/music-bot",
      "prefetch_enabled": false
    })"));
  require(result.has_value(), result ? "" : result.error());
  require(!result->youtubeResolver().prefetchEnabled, "prefetch setting was not disabled");
}

constexpr std::string_view kResolverSection = R"("youtube_resolver": {
      "yt_dlp_path": "/opt/yt-dlp", "deno_path": "/opt/deno", "cache_path": "/var/cache"
    })";

[[nodiscard]] std::string botJson(std::string_view botFields)
{
  return std::format(
    R"({{"bot": {{"token": "test-token", {}}}, {}}})", botFields, kResolverSection);
}

void testDeployedBotConfigShape()
{
  auto result =
    loadConfig(botJson(R"("command_channel_ids": [112233445566778899, 998877665544332211],
      "idle_timeout_minutes": 5,
      "gateway_reconnect_timeout_seconds": 180,
      "log_level": "debug")"));
  require(result.has_value(), result ? "" : result.error());
  const auto& bot = result->bot();
  require(
    bot.commandChannelIds == std::vector<uint64_t>{112233445566778899, 998877665544332211},
    "command channel IDs were not loaded");
  require(bot.responseChannelId == 0, "response channel should default to unset");
  require(bot.idleTimeout == std::chrono::minutes{5}, "idle timeout was not loaded");
  require(
    bot.gatewayReconnectTimeout == std::chrono::seconds{180}, "gateway timeout was not loaded");
  require(bot.logLevel == config::LogLevel::Debug, "log level was not loaded");
  require(bot.defaultVolumePercent == 100, "default volume changed");
  require(bot.playbackRetryAttempts == 2, "default retry attempts changed");
  require(
    bot.playbackRetryInitialDelay == std::chrono::milliseconds{1000},
    "default retry delay changed");

  auto legacy = loadConfig(botJson(R"("channel_id": 555)"));
  require(legacy.has_value(), legacy ? "" : legacy.error());
  require(
    legacy->bot().commandChannelIds == std::vector<uint64_t>{555},
    "legacy channel_id was not loaded");
}

void testBotFieldBounds()
{
  struct Bound
  {
    std::string_view field;
    int below;
    int above;
    std::string_view range;
  };
  constexpr Bound bounds[] = {
    {"idle_timeout_minutes", 0, 1441, "between 1 and 1440"},
    {"gateway_reconnect_timeout_seconds", 29, 3601, "between 30 and 3600"},
    {"default_volume_percent", -1, 201, "between 0 and 200"},
    {"playback_retry_attempts", -1, 6, "between 0 and 5"},
    {"playback_retry_initial_delay_ms", 99, 10001, "between 100 and 10000"},
  };
  for (const auto& bound : bounds)
  {
    for (const int value : {bound.below, bound.above})
    {
      requireErrorContains(
        configJson(kResolverSection, std::format(R"("{}": {})", bound.field, value)),
        std::format("Field bot.{} must be {}", bound.field, bound.range));
    }
  }
  requireErrorContains(
    configJson(kResolverSection, R"("default_volume_percent": "80")"),
    "Field bot.default_volume_percent must be an integer");
  requireErrorContains(
    configJson(kResolverSection, R"("log_level": "warning")"),
    "Field bot.log_level must be one of: debug, info, warn, error");
}

void testInvalidChannelIds()
{
  requireErrorContains(
    botJson(R"("command_channel_ids": [123, -1])"),
    "Field bot.command_channel_ids must hold positive integer channel IDs");
  requireErrorContains(
    botJson(R"("command_channel_ids": ["123", "456"])"),
    "Field bot.command_channel_ids must hold positive integer channel IDs");
  requireErrorContains(
    botJson(R"("command_channel_ids": {"music": "123"})"),
    "Field bot.command_channel_ids must hold positive integer channel IDs");
  requireErrorContains(
    botJson(R"("command_channel_ids": 123)"),
    "Field bot.command_channel_ids must be an array or object of channel IDs");
  requireErrorContains(
    botJson(R"("channel_id": "123")"),
    "Field bot.channel_id must hold positive integer channel IDs");
  requireErrorContains(
    botJson(R"("command_channel_ids": [123], "response_channel_id": -1)"),
    "Field bot.response_channel_id must hold positive integer channel IDs");
  requireErrorContains(
    botJson(R"("command_channel_ids": [123], "response_channel_id": {"replies": "456"})"),
    "Field bot.response_channel_id must hold positive integer channel IDs");
  requireErrorContains(
    botJson(R"("command_channel_ids": [123], "response_channel_id": {"a": 456, "b": 789})"),
    "Field bot.response_channel_id must be one channel ID or a one-entry labeled object");
  for (const auto* unset : {"null", "0", "{}"})
  {
    auto result = loadConfig(
      botJson(std::format(R"("command_channel_ids": [123], "response_channel_id": {})", unset)));
    require(result.has_value(), result ? "" : result.error());
    require(result->bot().responseChannelId == 0, "unset response channel should load as 0");
  }
}

void testExampleConfigLoads()
{
  // Resolver paths in the example are placeholders; loading checks only that they are absolute.
  auto result = config::ConfigManager::loadFromFile(MUSIC_BOT_EXAMPLE_CONFIG);
  require(result.has_value(), result ? "" : result.error());
  require(
    result->bot().commandChannelIds
      == std::vector<uint64_t>{123456789012345678, 987654321098765432},
    "example labeled command channel IDs were not loaded");
  require(
    result->bot().responseChannelId == 123456789012345678,
    "example labeled response channel ID was not loaded");
}

void testInvalidResolverConfig()
{
  // An empty token never reaches Discord READY, so it must fail at load time instead.
  requireErrorContains(
    R"({"bot":{"token":"","command_channel_ids":[123]}})", "Missing required field: bot.token");
  requireErrorContains(
    R"({"bot":{"token":"test-token","command_channel_ids":[123]}})",
    "Missing required section: youtube_resolver");
  requireErrorContains(
    configJson(R"("youtube_resolver": [])"), "Section youtube_resolver must be a JSON object");
  requireErrorContains(
    configJson(R"("youtube_resolver": {
      "deno_path": "/opt/deno",
      "cache_path": "/var/cache/music-bot"
    })"),
    "Missing required field: youtube_resolver.yt_dlp_path");
  requireErrorContains(
    configJson(R"("youtube_resolver": {
      "yt_dlp_path": "bin/yt-dlp",
      "deno_path": "/opt/deno",
      "cache_path": "/var/cache/music-bot"
    })"),
    "youtube_resolver.yt_dlp_path must be an absolute path");
  requireErrorContains(
    configJson(R"("youtube_resolver": {
      "yt_dlp_path": "/opt/yt-dlp",
      "deno_path": "/opt/deno",
      "cache_path": "/var/cache/music-bot",
      "resolve_timeout_seconds": 0
    })"),
    "youtube_resolver.resolve_timeout_seconds must be greater than zero");
  requireErrorContains(
    configJson(R"("youtube_resolver": {
      "yt_dlp_path": "/opt/yt-dlp",
      "deno_path": "/opt/deno",
      "cache_path": "/var/cache/music-bot",
      "playlist_timeout_seconds": "60"
    })"),
    "youtube_resolver.playlist_timeout_seconds must be an integer");
  requireErrorContains(
    configJson(R"("youtube_resolver": {
      "yt_dlp_path": "/opt/yt-dlp",
      "deno_path": "/opt/deno",
      "cache_path": "/var/cache/music-bot",
      "prefetch_enabled": "false"
    })"),
    "youtube_resolver.prefetch_enabled must be a boolean");
}

}  // namespace

int main()
{
  try
  {
    testValidResolverConfigAndGlobalAccessor();
    testTimeoutDefaults();
    testOpusConfiguration();
    testPrefetchCanBeDisabled();
    testInvalidResolverConfig();
    testDeployedBotConfigShape();
    testBotFieldBounds();
    testInvalidChannelIds();
    testExampleConfigLoads();
  }
  catch (const std::exception& ex)
  {
    std::cerr << "config manager test failed: " << ex.what() << '\n';
    return 1;
  }

  std::cout << "config manager tests passed\n";
  return 0;
}
