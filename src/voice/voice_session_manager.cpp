#include "voice/voice_session_manager.h"

#include "core/audio_logging.h"
#include "audio/audio_streamer.h"
#include "core/config_manager.h"
#include "resolver/extractor.h"
#include "resolver/prepared_track_resolver.h"

#include <dpp/cluster.h>
#include <dpp/discordclient.h>
#include <dpp/discordvoiceclient.h>
#include <dpp/message.h>
#include <dpp/presence.h>
#include <exception>
#include <format>
#include <shared_mutex>
#include <utility>

namespace logging = audio::logging;

namespace {

[[nodiscard]] const config::BotConfig& botConfig()
{
  return config::getConfig().bot();
}

[[nodiscard]] std::optional<TrackResolutionRequest>
  resolutionRequestFor(const QueueFrontSnapshot& snapshot)
{
  if (!snapshot.item)
  {
    return std::nullopt;
  }
  return TrackResolutionRequest{
    .itemId = snapshot.item->itemId,
    .query = snapshot.item->query,
  };
}

[[nodiscard]] std::string_view preparedTrackSourceName(PreparedTrackSource source) noexcept
{
  switch (source)
  {
    case PreparedTrackSource::Foreground:
      return "foreground";
    case PreparedTrackSource::PrefetchDisabled:
      return "prefetch_disabled";
    case PreparedTrackSource::PrefetchPromoted:
      return "prefetch_promoted_to_foreground";
    case PreparedTrackSource::PrefetchHit:
      return "prefetch_hit";
    case PreparedTrackSource::PrefetchFailedFallback:
      return "prefetch_failed_foreground_fallback";
    case PreparedTrackSource::PrefetchCancelledFallback:
      return "prefetch_cancelled_foreground_fallback";
    case PreparedTrackSource::PrefetchStaleFallback:
      return "prefetch_stale_foreground_fallback";
    case PreparedTrackSource::PrefetchLiveFallback:
      return "prefetch_live_foreground_fallback";
    case PreparedTrackSource::RepeatReuse:
      return "repeat_reuse";
  }
  return "unknown";
}

}  // namespace

struct VoiceSessionManager::VoiceClientLease
{
  std::shared_lock<std::shared_mutex> lifetimeLock;
  std::shared_ptr<dpp::discord_voice_client> client;

  [[nodiscard]] explicit operator bool() const noexcept
  {
    return client != nullptr;
  }
  [[nodiscard]] dpp::discord_voice_client* operator->() const noexcept
  {
    return client.get();
  }
};

VoiceSessionManager::VoiceSessionManager(
  MusicQueueManager& queue,
  std::atomic<bool>& shutdownRequested,
  std::atomic<std::uint64_t>& activeResponseChannel)
  : _queue(queue)
  , _shutdownRequested(shutdownRequested)
  , _activeResponseChannel(activeResponseChannel)
{}

VoiceSessionManager::~VoiceSessionManager()
{
  stopVoiceAndDisconnect();
}

void VoiceSessionManager::attachCluster(dpp::cluster* cluster)
{
  _cluster.store(cluster, std::memory_order_release);
}

void VoiceSessionManager::attachCoordinator(TrackResolutionCoordinator* coordinator)
{
  std::lock_guard frontLock(_resolutionFrontMutex);
  _coordinator.store(coordinator, std::memory_order_release);
}

dpp::snowflake VoiceSessionManager::responseChannel() const noexcept
{
  return dpp::snowflake(_activeResponseChannel.load(std::memory_order_acquire));
}

dpp::snowflake VoiceSessionManager::busyGuildId() const noexcept
{
  const bool busy = _voiceConnected.load(std::memory_order_acquire)
                    || _voiceConnectionPending.load(std::memory_order_acquire);
  return dpp::snowflake(busy ? _currentGuildId.load(std::memory_order_acquire) : 0);
}

bool VoiceSessionManager::isActiveVoiceSession(std::uint64_t expectedGeneration) const noexcept
{
  return _voiceConnected.load(std::memory_order_acquire)
         && _voiceSessionGeneration.load(std::memory_order_acquire) == expectedGeneration;
}

VoiceSessionManager::VoiceClientLease
  VoiceSessionManager::voiceClientForSessionLocked(std::uint64_t expectedGeneration)
{
  if (!isActiveVoiceSession(expectedGeneration) || !_activeVoiceConnection)
  {
    return {};
  }
  std::shared_lock lifetimeLock(_activeVoiceConnection->voiceclient_mutex);
  auto voiceClient = _activeVoiceConnection->voiceclient;
  if (!voiceClient || voiceClient->get_unique_id() != _activeVoiceClientUniqueId)
  {
    return {};
  }
  return VoiceClientLease{
    .lifetimeLock = std::move(lifetimeLock),
    .client = std::move(voiceClient),
  };
}

bool VoiceSessionManager::hasCurrentDppVoiceConnection(std::uint64_t guildId) const
{
  auto* cluster = _cluster.load(std::memory_order_acquire);
  if (auto* shard = cluster ? cluster->get_shard(0) : nullptr)
  {
    std::shared_lock voiceMapLock(shard->voice_mutex);
    return shard->connecting_voice_channels.contains(dpp::snowflake(guildId));
  }
  return false;
}

void VoiceSessionManager::scheduleDisconnect(
  dpp::snowflake guildId, std::uint64_t expectedGeneration)
{
  auto* cluster = _cluster.load(std::memory_order_acquire);
  if (!cluster)
  {
    return;
  }
  std::lock_guard lock(_disconnectThreadsMutex);
  if (!_disconnectThreadsAccepting)
  {
    return;
  }
  // Prune completed threads to avoid unbounded growth.
  for (auto it = _disconnectThreads.begin(); it != _disconnectThreads.end();)
  {
    if (it->done->load(std::memory_order_acquire))
    {
      if (it->thread.joinable())
      {
        it->thread.join();
      }
      it = _disconnectThreads.erase(it);
    }
    else
    {
      ++it;
    }
  }
  auto done = std::make_shared<std::atomic<bool>>(false);
  _disconnectThreads.push_back(
    TrackedThread{
      .thread = std::jthread([this, guildId, expectedGeneration, cluster, done] {
        // Admission and disconnect use the same lifecycle mutex. If a new attempt in
        // this guild won the race, leave its freshly inserted DPP map entry alone.
        std::lock_guard sessionLock(_voiceSessionMutex);
        // A newer session elsewhere must not keep the bot parked in this guild's channel.
        const bool currentGuild = guildId == _currentGuildId.load(std::memory_order_acquire);
        const bool joiningThisGuild =
          _voiceConnectionPending.load(std::memory_order_acquire) && currentGuild;
        if (
          (currentGuild
           && _voiceSessionGeneration.load(std::memory_order_acquire) != expectedGeneration)
          || joiningThisGuild)
        {
          done->store(true, std::memory_order_release);
          return;
        }
        if (auto* shard = cluster->get_shard(0))
        {
          shard->disconnect_voice(guildId);
        }
        done->store(true, std::memory_order_release);
      }),
      .done = done,
    });
}

