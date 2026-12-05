#pragma once

#include "core/audio_logging.h"
#include "audio/audio_pacer.h"
#include "audio/media_stream_input.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <opus/opus.h>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

namespace audio {

constexpr inline size_t RING_BUFFER_FRAMES = 256;
constexpr inline size_t PREBUFFER_FRAMES = 10;
constexpr inline int DEFAULT_OPUS_BITRATE = 96000;
constexpr inline int DEFAULT_OPUS_COMPLEXITY = 5;

template<typename T, size_t Capacity>
class LockFreeRingBuffer
{
  static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of 2");

  std::array<T, Capacity> _buffer{};
  alignas(64) std::atomic<size_t> _head{0};
  alignas(64) std::atomic<size_t> _tail{0};
  std::atomic<std::uint64_t> _spaceChanged{0};

  void signalSpaceChanged() noexcept
  {
    _spaceChanged.fetch_add(1, std::memory_order_release);
    _spaceChanged.notify_all();
  }

public:
  [[nodiscard]] bool push(const T& item) noexcept
  {
    const size_t head = _head.load(std::memory_order_relaxed);
    const size_t next = (head + 1) & (Capacity - 1);

    if (next == _tail.load(std::memory_order_acquire))
    {
      return false;
    }

    _buffer[head] = item;
    _head.store(next, std::memory_order_release);
    return true;
  }

  [[nodiscard]] bool push(T&& item) noexcept
  {
    const size_t head = _head.load(std::memory_order_relaxed);
    const size_t next = (head + 1) & (Capacity - 1);

    if (next == _tail.load(std::memory_order_acquire))
    {
      return false;
    }

    _buffer[head] = std::move(item);
    _head.store(next, std::memory_order_release);
    return true;
  }

  [[nodiscard]] bool pop(T& out) noexcept
  {
    const size_t tail = _tail.load(std::memory_order_relaxed);

    if (tail == _head.load(std::memory_order_acquire))
    {
      return false;
    }

    out = std::move(_buffer[tail]);
    _tail.store((tail + 1) & (Capacity - 1), std::memory_order_release);
    signalSpaceChanged();
    return true;
  }

  [[nodiscard]] std::optional<T> pop() noexcept
  {
    T item{};
    if (!pop(item))
    {
      return std::nullopt;
    }
    return item;
  }

  [[nodiscard]] size_t size() const noexcept
  {
    const size_t head = _head.load(std::memory_order_relaxed);
    const size_t tail = _tail.load(std::memory_order_relaxed);
    return (head - tail + Capacity) & (Capacity - 1);
  }

  [[nodiscard]] bool empty() const noexcept
  {
    return _head.load(std::memory_order_relaxed) == _tail.load(std::memory_order_relaxed);
  }

  [[nodiscard]] bool full() const noexcept
  {
    const size_t head = _head.load(std::memory_order_relaxed);
    const size_t next = (head + 1) & (Capacity - 1);
    return next == _tail.load(std::memory_order_acquire);
  }

  void clear() noexcept
  {
    _tail.store(_head.load(std::memory_order_relaxed), std::memory_order_release);
    signalSpaceChanged();
  }

  void waitForSpace(const std::atomic<bool>& shouldStop)
  {
    while (full() && !shouldStop.load(std::memory_order_acquire))
    {
      const auto observed = _spaceChanged.load(std::memory_order_acquire);
      if (!full() || shouldStop.load(std::memory_order_acquire))
      {
        continue;
      }
      _spaceChanged.wait(observed, std::memory_order_acquire);
    }
  }

  void notifyWaiters() noexcept
  {
    signalSpaceChanged();
  }
};

struct PlaybackController
{
  std::function<bool()> shouldStop;
  std::function<bool()> isPaused;
  std::function<bool()> waitWhilePaused;
  std::function<bool(const uint8_t*, size_t)> trySendAudioOpus;  // opus data length in bytes
  std::function<void()> tryStopAudio;
  std::function<bool()> isReady;
  std::function<void()> configureVoiceClient;
  std::function<bool(bool)> trySetAudioPaused;
  std::function<void()> onPlaybackStarted;
  std::function<double()> getVolumeScale;
};

class AudioStreamer
{
  using AudioFrame = std::array<int16_t, TOTAL_SAMPLES>;
  using RingBuffer = LockFreeRingBuffer<AudioFrame, RING_BUFFER_FRAMES>;
  using DecoderFunction = std::function<std::expected<void, std::string>(
    const MediaStreamInput&,
    const std::stop_token&,
    const std::function<bool(std::span<const int16_t>)>&)>;
  using StreamRefreshCallback =
    std::function<std::expected<MediaStreamInput, std::string>(const std::stop_token&)>;

  MediaStreamInput _stream;
  std::string _title;
  bool _isLive;
  StreamRefreshCallback _refreshStream;
  PlaybackController _controller;
  DecoderFunction _decode;

  RingBuffer _ringBuffer;
  std::atomic<bool> _producerDone{false};
  std::atomic<bool> _producerCompletedNaturally{false};
  std::atomic<bool> _completedNaturally{false};
  std::atomic<bool> _shouldStop{false};
  std::atomic<bool> _playedAudio{false};
  std::atomic<bool> _voiceUnavailable{false};
  std::atomic<bool> _firstDecodedFrameLogged{false};
  std::chrono::steady_clock::time_point _pipelineStartedAt{};
  int _opusBitrate;
  int _opusComplexity;

  std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> _encoder{
    nullptr, opus_encoder_destroy};

  std::jthread _producerThread;

public:
  AudioStreamer(
    MediaStreamInput stream,
    std::string title,
    bool isLive,
    StreamRefreshCallback refreshStream,
    PlaybackController controller,
    DecoderFunction decode = {},
    int opusBitrate = DEFAULT_OPUS_BITRATE,
    int opusComplexity = DEFAULT_OPUS_COMPLEXITY);

  ~AudioStreamer();

  AudioStreamer(const AudioStreamer&) = delete;
  AudioStreamer& operator=(const AudioStreamer&) = delete;
  AudioStreamer(AudioStreamer&&) = delete;
  AudioStreamer& operator=(AudioStreamer&&) = delete;

  void start();
  void stop();

  [[nodiscard]] bool playedAudio() const noexcept
  {
    return _playedAudio.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool completedNaturally() const noexcept
  {
    return _completedNaturally.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool voiceUnavailable() const noexcept
  {
    return _voiceUnavailable.load(std::memory_order_acquire);
  }

private:
  void initEncoder();
  void producerLoop(const std::stop_token& stopToken);
  void consumerLoop();
};

}  // namespace audio
