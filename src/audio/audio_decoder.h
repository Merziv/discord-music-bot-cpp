#pragma once

#include "audio/media_stream_input.h"

#include <cstdint>
#include <expected>
#include <functional>
#include <span>
#include <stop_token>
#include <string>

class FFmpegAudioDecoder
{
public:
  using SamplesCallback = std::function<bool(std::span<const int16_t>)>;

  [[nodiscard]] std::expected<void, std::string> decode(
    const MediaStreamInput& stream,
    const std::stop_token& stopToken,
    SamplesCallback onSamples) const;
};
