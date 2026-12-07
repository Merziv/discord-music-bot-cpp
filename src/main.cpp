#include "core/audio_logging.h"
#include "bot/command_parser.h"
#include "core/config_manager.h"
#include "resolver/extractor.h"
#include "bot/play_request_worker.h"
#include "resolver/prepared_track_resolver.h"
#include "voice/queue_manager.h"
#include "resolver/track_resolution_coordinator.h"
#include "voice/voice_session_manager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <dpp/cluster.h>
#include <dpp/discordclient.h>
#include <dpp/dpp.h>
#include <dpp/intents.h>
#include <dpp/message.h>
#include <dpp/misc-enum.h>
#include <dpp/presence.h>
#include <format>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace logging = audio::logging;

namespace {

std::atomic<bool> shutdownRequested{false};

MusicQueueManager musicQueue;

std::unique_ptr<dpp::cluster> bot;
std::unique_ptr<PlayRequestWorker> playRequestWorker;
std::unique_ptr<TrackResolutionCoordinator> resolutionCoordinator;
std::unique_ptr<VoiceSessionManager> voiceManager;

std::chrono::steady_clock::time_point botStartTime;
std::atomic<std::uint64_t> activeResponseChannel{0};
std::atomic<bool> initialReadyReceived{false};

// guild -> user -> voice channel. Filled from event copies: DPP writes its guild cache unlocked.
std::mutex voiceChannelsMutex;
std::unordered_map<dpp::snowflake, std::unordered_map<dpp::snowflake, dpp::snowflake>>
  userVoiceChannels;

[[nodiscard]] inline const config::BotConfig& botConfig()
{
  return config::getConfig().bot();
}

[[nodiscard]] inline bool isCommandChannel(dpp::snowflake id)
{
  const auto& ids = botConfig().commandChannelIds;
  const auto& constId = std::as_const(id);
  return std::ranges::find(ids, static_cast<uint64_t>(constId)) != ids.end();
}

[[nodiscard]] inline dpp::snowflake responseChannelFor(dpp::snowflake sourceChannel)
{
  const auto configured = botConfig().responseChannelId;
  return configured != 0 ? dpp::snowflake(configured) : sourceChannel;
}

[[nodiscard]] inline dpp::snowflake responseChannel()
{
  return dpp::snowflake(activeResponseChannel.load(std::memory_order_acquire));
}

void reply(const std::string& content, dpp::snowflake channel = responseChannel())
{
  bot->message_create(dpp::message().set_channel_id(channel).set_content(content));
}

void rememberVoiceState(const dpp::voicestate& state)
{
  std::lock_guard lock(voiceChannelsMutex);
  auto& members = userVoiceChannels[state.guild_id];
  if (state.channel_id.empty())
  {
    members.erase(state.user_id);
  }
  else
  {
    members[state.user_id] = state.channel_id;
  }
}

[[nodiscard]] dpp::snowflake userVoiceChannel(dpp::snowflake guildId, dpp::snowflake userId)
{
  std::lock_guard lock(voiceChannelsMutex);
  const auto guild = userVoiceChannels.find(guildId);
  if (guild == userVoiceChannels.end())
  {
    return {};
  }
  const auto member = guild->second.find(userId);
  return member == guild->second.end() ? dpp::snowflake() : member->second;
}

// Guild whose commands last used the shared queue and settings.
std::atomic<std::uint64_t> servedGuildId{0};

// The bot serves one server at a time. A server taking over the idle bot starts with an empty
// queue and default settings; the same server keeps what it set, e.g. while its join is pending.
void takeOverForGuild(dpp::snowflake guildId)
{
  const auto guild = static_cast<std::uint64_t>(std::as_const(guildId));
  if (servedGuildId.exchange(guild) != guild)
  {
    musicQueue.clear();
    musicQueue.resetPlaybackSettings();
  }
}

constexpr auto BUSY_ELSEWHERE_MESSAGE = "❌ I'm busy in another server right now.";

[[nodiscard]] bool busyInOtherGuild(dpp::snowflake guildId)
{
  const auto busyGuild = voiceManager ? voiceManager->busyGuildId() : dpp::snowflake(0);
  return busyGuild != dpp::snowflake(0) && busyGuild != guildId;
}

[[nodiscard]] std::string_view repeatModeName(RepeatMode mode)
{
  switch (mode)
  {
    case RepeatMode::One:
      return "one";
    case RepeatMode::All:
      return "all";
    case RepeatMode::Off:
      return "off";
  }
  return "off";
}

void handlePlayCommand(
  const dpp::message_create_t& event, std::string_view rawQuery, bool addToFront = false)
{
  const auto commandReceivedAt = std::chrono::steady_clock::now();
  const auto& msg = event.msg;

  auto sanitized = sanitizeQuery(rawQuery, botConfig().commandPrefix);
  if (!sanitized)
  {
    reply(sanitized.error());
    return;
  }
  std::string query = std::move(*sanitized);

  logging::info("Command stage: play_received");

  const dpp::snowflake channelId = userVoiceChannel(msg.guild_id, msg.author.id);
  if (channelId.empty())
  {
    reply("❌ You must be in a voice channel to use this command");
    return;
  }

  const dpp::snowflake requesterId = msg.author.id;
  const dpp::snowflake guildId = msg.guild_id;
  const dpp::snowflake responseChannelId = responseChannelFor(msg.channel_id);
  const dpp::snowflake commandChannelId = msg.channel_id;

  const bool accepted =
    playRequestWorker
    && playRequestWorker->submit(
      [query = std::move(query),
       requesterId,
       guildId,
       channelId,
       responseChannelId,
       commandChannelId,
       commandReceivedAt,
       addToFront](const std::stop_token& stopToken, uint64_t generation) mutable {
        auto cancelled = [&] {
          return shutdownRequested.load(std::memory_order_acquire) || !playRequestWorker
                 || playRequestWorker->isCancelled(stopToken, generation);
        };

        auto playlistResult = extractPlaylistInfo(query, cancelled);
        if (!playlistResult)
        {
          if (playlistResult.error().category == ExtractorErrorCategory::Cancelled || cancelled())
          {
            return;
          }

          logging::warn("Failed to load playlist '{}': {}", query, playlistResult.error().message);
          if (bot && !shutdownRequested.load(std::memory_order_acquire))
          {
            reply(
              "❌ Failed to load playlist. It may be unavailable or temporarily unreachable.",
              responseChannelId);
          }
          return;
        }

        if (cancelled())
        {
          return;
        }

        // A single track takes the same path as a playlist of one.
        auto& playlist = *playlistResult;
        std::vector<QueueItem> items;
        auto addItem = [&](std::string itemQuery) {
          items.push_back(
            QueueItem{
              .query = std::move(itemQuery),
              .requesterId = requesterId,
              .guildId = guildId,
              .channelId = channelId,
              .responseChannelId = responseChannelId,
              .commandReceivedAt = commandReceivedAt,
            });
        };
        if (playlist)
        {
          items.reserve(playlist->videoUrls.size());
          std::ranges::for_each(playlist->videoUrls, addItem);
        }
        else
        {
          addItem(std::move(query));
        }

        const size_t count = items.size();
        size_t queuePosition = 0;
        bool busyElsewhere = false;
        const bool committed = playRequestWorker->commit(generation, [&] {
          if (shutdownRequested.load(std::memory_order_acquire))
          {
            return;
          }
          // Another server's play may have committed while this one was resolving.
          busyElsewhere = busyInOtherGuild(guildId);
          if (busyElsewhere)
          {
            return;
          }
          takeOverForGuild(guildId);
          activeResponseChannel.store(
            static_cast<uint64_t>(std::as_const(responseChannelId)), std::memory_order_release);
          if (addToFront)
          {
            musicQueue.enqueueBatchAtFront(std::move(items));
          }
          else
          {
            musicQueue.enqueueBatch(std::move(items));
          }
          queuePosition = musicQueue.size();
          logging::info(
            "Queue stage: items={} enqueued command_to_enqueue_ms={}",
            count,
            std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - commandReceivedAt)
              .count());
          if (voiceManager)
          {
            voiceManager->connectVoiceIfNeeded(guildId, channelId);
          }
        });
        if (!committed || !bot || shutdownRequested.load(std::memory_order_acquire))
        {
          return;
        }
        if (busyElsewhere)
        {
          reply(BUSY_ELSEWHERE_MESSAGE, commandChannelId);
        }
        else if (playlist)
        {
          reply(
            std::format(
              "📝 Added {} tracks from '{}' to {}{}",
              count,
              playlist->playlistTitle,
              addToFront ? "front of queue" : "queue",
              playlist->partial ? " (partial playlist)" : ""),
            responseChannelId);
        }
        else
        {
          reply(
            addToFront ? "📝 Added to front of queue"
                       : std::format("📝 Added to queue (position {})", queuePosition),
            responseChannelId);
        }
      });

