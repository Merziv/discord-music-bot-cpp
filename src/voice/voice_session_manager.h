#pragma once

#include "resolver/prepared_candidate_runner.h"
#include "voice/queue_manager.h"
#include "resolver/track_resolution_coordinator.h"
#include "voice/voice_session_policy.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace dpp {
class cluster;
class voiceconn;
struct voice_ready_t;
struct voice_state_update_t;
}  // namespace dpp

struct NowPlayingSnapshot
{
  bool playing{false};
  std::string title;
  std::chrono::steady_clock::duration elapsed{};
};

struct VoiceUptimeSnapshot
{
  bool connected{false};
  std::chrono::steady_clock::duration sessionDuration{};
  std::chrono::steady_clock::duration totalPlayTime{};
};

class VoiceSessionManager
{
public:
  VoiceSessionManager(
    MusicQueueManager& queue,
    std::atomic<bool>& shutdownRequested,
    std::atomic<std::uint64_t>& activeResponseChannel);
  ~VoiceSessionManager();

  VoiceSessionManager(const VoiceSessionManager&) = delete;
  VoiceSessionManager& operator=(const VoiceSessionManager&) = delete;
  VoiceSessionManager(VoiceSessionManager&&) = delete;
  VoiceSessionManager& operator=(VoiceSessionManager&&) = delete;

  void attachCluster(dpp::cluster* cluster);
  void attachCoordinator(TrackResolutionCoordinator* coordinator);

  void connectVoiceIfNeeded(
    dpp::snowflake guildId, dpp::snowflake channelId, bool retryAttempt = false);
  void clearPendingConnection();
  // Guild the bot is connected to or joining; 0 when idle.
  [[nodiscard]] dpp::snowflake busyGuildId() const noexcept;

  void handleVoiceReady(const dpp::voice_ready_t& event);
  void handleVoiceStateUpdate(const dpp::voice_state_update_t& event);
  void recoverAfterGatewayReady();

  void handleResolutionFrontChange(const QueueFrontSnapshot& snapshot);
  void handleQueueItemsRemoved(const std::vector<std::uint64_t>& itemIds);

  [[nodiscard]] bool requestSkipIfPlaying();
  [[nodiscard]] NowPlayingSnapshot nowPlayingSnapshot() const;
  [[nodiscard]] VoiceUptimeSnapshot uptimeSnapshot() const;

  void stopVoiceAndDisconnect();
  void joinDisconnectThreads();

private:
  using PlaybackOutcome = CandidatePlaybackOutcome;

  struct PlaybackResult
  {
    PlaybackOutcome outcome{PlaybackOutcome::Failed};
    std::optional<PreparedTrack> repeatPreparation;
    std::uint64_t skipGeneration{};
    bool audioStarted{false};
  };

  struct VoiceClientLease;

  struct TrackedThread
  {
    std::jthread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  constexpr static unsigned int MAX_VOICE_CONNECTION_RETRIES = 2;
  constexpr static auto PENDING_VOICE_TIMEOUT = std::chrono::seconds(15);

  [[nodiscard]] dpp::snowflake responseChannel() const noexcept;
  [[nodiscard]] bool isActiveVoiceSession(std::uint64_t expectedGeneration) const noexcept;
  [[nodiscard]] VoiceClientLease voiceClientForSessionLocked(std::uint64_t expectedGeneration);
  [[nodiscard]] bool hasCurrentDppVoiceConnection(std::uint64_t guildId) const;

  void scheduleDisconnect(dpp::snowflake guildId, std::uint64_t expectedGeneration);
  [[nodiscard]] std::optional<std::uint64_t> invalidateVoiceSession(
    std::optional<std::uint64_t> expectedGeneration = std::nullopt,
    std::optional<voice_session::Identity> expectedIdentity = std::nullopt,
    std::shared_ptr<dpp::voiceconn>* retiredOut = nullptr);
  void reconnectQueuedFrontIfNeeded(bool retryAttempt);
  void expirePendingConnection(std::uint64_t attempt);
  void notifyJoinFailed();
  void cleanupStaleVoice(
    std::string_view reason,
    std::optional<voice_session::Identity> expectedIdentity = std::nullopt);
  void forcePublishResolutionFront();

  [[nodiscard]] PlaybackResult streamAudio(
    const QueueItem& item,
    std::uint64_t sessionGeneration,
    const std::stop_token& sessionStopToken,
    std::optional<TrackResolutionClaim> resolutionClaim,
    std::uint64_t playbackSkipGeneration);
  void voiceSessionLoop(
    const std::stop_token& stopToken, dpp::snowflake guildId, std::uint64_t sessionGeneration);

  MusicQueueManager& _queue;
  std::atomic<bool>& _shutdownRequested;
  std::atomic<std::uint64_t>& _activeResponseChannel;

  std::atomic<dpp::cluster*> _cluster{nullptr};
  std::atomic<TrackResolutionCoordinator*> _coordinator{nullptr};

  std::mutex _resolutionFrontMutex;
  std::uint64_t _lastResolutionFrontRevision{0};

  std::atomic<bool> _voiceConnectionPending{false};
  std::chrono::steady_clock::time_point _voiceConnectionPendingSince{};
  std::atomic<std::uint64_t> _currentGuildId{0};
  std::atomic<bool> _voiceConnected{false};
  std::atomic<std::uint64_t> _voiceSessionGeneration{0};

  std::atomic<std::chrono::steady_clock::time_point> _voiceSessionStart{};
  std::atomic<std::chrono::steady_clock::duration> _totalPlayTime{
    std::chrono::steady_clock::duration::zero()};
  std::atomic<bool> _isCurrentlyPlaying{false};
  std::chrono::steady_clock::time_point _currentTrackStart{};
  mutable std::mutex _playTimeMutex;
  std::string _currentTrackTitle;

  std::mutex _voiceClientMutex;
  std::condition_variable _voiceClientCv;
  std::shared_ptr<dpp::voiceconn> _activeVoiceConnection;
  std::uint64_t _activeVoiceClientUniqueId{0};
  std::uint64_t _activeVoiceGuildId{0};
  std::string _activeVoiceSessionId;

  std::mutex _voiceSessionMutex;
  unsigned int _voiceConnectionRetryCount{0};
  std::uint64_t _voiceConnectionAttempt{0};

  std::mutex _disconnectThreadsMutex;
  bool _disconnectThreadsAccepting{true};
  std::vector<TrackedThread> _disconnectThreads;

  std::jthread _voiceSessionThread;
};