std::optional<std::uint64_t> VoiceSessionManager::invalidateVoiceSession(
  std::optional<std::uint64_t> expectedGeneration,
  std::optional<voice_session::Identity> expectedIdentity,
  std::shared_ptr<dpp::voiceconn>* retiredOut)
{
  // Keep the retired DPP connection alive until after _voiceClientMutex is
  // released. Its destructor stops and destroys the voice client.
  std::shared_ptr<dpp::voiceconn> retiredConnection;
  std::uint64_t invalidatedGeneration = 0;
  {
    std::lock_guard lock(_voiceClientMutex);

    const std::uint64_t currentGeneration = _voiceSessionGeneration.load(std::memory_order_acquire);
    if (
      (expectedGeneration && *expectedGeneration != currentGeneration)
      || (expectedIdentity
          && !voice_session::identitiesMatch(
            voice_session::Identity{
              .guildId = _activeVoiceGuildId,
              .sessionId = _activeVoiceSessionId,
            },
            *expectedIdentity))
      || !_voiceConnected.exchange(false, std::memory_order_acq_rel))
    {
      return std::nullopt;
    }

    invalidatedGeneration =
      _voiceSessionGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    retiredConnection = std::move(_activeVoiceConnection);
    _activeVoiceClientUniqueId = 0;
    _activeVoiceGuildId = 0;
    _activeVoiceSessionId.clear();
    _queue.setDisconnected(true);
    _queue.requestSkip();
    if (auto* coordinator = _coordinator.load(std::memory_order_acquire))
    {
      coordinator->cancelAll();
      logging::info("Resolution stage: voice_session_invalidated; preparation_cancelled");
    }
    _voiceClientCv.notify_all();
  }
  if (retiredOut)
  {
    *retiredOut = std::move(retiredConnection);
  }
  return invalidatedGeneration;
}

void VoiceSessionManager::connectVoiceIfNeeded(
  dpp::snowflake guildId, dpp::snowflake channelId, bool retryAttempt)
{
  // Destroy any removed stale dpp::voiceconn outside both DPP and session locks.
  std::shared_ptr<dpp::voiceconn> expiredPendingConnection;
  std::shared_ptr<dpp::voiceconn> staleConnection;

  // Serialize admission with READY publication and disconnect correlation.
  // DPP inserts its voiceconn synchronously inside connect_voice(), so a
  // queued disconnect callback cannot mistake a newer attempt for its own.
  std::lock_guard sessionLock(_voiceSessionMutex);
  if (
    _shutdownRequested.load(std::memory_order_acquire)
    || _voiceConnected.load(std::memory_order_acquire))
  {
    return;
  }

  auto* cluster = _cluster.load(std::memory_order_acquire);
  const auto now = std::chrono::steady_clock::now();
  if (_voiceConnectionPending.load(std::memory_order_acquire))
  {
    if (now - _voiceConnectionPendingSince < PENDING_VOICE_TIMEOUT)
    {
      return;
    }
    logging::warn(
      "Pending voice connection timed out after {}s; resetting pending state",
      std::chrono::duration_cast<std::chrono::seconds>(now - _voiceConnectionPendingSince).count());
    _voiceConnectionPending.store(false, std::memory_order_release);
    _voiceConnectionPendingSince = {};

    const auto previousGuildId = dpp::snowflake(_currentGuildId.load(std::memory_order_acquire));
    if (previousGuildId != dpp::snowflake(0) && previousGuildId != guildId)
    {
      if (auto* shard = cluster ? cluster->get_shard(0) : nullptr)
      {
        std::unique_lock voiceMapLock(shard->voice_mutex);
        const auto stale = shard->connecting_voice_channels.find(previousGuildId);
        if (stale != shard->connecting_voice_channels.end())
        {
          expiredPendingConnection = std::move(stale->second);
          shard->connecting_voice_channels.erase(stale);
        }
      }
    }
  }

  if (!retryAttempt)
  {
    _voiceConnectionRetryCount = 0;
  }
  // Guild first, so busyGuildId() never pairs the new pending flag with the old guild.
  _currentGuildId.store(
    static_cast<std::uint64_t>(std::as_const(guildId)), std::memory_order_release);
  _voiceConnectionPending.store(true, std::memory_order_release);
  _voiceConnectionPendingSince = now;
  if (cluster)
  {
    if (auto* shard = cluster->get_shard(0))
    {
      logging::debug("Initiating voice connection");
      try
      {
        // A just-ended session may still occupy DPP's guild map until its
        // asynchronous disconnect worker runs. connect_voice() is a no-op for
        // that same channel, which would otherwise leave pending=true forever.
        {
          std::unique_lock voiceMapLock(shard->voice_mutex);
          const auto stale = shard->connecting_voice_channels.find(guildId);
          if (stale != shard->connecting_voice_channels.end())
          {
            staleConnection = std::move(stale->second);
            shard->connecting_voice_channels.erase(stale);
          }
        }
        if (staleConnection)
        {
          logging::debug("Removing stale DPP voice connection before reconnect");
        }
        shard->connect_voice(guildId, channelId, false, false, true);
        // Without this a join Discord never completes is only noticed on the next play request.
        cluster->start_timer(
          [this, cluster, attempt = ++_voiceConnectionAttempt](dpp::timer timer) {
            cluster->stop_timer(timer);
            // Timers tick on DPP's socket thread; never block it on the session lock.
            cluster->queue_work(0, [this, attempt] { expirePendingConnection(attempt); });
          },
          PENDING_VOICE_TIMEOUT.count());
      }
      catch (const std::exception& error)
      {
        _voiceConnectionPending.store(false, std::memory_order_release);
        _voiceConnectionPendingSince = {};
        logging::error("Failed to initiate voice connection: {}", error.what());
        return;
      }
      return;
    }
  }
  _voiceConnectionPending.store(false, std::memory_order_release);
  _voiceConnectionPendingSince = {};
}

void VoiceSessionManager::clearPendingConnection()
{
  std::lock_guard sessionLock(_voiceSessionMutex);
  _voiceConnectionPending.store(false, std::memory_order_release);
  _voiceConnectionPendingSince = {};
  _voiceConnectionRetryCount = 0;
}

void VoiceSessionManager::expirePendingConnection(std::uint64_t attempt)
{
  std::uint64_t guildId = 0;
  std::uint64_t generation = 0;
  {
    std::lock_guard sessionLock(_voiceSessionMutex);
    if (
      _shutdownRequested.load(std::memory_order_acquire)
      || !_voiceConnectionPending.load(std::memory_order_acquire)
      || _voiceConnectionAttempt != attempt)
    {
      return;
    }
    _voiceConnectionPending.store(false, std::memory_order_release);
    _voiceConnectionPendingSince = {};
    guildId = _currentGuildId.load(std::memory_order_acquire);
    // Read under the lock so a session a newer join publishes later is never disconnected.
    generation = _voiceSessionGeneration.load(std::memory_order_acquire);
  }
  logging::warn(
    "Voice connection not ready after {}s; abandoning join", PENDING_VOICE_TIMEOUT.count());
  // Also tells Discord to drop a half-finished join; skips itself if a new join starts.
  scheduleDisconnect(dpp::snowflake(guildId), generation);
  notifyJoinFailed();
}

