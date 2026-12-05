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

void testInvalidResolverConfig()
{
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
  }
  catch (const std::exception& ex)
  {
    std::cerr << "config manager test failed: " << ex.what() << '\n';
    return 1;
  }

  std::cout << "config manager tests passed\n";
  return 0;
}
