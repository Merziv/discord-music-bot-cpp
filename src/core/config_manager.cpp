#include "core/config_manager.h"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <rapidjson/document.h>
#include <rapidjson/error/en.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace config {

namespace {

std::optional<ConfigManager> g_globalConfig;

[[nodiscard]] std::optional<std::string> getString(const rapidjson::Value& obj, const char* key)
{
  if (obj.HasMember(key) && obj[key].IsString())
  {
    return std::string(obj[key].GetString(), obj[key].GetStringLength());
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<uint64_t> getUint64(const rapidjson::Value& obj, const char* key)
{
  if (obj.HasMember(key) && obj[key].IsUint64())
  {
    return obj[key].GetUint64();
  }
  if (obj.HasMember(key) && obj[key].IsInt64())
  {
    return static_cast<uint64_t>(obj[key].GetInt64());
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<int> getInt(const rapidjson::Value& obj, const char* key)
{
  if (obj.HasMember(key) && obj[key].IsInt())
  {
    return obj[key].GetInt();
  }
  return std::nullopt;
}

[[nodiscard]] std::expected<int, std::string> getBoundedInt(
  const rapidjson::Value& obj,
  const char* key,
  std::string_view section,
  int defaultValue,
  int minimum,
  int maximum)
{
  if (!obj.HasMember(key))
  {
    return defaultValue;
  }

  const auto& value = obj[key];
  const std::string fieldName = std::format("{}.{}", section, key);
  if (!value.IsInt())
  {
    return std::unexpected(std::format("Field {} must be an integer", fieldName));
  }

  const int integer = value.GetInt();
  if (integer < minimum || integer > maximum)
  {
    return std::unexpected(
      std::format("Field {} must be between {} and {}", fieldName, minimum, maximum));
  }
  return integer;
}

[[nodiscard]] const rapidjson::Value* getObject(const rapidjson::Value& obj, const char* key)
{
  if (obj.HasMember(key) && obj[key].IsObject())
  {
    return &obj[key];
  }
  return nullptr;
}

[[nodiscard]] std::expected<std::string, std::string>
  getRequiredAbsolutePath(const rapidjson::Value& obj, const char* key)
{
  const std::string fieldName = std::format("youtube_resolver.{}", key);
  if (!obj.HasMember(key))
  {
    return std::unexpected(std::format("Missing required field: {}", fieldName));
  }

  if (!obj[key].IsString())
  {
    return std::unexpected(std::format("Field {} must be a string", fieldName));
  }

  std::string value{obj[key].GetString(), obj[key].GetStringLength()};
  if (value.empty())
  {
    return std::unexpected(std::format("Field {} must not be empty", fieldName));
  }
  if (value.find('\0') != std::string::npos)
  {
    return std::unexpected(std::format("Field {} must not contain a NUL byte", fieldName));
  }
  if (!std::filesystem::path{value}.is_absolute())
  {
    return std::unexpected(std::format("Field {} must be an absolute path", fieldName));
  }

  return value;
}

[[nodiscard]] std::expected<std::chrono::seconds, std::string> getPositiveSeconds(
  const rapidjson::Value& obj, const char* key, std::chrono::seconds defaultValue)
{
  if (!obj.HasMember(key))
  {
    return defaultValue;
  }

  const std::string fieldName = std::format("youtube_resolver.{}", key);
  if (!obj[key].IsInt())
  {
    return std::unexpected(std::format("Field {} must be an integer", fieldName));
  }

  const int value = obj[key].GetInt();
  if (value <= 0)
  {
    return std::unexpected(std::format("Field {} must be greater than zero", fieldName));
  }

  return std::chrono::seconds{value};
}

[[nodiscard]] std::expected<bool, std::string>
  getOptionalBool(const rapidjson::Value& obj, const char* key, bool defaultValue)
{
  if (!obj.HasMember(key))
  {
    return defaultValue;
  }

  const std::string fieldName = std::format("youtube_resolver.{}", key);
  if (!obj[key].IsBool())
  {
    return std::unexpected(std::format("Field {} must be a boolean", fieldName));
  }

  return obj[key].GetBool();
}

// Constrained to a yt-dlp client-name list so it cannot smuggle extra CLI arguments.
[[nodiscard]] std::expected<std::string, std::string>
  getOptionalClientList(const rapidjson::Value& obj, const char* key, std::string defaultValue)
{
  if (!obj.HasMember(key))
  {
    return defaultValue;
  }

  const std::string fieldName = std::format("youtube_resolver.{}", key);
  if (!obj[key].IsString())
  {
    return std::unexpected(std::format("Field {} must be a string", fieldName));
  }

  std::string value{obj[key].GetString(), obj[key].GetStringLength()};
  const bool valid = std::ranges::all_of(value, [](unsigned char character) {
    return std::isalnum(character) != 0 || character == '_' || character == '-'
           || character == ',' || character == '+';
  });
  if (!valid)
  {
    return std::unexpected(
      std::format("Field {} may only contain yt-dlp client names separated by commas", fieldName));
  }

  return value;
}

// Accepts either:
//   "key": [123, 456]                          — plain array of IDs
//   "key": { "label1": 123, "label2": 456 }  — object with descriptive keys (values are IDs)
[[nodiscard]] std::vector<uint64_t> getUint64Array(const rapidjson::Value& obj, const char* key)
{
  std::vector<uint64_t> result;
  if (!obj.HasMember(key))
  {
    return result;
  }
  const auto& val = obj[key];
  if (val.IsArray())
  {
    for (const auto& elem : val.GetArray())
    {
      if (elem.IsUint64())
      {
        result.push_back(elem.GetUint64());
      }
      else if (elem.IsInt64())
      {
        result.push_back(static_cast<uint64_t>(elem.GetInt64()));
      }
    }
  }
  else if (val.IsObject())
  {
    for (auto it = val.MemberBegin(); it != val.MemberEnd(); ++it)
    {
      if (it->value.IsUint64())
      {
        result.push_back(it->value.GetUint64());
      }
      else if (it->value.IsInt64())
      {
        result.push_back(static_cast<uint64_t>(it->value.GetInt64()));
      }
    }
  }
  return result;
}

// Accepts either:
//   "key": 123                     — plain number
//   "key": { "label": 123 }       — object with one descriptive key (value is the ID)
[[nodiscard]] std::optional<uint64_t>
  getAnnotatedUint64(const rapidjson::Value& obj, const char* key)
{
  if (!obj.HasMember(key))
  {
    return std::nullopt;
  }
  const auto& val = obj[key];
  if (val.IsUint64())
  {
    return val.GetUint64();
  }
  if (val.IsInt64())
  {
    return static_cast<uint64_t>(val.GetInt64());
  }
  if (val.IsObject())
  {
    for (auto it = val.MemberBegin(); it != val.MemberEnd(); ++it)
    {
      if (it->value.IsUint64())
      {
        return it->value.GetUint64();
      }
      if (it->value.IsInt64())
      {
        return static_cast<uint64_t>(it->value.GetInt64());
      }
    }
  }
  return std::nullopt;
}

}  // namespace

std::expected<ConfigManager, std::string> ConfigManager::loadFromFile(std::string_view filePath)
{
  std::ifstream file{std::string(filePath)};
  if (!file.is_open())
  {
    return std::unexpected(std::format("Failed to open config file: {}", filePath));
  }

  std::stringstream buffer;
  buffer << file.rdbuf();
  std::string content = buffer.str();

  rapidjson::Document doc;
  doc.Parse(content.c_str());

  if (doc.HasParseError())
  {
    return std::unexpected(
      std::format(
        "JSON parse error at offset {}: {}",
        doc.GetErrorOffset(),
        rapidjson::GetParseError_En(doc.GetParseError())));
  }

  if (!doc.IsObject())
  {
    return std::unexpected("Config file must contain a JSON object");
  }

  ConfigManager manager;
  auto& cfg = manager._config;

  if (const auto* botSection = getObject(doc, "bot"))
  {
    if (auto val = getString(*botSection, "token"))
    {
      cfg.bot.botToken = *val;
    }
    else
    {
      return std::unexpected("Missing required field: bot.token");
    }

    if (auto val = getString(*botSection, "startup_message"))
    {
      cfg.bot.startupMessage = *val;
    }
    else
    {
      cfg.bot.startupMessage = "Bot is now online!";
    }

    if (auto val = getString(*botSection, "status_playing_game"))
    {
      cfg.bot.statusPlayingGame = *val;
    }
    else
    {
      cfg.bot.statusPlayingGame = "Music";
    }

    if (auto val = getString(*botSection, "command_prefix"))
    {
      cfg.bot.commandPrefix = *val;
    }
    else
    {
      cfg.bot.commandPrefix = "!";
    }

    auto channelIds = getUint64Array(*botSection, "command_channel_ids");
    if (!channelIds.empty())
    {
      cfg.bot.commandChannelIds = std::move(channelIds);
    }
    else if (auto val = getUint64(*botSection, "channel_id"))
    {
      cfg.bot.commandChannelIds = {*val};
    }
    else
    {
      return std::unexpected("Missing required field: bot.command_channel_ids (or bot.channel_id)");
    }

    if (auto val = getAnnotatedUint64(*botSection, "response_channel_id"))
    {
      cfg.bot.responseChannelId = *val;
    }

    if (auto val = getString(*botSection, "reaction_image"))
    {
      cfg.bot.botReactionImage = *val;
    }
    else
    {
      cfg.bot.botReactionImage = "";
    }

    if (auto val = getInt(*botSection, "idle_timeout_minutes"))
    {
      cfg.bot.idleTimeout = std::chrono::minutes(*val);
    }
    else
    {
      cfg.bot.idleTimeout = std::chrono::minutes(5);
    }

    if (auto val = getInt(*botSection, "gateway_reconnect_timeout_seconds"))
    {
      const int seconds = (*val > 0) ? *val : 1;
      cfg.bot.gatewayReconnectTimeout = std::chrono::seconds(seconds);
    }
    else
    {
      cfg.bot.gatewayReconnectTimeout = std::chrono::minutes(3);
    }

    if (auto val = getInt(*botSection, "default_volume_percent"))
    {
      cfg.bot.defaultVolumePercent = std::clamp(*val, 0, 200);
    }

    if (auto val = getInt(*botSection, "playback_retry_attempts"))
    {
      cfg.bot.playbackRetryAttempts = std::clamp(*val, 0, 5);
    }

    if (auto val = getInt(*botSection, "playback_retry_initial_delay_ms"))
    {
      cfg.bot.playbackRetryInitialDelay = std::chrono::milliseconds(std::clamp(*val, 100, 10000));
    }

    auto opusBitrate = getBoundedInt(*botSection, "opus_bitrate", "bot", 96000, 6000, 512000);
    if (!opusBitrate)
    {
      return std::unexpected(opusBitrate.error());
    }
    cfg.bot.opusBitrate = *opusBitrate;

    auto opusComplexity = getBoundedInt(*botSection, "opus_complexity", "bot", 5, 0, 10);
    if (!opusComplexity)
    {
      return std::unexpected(opusComplexity.error());
    }
    cfg.bot.opusComplexity = *opusComplexity;

    if (auto val = getString(*botSection, "log_level"))
    {
      if (*val == "debug")
      {
        cfg.bot.logLevel = LogLevel::Debug;
      }
      else if (*val == "info")
      {
        cfg.bot.logLevel = LogLevel::Info;
      }
      else if (*val == "warn")
      {
        cfg.bot.logLevel = LogLevel::Warn;
      }
      else if (*val == "error")
      {
        cfg.bot.logLevel = LogLevel::Error;
      }
    }
  }
  else
  {
    return std::unexpected("Missing required section: bot");
  }

  const auto* resolverSection = getObject(doc, "youtube_resolver");
  if (resolverSection == nullptr)
  {
    if (doc.HasMember("youtube_resolver"))
    {
      return std::unexpected("Section youtube_resolver must be a JSON object");
    }
    return std::unexpected("Missing required section: youtube_resolver");
  }

  auto ytDlpPath = getRequiredAbsolutePath(*resolverSection, "yt_dlp_path");
  if (!ytDlpPath)
  {
    return std::unexpected(ytDlpPath.error());
  }

  auto denoPath = getRequiredAbsolutePath(*resolverSection, "deno_path");
  if (!denoPath)
  {
    return std::unexpected(denoPath.error());
  }

  auto cachePath = getRequiredAbsolutePath(*resolverSection, "cache_path");
  if (!cachePath)
  {
    return std::unexpected(cachePath.error());
  }

  auto resolveTimeout = getPositiveSeconds(
    *resolverSection, "resolve_timeout_seconds", cfg.youtubeResolver.resolveTimeout);
  if (!resolveTimeout)
  {
    return std::unexpected(resolveTimeout.error());
  }

  auto playlistTimeout = getPositiveSeconds(
    *resolverSection, "playlist_timeout_seconds", cfg.youtubeResolver.playlistTimeout);
  if (!playlistTimeout)
  {
    return std::unexpected(playlistTimeout.error());
  }

  auto prefetchEnabled =
    getOptionalBool(*resolverSection, "prefetch_enabled", cfg.youtubeResolver.prefetchEnabled);
  if (!prefetchEnabled)
  {
    return std::unexpected(prefetchEnabled.error());
  }

  auto forceIpv4 =
    getOptionalBool(*resolverSection, "force_ipv4", cfg.youtubeResolver.forceIpv4);
  if (!forceIpv4)
  {
    return std::unexpected(forceIpv4.error());
  }

  auto playerClients = getOptionalClientList(
    *resolverSection, "player_clients", cfg.youtubeResolver.playerClients);
  if (!playerClients)
  {
    return std::unexpected(playerClients.error());
  }

  cfg.youtubeResolver.ytDlpPath = std::move(*ytDlpPath);
  cfg.youtubeResolver.denoPath = std::move(*denoPath);
  cfg.youtubeResolver.cachePath = std::move(*cachePath);
  cfg.youtubeResolver.resolveTimeout = *resolveTimeout;
  cfg.youtubeResolver.playlistTimeout = *playlistTimeout;
  cfg.youtubeResolver.prefetchEnabled = *prefetchEnabled;
  cfg.youtubeResolver.forceIpv4 = *forceIpv4;
  cfg.youtubeResolver.playerClients = std::move(*playerClients);

  return manager;
}

ConfigManager& getConfig()
{
  if (!g_globalConfig.has_value())
  {
    throw std::runtime_error("Config not loaded. Call setGlobalConfig() first.");
  }
  return *g_globalConfig;
}

const YoutubeResolverConfig& youtubeResolverConfig()
{
  return getConfig().youtubeResolver();
}

void setGlobalConfig(ConfigManager manager)
{
  g_globalConfig = std::move(manager);
}

}  // namespace config