void VoiceSessionManager::notifyJoinFailed()
{
  if (
    auto* cluster = _cluster.load(std::memory_order_acquire);
    cluster != nullptr && !_shutdownRequested.load(std::memory_order_acquire))
  {
    cluster->message_create(
      dpp::message()
        .set_channel_id(responseChannel())
        .set_content("❌ Couldn't join the voice channel (missing permission or channel full?)"));
  }
}

void VoiceSessionManager::reconnectQueuedFrontIfNeeded(bool retryAttempt)
{
  const auto front = _queue.frontSnapshot();
  if (front.item)
  {
    connectVoiceIfNeeded(front.item->guildId, front.item->channelId, retryAttempt);
  }
}

void VoiceSessionManager::cleanupStaleVoice(
  std::string_view reason, std::optional<voice_session::Identity> expectedIdentity)
{
  // Destroy the retired voice connection outside _voiceSessionMutex.
  std::shared_ptr<dpp::voiceconn> retiredConnection;
  std::optional<std::uint64_t> generation;
  std::uint64_t disconnectGuildId = _currentGuildId.load(std::memory_order_acquire);
  bool retryPendingConnection = false;
  bool retryLimitReached = false;
  {
    // READY holds this lock across old-session teardown and publication. A
    // disconnect observed during that transition must invalidate the newly
    // published session instead of being lost while _voiceConnected is false.
    std::lock_guard sessionLock(_voiceSessionMutex);
    if (_shutdownRequested.load(std::memory_order_acquire))
    {
      return;
    }
    generation = invalidateVoiceSession(std::nullopt, expectedIdentity, &retiredConnection);
    if (generation)
    {
      _voiceConnectionPending.store(false, std::memory_order_release);
      _voiceConnectionPendingSince = {};
      disconnectGuildId = expectedIdentity ? expectedIdentity->guildId
                                           : _currentGuildId.load(std::memory_order_acquire);
    }
    const auto pendingAction =
      !generation && expectedIdentity
        ? voice_session::pendingDisconnectAction(
            expectedIdentity->guildId,
            voice_session::PendingDisconnectState{
              .connected = _voiceConnected.load(std::memory_order_acquire),
              .pending = _voiceConnectionPending.load(std::memory_order_acquire),
              .currentDppConnectionPresent =
                hasCurrentDppVoiceConnection(expectedIdentity->guildId),
              .currentGuildId = _currentGuildId.load(std::memory_order_acquire),
              .retryCount = _voiceConnectionRetryCount,
              .maxRetries = MAX_VOICE_CONNECTION_RETRIES,
            })
        : voice_session::PendingDisconnectAction::Ignore;
    if (pendingAction == voice_session::PendingDisconnectAction::Retry)
    {
      _voiceConnectionPending.store(false, std::memory_order_release);
      _voiceConnectionPendingSince = {};
      ++_voiceConnectionRetryCount;
      retryPendingConnection = true;
    }
    else if (pendingAction == voice_session::PendingDisconnectAction::Exhausted)
    {
      _voiceConnectionPending.store(false, std::memory_order_release);
      _voiceConnectionPendingSince = {};
      retryLimitReached = true;
    }
  }
  retiredConnection.reset();
  if (!generation)
  {
    if (retryPendingConnection)
    {
      logging::warn("Voice connection attempt ended before READY; retrying queued front");
      reconnectQueuedFrontIfNeeded(true);
    }
    else if (retryLimitReached)
    {
      logging::error(
        "Voice connection failed after {} retries; a new play request will retry",
        MAX_VOICE_CONNECTION_RETRIES);
      notifyJoinFailed();
    }
    return;
  }
  logging::warn("Cleaning up stale voice state: {}", reason);
  if (expectedIdentity)
  {
    // Discord removed the bot from voice; a gateway reset rejoins and keeps the settings.
    _queue.resetPlaybackSettings();
  }

  // Disconnect on a separate thread — disconnect_voice can re-enter
  // on_voice_ready on the same DPP thread, which would deadlock.
  scheduleDisconnect(dpp::snowflake(disconnectGuildId), *generation);
}

void VoiceSessionManager::recoverAfterGatewayReady()
{
  using voice_session::GatewayReadyRecoveryAction;

  GatewayReadyRecoveryAction action = GatewayReadyRecoveryAction::Ignore;
  std::shared_ptr<dpp::voiceconn> stalePendingConnection;
  {
    std::lock_guard sessionLock(_voiceSessionMutex);
    if (_shutdownRequested.load(std::memory_order_acquire))
    {
      return;
    }

    action = voice_session::gatewayReadyRecoveryAction({
      .connected = _voiceConnected.load(std::memory_order_acquire),
      .pending = _voiceConnectionPending.load(std::memory_order_acquire),
      .retryCount = _voiceConnectionRetryCount,
      .maxRetries = MAX_VOICE_CONNECTION_RETRIES,
    });
    if (
      action == GatewayReadyRecoveryAction::RetryPending
      || action == GatewayReadyRecoveryAction::PendingExhausted)
    {
      _voiceConnectionPending.store(false, std::memory_order_release);
      _voiceConnectionPendingSince = {};
      if (action == GatewayReadyRecoveryAction::RetryPending)
      {
        ++_voiceConnectionRetryCount;
      }

      const auto guildId = dpp::snowflake(_currentGuildId.load(std::memory_order_acquire));
      auto* cluster = _cluster.load(std::memory_order_acquire);
      if (auto* shard = cluster ? cluster->get_shard(0) : nullptr)
      {
        std::unique_lock voiceMapLock(shard->voice_mutex);
        const auto stale = shard->connecting_voice_channels.find(guildId);
        if (stale != shard->connecting_voice_channels.end())
        {
          stalePendingConnection = std::move(stale->second);
          shard->connecting_voice_channels.erase(stale);
        }
      }
    }
  }

  // Destroy the retired voice connection without holding either lifecycle or
  // DPP map locks; its shutdown can join callbacks and worker threads.
  stalePendingConnection.reset();

  switch (action)
  {
    case GatewayReadyRecoveryAction::InvalidateConnected:
      cleanupStaleVoice("gateway sent new READY (session was not resumable)");
      {
        // Let the old session put back its unstarted track before reading the queue front.
        // As in handleVoiceReady, the session thread never takes this lock. A session
        // published since the cleanup is newer and must keep running.
        std::lock_guard sessionLock(_voiceSessionMutex);
        if (!_voiceConnected.load(std::memory_order_acquire) && _voiceSessionThread.joinable())
        {
          _voiceSessionThread.request_stop();
          _voiceSessionThread.join();
        }
      }
      if (!_voiceConnected.load(std::memory_order_acquire) && !_queue.frontSnapshot().item)
      {
        // Nothing to rejoin for, so the bot has left for good.
        _queue.resetPlaybackSettings();
      }
      reconnectQueuedFrontIfNeeded(false);
      break;
    case GatewayReadyRecoveryAction::RetryPending:
      logging::warn("Gateway reset interrupted voice connection; retrying queued front");
      reconnectQueuedFrontIfNeeded(true);
      break;
    case GatewayReadyRecoveryAction::PendingExhausted:
      logging::error(
        "Gateway reset interrupted voice connection after {} retries; a new play request will "
        "retry",
        MAX_VOICE_CONNECTION_RETRIES);
      notifyJoinFailed();
      break;
    case GatewayReadyRecoveryAction::Ignore:
      break;
  }
}