  if (!accepted && !shutdownRequested.load(std::memory_order_acquire))
  {
    reply("❌ Too many pending play requests; try again shortly", responseChannelId);
  }
}

void handleSkipCommand(const dpp::message_create_t& /*event*/)
{
  if (!voiceManager || !voiceManager->requestSkipIfPlaying())
  {
    reply("❌ Nothing is playing");
    return;
  }

  reply("⏭️ Skipping...");
}

void handleQueueCommand(const dpp::message_create_t& /*event*/, std::string_view args)
{
  const size_t queueSize = musicQueue.size();
  if (queueSize == 0 && !musicQueue.isPlaying())
  {
    reply("📭 Queue is empty");
    return;
  }

  size_t page = 1;
  if (!args.empty())
  {
    const auto parsedPage = parsePositivePosition(args);
    if (!parsedPage)
    {
      reply("❌ Invalid page number");
      return;
    }
    page = *parsedPage;
  }

  constexpr size_t ITEMS_PER_PAGE = 10;
  auto [items, totalPages] = musicQueue.getQueuePage(page, ITEMS_PER_PAGE);

  if (items.empty() && page > 1)
  {
    reply(std::format("❌ Page {} doesn't exist (max: {})", page, totalPages));
    return;
  }

  std::string content;
  content.reserve(1024);

  content += std::format(
    "📋 **Queue** ({} items){}\n",
    queueSize,
    musicQueue.isPlaying() ? " - 🎵 Currently playing" : "");

  const size_t startIdx = (page - 1) * ITEMS_PER_PAGE;
  for (size_t i = 0; i < items.size(); ++i)
  {
    std::string_view query = items[i];
    if (query.size() > 60)
    {
      content += std::format("**{}**. {}...\n", startIdx + i + 1, query.substr(0, 57));
    }
    else
    {
      content += std::format("**{}**. {}\n", startIdx + i + 1, query);
    }
  }

  if (totalPages > 1)
  {
    content += std::format(
      "\n📄 Page {}/{} • Use `{}queue <page>` to see more",
      page,
      totalPages,
      botConfig().commandPrefix);
  }

  reply(content);
}

