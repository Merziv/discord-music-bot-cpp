#pragma once

#include "voice/queue_manager.h"

#include <chrono>
#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

struct ParsedCommand
{
  std::string_view command;
  std::string_view args;
};

[[nodiscard]] ParsedCommand splitCommandMessage(std::string_view content) noexcept;
[[nodiscard]] std::string formatDuration(std::chrono::steady_clock::duration dur);
[[nodiscard]] std::expected<std::string, std::string>
  sanitizeQuery(std::string_view input, std::string_view commandPrefix);
[[nodiscard]] std::optional<size_t> parsePositivePosition(std::string_view text) noexcept;

struct RemoveCommandArgs
{
  size_t startPos{};
  std::optional<size_t> endPos;

  bool operator==(const RemoveCommandArgs&) const = default;
};

[[nodiscard]] std::optional<RemoveCommandArgs> parseRemoveArgs(std::string_view args) noexcept;
[[nodiscard]] std::optional<std::pair<size_t, size_t>>
  parseMoveArgs(std::string_view args) noexcept;
[[nodiscard]] std::optional<int> parseVolumePercentArg(std::string_view args) noexcept;
[[nodiscard]] std::optional<RepeatMode> parseRepeatModeArg(std::string_view args) noexcept;