void VoiceSessionManager::handleVoiceReady(const dpp::voice_ready_t& event)
{
  if (_shutdownRequested.load(std::memory_order_acquire))
  {
    return;
  }
  auto* vc = event.voice_client;
  if (!vc)
  {
    return;
  }

  std::shared_ptr<dpp::voiceconn> readyConnection;
  std::shared_ptr<dpp::discord_voice_client> readyVoiceClient;
  std::shared_ptr<dpp::voiceconn> retiredConnection;
  // Serialize READY callbacks for the lifetime of the old-thread join and replacement.
  // cleanupStaleVoice takes the same mutex so a disconnect observed during
  // setup is applied after publication instead of being lost.
  std::lock_guard sessionLock(_voiceSessionMutex);
  if (_shutdownRequested.load(std::memory_order_acquire))
  {
    return;
  }

  auto* cluster = _cluster.load(std::memory_order_acquire);
  if (auto* shard = cluster ? cluster->get_shard(0) : nullptr)
  {
    std::shared_lock voiceMapLock(shard->voice_mutex);
    const auto connection = shard->connecting_voice_channels.find(vc->server_id);
    if (connection != shard->connecting_voice_channels.end())
    {
      readyConnection = connection->second;
    }
  }
  if (readyConnection)
  {
    // Release voiceclient_mutex immediately after copying the shared_ptr so
    // it is never held across _voiceClientMutex, thread joins, or queue work.
    std::shared_lock readyClientLifetime(readyConnection->voiceclient_mutex);
    readyVoiceClient = readyConnection->voiceclient;
  }

  const auto readyGuildId = static_cast<std::uint64_t>(std::as_const(vc->server_id));
  const bool correlated =
    readyConnection && readyConnection->guild_id == vc->server_id && readyVoiceClient.get() == vc;
  if (!correlated || readyGuildId != _currentGuildId.load(std::memory_order_acquire))
  {
    logging::warn("Ignoring stale or uncorrelated voice READY for guild {}", readyGuildId);
    if (correlated)
    {
      // A live connection to a guild the bot no longer serves, e.g. a join !stop cancelled
      // before another server's began. Leave it; the current guild is never this one.
      scheduleDisconnect(
        dpp::snowflake(readyGuildId), _voiceSessionGeneration.load(std::memory_order_acquire));
    }
    return;
  }

  std::uint64_t newGeneration = 0;
  bool replacingSession = false;
  bool continuingConnection = false;
  bool unexpectedReady = false;
  {
    std::lock_guard lock(_voiceClientMutex);
    const bool wasConnected = _voiceConnected.load(std::memory_order_acquire);
    unexpectedReady = !voice_session::readyIsExpected(
      wasConnected, _voiceConnectionPending.load(std::memory_order_acquire));
    if (!unexpectedReady)
    {
      continuingConnection = wasConnected && _activeVoiceConnection == readyConnection;
      replacingSession = voice_session::replacesActiveSession({
        .connected = wasConnected,
        .sameConnection = continuingConnection,
      });
      if (continuingConnection)
      {
        _activeVoiceSessionId = vc->sessionid;
        _activeVoiceClientUniqueId = vc->get_unique_id();
        _voiceConnectionPending.store(false, std::memory_order_release);
        _voiceConnectionPendingSince = {};
        _voiceConnectionRetryCount = 0;
        _voiceClientCv.notify_all();
      }
      else
      {
        _voiceConnected.store(false, std::memory_order_release);
        newGeneration = _voiceSessionGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        retiredConnection = std::move(_activeVoiceConnection);
        _activeVoiceClientUniqueId = 0;
        if (replacingSession)
        {
          _queue.setDisconnected(true);
          _queue.requestSkip();
          if (auto* coordinator = _coordinator.load(std::memory_order_acquire))
          {
            coordinator->cancelAll();
          }
        }
      }
    }
  }
  if (unexpectedReady)
  {
    // e.g. !stop cancelled a join that Discord still completed. No session thread exists to
    // run the idle timeout, so leave now; the disconnect skips itself if a new join starts.
    logging::warn("Leaving voice after unexpected READY for inactive guild {}", readyGuildId);
    scheduleDisconnect(
      dpp::snowflake(readyGuildId), _voiceSessionGeneration.load(std::memory_order_acquire));
    return;
  }
  if (continuingConnection)
  {
    forcePublishResolutionFront();
    logging::info("Voice client reconnected without replacing the playback session");
    return;
  }
  if (_voiceSessionThread.joinable())
  {
    _voiceSessionThread.request_stop();
    _voiceSessionThread.join();
  }

  // Publish the client, queue state, and session thread as one voice-state transition.
  // cleanupStaleVoice uses the same lock, so it can only tear down either the old state or
  // the fully initialized replacement.
  {
    std::lock_guard lock(_voiceClientMutex);
    if (!voice_session::mayPublish(
          _shutdownRequested.load(std::memory_order_acquire),
          _voiceSessionGeneration.load(std::memory_order_acquire),
          newGeneration))
    {
      _voiceConnectionPending.store(false, std::memory_order_release);
      _voiceConnectionPendingSince = {};
      logging::warn("Voice READY {} was superseded during setup", newGeneration);
      return;
    }
    _activeVoiceConnection = readyConnection;
    _activeVoiceClientUniqueId = vc->get_unique_id();
    _activeVoiceGuildId = readyGuildId;
    _activeVoiceSessionId = vc->sessionid;
    _voiceConnected.store(true, std::memory_order_release);
    _voiceConnectionPending.store(false, std::memory_order_release);
    _voiceConnectionPendingSince = {};
    _voiceConnectionRetryCount = 0;

    _queue.resetForNewSession();
    const auto guildId = dpp::snowflake(_currentGuildId.load(std::memory_order_acquire));
    _voiceSessionStart.store(std::chrono::steady_clock::now(), std::memory_order_release);
    _voiceSessionThread =
      std::jthread([this, guildId, newGeneration](const std::stop_token& stopToken) {
        voiceSessionLoop(stopToken, guildId, newGeneration);
      });
    _voiceClientCv.notify_all();
  }
  forcePublishResolutionFront();
  logging::info("Voice client set (ptr={})", static_cast<void*>(vc));
}

void VoiceSessionManager::handleVoiceStateUpdate(const dpp::voice_state_update_t& event)
{
  if (_shutdownRequested.load(std::memory_order_acquire))
  {
    return;
  }
  auto* cluster = _cluster.load(std::memory_order_acquire);
  if (!cluster || event.state.user_id != cluster->me.id)
  {
    return;
  }
  if (!event.state.channel_id)
  {
    logging::info("Bot disconnected from voice channel");
    cleanupStaleVoice(
      "bot left voice channel",
      voice_session::Identity{
        .guildId = static_cast<std::uint64_t>(event.state.guild_id),
        .sessionId = event.state.session_id,
      });
  }
}

