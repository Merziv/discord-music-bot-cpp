#include "audio/audio_streamer.h"

#include "audio/audio_decoder.h"
#include "audio/audio_gain.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <stdexcept>
#include <thread>
#include <vector>

namespace audio {

AudioStreamer::AudioStreamer(
  MediaStreamInput stream,
  std::string title,
  bool isLive,
  StreamRefreshCallback refreshStream,
  PlaybackController controller,
  DecoderFunction decode,
  int opusBitrate,
  int opusComplexity)
  : _stream(std::move(stream))
  , _title(std::move(title))
  , _isLive(isLive)
  , _refreshStream(std::move(refreshStream))
  , _controller(std::move(controller))
  , _decode(std::move(decode))
  , _opusBitrate(opusBitrate)
  , _opusComplexity(opusComplexity)
{
  if (!_decode)
  {
    _decode = [](
                const MediaStreamInput& input,
                const std::stop_token& stopToken,
                const std::function<bool(std::span<const int16_t>)>& onSamples) {
      return FFmpegAudioDecoder{}.decode(input, stopToken, onSamples);
    };
  }
  initEncoder();
}

AudioStreamer::~AudioStreamer()
{
  stop();
}

void AudioStreamer::start()
{
  _producerDone.store(false, std::memory_order_release);
  _producerCompletedNaturally.store(false, std::memory_order_release);
  _completedNaturally.store(false, std::memory_order_release);
  _shouldStop.store(false, std::memory_order_release);
  _playedAudio.store(false, std::memory_order_release);
  _voiceUnavailable.store(false, std::memory_order_release);
  _firstDecodedFrameLogged.store(false, std::memory_order_release);
  _ringBuffer.clear();
  _pipelineStartedAt = std::chrono::steady_clock::now();

  _producerThread = std::jthread([this](const std::stop_token& st) { producerLoop(st); });
  consumerLoop();
}

void AudioStreamer::stop()
{
  _shouldStop.store(true, std::memory_order_release);
  _ringBuffer.notifyWaiters();

  if (_producerThread.joinable())
  {
    _producerThread.request_stop();
    _producerThread.join();
  }
}

void AudioStreamer::initEncoder()
{
  int err = 0;
  _encoder.reset(opus_encoder_create(SAMPLE_RATE, CHANNELS, OPUS_APPLICATION_AUDIO, &err));
  if (!_encoder || err != OPUS_OK)
  {
    throw std::runtime_error(std::format("Opus encoder init failed: {}", opus_strerror(err)));
  }

  opus_encoder_ctl(_encoder.get(), OPUS_SET_BITRATE(_opusBitrate));
  opus_encoder_ctl(_encoder.get(), OPUS_SET_VBR(1));
  opus_encoder_ctl(_encoder.get(), OPUS_SET_VBR_CONSTRAINT(1));
  opus_encoder_ctl(_encoder.get(), OPUS_SET_COMPLEXITY(_opusComplexity));
  opus_encoder_ctl(_encoder.get(), OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
  opus_encoder_ctl(_encoder.get(), OPUS_SET_INBAND_FEC(0));
  opus_encoder_ctl(_encoder.get(), OPUS_SET_DTX(0));
  opus_encoder_ctl(_encoder.get(), OPUS_SET_PACKET_LOSS_PERC(0));
}

void AudioStreamer::producerLoop(const std::stop_token& stopToken)
{
  auto shouldAbort = [&] {
    return stopToken.stop_requested() || _shouldStop.load(std::memory_order_acquire)
           || _controller.shouldStop();
  };

  auto pushFrame = [&](const AudioFrame& frame) {
    while (!_ringBuffer.push(frame))
    {
      if (shouldAbort())
      {
        return false;
      }

      _ringBuffer.waitForSpace(_shouldStop);
    }
    return true;
  };

  constexpr size_t MAX_CONSECUTIVE_EMPTY_LIVE_REFRESHES = 3;
  constexpr auto BASE_LIVE_REFRESH_BACKOFF = std::chrono::milliseconds(500);
  constexpr auto LIVE_REFRESH_BACKOFF_STEP = std::chrono::milliseconds(25);

  AudioFrame frame{};
  size_t frameOffset = 0;
  MediaStreamInput currentStream = _stream;
  size_t consecutiveEmptyLiveRefreshes = 0;
  bool producedFrameSinceRefresh = false;

  auto onSamples = [&](std::span<const int16_t> samples) -> bool {
    size_t pos = 0;

    while (pos < samples.size())
    {
      if (shouldAbort())
      {
        return false;
      }

      const size_t remainingInFrame = static_cast<size_t>(TOTAL_SAMPLES) - frameOffset;
      const size_t remainingInChunk = samples.size() - pos;
      const size_t toCopy = std::min(remainingInFrame, remainingInChunk);

      std::copy_n(
        samples.data() + static_cast<std::ptrdiff_t>(pos),
        static_cast<std::ptrdiff_t>(toCopy),
        frame.data() + static_cast<std::ptrdiff_t>(frameOffset));

      frameOffset += toCopy;
      pos += toCopy;

      if (frameOffset >= static_cast<size_t>(TOTAL_SAMPLES))
      {
        if (!pushFrame(frame))
        {
          return false;
        }
        producedFrameSinceRefresh = true;
        if (!_firstDecodedFrameLogged.exchange(true, std::memory_order_acq_rel))
        {
          const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - _pipelineStartedAt);
          logging::info(
            "Decoder produced first frame for '{}' after {}ms", _title, elapsed.count());
        }
        frameOffset = 0;
      }
    }

    return true;
  };

  auto refreshLiveStream = [&]() -> bool {
    if (!_isLive || !_refreshStream || shouldAbort())
    {
      return false;
    }

    if (producedFrameSinceRefresh)
    {
      consecutiveEmptyLiveRefreshes = 0;
      producedFrameSinceRefresh = false;
    }
    else
    {
      ++consecutiveEmptyLiveRefreshes;
      if (consecutiveEmptyLiveRefreshes > MAX_CONSECUTIVE_EMPTY_LIVE_REFRESHES)
      {
        logging::warn(
          "Stopping live refresh for '{}' after {} consecutive empty refreshes",
          _title,
          MAX_CONSECUTIVE_EMPTY_LIVE_REFRESHES);
        return false;
      }

      const auto backoff =
        BASE_LIVE_REFRESH_BACKOFF
        * (int64_t{1} << static_cast<unsigned>(consecutiveEmptyLiveRefreshes - 1));
      const auto deadline = std::chrono::steady_clock::now() + backoff;
      for (;;)
      {
        if (shouldAbort())
        {
          return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
        {
          break;
        }
        std::this_thread::sleep_for(
          std::min<std::chrono::steady_clock::duration>(LIVE_REFRESH_BACKOFF_STEP, deadline - now));
      }
    }

    auto refreshed = _refreshStream(stopToken);
    if (!refreshed)
    {
      logging::warn("Failed to refresh live media input for '{}': {}", _title, refreshed.error());
      return false;
    }
    if (refreshed->url.empty())
    {
      logging::warn("Live refresh returned an empty media URL for '{}'", _title);
      return false;
    }

    currentStream = std::move(*refreshed);
    logging::info("Refreshed live media input for '{}'", _title);
    return true;
  };

  while (!shouldAbort())
  {
    auto decoded = _decode(currentStream, stopToken, onSamples);
    if (decoded)
    {
      if (!_isLive || shouldAbort())
      {
        if (!_isLive && !shouldAbort())
        {
          _producerCompletedNaturally.store(true, std::memory_order_release);
        }
        break;
      }

      logging::info("Live stream ended for '{}', attempting refresh", _title);
      if (refreshLiveStream())
      {
        continue;
      }

      logging::warn("Stopping live playback for '{}' after refresh failure", _title);
      break;
    }

    if (shouldAbort())
    {
      logging::debug("In-process decoder stopped for '{}': {}", _title, decoded.error());
      break;
    }

    if (_isLive)
    {
      logging::warn(
        "Live decoder ended for '{}': {}. Attempting refresh.", _title, decoded.error());
      if (refreshLiveStream())
      {
        continue;
      }

      logging::warn("Stopping live playback for '{}' after refresh failure", _title);
      break;
    }

    logging::warn("In-process decoder failed for '{}': {}", _title, decoded.error());
    break;
  }

  if (frameOffset > 0 && !shouldAbort())
  {
    std::fill(frame.begin() + static_cast<std::ptrdiff_t>(frameOffset), frame.end(), 0);
    (void)pushFrame(frame);
  }

  _producerDone.store(true, std::memory_order_release);
  logging::info("Audio producer finished");
}

void AudioStreamer::consumerLoop()
{
  using Clock = std::chrono::steady_clock;

  struct StopGuard
  {
    AudioStreamer& streamer;
    explicit StopGuard(AudioStreamer& target) noexcept : streamer(target)
    {}
    ~StopGuard()
    {
      streamer.stop();
      logging::info("Audio consumer finished");
    }
    StopGuard(const StopGuard&) = delete;
    StopGuard& operator=(const StopGuard&) = delete;
    StopGuard(StopGuard&&) = delete;
    StopGuard& operator=(StopGuard&&) = delete;
  };
  StopGuard stopGuard{*this};

  constexpr auto PREBUFFER_TIMEOUT = std::chrono::seconds(15);
  // Matches the mid-track voice reconnect hold so a reconnect at a track boundary is survived.
  constexpr auto VOICE_READY_TIMEOUT = std::chrono::seconds(15);
  constexpr auto STARTUP_POLL_INTERVAL = std::chrono::milliseconds(5);
  const auto startupStart = Clock::now();

  auto stopRequested = [&] {
    return _shouldStop.load(std::memory_order_acquire) || _controller.shouldStop();
  };

  // Voice readiness is observed while prebuffering so the two waits overlap.
  std::optional<Clock::time_point> prebufferReadyAt;
  std::optional<Clock::time_point> voiceReadyAt;
  auto pollVoiceReady = [&](Clock::time_point now) {
    if (!voiceReadyAt && _controller.isReady())
    {
      voiceReadyAt = now;
    }
  };

  while (_ringBuffer.size() < PREBUFFER_FRAMES && !_producerDone.load(std::memory_order_acquire))
  {
    if (stopRequested())
    {
      logging::warn("Stopped while waiting for pre-buffer");
      return;
    }
    const auto now = Clock::now();
    pollVoiceReady(now);
    if ((now - startupStart) >= PREBUFFER_TIMEOUT)
    {
      break;
    }
    std::this_thread::sleep_for(STARTUP_POLL_INTERVAL);
  }

  if (_ringBuffer.empty())
  {
    logging::warn("No audio data available after pre-buffer phase");
    return;
  }

  prebufferReadyAt = Clock::now();
  pollVoiceReady(*prebufferReadyAt);
  logging::info(
    "Pre-buffer complete after {}ms, starting playback. Buffer size: {}",
    std::chrono::duration_cast<std::chrono::milliseconds>(*prebufferReadyAt - startupStart).count(),
    _ringBuffer.size());

  // The readiness budget still starts once audio is ready to go out.
  const auto voiceReadyDeadline = *prebufferReadyAt + VOICE_READY_TIMEOUT;
  while (!voiceReadyAt)
  {
    if (stopRequested())
    {
      logging::warn("Stopped while waiting for voice readiness");
      return;
    }
    const auto now = Clock::now();
    pollVoiceReady(now);
    if (voiceReadyAt)
    {
      break;
    }
    if (now >= voiceReadyDeadline)
    {
      if (!stopRequested())
      {
        logging::error(
          "Voice client not ready after {}s, aborting playback", VOICE_READY_TIMEOUT.count());
        _voiceUnavailable.store(true, std::memory_order_release);
      }
      return;
    }
    std::this_thread::sleep_for(STARTUP_POLL_INTERVAL);
  }

  logging::info(
    "Voice client confirmed ready after {}ms",
    std::chrono::duration_cast<std::chrono::milliseconds>(*voiceReadyAt - startupStart).count());

  // Pace on absolute deadlines so a late wakeup does not shift every later frame.
  _controller.configureVoiceClient();

  std::vector<unsigned char> opusBuf(4000);
  bool stoppedEarly = false;
  size_t sendCount = 0;
  double currentVolumeScale =
    _controller.getVolumeScale ? std::clamp(_controller.getVolumeScale(), 0.0, 2.0) : 1.0;
  _playedAudio.store(false, std::memory_order_release);
  FramePacer pacer{Clock::now()};
  auto watchdogWindowStart = Clock::now();
  size_t watchdogFrames = 0;
  size_t watchdogBursts = 0;
  size_t watchdogReanchors = 0;
  size_t watchdogUnderruns = 0;
  bool inUnderrun = false;
  auto watchdogMaxLateness = Clock::duration::zero();
  bool inCatchUpBurst = false;
  AudioFrame frame{};

  while (!stopRequested())
  {
    if (_controller.isPaused())
    {
      if (_controller.trySetAudioPaused)
      {
        (void)_controller.trySetAudioPaused(true);
      }
      if (!_controller.waitWhilePaused())
      {
        if (_controller.trySetAudioPaused)
        {
          (void)_controller.trySetAudioPaused(false);
        }
        stoppedEarly = true;
        break;
      }
      if (_controller.trySetAudioPaused)
      {
        (void)_controller.trySetAudioPaused(false);
      }
      const auto resumedAt = Clock::now();
      pacer.reset(resumedAt);
      watchdogWindowStart = resumedAt;
      watchdogFrames = 0;
      watchdogBursts = 0;
      watchdogReanchors = 0;
      watchdogUnderruns = 0;
      watchdogMaxLateness = Clock::duration::zero();
      inCatchUpBurst = false;
    }

    const auto pacing = pacer.schedule(Clock::now());
    if (!pacing.due)
    {
      std::this_thread::sleep_until(pacing.deadline);
      continue;
    }
    if (!_ringBuffer.pop(frame))
    {
      if (_producerDone.load(std::memory_order_acquire))
      {
        if (_producerCompletedNaturally.load(std::memory_order_acquire))
        {
          _completedNaturally.store(true, std::memory_order_release);
        }
        logging::info("Buffer drained, playback complete");
        break;
      }
      // Underrun: frames did not exist yet, so restart the schedule instead of
      // bursting them out once decoding resumes.
      if (!inUnderrun)
      {
        ++watchdogUnderruns;
        inUnderrun = true;
      }
      inCatchUpBurst = false;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      pacer.reset(Clock::now());
      continue;
    }

    if (inUnderrun)
    {
      inUnderrun = false;
    }
    else
    {
      watchdogMaxLateness = std::max(watchdogMaxLateness, pacing.lateness);
      if (pacing.reanchored)
      {
        ++watchdogReanchors;
      }
      const bool catchingUp = pacing.lateness > std::chrono::milliseconds(1);
      if (catchingUp && !inCatchUpBurst)
      {
        ++watchdogBursts;
      }
      inCatchUpBurst = catchingUp;
    }

    applyGainRamp(
      frame, currentVolumeScale, _controller.getVolumeScale ? _controller.getVolumeScale() : 1.0);

    int bytes = opus_encode(
      _encoder.get(),
      frame.data(),
      SAMPLES_PER_CHANNEL,
      opusBuf.data(),
      static_cast<opus_int32>(opusBuf.size()));

    if (bytes < 0)
    {
      logging::warn("Opus encode failed: {}", opus_strerror(bytes));
      continue;
    }

    if (!_controller.trySendAudioOpus(opusBuf.data(), static_cast<size_t>(bytes)))
    {
      if (!stopRequested())
      {
        logging::warn("Voice client disconnected, stopping playback");
        _voiceUnavailable.store(true, std::memory_order_release);
      }
      stoppedEarly = true;
      break;
    }

    if (!_playedAudio.load(std::memory_order_acquire))
    {
      const auto pipelineElapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - _pipelineStartedAt);
      logging::info("First Opus frame sent for '{}' after {}ms", _title, pipelineElapsed.count());
    }

    if (!_playedAudio.exchange(true, std::memory_order_acq_rel) && _controller.onPlaybackStarted)
    {
      _controller.onPlaybackStarted();
    }
    ++sendCount;
    ++watchdogFrames;
    pacer.frameSent();

    const auto now = Clock::now();
    const auto watchdogElapsed = now - watchdogWindowStart;
    if (watchdogElapsed >= std::chrono::seconds(10))
    {
      const auto elapsedSeconds = std::chrono::duration<double>(watchdogElapsed).count();
      const double realtimeRatio =
        static_cast<double>(watchdogFrames) / (elapsedSeconds * 1000.0 / FRAME_DURATION_MS);
      const auto maxLatenessMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(watchdogMaxLateness).count();
      const double ringSeconds =
        static_cast<double>(_ringBuffer.size() * FRAME_DURATION_MS) / 1000.0;
      logging::log(
        realtimeRatio < 0.95 ? logging::Level::Warn : logging::Level::Info,
        "Audio watchdog: sends={}, realtime={:.3f}x, ring={} ({:.2f}s), "
        "max_lateness_ms={}, catchup_bursts={}, reanchors={}, underruns={}",
        sendCount,
        realtimeRatio,
        _ringBuffer.size(),
        ringSeconds,
        maxLatenessMs,
        watchdogBursts,
        watchdogReanchors,
        watchdogUnderruns);
      watchdogWindowStart = now;
      watchdogFrames = 0;
      watchdogBursts = 0;
      watchdogReanchors = 0;
      watchdogUnderruns = 0;
      watchdogMaxLateness = Clock::duration::zero();
    }
  }

  if (stoppedEarly || stopRequested())
  {
    _controller.tryStopAudio();
    logging::info("Audio stopped early, cleared DPP buffer");
  }
}

}  // namespace audio
