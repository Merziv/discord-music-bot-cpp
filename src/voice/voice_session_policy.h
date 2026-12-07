#pragma once

#include "resolver/extractor.h"

#include <cstdint>
#include <string_view>

namespace voice_session {

struct ReadyState
{
  bool connected{false};
  bool sameConnection{false};
};

// READY for a different active voiceconn replaces the session; a new inner
// client on the same voiceconn is DPP's transparent full-reconnect path.
[[nodiscard]] constexpr bool replacesActiveSession(ReadyState state) noexcept
{
  return state.connected && !state.sameConnection;
}

[[nodiscard]] constexpr bool mayPublish(
  bool shuttingDown, std::uint64_t currentGeneration, std::uint64_t expectedGeneration) noexcept
{
  return !shuttingDown && currentGeneration == expectedGeneration;
}

[[nodiscard]] constexpr bool readyIsExpected(bool connected, bool pending) noexcept
{
  return connected || pending;
}

enum class GatewayReadyRecoveryAction : std::uint8_t
{
  Ignore,
  InvalidateConnected,
  RetryPending,
  PendingExhausted,
};

struct GatewayReadyRecoveryState
{
  bool connected{false};
  bool pending{false};
  unsigned int retryCount{};
  unsigned int maxRetries{};
};

[[nodiscard]] constexpr GatewayReadyRecoveryAction
  gatewayReadyRecoveryAction(GatewayReadyRecoveryState state) noexcept
{
  if (state.connected)
  {
    return GatewayReadyRecoveryAction::InvalidateConnected;
  }
  if (!state.pending)
  {
    return GatewayReadyRecoveryAction::Ignore;
  }
  return state.retryCount < state.maxRetries ? GatewayReadyRecoveryAction::RetryPending
                                             : GatewayReadyRecoveryAction::PendingExhausted;
}

struct InterruptedTrackState
{
  bool playbackStopped{false};
  bool audioStarted{false};
  bool shuttingDown{false};
  std::uint64_t playbackSessionGeneration{};
  std::uint64_t currentSessionGeneration{};
  std::uint64_t playbackSkipGeneration{};
  std::uint64_t currentSkipGeneration{};
};

// A voice-session invalidation increments both generations once. Restore only
// a track that never became audible; an extra skip increment means an explicit
// user skip/stop won the race and must not be undone.
[[nodiscard]] constexpr bool shouldRestoreUnstartedTrack(InterruptedTrackState state) noexcept
{
  return state.playbackStopped && !state.audioStarted && !state.shuttingDown
         && state.currentSessionGeneration != state.playbackSessionGeneration
         && state.currentSkipGeneration == state.playbackSkipGeneration + 1;
}

struct Identity
{
  std::uint64_t guildId{};
  std::string_view sessionId;
};

// Discord may deliver the acknowledgement for an old disconnect after a new
// voice client is already ready. Guild and session ID must both match before a
// gateway voice-state update is allowed to tear down the active session.
[[nodiscard]] constexpr bool identitiesMatch(Identity active, Identity event) noexcept
{
  return active.guildId != 0 && active.guildId == event.guildId && !active.sessionId.empty()
         && active.sessionId == event.sessionId;
}

enum class PendingDisconnectAction : std::uint8_t
{
  Ignore,
  Retry,
  Exhausted,
};

struct PendingDisconnectState
{
  bool connected{false};
  bool pending{false};
  bool currentDppConnectionPresent{false};
  std::uint64_t currentGuildId{};
  unsigned int retryCount{};
  unsigned int maxRetries{};
};

// DPP removes a failed attempt from its guild connection map before queuing
// the application callback. If a map entry is present, the callback belongs
// to an older attempt and must not disturb the current one.
[[nodiscard]] constexpr PendingDisconnectAction
  pendingDisconnectAction(std::uint64_t eventGuildId, PendingDisconnectState state) noexcept
{
  if (
    state.connected || !state.pending || eventGuildId == 0 || eventGuildId != state.currentGuildId
    || state.currentDppConnectionPresent)
  {
    return PendingDisconnectAction::Ignore;
  }
  return state.retryCount < state.maxRetries ? PendingDisconnectAction::Retry
                                             : PendingDisconnectAction::Exhausted;
}

// Rate limits and bot verification fail every lookup; other sign-in errors (members-only,
// age-restricted) affect only that video.
[[nodiscard]] inline bool blocksAllLookups(const ExtractorError& error)
{
  if (error.category == ExtractorErrorCategory::Authentication)
  {
    return error.message.contains(BOT_VERIFICATION_REQUIRED);
  }
  return error.category == ExtractorErrorCategory::RateLimited;
}

}  // namespace voice_session