void VoiceSessionManager::handleResolutionFrontChange(const QueueFrontSnapshot& snapshot)
{
  std::lock_guard frontLock(_resolutionFrontMutex);
  auto* coordinator = _coordinator.load(std::memory_order_acquire);
  if (
    _shutdownRequested.load(std::memory_order_acquire)
    || snapshot.revision <= _lastResolutionFrontRevision)
  {
    return;
  }
  _lastResolutionFrontRevision = snapshot.revision;
  if (!coordinator)
  {
    return;
  }
  if (snapshot.item)
  {
    const auto queueAge = snapshot.item->enqueuedAt == std::chrono::steady_clock::time_point{}
                            ? std::chrono::milliseconds::zero()
                            : std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - snapshot.item->enqueuedAt);
    logging::info(
      "Queue stage: revision={} front_item={} published queue_age_ms={}",
      snapshot.revision,
      snapshot.item->itemId,
      queueAge.count());
  }
  else
  {
    logging::info("Queue stage: revision={} front_empty", snapshot.revision);
  }
  coordinator->updateFront(resolutionRequestFor(snapshot));
}

void VoiceSessionManager::handleQueueItemsRemoved(const std::vector<std::uint64_t>& itemIds)
{
  std::lock_guard frontLock(_resolutionFrontMutex);
  auto* coordinator = _coordinator.load(std::memory_order_acquire);
  if (_shutdownRequested.load(std::memory_order_acquire) || !coordinator)
  {
    return;
  }
  for (const auto itemId : itemIds)
  {
    coordinator->invalidate(itemId);
  }
}

void VoiceSessionManager::forcePublishResolutionFront()
{
  const auto snapshot = _queue.frontSnapshot();
  {
    std::lock_guard frontLock(_resolutionFrontMutex);
    auto* coordinator = _coordinator.load(std::memory_order_acquire);
    if (
      _shutdownRequested.load(std::memory_order_acquire) || !coordinator
      || snapshot.revision < _lastResolutionFrontRevision)
    {
      return;
    }
    _lastResolutionFrontRevision = snapshot.revision;
    coordinator->updateFront(resolutionRequestFor(snapshot));
  }
  // Also release a queue claim waiting for this revision. The normal callback
  // ignores the equal revision, while the queue records it as published.
  _queue.publishFrontChange();
}

bool VoiceSessionManager::requestSkipIfPlaying()
{
  bool skipped = false;
  {
    std::lock_guard voiceLock(_voiceClientMutex);
    if (_queue.isPlaying())
    {
      _queue.requestSkip();
      skipped = true;
    }
  }
  if (skipped)
  {
    _voiceClientCv.notify_all();
  }
  return skipped;
}

NowPlayingSnapshot VoiceSessionManager::nowPlayingSnapshot() const
{
  std::lock_guard lock(_playTimeMutex);
  const bool playing = _isCurrentlyPlaying.load(std::memory_order_acquire);
  return NowPlayingSnapshot{
    .playing = playing,
    .title = _currentTrackTitle,
    .elapsed = playing ? (std::chrono::steady_clock::now() - _currentTrackStart)
                       : std::chrono::steady_clock::duration::zero(),
  };
}

VoiceUptimeSnapshot VoiceSessionManager::uptimeSnapshot() const
{
  if (!_voiceConnected.load(std::memory_order_acquire))
  {
    return {};
  }
  const auto now = std::chrono::steady_clock::now();
  const auto sessionStart = _voiceSessionStart.load(std::memory_order_acquire);
  std::lock_guard lock(_playTimeMutex);
  auto totalPlay = _totalPlayTime.load(std::memory_order_acquire);
  if (_isCurrentlyPlaying.load(std::memory_order_acquire))
  {
    totalPlay += now - _currentTrackStart;
  }
  return VoiceUptimeSnapshot{
    .connected = true,
    .sessionDuration = now - sessionStart,
    .totalPlayTime = totalPlay,
  };
}

void VoiceSessionManager::stopVoiceAndDisconnect()
{
  _voiceClientCv.notify_all();
  {
    std::lock_guard sessionLock(_voiceSessionMutex);
    _voiceConnectionPending.store(false, std::memory_order_release);
    _voiceConnectionPendingSince = {};
    if (_voiceSessionThread.joinable())
    {
      _voiceSessionThread.request_stop();
      _voiceSessionThread.join();
    }
  }

  auto* cluster = _cluster.load(std::memory_order_acquire);
  dpp::discord_client* shutdownShard = cluster ? cluster->get_shard(0) : nullptr;
  const auto guildId = dpp::snowflake(_currentGuildId.load(std::memory_order_acquire));

  if (invalidateVoiceSession())
  {
    if (shutdownShard)
    {
      shutdownShard->disconnect_voice(guildId);
    }
  }

  joinDisconnectThreads();

  if (
    shutdownShard && guildId != dpp::snowflake(0)
    && hasCurrentDppVoiceConnection(static_cast<std::uint64_t>(guildId)))
  {
    shutdownShard->disconnect_voice(guildId);
  }
}

void VoiceSessionManager::joinDisconnectThreads()
{
  std::vector<TrackedThread> threadsToJoin;
  {
    std::lock_guard lock(_disconnectThreadsMutex);
    _disconnectThreadsAccepting = false;
    threadsToJoin.swap(_disconnectThreads);
  }
  for (auto& tracked : threadsToJoin)
  {
    if (tracked.thread.joinable())
    {
      tracked.thread.join();
    }
  }
}

