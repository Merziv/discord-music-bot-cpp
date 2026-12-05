#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <format>
#include <iostream>
#include <string>
#include <utility>

namespace audio {

constexpr inline int SAMPLE_RATE = 48000;
constexpr inline int CHANNELS = 2;
constexpr inline int FRAME_DURATION_MS = 20;
constexpr inline int SAMPLES_PER_CHANNEL = (SAMPLE_RATE / 1000) * FRAME_DURATION_MS;
constexpr inline int TOTAL_SAMPLES = SAMPLES_PER_CHANNEL * CHANNELS;

namespace logging {

enum class Level : std::uint8_t
{
  Debug,
  Info,
  Warn,
  Error
};

inline std::atomic<Level> g_minLevel{Level::Info};

inline void setMinLevel(Level level)
{
  g_minLevel.store(level, std::memory_order_relaxed);
}

[[nodiscard]] inline std::string timestamp()
{
  using namespace std::chrono;
  const auto now = system_clock::now();
  const auto time = system_clock::to_time_t(now);
  const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
  std::tm tm{};
  localtime_r(&time, &tm);
  return std::format(
    "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}",
    tm.tm_year + 1900,
    tm.tm_mon + 1,
    tm.tm_mday,
    tm.tm_hour,
    tm.tm_min,
    tm.tm_sec,
    ms.count());
}

template<typename... Args>
void log(Level level, std::format_string<Args...> fmt, Args&&... args)
{
  if (level < g_minLevel.load(std::memory_order_relaxed))
  {
    return;
  }
  constexpr static std::array levelNames = {"DEBUG", "INFO", "WARN", "ERROR"};
  const auto msg = std::format(fmt, std::forward<Args>(args)...);
  std::cerr << std::format("[{}] [{}] {}\n", timestamp(), levelNames[static_cast<int>(level)], msg);
}

template<typename... Args>
void debug(std::format_string<Args...> fmt, Args&&... args)
{
  log(Level::Debug, fmt, std::forward<Args>(args)...);
}

template<typename... Args>
void info(std::format_string<Args...> fmt, Args&&... args)
{
  log(Level::Info, fmt, std::forward<Args>(args)...);
}

template<typename... Args>
void warn(std::format_string<Args...> fmt, Args&&... args)
{
  log(Level::Warn, fmt, std::forward<Args>(args)...);
}

template<typename... Args>
void error(std::format_string<Args...> fmt, Args&&... args)
{
  log(Level::Error, fmt, std::forward<Args>(args)...);
}

}  // namespace logging

}  // namespace audio
