#include "audio/audio_decoder.h"

#include "core/audio_logging.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr std::string_view DECODER_STOP_SENTINEL = "__decoder_stopped__";
constexpr size_t MAX_HTTP_HEADERS_SIZE = 64 * 1024;
constexpr int64_t MAX_RESAMPLED_FRAME_SAMPLES = static_cast<int64_t>(audio::SAMPLE_RATE) * 10;

// FFmpeg defaults (5 MB / 5 s) spend seconds downloading before the first packet is decoded.
constexpr const char* FAST_PROBE_SIZE = "131072";
constexpr const char* FAST_ANALYZE_DURATION = "500000";

struct ValidatedHttpOptions
{
  std::optional<std::string> userAgent;
  std::optional<std::string> referer;
  std::string otherHeaders;
};

[[nodiscard]] bool hasForbiddenControlCharacter(std::string_view value) noexcept
{
  return std::ranges::any_of(value, [](unsigned char ch) { return ch < 0x20U || ch == 0x7fU; });
}

[[nodiscard]] bool isHttpTokenCharacter(char character) noexcept
{
  const auto c = static_cast<unsigned char>(character);
  if (
    (c >= static_cast<unsigned char>('a') && c <= static_cast<unsigned char>('z'))
    || (c >= static_cast<unsigned char>('A') && c <= static_cast<unsigned char>('Z'))
    || (c >= static_cast<unsigned char>('0') && c <= static_cast<unsigned char>('9')))
  {
    return true;
  }

  switch (c)
  {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
      return true;
    default:
      return false;
  }
}

[[nodiscard]] constexpr char asciiLower(char character) noexcept
{
  if (character >= 'A' && character <= 'Z')
  {
    return static_cast<char>(character + ('a' - 'A'));
  }
  return character;
}