VoiceSessionManager::PlaybackResult VoiceSessionManager::streamAudio(
  const QueueItem& item,
  std::uint64_t sessionGeneration,
  const std::stop_token& sessionStopToken,
  std::optional<TrackResolutionClaim> resolutionClaim,
  std::uint64_t playbackSkipGeneration)
{
  using Clock = std::chrono::steady_clock;

  logging::info("Playback stage: item={} foreground_acquire_started", item.itemId);
  _queue.setPlaying(true);

  bool finalized = false;
  struct PlayingGuard
  {
    MusicQueueManager& queue;
    bool& finalizedFlag;
    ~PlayingGuard()
    {
      if (!finalizedFlag)
      {
        queue.setPlaying(false);
      }
    }
  } playingGuard{_queue, finalized};

  bool hasLoggedNowPlaying = false;
  bool audioWasSent = false;
  std::optional<Clock::time_point> playbackStartedAt;
  auto cancelRequested = [this, &sessionStopToken, sessionGeneration] {
    return sessionStopToken.stop_requested() || _shutdownRequested.load(std::memory_order_acquire)
           || _queue.shouldStop() || !isActiveVoiceSession(sessionGeneration);
  };
  auto finalizePlayback =
    [&](PlaybackOutcome outcome, std::optional<PreparedTrack> repeatPreparation) {
      finalized = true;
      _queue.setPlaying(false);
      {
        std::lock_guard lock(_playTimeMutex);
        if (playbackStartedAt)
        {
          const auto trackDuration = Clock::now() - *playbackStartedAt;
          _totalPlayTime.store(
            _totalPlayTime.load(std::memory_order_relaxed) + trackDuration,
            std::memory_order_release);
        }
        _isCurrentlyPlaying.store(false, std::memory_order_release);
        _currentTrackTitle.clear();
      }
      if (
        auto* cluster = _cluster.load(std::memory_order_acquire);
        cluster != nullptr && !_shutdownRequested.load(std::memory_order_acquire))
      {
        cluster->set_presence(
          dpp::presence(dpp::ps_online, dpp::at_game, std::string(botConfig().statusPlayingGame)));
      }
      if (outcome != PlaybackOutcome::Completed)
      {
        repeatPreparation.reset();
      }
      return PlaybackResult{
        .outcome = outcome,
        .repeatPreparation = std::move(repeatPreparation),
        .skipGeneration = playbackSkipGeneration,
        .audioStarted = audioWasSent,
      };
    };

  auto* coordinator = _coordinator.load(std::memory_order_acquire);
  const TrackResolutionRequest request{.itemId = item.itemId, .query = item.query};
  auto prepared =
    coordinator
      ? (resolutionClaim ? coordinator->acquire(std::move(*resolutionClaim), cancelRequested)
                         : coordinator->acquire(request, cancelRequested))
      : resolvePreparedTrack(request, TrackResolutionPriority::Foreground, cancelRequested);

  // claimFront deliberately claims silently so matching preparation survives
  // until acquire. A disconnected/replaced session must not restart work that
  // its lifecycle cancellation just invalidated.
  if (
    std::lock_guard voiceLifecycleLock(_voiceClientMutex);
    !sessionStopToken.stop_requested() && !_shutdownRequested.load(std::memory_order_acquire)
    && isActiveVoiceSession(sessionGeneration))
  {
    _queue.publishFrontChange();
  }

  if (!prepared)
  {
    logging::warn(
      "Playback stage: item={} resolution_failed='{}'", item.itemId, prepared.error().message);
    // Every queued lookup would hit the same block, so stop instead of failing them one by one.
    const bool blocked = !cancelRequested() && voice_session::blocksAllLookups(prepared.error());
    if (blocked)
    {
      _queue.stopAndClear();
    }
    if (
      auto* cluster = _cluster.load(std::memory_order_acquire);
      cluster != nullptr && (blocked || !cancelRequested()))
    {
      cluster->message_create(
        dpp::message()
          .set_channel_id(item.responseChannelId)
          .set_content(
            blocked
              ? "❌ YouTube is blocking requests right now. Stopped playback and cleared the "
                "queue; try again later."
              : "❌ Failed to resolve track. It may be unavailable or temporarily unreachable."));
    }
    return finalizePlayback(
      cancelRequested() ? PlaybackOutcome::Stopped : PlaybackOutcome::Failed, std::nullopt);
  }

  logging::info(
    "Playback stage: item={} resolution_ready source={} search_ms={} media_ms={}",
    item.itemId,
    preparedTrackSourceName(prepared->source),
    std::chrono::duration_cast<std::chrono::milliseconds>(prepared->searchDuration).count(),
    std::chrono::duration_cast<std::chrono::milliseconds>(prepared->resolveDuration).count());

  PreparedTrack repeatPreparation = *prepared;
  auto updateRepeatPreparation = [&](
                                   const ExtractedInfo& info,
                                   size_t candidateIndex,
                                   std::vector<std::string> candidates,
                                   bool freshlyResolved) {
    repeatPreparation.selectedCandidateIndex = candidateIndex;
    if (!candidates.empty())
    {
      repeatPreparation.candidates = std::move(candidates);
    }
    repeatPreparation.info = info;
    if (freshlyResolved)
    {
      repeatPreparation.resolvedAt = Clock::now();
      repeatPreparation.mediaExpiresAt = parseMediaExpiry(info.stream.url);
      repeatPreparation.resolveDuration = Clock::duration::zero();
    }
  };

  auto resolveForegroundCandidate = [&](
                                      std::string_view videoUrl,
                                      size_t candidateIndex,
                                      size_t candidateCount,
                                      const ExtractorCancelPredicate& cancellation) {
    // A current-track recovery outranks preparation of the next track.
    if (coordinator)
    {
      coordinator->updateFront(std::nullopt);
    }
    auto result = resolveCandidateWithRetry(
      videoUrl,
      CandidateResolutionContext{
        .itemId = item.itemId,
        .candidateIndex = candidateIndex,
        .candidateCount = candidateCount,
        .priority = TrackResolutionPriority::Foreground,
      },
      cancellation);
    if (
      std::lock_guard voiceLifecycleLock(_voiceClientMutex);
      !sessionStopToken.stop_requested() && !_shutdownRequested.load(std::memory_order_acquire)
      && isActiveVoiceSession(sessionGeneration))
    {
      forcePublishResolutionFront();
    }
    return result;
  };

  auto attemptPlayback = [&](const ExtractedInfo& info) -> std::optional<PlaybackOutcome> {
    logging::info("Playback stage: item={} decoder_started", item.itemId);
    try
    {
      const std::string liveRefreshUrl = info.webpageUrl;
      audio::PlaybackController controller{
        .shouldStop =
          [this, sessionGeneration] {
            return _queue.shouldStop() || !isActiveVoiceSession(sessionGeneration);
          },
        .isPaused = [this] { return _queue.isPaused(); },
        .waitWhilePaused = [this] { return _queue.waitWhilePaused(); },
        .trySendAudioOpus = [this, sessionGeneration](const uint8_t* data, size_t len) -> bool {
          using namespace std::chrono_literals;
          constexpr auto RECONNECT_WAIT = 15s;
          const auto deadline = std::chrono::steady_clock::now() + RECONNECT_WAIT;
          std::unique_lock lock(_voiceClientMutex);
          auto voiceClient = voiceClientForSessionLocked(sessionGeneration);
          auto voiceClientReady = [&] { return voiceClient && voiceClient->is_ready(); };
          const bool reconnecting = !voiceClientReady() && isActiveVoiceSession(sessionGeneration);
          if (reconnecting)
          {
            logging::warn("Voice client is reconnecting; holding the current audio frame");
          }
          while (!voiceClientReady() && isActiveVoiceSession(sessionGeneration)
                 && !_shutdownRequested.load(std::memory_order_acquire) && !_queue.shouldStop()
                 && std::chrono::steady_clock::now() < deadline)
          {
            voiceClient = {};
            _voiceClientCv.wait_for(lock, 100ms);
            voiceClient = voiceClientForSessionLocked(sessionGeneration);
          }
          if (!voiceClientReady() || _queue.shouldStop())
          {
            return false;
          }
          if (reconnecting)
          {
            logging::info("Voice client reconnected; resuming the held audio frame");
          }
          voiceClient->send_audio_opus(data, len, 20, true);
          return true;
        },
        .tryStopAudio =
          [this, sessionGeneration] {
            std::lock_guard lock(_voiceClientMutex);
            if (auto voiceClient = voiceClientForSessionLocked(sessionGeneration))
            {
              voiceClient->stop_audio();
            }
          },
        .isReady = [this, sessionGeneration]() -> bool {
          std::lock_guard lock(_voiceClientMutex);
          auto voiceClient = voiceClientForSessionLocked(sessionGeneration);
          return voiceClient && voiceClient->is_ready();
        },
        .configureVoiceClient =
          [this, sessionGeneration] {
            std::lock_guard lock(_voiceClientMutex);
            if (auto voiceClient = voiceClientForSessionLocked(sessionGeneration))
            {
              voiceClient->set_timescale(1000000);
              voiceClient->speak();
              logging::info(
                "Voice client configured: timescale=1000000, using absolute-deadline pacing");
            }
          },
        .trySetAudioPaused = [this, sessionGeneration](bool paused) -> bool {
          std::lock_guard lock(_voiceClientMutex);
          auto voiceClient = voiceClientForSessionLocked(sessionGeneration);
          if (!voiceClient)
          {
            return false;
          }
          voiceClient->pause_audio(paused);
          return true;
        },
        .onPlaybackStarted =
          [this,
           sessionGeneration,
           &hasLoggedNowPlaying,
           &audioWasSent,
           &playbackStartedAt,
           itemId = item.itemId,
           commandReceivedAt = item.commandReceivedAt,
           enqueuedAt = item.enqueuedAt,
           title = info.title,
           webpageUrl = info.webpageUrl,
           responseChannelId = item.responseChannelId] {
            audioWasSent = true;
            if (hasLoggedNowPlaying || !isActiveVoiceSession(sessionGeneration))
            {
              return;
            }

            hasLoggedNowPlaying = true;
            playbackStartedAt = Clock::now();
            const auto commandLatency = commandReceivedAt == Clock::time_point{}
                                          ? std::chrono::milliseconds::zero()
                                          : std::chrono::duration_cast<std::chrono::milliseconds>(
                                              *playbackStartedAt - commandReceivedAt);
            const auto queueLatency = enqueuedAt == Clock::time_point{}
                                        ? std::chrono::milliseconds::zero()
                                        : std::chrono::duration_cast<std::chrono::milliseconds>(
                                            *playbackStartedAt - enqueuedAt);
            logging::info(
              "Playback stage: item={} first_opus_sent command_to_audio_ms={} queue_to_audio_ms={}",
              itemId,
              commandLatency.count(),
              queueLatency.count());
            logging::info("Now playing: '{}'", title);
            {
              std::lock_guard lock(_playTimeMutex);
              _currentTrackStart = *playbackStartedAt;
              _currentTrackTitle = title;
              _isCurrentlyPlaying.store(true, std::memory_order_release);
            }

            if (
              auto* cluster = _cluster.load(std::memory_order_acquire);
              cluster != nullptr && !_shutdownRequested.load(std::memory_order_acquire))
            {
              std::string presenceText = title;
              if (presenceText.size() > 120)
              {
                presenceText = presenceText.substr(0, 117) + "...";
              }
              cluster->set_presence(dpp::presence(dpp::ps_online, dpp::at_listening, presenceText));
              cluster->message_create(
                dpp::message()
                  .set_channel_id(responseChannelId)
                  .set_content(
                    std::format(
                      "🎵 Now playing: '{}'\n{} {}",
                      title,
                      webpageUrl,
                      botConfig().botReactionImage)));
            }
          },
        .getVolumeScale = [this] { return static_cast<double>(_queue.volumePercent()) / 100.0; },
      };
      auto refreshLiveStream =
        [liveRefreshUrl,
         &cancelRequested,
         &resolveForegroundCandidate,
         candidateCount = prepared->candidates.size()](
          const std::stop_token& decoderStopToken) -> std::expected<MediaStreamInput, std::string> {
        auto refreshCancelled = [&] {
          return decoderStopToken.stop_requested() || cancelRequested();
        };
        auto refreshed =
          resolveForegroundCandidate(liveRefreshUrl, 0, candidateCount, refreshCancelled);
        if (!refreshed)
        {
          return std::unexpected(refreshed.error().message);
        }
        return std::move(refreshed->stream);
      };

      audio::AudioStreamer streamer(
        info.stream,
        info.title,
        info.isLive,
        refreshLiveStream,
        std::move(controller),
        {},
        botConfig().opusBitrate,
        botConfig().opusComplexity);
      streamer.start();
      if (streamer.voiceUnavailable())
      {
        logging::warn(
          "Playback stage: item={} voice_unavailable; invalidating voice session", item.itemId);
        if (!cancelRequested())
        {
          if (const auto invalidated = invalidateVoiceSession(sessionGeneration))
          {
            scheduleDisconnect(item.guildId, *invalidated);
            _queue.resetPlaybackSettings();
          }
        }
        return PlaybackOutcome::Stopped;
      }
      if (cancelRequested())
      {
        return PlaybackOutcome::Stopped;
      }
      if (!streamer.playedAudio())
      {
        logging::warn("Playback stage: item={} decoder_produced_no_audio", item.itemId);
        return std::nullopt;
      }
      return streamer.completedNaturally() ? PlaybackOutcome::Completed : PlaybackOutcome::Failed;
    }
    catch (const std::exception& error)
    {
      logging::error(
        "Playback stage: item={} media_open_or_stream_failed='{}'", item.itemId, error.what());
      return std::nullopt;
    }
  };

  auto candidateResult = runPreparedCandidates(
    *prepared,
    [&](std::string_view videoUrl, size_t candidateIndex, size_t candidateCount) {
      return resolveForegroundCandidate(videoUrl, candidateIndex, candidateCount, cancelRequested);
    },
    [&](const ExtractedInfo& info) {
      logging::info("Playback stage: item={} candidate_playback_attempt_started", item.itemId);
      return attemptPlayback(info);
    },
    cancelRequested,
    [&] {
      logging::warn(
        "Playback stage: item={} prepared_fallback_reason=no_audio_or_open_failure; "
        "refreshing_same_candidate",
        item.itemId);
      if (coordinator)
      {
        coordinator->invalidate(item.itemId);
      }
    },
    [&]() -> std::vector<std::string> {
      if (!isSearchQuery(item.query))
      {
        return {};
      }
      logging::warn(
        "Playback stage: item={} candidates_exhausted; expanding via candidate search",
        item.itemId);
      auto expanded =
        searchCandidateUrls(item.query, cancelRequested, 10, ExtractorRequestPriority::Playback);
      if (!expanded)
      {
        logging::warn(
          "Playback stage: item={} candidate_expansion_failed='{}'",
          item.itemId,
          expanded.error().message);
        return {};
      }
      return std::move(*expanded);
    });

  if (candidateResult.playedInfo)
  {
    updateRepeatPreparation(
      *candidateResult.playedInfo,
      candidateResult.candidateIndex,
      std::move(candidateResult.candidates),
      candidateResult.freshlyResolved);
    return finalizePlayback(candidateResult.outcome, repeatPreparation);
  }

  if (candidateResult.outcome == PlaybackOutcome::Failed && !cancelRequested())
  {
    if (auto* cluster = _cluster.load(std::memory_order_acquire))
    {
      cluster->message_create(
        dpp::message()
          .set_channel_id(item.responseChannelId)
          .set_content("❌ Failed to play track after multiple attempts"));
    }
  }
  return finalizePlayback(candidateResult.outcome, std::nullopt);
}