void handleStopCommand(const dpp::message_create_t& /*event*/)
{
  if (playRequestWorker)
  {
    playRequestWorker->cancelPending();
  }
  if (voiceManager)
  {
    voiceManager->clearPendingConnection();
  }
  musicQueue.stopAndClear();

  reply("⏹️ Stopped playback and cleared queue");
}

void handlePauseCommand(const dpp::message_create_t& /*event*/)
{
  if (!musicQueue.isPlaying())
  {
    reply("❌ Nothing is playing");
    return;
  }

  if (musicQueue.isPaused())
  {
    reply("⏸️ Already paused");
    return;
  }

  musicQueue.setPaused(true);
  reply("⏸️ Paused");
}

void handleResumeCommand(const dpp::message_create_t& /*event*/)
{
  if (!musicQueue.isPlaying())
  {
    reply("❌ Nothing is playing");
    return;
  }

  if (!musicQueue.isPaused())
  {
    reply("▶️ Not paused");
    return;
  }

  musicQueue.setPaused(false);
  reply("▶️ Resumed");
}

void handleVolumeCommand(const dpp::message_create_t& /*event*/, std::string_view args)
{
  if (args.empty())
  {
    reply(std::format("🔊 Volume: {}%", musicQueue.volumePercent()));
    return;
  }

  const auto percent = parseVolumePercentArg(args);
  if (!percent)
  {
    reply(std::format("Usage: `{}volume <0-200>`", botConfig().commandPrefix));
    return;
  }

  musicQueue.setVolumePercent(*percent);
  reply(std::format("🔊 Volume set to {}%", *percent));
}

