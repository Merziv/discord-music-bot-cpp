#include "bot/command_parser.h"

#include <charconv>
#include <format>
#include <system_error>

namespace {

constexpr std::string_view WHITESPACE = " \t\n\r";

[[nodiscard]] std::string_view trimWhitespace(std::string_view text) noexcept
{
  const auto start = text.find_first_not_of(WHITESPACE);
  if (start == std::string_view::npos)
  {
    return {};
  }
  const auto end = text.find_last_not_of(WHITESPACE);
  return text.substr(start, end - start + 1);
}

[[nodiscard]] std::string_view nextToken(std::string_view& remaining) noexcept
{
  remaining = trimWhitespace(remaining);
  if (remaining.empty())
  {
    return {};
  }
  const auto spacePos = remaining.find_first_of(WHITESPACE);
  if (spacePos == std::string_view::npos)
  {
    const auto token = remaining;
    remaining = {};
    return token;
  }
  const auto token = remaining.substr(0, spacePos);
  remaining = trimWhitespace(remaining.substr(spacePos));
  return token;
}

}  // namespace

ParsedCommand splitCommandMessage(std::string_view content) noexcept
{
  content = trimWhitespace(content);
  if (content.empty())
  {
    return {};
  }
  const auto spacePos = content.find_first_of(WHITESPACE);
  if (spacePos == std::string_view::npos)
  {
    return ParsedCommand{.command = content, .args = {}};
  }
  return ParsedCommand{
    .command = content.substr(0, spacePos),
    .args = trimWhitespace(content.substr(spacePos)),
  };
}

std::string formatDuration(std::chrono::steady_clock::duration dur)
{
  using namespace std::chrono;
  if (dur < steady_clock::duration::zero())
  {
    dur = steady_clock::duration::zero();
  }
  const auto hrs = duration_cast<hours>(dur);
  const auto mins = duration_cast<minutes>(dur) % 60;
  const auto secs = duration_cast<seconds>(dur) % 60;

  if (hrs.count() > 0)
  {
    return std::format("{}h {}m {}s", hrs.count(), mins.count(), secs.count());
  }
  if (mins.count() > 0)
  {
    return std::format("{}m {}s", mins.count(), secs.count());
  }
  return std::format("{}s", secs.count());
}

std::expected<std::string, std::string>
  sanitizeQuery(std::string_view input, std::string_view commandPrefix)
{
  input = trimWhitespace(input);
  if (input.empty())
  {
    return std::unexpected(
      std::format("Usage: `{}play <YouTube URL or search query>`", commandPrefix));
  }

  constexpr size_t MAX_QUERY_LENGTH = 500;
  if (input.size() > MAX_QUERY_LENGTH)
  {
    return std::unexpected(std::string("\u274c Query is too long (max 500 characters)"));
  }

  for (char c : input)
  {
    if (c == '\0' || (static_cast<unsigned char>(c) < 0x20 && c != ' ' && c != '\t'))
    {
      return std::unexpected(std::string("\u274c Query contains invalid characters"));
    }
  }

  if (input.starts_with('-'))
  {
    return std::unexpected(std::string("\u274c Invalid query"));
  }

  if (input.starts_with('/') || input.starts_with("file://"))
  {
    return std::unexpected(std::string("\u274c Local file paths are not supported"));
  }

  return std::string(input);
}

std::optional<size_t> parsePositivePosition(std::string_view text) noexcept
{
  text = trimWhitespace(text);
  if (text.empty())
  {
    return std::nullopt;
  }

  size_t value = 0;
  const char* const begin = text.data();
  const char* const end = begin + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end || value == 0)
  {
    return std::nullopt;
  }
  return value;
}

std::optional<RemoveCommandArgs> parseRemoveArgs(std::string_view args) noexcept
{
  const auto firstToken = nextToken(args);
  if (firstToken.empty())
  {
    return std::nullopt;
  }

  const auto startPos = parsePositivePosition(firstToken);
  if (!startPos)
  {
    return std::nullopt;
  }

  const auto secondToken = nextToken(args);
  if (secondToken.empty())
  {
    return RemoveCommandArgs{.startPos = *startPos, .endPos = std::nullopt};
  }

  if (!nextToken(args).empty())
  {
    return std::nullopt;
  }

  const auto endPos = parsePositivePosition(secondToken);
  if (!endPos)
  {
    return std::nullopt;
  }
  return RemoveCommandArgs{.startPos = *startPos, .endPos = *endPos};
}

std::optional<std::pair<size_t, size_t>> parseMoveArgs(std::string_view args) noexcept
{
  const auto firstToken = nextToken(args);
  const auto secondToken = nextToken(args);
  if (firstToken.empty() || secondToken.empty() || !nextToken(args).empty())
  {
    return std::nullopt;
  }

  const auto fromPos = parsePositivePosition(firstToken);
  const auto toPos = parsePositivePosition(secondToken);
  if (!fromPos || !toPos)
  {
    return std::nullopt;
  }
  return std::pair<size_t, size_t>{*fromPos, *toPos};
}

std::optional<int> parseVolumePercentArg(std::string_view args) noexcept
{
  args = trimWhitespace(args);
  if (args.empty() || args.starts_with('-'))
  {
    return std::nullopt;
  }

  int percent = 0;
  const char* const begin = args.data();
  const char* const end = begin + args.size();
  const auto [ptr, ec] = std::from_chars(begin, end, percent);
  if (ec != std::errc{} || ptr != end || percent < 0 || percent > 200)
  {
    return std::nullopt;
  }
  return percent;
}

std::optional<RepeatMode> parseRepeatModeArg(std::string_view args) noexcept
{
  args = trimWhitespace(args);
  if (args == "off")
  {
    return RepeatMode::Off;
  }
  if (args == "one")
  {
    return RepeatMode::One;
  }
  if (args == "all")
  {
    return RepeatMode::All;
  }
  return std::nullopt;
}