[[nodiscard]] bool asciiCaseInsensitiveEquals(std::string_view lhs, std::string_view rhs) noexcept
{
  if (lhs.size() != rhs.size())
  {
    return false;
  }

  for (size_t i = 0; i < lhs.size(); ++i)
  {
    if (asciiLower(lhs[i]) != asciiLower(rhs[i]))
    {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::expected<ValidatedHttpOptions, std::string>
  validateHttpOptions(const MediaStreamInput& stream)
{
  if (stream.url.empty())
  {
    return std::unexpected("Decoder input URL is empty");
  }
  if (stream.url.find('\0') != std::string::npos)
  {
    return std::unexpected("Decoder input URL contains an embedded NUL byte");
  }
  if (hasForbiddenControlCharacter(stream.url))
  {
    return std::unexpected("Decoder input URL contains a forbidden control character");
  }
  if (!stream.url.starts_with("http://") && !stream.url.starts_with("https://"))
  {
    return std::unexpected("Decoder input URL must use http:// or https:// scheme");
  }

  ValidatedHttpOptions result;
  size_t totalSize = 0;
  for (const auto& header : stream.httpHeaders)
  {
    if (header.name.empty() || !std::ranges::all_of(header.name, isHttpTokenCharacter))
    {
      return std::unexpected("Media request contains an invalid HTTP header name");
    }
    if (hasForbiddenControlCharacter(header.value))
    {
      return std::unexpected(
        std::format(
          "Media request HTTP header '{}' contains a forbidden control character", header.name));
    }

    constexpr size_t HEADER_DELIMITER_SIZE = 4;  // ": " and CRLF.
    if (
      header.name.size() > MAX_HTTP_HEADERS_SIZE || header.value.size() > MAX_HTTP_HEADERS_SIZE
      || header.name.size() + header.value.size() > MAX_HTTP_HEADERS_SIZE - HEADER_DELIMITER_SIZE)
    {
      return std::unexpected("Media request HTTP headers exceed the 64 KiB limit");
    }
    const size_t encodedSize = header.name.size() + header.value.size() + HEADER_DELIMITER_SIZE;
    if (encodedSize > MAX_HTTP_HEADERS_SIZE - totalSize)
    {
      return std::unexpected("Media request HTTP headers exceed the 64 KiB limit");
    }
    totalSize += encodedSize;

    if (asciiCaseInsensitiveEquals(header.name, "User-Agent"))
    {
      if (result.userAgent)
      {
        return std::unexpected("Media request contains duplicate User-Agent headers");
      }
      result.userAgent = header.value;
      continue;
    }
    if (asciiCaseInsensitiveEquals(header.name, "Referer"))
    {
      if (result.referer)
      {
        return std::unexpected("Media request contains duplicate Referer headers");
      }
      result.referer = header.value;
      continue;
    }

    result.otherHeaders.append(header.name);
    result.otherHeaders.append(": ");
    result.otherHeaders.append(header.value);
    result.otherHeaders.append("\r\n");
  }

  return result;
}

struct DecoderInterruptContext
{
  std::stop_token stopToken;
};

int interruptDecode(void* opaque) noexcept
{
  const auto* context = static_cast<const DecoderInterruptContext*>(opaque);
  return context != nullptr && context->stopToken.stop_requested() ? 1 : 0;
}

struct FormatContextDeleter
{
  void operator()(AVFormatContext* ctx) const
  {
    if (ctx != nullptr)
    {
      avformat_close_input(&ctx);
    }
  }
};

struct CodecContextDeleter
{
  void operator()(AVCodecContext* ctx) const
  {
    if (ctx != nullptr)
    {
      avcodec_free_context(&ctx);
    }
  }
};

struct FrameDeleter
{
  void operator()(AVFrame* frame) const
  {
    if (frame != nullptr)
    {
      av_frame_free(&frame);
    }
  }
};

struct PacketDeleter
{
  void operator()(AVPacket* packet) const
  {
    if (packet != nullptr)
    {
      av_packet_free(&packet);
    }
  }
};

struct SwrContextDeleter
{
  void operator()(SwrContext* swr) const
  {
    if (swr != nullptr)
    {
      swr_free(&swr);
    }
  }
};

struct DictionaryHandle
{
  AVDictionary* value{nullptr};

  ~DictionaryHandle()
  {
    av_dict_free(&value);
  }

  DictionaryHandle(const DictionaryHandle&) = delete;
  DictionaryHandle& operator=(const DictionaryHandle&) = delete;

  DictionaryHandle() = default;
};

void ensureNetworkInitialized()
{
  static std::once_flag once;
  std::call_once(once, [] { (void)avformat_network_init(); });
}

[[nodiscard]] std::string ffmpegErrorToString(int errorCode)
{
  std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
  av_strerror(errorCode, buffer.data(), buffer.size());
  return std::string(buffer.data());
}

[[nodiscard]] std::expected<void, std::string>
  makeFfmpegError(std::string_view operation, int errorCode)
{
  return std::unexpected(std::format("{} failed: {}", operation, ffmpegErrorToString(errorCode)));
}

[[nodiscard]] std::expected<void, std::string>
  setDictionaryOption(DictionaryHandle& dictionary, const char* name, const char* value)
{
  const int rc = av_dict_set(&dictionary.value, name, value, 0);
  if (rc < 0)
  {
    return std::unexpected(
      std::format("Failed to set FFmpeg option '{}': {}", name, ffmpegErrorToString(rc)));
  }
  return {};
}

[[nodiscard]] int findAudioStreamIndex(const AVFormatContext& formatContext)
{
  for (unsigned int i = 0; i < formatContext.nb_streams; ++i)
  {
    if (formatContext.streams[i] == nullptr || formatContext.streams[i]->codecpar == nullptr)
    {
      continue;
    }

    if (formatContext.streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
    {
      return static_cast<int>(i);
    }
  }

  return -1;
}

struct ChannelLayoutHandle
{
  AVChannelLayout value{};

  ChannelLayoutHandle() = default;
  ~ChannelLayoutHandle()
  {
    av_channel_layout_uninit(&value);
  }
  ChannelLayoutHandle(const ChannelLayoutHandle&) = delete;
  ChannelLayoutHandle& operator=(const ChannelLayoutHandle&) = delete;
  ChannelLayoutHandle(ChannelLayoutHandle&&) = delete;
  ChannelLayoutHandle& operator=(ChannelLayoutHandle&&) = delete;
};

struct ResamplerInputFormat
{
  AVSampleFormat sampleFmt{AV_SAMPLE_FMT_NONE};
  int sampleRate{0};
  AVChannelLayout channelLayout{};

  ResamplerInputFormat() = default;
  ~ResamplerInputFormat()
  {
    av_channel_layout_uninit(&channelLayout);
  }
  ResamplerInputFormat(const ResamplerInputFormat&) = delete;
  ResamplerInputFormat& operator=(const ResamplerInputFormat&) = delete;
  ResamplerInputFormat(ResamplerInputFormat&&) = delete;
  ResamplerInputFormat& operator=(ResamplerInputFormat&&) = delete;
};

[[nodiscard]] bool isValidChannelLayout(const AVChannelLayout& layout) noexcept
{
  return layout.nb_channels > 0 && av_channel_layout_check(&layout) != 0;
}

[[nodiscard]] const AVChannelLayout* resolveFrameChannelLayout(
  const AVFrame& frame, const AVCodecContext& codecContext, AVChannelLayout& defaultStorage) noexcept
{
  if (isValidChannelLayout(frame.ch_layout))
  {
    return &frame.ch_layout;
  }
  if (frame.ch_layout.nb_channels > 0)
  {
    return nullptr;
  }
  if (isValidChannelLayout(codecContext.ch_layout))
  {
    return &codecContext.ch_layout;
  }
  av_channel_layout_default(&defaultStorage, audio::CHANNELS);
  return &defaultStorage;
}

[[nodiscard]] std::expected<void, std::string> ensureResampler(
  std::unique_ptr<SwrContext, SwrContextDeleter>& swr,
  ResamplerInputFormat& current,
  const AVFrame& frame,
  const AVChannelLayout& inLayout)
{
  const auto sampleFmt = static_cast<AVSampleFormat>(frame.format);
  if (
    swr && current.sampleFmt == sampleFmt && current.sampleRate == frame.sample_rate
    && av_channel_layout_compare(&current.channelLayout, &inLayout) == 0)
  {
    return {};
  }

  ChannelLayoutHandle outChannelLayout;
  av_channel_layout_default(&outChannelLayout.value, audio::CHANNELS);

  SwrContext* swrRaw = nullptr;
  int rc = swr_alloc_set_opts2(
    &swrRaw,
    &outChannelLayout.value,
    AV_SAMPLE_FMT_S16,
    audio::SAMPLE_RATE,
    &inLayout,
    sampleFmt,
    frame.sample_rate,
    0,
    nullptr);
  if (rc < 0 || swrRaw == nullptr)
  {
    return makeFfmpegError("swr_alloc_set_opts2", rc);
  }

  std::unique_ptr<SwrContext, SwrContextDeleter> nextSwr(swrRaw);
  rc = swr_init(nextSwr.get());
  if (rc < 0)
  {
    return makeFfmpegError("swr_init", rc);
  }

  ChannelLayoutHandle nextLayout;
  rc = av_channel_layout_copy(&nextLayout.value, &inLayout);
  if (rc < 0)
  {
    return makeFfmpegError("av_channel_layout_copy", rc);
  }

  const bool reconfigured = static_cast<bool>(swr);
  swr = std::move(nextSwr);
  current.sampleFmt = sampleFmt;
  current.sampleRate = frame.sample_rate;
  av_channel_layout_uninit(&current.channelLayout);
  current.channelLayout = std::exchange(nextLayout.value, AVChannelLayout{});

  if (reconfigured)
  {
    audio::logging::info(
      "Decoder stage: reconfigured resampler rate={} channels={} sample_fmt={}",
      current.sampleRate,
      current.channelLayout.nb_channels,
      static_cast<int>(current.sampleFmt));
  }
  return {};
}

[[nodiscard]] std::expected<int, std::string>
  computeOutSamples(SwrContext* swr, int inSampleRate, int inSamples)
{
  const int64_t delayedSamples = swr_get_delay(swr, inSampleRate);
  if (delayedSamples < 0)
  {
    return std::unexpected("Decoder resampler reported negative delay");
  }
  if (delayedSamples > std::numeric_limits<int64_t>::max() - inSamples)
  {
    return std::unexpected("Decoder resampler delay overflow");
  }
  const int64_t outSamples64 =
    av_rescale_rnd(delayedSamples + inSamples, audio::SAMPLE_RATE, inSampleRate, AV_ROUND_UP);
  if (outSamples64 < 0 || outSamples64 > MAX_RESAMPLED_FRAME_SAMPLES)
  {
    return std::unexpected("Decoder frame produced malformed output sample count");
  }
  return static_cast<int>(outSamples64);
}

}  // namespace

std::expected<void, std::string> FFmpegAudioDecoder::decode(
  const MediaStreamInput& stream, const std::stop_token& stopToken, SamplesCallback onSamples) const
{
  if (!onSamples)
  {
    return std::unexpected("Decoder callback is not set");
  }
  if (stopToken.stop_requested())
  {
    return {};
  }

  auto httpOptions = validateHttpOptions(stream);
  if (!httpOptions)
  {
    return std::unexpected(std::move(httpOptions.error()));
  }

  ensureNetworkInitialized();

  DecoderInterruptContext interruptContext{stopToken};

  struct OpenError
  {
    std::string message;
    bool allowProbeFallback{false};
  };

  struct OpenedMedia
  {
    std::unique_ptr<AVFormatContext, FormatContextDeleter> formatContext;
    int audioStreamIndex{-1};
  };

  auto openMedia = [&](bool tightProbe) -> std::expected<OpenedMedia, OpenError> {
    DictionaryHandle openOptions;
    const std::array baseOptions{
      std::pair{"reconnect", "1"},
      std::pair{"reconnect_streamed", "1"},
      std::pair{"reconnect_delay_max", "5"},
      std::pair{"rw_timeout", "15000000"},
      std::pair{"protocol_whitelist", "http,https,tls,tcp"},
    };
    for (const auto& [name, value] : baseOptions)
    {
      if (auto result = setDictionaryOption(openOptions, name, value); !result)
      {
        return std::unexpected(OpenError{.message = std::move(result.error())});
      }
    }
    if (tightProbe)
    {
      const std::array probeOptions{
        std::pair{"probesize", FAST_PROBE_SIZE},
        std::pair{"analyzeduration", FAST_ANALYZE_DURATION},
      };
      for (const auto& [name, value] : probeOptions)
      {
        if (auto result = setDictionaryOption(openOptions, name, value); !result)
        {
          return std::unexpected(OpenError{.message = std::move(result.error())});
        }
      }
    }
    if (httpOptions->userAgent)
    {
      if (
        auto result =
          setDictionaryOption(openOptions, "user_agent", httpOptions->userAgent->c_str());
        !result)
      {
        return std::unexpected(OpenError{.message = std::move(result.error())});
      }
    }
    if (httpOptions->referer)
    {
      if (
        auto result = setDictionaryOption(openOptions, "referer", httpOptions->referer->c_str());
        !result)
      {
        return std::unexpected(OpenError{.message = std::move(result.error())});
      }
    }
    if (!httpOptions->otherHeaders.empty())
    {
      if (
        auto result = setDictionaryOption(openOptions, "headers", httpOptions->otherHeaders.c_str());
        !result)
      {
        return std::unexpected(OpenError{.message = std::move(result.error())});
      }
    }

    AVFormatContext* formatRaw = avformat_alloc_context();
    if (formatRaw == nullptr)
    {
      return std::unexpected(OpenError{.message = "Failed to allocate AVFormatContext"});
    }
    formatRaw->interrupt_callback = AVIOInterruptCB{
      .callback = interruptDecode,
      .opaque = &interruptContext,
    };

    const auto openStartedAt = std::chrono::steady_clock::now();
    int openRc = avformat_open_input(&formatRaw, stream.url.c_str(), nullptr, &openOptions.value);
    if (openRc < 0)
    {
      if (formatRaw != nullptr)
      {
        avformat_free_context(formatRaw);
      }
      return std::unexpected(OpenError{
        .message = makeFfmpegError("avformat_open_input", openRc).error(),
        .allowProbeFallback = false,
      });
    }

    OpenedMedia opened;
    opened.formatContext.reset(formatRaw);
    const auto probeStartedAt = std::chrono::steady_clock::now();

    openRc = avformat_find_stream_info(opened.formatContext.get(), nullptr);
    if (openRc < 0)
    {
      return std::unexpected(OpenError{
        .message = makeFfmpegError("avformat_find_stream_info", openRc).error(),
        .allowProbeFallback = true,
      });
    }

    opened.audioStreamIndex = findAudioStreamIndex(*opened.formatContext);
    if (opened.audioStreamIndex < 0)
    {
      return std::unexpected(OpenError{
        .message = "No audio stream found",
        .allowProbeFallback = true,
      });
    }

    const auto probeCompletedAt = std::chrono::steady_clock::now();
    audio::logging::info(
      "Decoder stage: media_opened tight_probe={} open_ms={} probe_ms={}",
      tightProbe,
      std::chrono::duration_cast<std::chrono::milliseconds>(probeStartedAt - openStartedAt).count(),
      std::chrono::duration_cast<std::chrono::milliseconds>(probeCompletedAt - probeStartedAt)
        .count());
    return opened;
  };

  auto opened = openMedia(true);
  if (!opened && opened.error().allowProbeFallback && !stopToken.stop_requested())
  {
    audio::logging::warn(
      "Decoder stage: fast probe failed ('{}'), retrying with FFmpeg probe defaults",
      opened.error().message);
    opened = openMedia(false);
  }
  if (!opened)
  {
    if (stopToken.stop_requested())
    {
      return {};
    }
    return std::unexpected(std::move(opened.error().message));
  }

  auto formatContext = std::move(opened->formatContext);
  const int audioStreamIndex = opened->audioStreamIndex;

  AVStream* audioStream = formatContext->streams[audioStreamIndex];
  if (audioStream == nullptr || audioStream->codecpar == nullptr)
  {
    return std::unexpected("Audio stream metadata is incomplete");
  }

  const AVCodec* codec = avcodec_find_decoder(audioStream->codecpar->codec_id);
  if (codec == nullptr)
  {
    return std::unexpected("No decoder found for audio stream codec");
  }

  std::unique_ptr<AVCodecContext, CodecContextDeleter> codecContext(avcodec_alloc_context3(codec));
  if (!codecContext)
  {
    return std::unexpected("Failed to allocate AVCodecContext");
  }

  int rc = avcodec_parameters_to_context(codecContext.get(), audioStream->codecpar);
  if (rc < 0)
  {
    return makeFfmpegError("avcodec_parameters_to_context", rc);
  }

  codecContext->pkt_timebase = audioStream->time_base;
  codecContext->thread_count = 1;

  rc = avcodec_open2(codecContext.get(), codec, nullptr);
  if (rc < 0)
  {
    return makeFfmpegError("avcodec_open2", rc);
  }

  std::unique_ptr<SwrContext, SwrContextDeleter> swr;
  ResamplerInputFormat resamplerInput;

  std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
  std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
  if (!packet || !frame)
  {
    return std::unexpected("Failed to allocate AVPacket/AVFrame");
  }

  std::vector<int16_t> pcmBuffer;

  auto convertAndEmit = [&](
                          const uint8_t** inputPlanes,
                          int inputSamples,
                          int outSamples,
                          std::string_view operation) -> std::expected<void, std::string> {
    if (outSamples <= 0)
    {
      return {};
    }

    const size_t totalSamples =
      static_cast<size_t>(outSamples) * static_cast<size_t>(audio::CHANNELS);
    pcmBuffer.resize(totalSamples);

    // swr_convert expects planar pointers. We provide one interleaved output plane for S16.
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
    auto* outputBytes = reinterpret_cast<uint8_t*>(pcmBuffer.data());
    uint8_t* outputPlanes[] = {outputBytes};
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)

    const int converted = swr_convert(swr.get(), outputPlanes, outSamples, inputPlanes, inputSamples);
    if (converted < 0)
    {
      return makeFfmpegError(operation, converted);
    }
    if (converted > 0)
    {
      const size_t producedSamples =
        static_cast<size_t>(converted) * static_cast<size_t>(audio::CHANNELS);
      if (!onSamples(std::span<const int16_t>(pcmBuffer.data(), producedSamples)))
      {
        return std::unexpected(std::string(DECODER_STOP_SENTINEL));
      }
    }
    return {};
  };

  auto flushResampler = [&]() -> std::expected<void, std::string> {
    if (!swr || resamplerInput.sampleRate <= 0)
    {
      return {};
    }
    auto outSamples = computeOutSamples(swr.get(), resamplerInput.sampleRate, 0);
    if (!outSamples)
    {
      return std::unexpected(std::move(outSamples.error()));
    }
    return convertAndEmit(nullptr, 0, *outSamples, "swr_convert(flush)");
  };

  auto drainFrames = [&]() -> std::expected<void, std::string> {
    while (!stopToken.stop_requested())
    {
      rc = avcodec_receive_frame(codecContext.get(), frame.get());
      if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
      {
        return {};
      }
      if (rc < 0)
      {
        return makeFfmpegError("avcodec_receive_frame", rc);
      }

      const auto sampleFmt = static_cast<AVSampleFormat>(frame->format);
      if (
        frame->nb_samples <= 0 || frame->sample_rate <= 0 || sampleFmt == AV_SAMPLE_FMT_NONE
        || frame->extended_data == nullptr)
      {
        av_frame_unref(frame.get());
        return std::unexpected("Decoded audio frame has invalid format or dimensions");
      }

      ChannelLayoutHandle fallbackLayout;
      const AVChannelLayout* resolvedLayout =
        resolveFrameChannelLayout(*frame, *codecContext, fallbackLayout.value);
      if (resolvedLayout == nullptr)
      {
        av_frame_unref(frame.get());
        return std::unexpected("Decoded audio frame has invalid channel layout");
      }
      const AVChannelLayout& frameLayout = *resolvedLayout;

      const bool formatChanged =
        !swr || resamplerInput.sampleFmt != sampleFmt
        || resamplerInput.sampleRate != frame->sample_rate
        || av_channel_layout_compare(&resamplerInput.channelLayout, &frameLayout) != 0;
      if (formatChanged)
      {
        if (swr)
        {
          if (auto flushed = flushResampler(); !flushed)
          {
            av_frame_unref(frame.get());
            return flushed;
          }
        }
        if (auto configured = ensureResampler(swr, resamplerInput, *frame, frameLayout); !configured)
        {
          av_frame_unref(frame.get());
          return configured;
        }
      }

      const bool planarInput = av_sample_fmt_is_planar(resamplerInput.sampleFmt) != 0;
      if (planarInput)
      {
        if (
          frame->extended_data == frame->data
          && resamplerInput.channelLayout.nb_channels > AV_NUM_DATA_POINTERS)
        {
          av_frame_unref(frame.get());
          return std::unexpected("Decoded planar audio frame has truncated channel plane table");
        }
        for (int plane = 0; plane < resamplerInput.channelLayout.nb_channels; ++plane)
        {
          if (frame->extended_data[plane] == nullptr)
          {
            av_frame_unref(frame.get());
            return std::unexpected("Decoded planar audio frame has a null channel plane");
          }
        }
      }
      else if (frame->extended_data[0] == nullptr)
      {
        av_frame_unref(frame.get());
        return std::unexpected("Decoded packed audio frame has a null data plane");
      }

      auto outSamples = computeOutSamples(swr.get(), resamplerInput.sampleRate, frame->nb_samples);
      if (!outSamples)
      {
        av_frame_unref(frame.get());
        return std::unexpected(std::move(outSamples.error()));
      }

      auto converted = convertAndEmit(
        const_cast<const uint8_t**>(frame->extended_data),
        frame->nb_samples,
        *outSamples,
        "swr_convert");
      av_frame_unref(frame.get());
      if (!converted)
      {
        return converted;
      }
    }

    return std::unexpected(std::string(DECODER_STOP_SENTINEL));
  };

  while (!stopToken.stop_requested())
  {
    rc = av_read_frame(formatContext.get(), packet.get());
    if (rc == AVERROR_EOF)
    {
      break;
    }
    if (rc == AVERROR(EAGAIN))
    {
      continue;
    }
    if (rc < 0)
    {
      if (stopToken.stop_requested())
      {
        return {};
      }
      return makeFfmpegError("av_read_frame", rc);
    }

    if (packet->stream_index != audioStreamIndex)
    {
      av_packet_unref(packet.get());
      continue;
    }

    while (true)
    {
      rc = avcodec_send_packet(codecContext.get(), packet.get());
      if (rc == AVERROR(EAGAIN))
      {
        auto drained = drainFrames();
        if (!drained)
        {
          if (drained.error() == DECODER_STOP_SENTINEL)
          {
            av_packet_unref(packet.get());
            return {};
          }
          return std::unexpected(drained.error());
        }
        continue;
      }
      break;
    }

    av_packet_unref(packet.get());

    if (rc < 0)
    {
      return makeFfmpegError("avcodec_send_packet", rc);
    }

    auto drained = drainFrames();
    if (!drained)
    {
      if (drained.error() == DECODER_STOP_SENTINEL)
      {
        return {};
      }
      return std::unexpected(drained.error());
    }
  }

  if (!stopToken.stop_requested())
  {
    rc = avcodec_send_packet(codecContext.get(), nullptr);
    if (rc >= 0 || rc == AVERROR_EOF)
    {
      auto drained = drainFrames();
      if (!drained)
      {
        if (drained.error() == DECODER_STOP_SENTINEL)
        {
          return {};
        }
        return std::unexpected(drained.error());
      }
      auto flushed = flushResampler();
      if (!flushed && flushed.error() != DECODER_STOP_SENTINEL)
      {
        return std::unexpected(flushed.error());
      }
    }
    else
    {
      return makeFfmpegError("avcodec_send_packet(flush)", rc);
    }
  }

  return {};
}