void handleRepeatCommand(const dpp::message_create_t& /*event*/, std::string_view args)
{
  if (args.empty())
  {
    reply(std::format("🔁 Repeat: {}", repeatModeName(musicQueue.repeatMode())));
    return;
  }

  const auto mode = parseRepeatModeArg(args);
  if (!mode)
  {
    reply(std::format("Usage: `{}repeat <off|one|all>`", botConfig().commandPrefix));
    return;
  }

  musicQueue.setRepeatMode(*mode);
  reply(std::format("🔁 Repeat set to {}", repeatModeName(*mode)));
}

void handleClearCommand(const dpp::message_create_t& /*event*/)
{
  if (playRequestWorker)
  {
    playRequestWorker->cancelPending();
  }
  const size_t cleared = musicQueue.size();
  musicQueue.clear();

  if (cleared == 0)
  {
    reply("📭 Queue was already empty");
  }
  else
  {
    reply(std::format("🗑️ Cleared {} items from queue", cleared));
  }
}

void handlePlayTopCommand(const dpp::message_create_t& event, std::string_view query)
{
  handlePlayCommand(event, query, true);
}

void handleShuffleCommand(const dpp::message_create_t& /*event*/)
{
  const size_t queueSize = musicQueue.size();

  if (queueSize < 2)
  {
    reply("❌ Need at least 2 items in queue to shuffle");
    return;
  }

  musicQueue.shuffle();
  reply(std::format("🔀 Shuffled {} items in queue", queueSize));
}

void handleUptimeCommand(const dpp::message_create_t& /*event*/)
{
  const auto now = std::chrono::steady_clock::now();
  const auto botUptime = now - botStartTime;

  std::string content = std::format("⏱️ **Bot uptime:** {}", formatDuration(botUptime));

  if (voiceManager)
  {
    const auto uptime = voiceManager->uptimeSnapshot();
    if (uptime.connected)
    {
      content += std::format(
        "\n🎵 **Voice session:** {} (playing: {})",
        formatDuration(uptime.sessionDuration),
        formatDuration(uptime.totalPlayTime));
    }
  }

  reply(content);
}

void handleRemoveCommand(const dpp::message_create_t& /*event*/, std::string_view args)
{
  if (args.empty())
  {
    reply(
      std::format(
        "Usage: `{}remove <position>` or `{}remove <start> <end>` for range",
        botConfig().commandPrefix,
        botConfig().commandPrefix));
    return;
  }

  const auto parsed = parseRemoveArgs(args);
  if (!parsed)
  {
    reply("❌ Invalid position or range");
    return;
  }

  if (parsed->endPos)
  {
    const size_t removed = musicQueue.removeRange(parsed->startPos, *parsed->endPos);
    if (removed == 0)
    {
      reply("❌ Invalid range or queue is empty");
    }
    else
    {
      reply(
        std::format(
          "🗑️ Removed {} items (positions {}-{})", removed, parsed->startPos, *parsed->endPos));
    }
  }
  else
  {
    if (musicQueue.remove(parsed->startPos))
    {
      reply(std::format("🗑️ Removed item at position {}", parsed->startPos));
    }
    else
    {
      reply("❌ Invalid position or queue is empty");
    }
  }
}

void handleMoveCommand(const dpp::message_create_t& /*event*/, std::string_view args)
{
  if (args.empty())
  {
    reply(std::format("Usage: `{}move <from> <to>`", botConfig().commandPrefix));
    return;
  }

  const auto parsed = parseMoveArgs(args);
  if (!parsed)
  {
    reply("❌ Invalid positions");
    return;
  }

  const auto [fromPos, toPos] = *parsed;
  if (musicQueue.move(fromPos, toPos))
  {
    reply(std::format("↕️ Moved item from position {} to {}", fromPos, toPos));
  }
  else
  {
    reply("❌ Invalid positions or queue is empty");
  }
}

void handleNowPlayingCommand(const dpp::message_create_t& /*event*/)
{
  auto snapshot = voiceManager ? voiceManager->nowPlayingSnapshot() : NowPlayingSnapshot{};

  if (snapshot.title.empty())
  {
    if (const auto front = musicQueue.frontSnapshot(); front.item)
    {
      snapshot.title = front.item->query;
    }
  }

  if (snapshot.title.empty())
  {
    reply("📭 Nothing is playing or queued");
    return;
  }

  if (snapshot.playing)
  {
    reply(
      std::format(
        "🎧 Now playing: '{}' • elapsed: {} • repeat: {}",
        snapshot.title,
        formatDuration(snapshot.elapsed),
        repeatModeName(musicQueue.repeatMode())));
  }
  else
  {
    reply(std::format("🎧 Next: '{}'", snapshot.title));
  }
}

}  // namespace

