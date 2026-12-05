#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

namespace audio {

inline void
  applyGainRamp(std::span<int16_t> samples, double& currentScale, double requestedScale) noexcept
{
  const double targetScale = std::clamp(requestedScale, 0.0, 2.0);
  if (samples.empty())
  {
    currentScale = targetScale;
    return;
  }
  if (currentScale == 1.0 && targetScale == 1.0)
  {
    return;
  }

  const double scaleStep = (targetScale - currentScale) / static_cast<double>(samples.size());
  for (auto& sample : samples)
  {
    currentScale += scaleStep;
    const double scaled = std::clamp(static_cast<double>(sample) * currentScale, -32768.0, 32767.0);
    sample = static_cast<int16_t>(std::lround(scaled));
  }
  currentScale = targetScale;
}

}  // namespace audio
