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

[[nodiscard]] std::expected<uint64_t, std::string>
  toChannelId(const rapidjson::Value& val, const char* key)
{
  if (val.IsUint64() && val.GetUint64() != 0)
  {
    return val.GetUint64();
  }
  return std::unexpected(std::format("Field bot.{} must hold positive integer channel IDs", key));
}

// Accepts either:
//   "key": [123, 456]                          — plain array of IDs
//   "key": { "label1": 123, "label2": 456 }  — object with descriptive keys (values are IDs)
[[nodiscard]] std::expected<std::vector<uint64_t>, std::string>
  getChannelIds(const rapidjson::Value& obj, const char* key)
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
      auto id = toChannelId(elem, key);
      if (!id)
      {
        return std::unexpected(id.error());
      }
      result.push_back(*id);
    }
  }
  else if (val.IsObject())
  {
    for (const auto& member : val.GetObject())
    {
      auto id = toChannelId(member.value, key);
      if (!id)
      {
        return std::unexpected(id.error());
      }
      result.push_back(*id);
    }
  }
  else
  {
    return std::unexpected(
      std::format("Field bot.{} must be an array or object of channel IDs", key));
  }
  return result;
}

// Accepts either:
//   "key": 123                     — plain number
//   "key": { "label": 123 }       — object with one descriptive key (value is the ID)
// Returns 0 when the key is absent, null, 0 or an empty object.
[[nodiscard]] std::expected<uint64_t, std::string>
  getAnnotatedChannelId(const rapidjson::Value& obj, const char* key)
{
  if (!obj.HasMember(key))
  {
    return 0;
  }
  const auto& val = obj[key];
  if (
    val.IsNull() || (val.IsUint64() && val.GetUint64() == 0)
    || (val.IsObject() && val.MemberCount() == 0))
  {
    return 0;
  }
  if (val.IsObject())
  {
    if (val.MemberCount() != 1)
    {
      return std::unexpected(
        std::format("Field bot.{} must be one channel ID or a one-entry labeled object", key));
    }
    return toChannelId(val.MemberBegin()->value, key);
  }
  return toChannelId(val, key);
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
    if (auto val = getString(*botSection, "token"); val && !val->empty())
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

    auto channelIds = getChannelIds(*botSection, "command_channel_ids");
    if (!channelIds)
    {
      return std::unexpected(channelIds.error());
    }
    if (channelIds->empty())
    {
      auto legacyId = getAnnotatedChannelId(*botSection, "channel_id");
      if (!legacyId)
      {
        return std::unexpected(legacyId.error());
      }
      if (*legacyId == 0)
      {
        return std::unexpected(
          "Missing required field: bot.command_channel_ids (or bot.channel_id)");
      }
      channelIds->push_back(*legacyId);
    }
    cfg.bot.commandChannelIds = std::move(*channelIds);

    auto responseChannelId = getAnnotatedChannelId(*botSection, "response_channel_id");
    if (!responseChannelId)
    {
      return std::unexpected(responseChannelId.error());
    }
    cfg.bot.responseChannelId = *responseChannelId;

    if (auto val = getString(*botSection, "reaction_image"))
    {
      cfg.bot.botReactionImage = *val;
    }
    else
    {
      cfg.bot.botReactionImage = "";
    }

    auto idleTimeout = getBoundedInt(*botSection, "idle_timeout_minutes", "bot", 5, 1, 1440);
    if (!idleTimeout)
    {
      return std::unexpected(idleTimeout.error());
    }
    cfg.bot.idleTimeout = std::chrono::minutes(*idleTimeout);

    auto gatewayTimeout =
      getBoundedInt(*botSection, "gateway_reconnect_timeout_seconds", "bot", 180, 30, 3600);
    if (!gatewayTimeout)
    {
      return std::unexpected(gatewayTimeout.error());
    }
    cfg.bot.gatewayReconnectTimeout = std::chrono::seconds(*gatewayTimeout);

    auto volume = getBoundedInt(*botSection, "default_volume_percent", "bot", 100, 0, 200);
    if (!volume)
    {
      return std::unexpected(volume.error());
    }
    cfg.bot.defaultVolumePercent = *volume;

    auto retryAttempts = getBoundedInt(*botSection, "playback_retry_attempts", "bot", 2, 0, 5);
    if (!retryAttempts)
    {
      return std::unexpected(retryAttempts.error());
    }
    cfg.bot.playbackRetryAttempts = *retryAttempts;

    auto retryDelay =
      getBoundedInt(*botSection, "playback_retry_initial_delay_ms", "bot", 1000, 100, 10000);
    if (!retryDelay)
    {
      return std::unexpected(retryDelay.error());
    }
    cfg.bot.playbackRetryInitialDelay = std::chrono::milliseconds(*retryDelay);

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

    if (botSection->HasMember("log_level"))
    {
      const auto val = getString(*botSection, "log_level").value_or("");
      if (val == "debug")
      {
        cfg.bot.logLevel = LogLevel::Debug;
      }
      else if (val == "info")
      {
        cfg.bot.logLevel = LogLevel::Info;
      }
      else if (val == "warn")
      {
        cfg.bot.logLevel = LogLevel::Warn;
      }
      else if (val == "error")
      {
        cfg.bot.logLevel = LogLevel::Error;
      }
      else
      {
        return std::unexpected("Field bot.log_level must be one of: debug, info, warn, error");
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