void VoiceSessionManager::voiceSessionLoop(
  const std::stop_token& stopToken, const dpp::snowflake guildId, std::uint64_t sessionGeneration)
{
  logging::info("Voice session started for guild {}", static_cast<std::uint64_t>(guildId));

  _voiceSessionStart.store(std::chrono::steady_clock::now(), std::memory_order_release);
  _totalPlayTime.store(std::chrono::steady_clock::duration::zero(), std::memory_order_release);

  try
  {
    while (!stopToken.stop_requested() && !_shutdownRequested.load(std::memory_order_acquire)
           && isActiveVoiceSession(sessionGeneration))
    {
      const bool itemIsClaimable = _queue.waitForClaimableItem(std::chrono::seconds(30));
      std::optional<TrackResolutionClaim> resolutionClaim;
      std::optional<QueueItem> item;
      std::uint64_t playbackSkipGeneration{};
      auto* coordinator = _coordinator.load(std::memory_order_acquire);
      if (itemIsClaimable)
      {
        // Voice replacement/disconnect and removal from the queue linearize on
        // the same lifecycle lock. The coordinator claim is made while this
        // exact queue front is mutation-protected, but never waits on yt-dlp.
        std::lock_guard voiceLock(_voiceClientMutex);
        if (
          !stopToken.stop_requested() && !_shutdownRequested.load(std::memory_order_acquire)
          && isActiveVoiceSession(sessionGeneration))
        {
          item = _queue.claimFront([&](const QueueItem& front) {
            playbackSkipGeneration = _queue.skipGeneration();
            if (coordinator)
            {
              resolutionClaim.emplace(coordinator->claim(
                TrackResolutionRequest{
                  .itemId = front.itemId,
                  .query = front.query,
                }));
            }
          });
        }
      }

      if (item && item->guildId != guildId)
      {
        // e.g. put back by another server's ending session after this server took over.
        logging::warn("Playback stage: item={} queued for another server; dropped", item->itemId);
        _queue.setPlaying(false);
        if (coordinator)
        {
          coordinator->invalidate(item->itemId);
        }
        std::lock_guard voiceLock(_voiceClientMutex);
        if (
          !stopToken.stop_requested() && !_shutdownRequested.load(std::memory_order_acquire)
          && isActiveVoiceSession(sessionGeneration))
        {
          // Claims are silent; publish the next front as streamAudio would.
          _queue.publishFrontChange();
        }
        continue;
      }

      if (item)
      {
        PlaybackResult playback = streamAudio(
          *item, sessionGeneration, stopToken, std::move(resolutionClaim), playbackSkipGeneration);
        std::optional<QueueItem> restoredItem;
        {
          std::lock_guard voiceLock(_voiceClientMutex);
          const std::uint64_t currentSkipGeneration = _queue.skipGeneration();
          if (
            voice_session::shouldRestoreUnstartedTrack({
              .playbackStopped = playback.outcome == PlaybackOutcome::Stopped,
              .audioStarted = playback.audioStarted,
              .shuttingDown = _shutdownRequested.load(std::memory_order_acquire),
              .playbackSessionGeneration = sessionGeneration,
              .currentSessionGeneration = _voiceSessionGeneration.load(std::memory_order_acquire),
              .playbackSkipGeneration = playback.skipGeneration,
              .currentSkipGeneration = currentSkipGeneration,
            }))
          {
            restoredItem = _queue.restoreAtFrontIfSkipGeneration(
              *item, playback.skipGeneration + std::uint64_t{1});
          }
        }
        if (restoredItem)
        {
          logging::info(
            "Playback stage: item={} voice_session_replaced_before_audio; requeued_as={}",
            item->itemId,
            restoredItem->itemId);
          continue;
        }
        if (playback.outcome == PlaybackOutcome::Completed)
        {
          const RepeatMode repeatMode = _queue.repeatMode();
          if (repeatMode != RepeatMode::Off)
          {
            // Make the skip check, fresh queue identity, and freshness transfer
            // one voice-lifecycle transaction. invalidateVoiceSession uses this
            // mutex, so an old session cannot publish repeat work afterward.
            std::lock_guard voiceLock(_voiceClientMutex);
            if (
              stopToken.stop_requested() || _shutdownRequested.load(std::memory_order_acquire)
              || _queue.skipGeneration() != playback.skipGeneration
              || !_voiceConnected.load(std::memory_order_acquire)
              || _voiceSessionGeneration.load(std::memory_order_acquire) != sessionGeneration)
            {
              continue;
            }
            (void)_queue.enqueueRepeatIfUnskipped(
              *item,
              repeatMode == RepeatMode::One,
              playback.skipGeneration,
              [&](const QueueItem& repeated) {
                if (playback.repeatPreparation && coordinator)
                {
                  coordinator->stageRepeatReuse(
                    TrackResolutionRequest{
                      .itemId = repeated.itemId,
                      .query = repeated.query,
                    },
                    std::move(*playback.repeatPreparation));
                }
              });
          }
        }
        continue;
      }

      if (!_voiceConnected.load(std::memory_order_acquire))
      {
        logging::info("Voice connection lost, exiting session loop");
        break;
      }

      const auto idleTime = std::chrono::steady_clock::now() - _queue.lastActivityTime();
      if (idleTime > botConfig().idleTimeout && _queue.isIdle())
      {
        logging::info("Idle timeout reached, disconnecting from voice");
        if (
          auto* cluster = _cluster.load(std::memory_order_acquire);
          cluster != nullptr && !_shutdownRequested.load(std::memory_order_acquire))
        {
          cluster->message_create(
            dpp::message()
              .set_channel_id(responseChannel())
              .set_content(
                std::format(
                  "👋 Disconnecting due to inactivity {}", botConfig().botReactionImage)));
        }
        break;
      }
    }
  }
  catch (const std::exception& e)
  {
    logging::error("Uncaught exception in voice session loop: {}", e.what());
  }
  catch (...)
  {
    logging::error("Unknown exception in voice session loop");
  }

  const auto invalidatedGeneration = invalidateVoiceSession(sessionGeneration);
  if (!invalidatedGeneration)
  {
    logging::info("Voice session {} superseded before teardown", sessionGeneration);
  }
  else
  {
    logging::debug(
      "Requesting voice disconnect, guild: {}", static_cast<std::uint64_t>(std::as_const(guildId)));

    // Schedule disconnect on a separate thread so this thread can exit
    // before on_voice_ready tries to join it (avoids deadlock).
    scheduleDisconnect(guildId, *invalidatedGeneration);
    _queue.resetPlaybackSettings();
  }
  if (
    auto* cluster = _cluster.load(std::memory_order_acquire);
    cluster != nullptr && !_shutdownRequested.load(std::memory_order_acquire))
  {
    cluster->set_presence(
      dpp::presence(dpp::ps_online, dpp::at_game, std::string(botConfig().statusPlayingGame)));
  }
  logging::info("Voice session ended");
}
