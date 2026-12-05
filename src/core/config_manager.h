#pragma once

#include "core/audio_logging.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace config {

using LogLevel = audio::logging::Level;

struct BotConfig
{
  std::string botToken;
  std::string startupMessage;
  std::string statusPlayingGame;
  std::string commandPrefix;
  std::vector<uint64_t> commandChannelIds;
  uint64_t responseChannelId{0};
  std::string botReactionImage;
  std::chrono::minutes idleTimeout{5};
  std::chrono::seconds gatewayReconnectTimeout{std::chrono::minutes(3)};
  int playbackRetryAttempts{2};
  std::chrono::milliseconds playbackRetryInitialDelay{1000};
  int defaultVolumePercent{100};
  int opusBitrate{96000};
  int opusComplexity{5};
  LogLevel logLevel{LogLevel::Info};
};

struct YoutubeResolverConfig
{
  std::string ytDlpPath;
  std::string denoPath;
  std::string cachePath;
  std::chrono::seconds resolveTimeout{60};
  std::chrono::seconds playlistTimeout{60};
  bool prefetchEnabled{true};
  bool forceIpv4{true};
  // Comma-separated yt-dlp youtube player clients; empty keeps yt-dlp's own default order.
  std::string playerClients;
};

struct AppConfig
{
  BotConfig bot;
  YoutubeResolverConfig youtubeResolver;
};

class ConfigManager
{
  AppConfig _config;

public:
  ConfigManager() = default;

  [[nodiscard]] static std::expected<ConfigManager, std::string>
    loadFromFile(std::string_view filePath);

  [[nodiscard]] const BotConfig& bot() const noexcept
  {
    return _config.bot;
  }

  [[nodiscard]] const YoutubeResolverConfig& youtubeResolver() const noexcept
  {
    return _config.youtubeResolver;
  }
};

ConfigManager& getConfig();
[[nodiscard]] const YoutubeResolverConfig& youtubeResolverConfig();
void setGlobalConfig(ConfigManager manager);

}  // namespace config
