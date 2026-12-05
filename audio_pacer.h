#pragma once

#include <chrono>

namespace audio {

class FramePacer
{
public:
  using Clock = std::chrono::steady_clock;
  using Duration = Clock::duration;

  struct Decision
  {
    bool due;
    Clock::time_point deadline;
    Duration lateness;
    bool reanchored;
  };

  static constexpr auto FRAME_PERIOD = std::chrono::milliseconds(20);
  static constexpr auto MAX_CATCH_UP = std::chrono::milliseconds(500);

  explicit FramePacer(Clock::time_point start) : _nextDeadline(start) {}

  [[nodiscard]] Decision schedule(Clock::time_point now)
  {
    if (now < _nextDeadline)
    {
      return {.due = false, .deadline = _nextDeadline, .lateness = {}, .reanchored = false};
    }

    const auto lateness = now - _nextDeadline;
    if (lateness > MAX_CATCH_UP)
    {
      _nextDeadline = now;
      return {.due = true, .deadline = _nextDeadline, .lateness = lateness, .reanchored = true};
    }
    return {.due = true, .deadline = _nextDeadline, .lateness = lateness, .reanchored = false};
  }

  void frameSent()
  {
    _nextDeadline += FRAME_PERIOD;
  }

  void reset(Clock::time_point now)
  {
    _nextDeadline = now;
  }

private:
  Clock::time_point _nextDeadline;
};

}  // namespace audio