void signalHandler(int /*signal*/)
{
  shutdownRequested.store(true, std::memory_order_release);
}

int main(int argc, char* argv[])
{
  std::string configPath = "config.json";
  if (argc > 1)
  {
    configPath = argv[1];
  }

  auto configResult = config::ConfigManager::loadFromFile(configPath);
  if (!configResult)
  {
    std::cerr << "Failed to load config: " << configResult.error() << "\n";
    return 1;
  }
  config::setGlobalConfig(std::move(*configResult));
  musicQueue.setDefaultVolumePercent(botConfig().defaultVolumePercent);

  audio::logging::setMinLevel(config::getConfig().bot().logLevel);

  auto resolverRuntime = validateResolverRuntime();
  if (!resolverRuntime)
  {
    std::cerr << "Failed to validate YouTube resolver runtime: " << resolverRuntime.error().message
              << "\n";
    return 1;
  }

  logging::info("Config loaded from: {}", configPath);

  resolutionCoordinator = std::make_unique<TrackResolutionCoordinator>(resolvePreparedTrack);
  resolutionCoordinator->setEnabled(config::youtubeResolverConfig().prefetchEnabled);

  voiceManager =
    std::make_unique<VoiceSessionManager>(musicQueue, shutdownRequested, activeResponseChannel);
  voiceManager->attachCoordinator(resolutionCoordinator.get());

  musicQueue.setRemovalCallback(
    [manager = voiceManager.get()](const std::vector<std::uint64_t>& itemIds) {
      manager->handleQueueItemsRemoved(itemIds);
    });
  musicQueue.setFrontChangeCallback(
    [manager = voiceManager.get()](const QueueFrontSnapshot& snapshot) {
      manager->handleResolutionFrontChange(snapshot);
    });
  logging::info(
    "Resolver prefetch is {}",
    config::youtubeResolverConfig().prefetchEnabled ? "enabled" : "disabled");

  // Prefer the dedicated response channel fall back to the first command channel.
  if (botConfig().responseChannelId != 0)
  {
    activeResponseChannel.store(botConfig().responseChannelId, std::memory_order_relaxed);
  }
  else if (!botConfig().commandChannelIds.empty())
  {
    activeResponseChannel.store(botConfig().commandChannelIds.front(), std::memory_order_relaxed);
  }

  std::signal(SIGINT, signalHandler);
  std::signal(SIGTERM, signalHandler);
  std::signal(SIGPIPE, SIG_IGN);  // Return EPIPE instead of killing process

  botStartTime = std::chrono::steady_clock::now();

  bot = std::make_unique<dpp::cluster>(
    botConfig().botToken, dpp::i_default_intents | dpp::i_message_content);
  voiceManager->attachCluster(bot.get());

  playRequestWorker = std::make_unique<PlayRequestWorker>(64, [](std::exception_ptr error) {
    try
    {
      if (error)
      {
        std::rethrow_exception(error);
      }
    }
    catch (const std::exception& exception)
    {
      logging::error("Unhandled play request error: {}", exception.what());
    }
    catch (...)
    {
      logging::error("Unhandled unknown play request error");
    }
  });

  bot->on_log([](const dpp::log_t& event) {
    switch (event.severity)
    {
      case dpp::ll_trace:
      case dpp::ll_debug:
        logging::debug("[DPP] {}", event.message);
        break;
      case dpp::ll_info:
        logging::info("[DPP] {}", event.message);
        break;
      case dpp::ll_warning:
        logging::warn("[DPP] {}", event.message);
        break;
      case dpp::ll_error:
      case dpp::ll_critical:
        logging::error("[DPP] {}", event.message);
        break;
    }
  });

  bot->on_ready([](const dpp::ready_t&) {
    if (shutdownRequested.load(std::memory_order_acquire))
    {
      return;
    }
    logging::info("{}", botConfig().startupMessage);
    bot->set_presence(
      dpp::presence(dpp::ps_online, dpp::at_game, std::string(botConfig().statusPlayingGame)));

    // After a full gateway reset (not the initial connection),
    // any existing or pending voice session is invalidated by Discord.
    if (initialReadyReceived.exchange(true, std::memory_order_acq_rel))
    {
      if (voiceManager)
      {
        voiceManager->recoverAfterGatewayReady();
      }
    }
  });

  bot->on_resumed(
    [](const dpp::resumed_t&) { logging::info("Gateway session resumed successfully"); });

  bot->on_message_create([](const dpp::message_create_t& event) {
    if (shutdownRequested.load(std::memory_order_acquire))
    {
      return;
    }
    const auto& msg = event.msg;

    if (!isCommandChannel(msg.channel_id))
    {
      return;
    }

    const std::string_view prefix = botConfig().commandPrefix;
    if (msg.author.id == bot->me.id || msg.content.empty() || !msg.content.starts_with(prefix))
    {
      return;
    }

    const dpp::snowflake respChannel = responseChannelFor(msg.channel_id);
    const auto parsed = splitCommandMessage(msg.content);
    const std::string_view cmd = parsed.command;
    const std::string_view args = parsed.args;

    // A matched command also claims the shared queue and reply channel, unless another
    // server holds them; unknown commands are left alone.
    auto isCmd = [&](std::initializer_list<std::string_view> names) {
      if (!cmd.starts_with(prefix))
      {
        return false;
      }
      const std::string_view cmdName = cmd.substr(prefix.size());
      if (!std::ranges::any_of(names, [&](std::string_view name) { return cmdName == name; }))
      {
        return false;
      }
      if (busyInOtherGuild(msg.guild_id))
      {
        // The configured response channel may belong to the busy server.
        reply(BUSY_ELSEWHERE_MESSAGE, msg.channel_id);
        return false;
      }
      takeOverForGuild(msg.guild_id);
      activeResponseChannel.store(
        static_cast<uint64_t>(std::as_const(respChannel)), std::memory_order_release);
      musicQueue.updateActivity();
      return true;
    };

    if (isCmd({"play", "p"}))
    {
      handlePlayCommand(event, args);
    }
    else if (isCmd({"playtop", "ptop"}))
    {
      handlePlayTopCommand(event, args);
    }
    else if (isCmd({"skip"}))
    {
      handleSkipCommand(event);
    }
    else if (isCmd({"queue", "q"}))
    {
      handleQueueCommand(event, args);
    }
    else if (isCmd({"clear"}))
    {
      handleClearCommand(event);
    }
    else if (isCmd({"shuffle"}))
    {
      handleShuffleCommand(event);
    }
    else if (isCmd({"stop"}))
    {
      handleStopCommand(event);
    }
    else if (isCmd({"pause"}))
    {
      handlePauseCommand(event);
    }
    else if (isCmd({"resume", "unpause"}))
    {
      handleResumeCommand(event);
    }
    else if (isCmd({"volume", "vol"}))
    {
      handleVolumeCommand(event, args);
    }
    else if (isCmd({"repeat", "loop"}))
    {
      handleRepeatCommand(event, args);
    }
    else if (isCmd({"uptime"}))
    {
      handleUptimeCommand(event);
    }
    else if (isCmd({"remove", "rm"}))
    {
      handleRemoveCommand(event, args);
    }
    else if (isCmd({"move", "mv"}))
    {
      handleMoveCommand(event, args);
    }
    else if (isCmd({"nowplaying", "np"}))
    {
      handleNowPlayingCommand(event);
    }
  });

  bot->on_guild_create([](const dpp::guild_create_t& event) {
    // event.created is a copy taken on DPP's socket thread, so reading it here is race-free.
    std::unordered_map<dpp::snowflake, dpp::snowflake> members;
    for (const auto& [userId, state] : event.created.voice_members)
    {
      members[userId] = state.channel_id;
    }
    std::lock_guard lock(voiceChannelsMutex);
    userVoiceChannels[event.created.id] = std::move(members);
  });

  bot->on_voice_ready([](const dpp::voice_ready_t& event) {
    if (shutdownRequested.load(std::memory_order_acquire))
    {
      return;
    }
    if (voiceManager)
    {
      voiceManager->handleVoiceReady(event);
    }
  });

  bot->on_voice_state_update([](const dpp::voice_state_update_t& event) {
    if (shutdownRequested.load(std::memory_order_acquire))
    {
      return;
    }
    rememberVoiceState(event.state);
    if (voiceManager)
    {
      voiceManager->handleVoiceStateUpdate(event);
    }
  });

  bot->start(dpp::st_return);

  bool gatewayRecoveryActive = false;
  bool restartForGatewayStall = false;
  std::chrono::steady_clock::time_point gatewayRecoveryStart{};

  while (!shutdownRequested.load(std::memory_order_acquire))
  {
    std::this_thread::sleep_for(std::chrono::seconds(1));

    auto* shard = bot ? bot->get_shard(0) : nullptr;
    const bool shardConnected = shard != nullptr && shard->is_connected();

    if (!initialReadyReceived.load(std::memory_order_acquire))
    {
      gatewayRecoveryActive = false;
      // DPP only logs a rejected token or a failed gateway lookup, so without this the
      // process would idle forever and the supervisor would never restart it.
      const auto waited = std::chrono::steady_clock::now() - botStartTime;
      if (waited >= botConfig().gatewayReconnectTimeout)
      {
        restartForGatewayStall = true;
        logging::error(
          "No gateway READY {}s after start; exiting so the supervisor can restart the bot",
          std::chrono::duration_cast<std::chrono::seconds>(waited).count());
        break;
      }
      continue;
    }

    if (shardConnected)
    {
      if (gatewayRecoveryActive)
      {
        const auto elapsed = std::chrono::steady_clock::now() - gatewayRecoveryStart;
        logging::info(
          "Gateway shard recovered after {}s",
          std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());
        gatewayRecoveryActive = false;
      }
      continue;
    }

    if (!gatewayRecoveryActive)
    {
      gatewayRecoveryActive = true;
      gatewayRecoveryStart = std::chrono::steady_clock::now();
      logging::warn(
        "Gateway shard disconnected; waiting up to {}s for recovery",
        std::chrono::duration_cast<std::chrono::seconds>(botConfig().gatewayReconnectTimeout)
          .count());
      continue;
    }

    const auto elapsed = std::chrono::steady_clock::now() - gatewayRecoveryStart;
    if (elapsed >= botConfig().gatewayReconnectTimeout)
    {
      restartForGatewayStall = true;
      logging::error(
        "Gateway reconnect stalled for {}s; exiting so the supervisor can restart the bot",
        std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());
      break;
    }
  }

  if (restartForGatewayStall)
  {
    logging::error("Skipping graceful shutdown after gateway stall; forcing process restart");
    std::cerr << std::flush;
    std::_Exit(1);
  }

  shutdownRequested.store(true, std::memory_order_release);
  logging::info("Shutting down...");

  // Queue mutations hold their publication lock while invoking the front
  // bridge. Detach without resolutionFrontMutex so an in-flight callback can
  // finish instead of forming publication -> bridge / bridge -> publication.
  musicQueue.setFrontChangeCallback({});
  musicQueue.setRemovalCallback({});
  if (resolutionCoordinator)
  {
    resolutionCoordinator->cancelAll();
  }

  // Send goodbye message before tearing anything down
  const auto respCh = responseChannel();
  if (respCh != dpp::snowflake(0) && bot)
  {
    reply(std::format("Time's up, gotta go. Adios! {}", botConfig().botReactionImage), respCh);
    // Give the HTTP request time to dispatch before we tear down
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }

  // Stop worker thread while bot and playRequestWorker objects remain alive;
  // unique_ptr resets wait until after bot->shutdown(); bot.reset().
  if (playRequestWorker)
  {
    playRequestWorker->shutdown();
  }

  musicQueue.shutdown();
  musicQueue.requestSkip();

  if (voiceManager)
  {
    voiceManager->stopVoiceAndDisconnect();
  }

  if (bot)
  {
    if (auto* shutdownShard = bot->get_shard(0))
    {
      shutdownShard->send_close_packet();
    }
    bot->shutdown();
    bot.reset();
  }

  // DPP's cluster::pool is now completely stopped and joined; safe to destroy
  // workers, coordinators, and voice session manager.
  if (playRequestWorker)
  {
    playRequestWorker.reset();
  }
  if (resolutionCoordinator)
  {
    resolutionCoordinator->shutdown();
    resolutionCoordinator.reset();
  }
  if (voiceManager)
  {
    voiceManager->attachCoordinator(nullptr);
    voiceManager->attachCluster(nullptr);
    voiceManager.reset();
  }

  return 0;
}
