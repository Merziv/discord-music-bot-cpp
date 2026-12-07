#include "audio/audio_streamer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <numbers>
#include <semaphore>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

void require(bool condition, const char* expression)
{
  if (!condition)
  {
    std::cerr << "Test assertion failed: " << expression << '\n';
    std::abort();
  }
}

#define REQUIRE(expression) require((expression), #expression)

MediaStreamInput makeStreamInput()
{
  return MediaStreamInput{
    .url = "fixture",
    .httpHeaders = {},
    .formatId = {},
    .protocol = {},
  };
}

audio::PlaybackController makeController()
{
  return audio::PlaybackController{
    .shouldStop = [] { return false; },
    .isPaused = [] { return false; },
    .waitWhilePaused = [] { return true; },
    .trySendAudioOpus = [](const uint8_t*, size_t) { return true; },
    .tryStopAudio = [] {},
    .isReady = [] { return true; },
    .configureVoiceClient = [] {},
    .trySetAudioPaused = [](bool) { return true; },
    .onPlaybackStarted = [] {},
    .getVolumeScale = [] { return 1.0; },
  };
}

void testPrebufferThresholdAndProducerJitter()
{
  using namespace std::chrono_literals;

  static_assert(audio::PREBUFFER_FRAMES == 10);
  static_assert(audio::DEFAULT_OPUS_BITRATE == 96000);
  static_assert(audio::DEFAULT_OPUS_COMPLEXITY == 5);

  std::binary_semaphore initialFramesProduced(0);
  std::binary_semaphore releasePrebuffer(0);
  std::atomic<size_t> sentFrames{0};
  std::atomic<size_t> playbackStarted{0};
  std::promise<std::chrono::steady_clock::time_point> firstOpusPromise;
  auto firstOpus = firstOpusPromise.get_future();

  auto decode = [&](
                  const MediaStreamInput&,
                  const std::stop_token& stopToken,
                  const std::function<bool(std::span<const int16_t>)>& onSamples)
    -> std::expected<void, std::string> {
    const std::vector<int16_t> frame(static_cast<size_t>(audio::TOTAL_SAMPLES), 100);
    for (size_t index = 0; index < audio::PREBUFFER_FRAMES - 1; ++index)
    {
      if (stopToken.stop_requested() || !onSamples(frame))
      {
        return {};
      }
    }
    initialFramesProduced.release();
    releasePrebuffer.acquire();

    if (!onSamples(frame))
    {
      return {};
    }

    std::this_thread::sleep_for(80ms);
    for (size_t index = 0; index < 5; ++index)
    {
      if (stopToken.stop_requested() || !onSamples(frame))
      {
        return {};
      }
    }
    return {};
  };

  audio::PlaybackController controller{
    .shouldStop = [] { return false; },
    .isPaused = [] { return false; },
    .waitWhilePaused = [] { return true; },
    .trySendAudioOpus =
      [&](const uint8_t*, size_t) {
        if (sentFrames.fetch_add(1, std::memory_order_acq_rel) == 0)
        {
          firstOpusPromise.set_value(std::chrono::steady_clock::now());
        }
        return true;
      },
    .tryStopAudio = [] {},
    .isReady = [] { return true; },
    .configureVoiceClient = [] {},
    .trySetAudioPaused = [](bool) { return true; },
    .onPlaybackStarted = [&] { playbackStarted.fetch_add(1, std::memory_order_acq_rel); },
    .getVolumeScale = [] { return 1.0; },
  };

  audio::AudioStreamer streamer(
    MediaStreamInput{
      .url = "fixture",
      .httpHeaders = {},
      .formatId = {},
      .protocol = {},
    },
    "jitter fixture",
    false,
    {},
    std::move(controller),
    std::move(decode));

  auto playback = std::async(std::launch::async, [&] { streamer.start(); });
  initialFramesProduced.acquire();
  std::this_thread::sleep_for(30ms);
  REQUIRE(sentFrames.load(std::memory_order_acquire) == 0);

  const auto prebufferReleasedAt = std::chrono::steady_clock::now();
  releasePrebuffer.release();
  REQUIRE(playback.wait_for(3s) == std::future_status::ready);
  playback.get();

  REQUIRE(firstOpus.wait_for(0s) == std::future_status::ready);
  REQUIRE(firstOpus.get() - prebufferReleasedAt < 1s);
  REQUIRE(sentFrames.load(std::memory_order_acquire) == audio::PREBUFFER_FRAMES + 5);
  REQUIRE(playbackStarted.load(std::memory_order_acquire) == 1);
  REQUIRE(streamer.playedAudio());
  REQUIRE(streamer.completedNaturally());
}

void testFullRingWaitsAndWakesOnPopOrStop()
{
  using namespace std::chrono_literals;

  audio::LockFreeRingBuffer<int, 4> ring;
  const std::atomic<bool> stopping{false};
  REQUIRE(ring.push(1));
  REQUIRE(ring.push(2));
  REQUIRE(ring.push(3));
  REQUIRE(!ring.push(4));
  REQUIRE(ring.full());

  auto waitForSpace = std::async(std::launch::async, [&] { ring.waitForSpace(stopping); });
  REQUIRE(waitForSpace.wait_for(50ms) == std::future_status::timeout);
  int out = 0;
  REQUIRE(ring.pop(out));
  REQUIRE(out == 1);
  REQUIRE(waitForSpace.wait_for(1s) == std::future_status::ready);
  waitForSpace.get();
  REQUIRE(!ring.full());

  REQUIRE(ring.push(4));
  REQUIRE(ring.full());
  std::atomic<bool> stop{false};
  auto waitForStop = std::async(std::launch::async, [&] { ring.waitForSpace(stop); });
  REQUIRE(waitForStop.wait_for(50ms) == std::future_status::timeout);
  stop.store(true, std::memory_order_release);
  ring.notifyWaiters();
  REQUIRE(waitForStop.wait_for(1s) == std::future_status::ready);
  waitForStop.get();

  out = 99;
  REQUIRE(ring.pop(out));
  REQUIRE(out == 2);
  REQUIRE(ring.pop(out));
  REQUIRE(out == 3);
  REQUIRE(ring.pop(out));
  REQUIRE(out == 4);
  out = 77;
  REQUIRE(!ring.pop(out));
  REQUIRE(out == 77);
}

void testFramePacerUsesDeadlinesAndCapsCatchUp()
{
  using Clock = audio::FramePacer::Clock;
  const auto start = Clock::time_point{};
  audio::FramePacer pacer{start};

  auto decision = pacer.schedule(start);
  REQUIRE(decision.due);
  REQUIRE(!decision.reanchored);
  pacer.frameSent();

  const auto delayedWake = start + std::chrono::milliseconds(260);
  size_t caughtUpFrames = 0;
  while ((decision = pacer.schedule(delayedWake)).due)
  {
    REQUIRE(!decision.reanchored);
    ++caughtUpFrames;
    pacer.frameSent();
  }
  REQUIRE(caughtUpFrames == 13);
  REQUIRE(decision.deadline == start + std::chrono::milliseconds(280));

  audio::FramePacer delayedPacer{start};
  delayedPacer.frameSent();
  decision = delayedPacer.schedule(start + std::chrono::seconds(2));
  REQUIRE(decision.due);
  REQUIRE(decision.reanchored);
  REQUIRE(decision.lateness > audio::FramePacer::MAX_CATCH_UP);
  delayedPacer.frameSent();
  decision = delayedPacer.schedule(start + std::chrono::seconds(2));
  REQUIRE(!decision.due);
  REQUIRE(decision.deadline == start + std::chrono::milliseconds(2020));
}

void testInitialVolumeAppliesToFirstFrameWithoutBurst()
{
  using namespace std::chrono_literals;

  std::vector<int16_t> sineFrame(static_cast<size_t>(audio::TOTAL_SAMPLES), 0);
  for (size_t i = 0; i < static_cast<size_t>(audio::SAMPLES_PER_CHANNEL); ++i)
  {
    const double angle = 2.0 * std::numbers::pi * 440.0 * static_cast<double>(i)
                         / static_cast<double>(audio::SAMPLE_RATE);
    const auto sample = static_cast<int16_t>(std::lround(10000.0 * std::sin(angle)));
    sineFrame[i * 2] = sample;
    sineFrame[i * 2 + 1] = sample;
  }

  auto decode = [&](
                  const MediaStreamInput&,
                  const std::stop_token& stopToken,
                  const std::function<bool(std::span<const int16_t>)>& onSamples)
    -> std::expected<void, std::string> {
    for (size_t index = 0; index < 15; ++index)
    {
      if (stopToken.stop_requested() || !onSamples(sineFrame))
      {
        return {};
      }
    }
    return {};
  };

  std::vector<uint8_t> firstPacket;
  auto controller = makeController();
  controller.getVolumeScale = [] { return 0.0; };
  controller.trySendAudioOpus = [&](const uint8_t* data, size_t len) {
    if (firstPacket.empty())
    {
      firstPacket.assign(data, data + static_cast<std::ptrdiff_t>(len));
    }
    return true;
  };

  audio::AudioStreamer streamer(
    makeStreamInput(),
    "initial volume fixture",
    false,
    {},
    std::move(controller),
    std::move(decode));
  auto playback = std::async(std::launch::async, [&] { streamer.start(); });
  REQUIRE(playback.wait_for(5s) == std::future_status::ready);
  playback.get();

  REQUIRE(!firstPacket.empty());
  int opusErr = OPUS_OK;
  std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder(
    opus_decoder_create(audio::SAMPLE_RATE, audio::CHANNELS, &opusErr), opus_decoder_destroy);
  REQUIRE(decoder != nullptr);
  REQUIRE(opusErr == OPUS_OK);

  std::vector<int16_t> decodedPcm(static_cast<size_t>(audio::TOTAL_SAMPLES), 0);
  const int decodedSamples = opus_decode(
    decoder.get(),
    firstPacket.data(),
    static_cast<opus_int32>(firstPacket.size()),
    decodedPcm.data(),
    audio::SAMPLES_PER_CHANNEL,
    0);
  REQUIRE(decodedSamples == audio::SAMPLES_PER_CHANNEL);

  int maxAbs = 0;
  for (const int16_t sample : decodedPcm)
  {
    maxAbs = std::max(maxAbs, std::abs(static_cast<int>(sample)));
  }
  REQUIRE(maxAbs < 50);
  REQUIRE(streamer.playedAudio());
  REQUIRE(streamer.completedNaturally());
}

void testBrokenLiveStreamStopsAfterBoundedRefreshes()
{
  using namespace std::chrono_literals;

  std::atomic<size_t> refreshCalls{0};
  auto decode =
    [](
      const MediaStreamInput&,
      const std::stop_token&,
      const std::function<bool(std::span<const int16_t>)>&) -> std::expected<void, std::string> {
    return {};
  };
  auto refreshStream = [&](const std::stop_token&) -> std::expected<MediaStreamInput, std::string> {
    refreshCalls.fetch_add(1, std::memory_order_acq_rel);
    return makeStreamInput();
  };

  audio::AudioStreamer streamer(
    makeStreamInput(),
    "broken live stream fixture",
    true,
    std::move(refreshStream),
    makeController(),
    std::move(decode));

  const auto startedAt = std::chrono::steady_clock::now();
  auto playback = std::async(std::launch::async, [&] { streamer.start(); });
  REQUIRE(playback.wait_for(8s) == std::future_status::ready);
  playback.get();
  const auto elapsed = std::chrono::steady_clock::now() - startedAt;

  REQUIRE(refreshCalls.load(std::memory_order_acquire) == 3);
  REQUIRE(elapsed >= 3s);
  REQUIRE(!streamer.playedAudio());
  REQUIRE(!streamer.completedNaturally());
}

void testHealthyLiveStreamRefreshesWithoutBackoff()
{
  using namespace std::chrono_literals;

  std::atomic<size_t> refreshCalls{0};
  std::atomic<size_t> sentFrames{0};
  std::promise<std::chrono::steady_clock::time_point> fifthRefreshPromise;
  auto fifthRefresh = fifthRefreshPromise.get_future();
  auto decode = [](
                  const MediaStreamInput&,
                  const std::stop_token& stopToken,
                  const std::function<bool(std::span<const int16_t>)>& onSamples)
    -> std::expected<void, std::string> {
    const std::vector<int16_t> frame(static_cast<size_t>(audio::TOTAL_SAMPLES), 100);
    for (size_t index = 0; index < 2; ++index)
    {
      if (stopToken.stop_requested() || !onSamples(frame))
      {
        return {};
      }
    }
    return {};
  };
  auto refreshStream = [&](const std::stop_token&) -> std::expected<MediaStreamInput, std::string> {
    if (refreshCalls.fetch_add(1, std::memory_order_acq_rel) + 1 == 5)
    {
      fifthRefreshPromise.set_value(std::chrono::steady_clock::now());
    }
    return makeStreamInput();
  };

  // Each decode yields 2 frames, so 20 sent frames take far more than the 3 allowed empty refreshes.
  constexpr size_t TARGET_SENT_FRAMES = 20;
  auto controller = makeController();
  controller.shouldStop = [&] {
    return sentFrames.load(std::memory_order_acquire) >= TARGET_SENT_FRAMES;
  };
  controller.trySendAudioOpus = [&](const uint8_t*, size_t) {
    sentFrames.fetch_add(1, std::memory_order_acq_rel);
    return true;
  };

  audio::AudioStreamer streamer(
    makeStreamInput(),
    "healthy live stream fixture",
    true,
    std::move(refreshStream),
    std::move(controller),
    std::move(decode));

  const auto startedAt = std::chrono::steady_clock::now();
  auto playback = std::async(std::launch::async, [&] { streamer.start(); });
  REQUIRE(playback.wait_for(5s) == std::future_status::ready);
  playback.get();

  REQUIRE(refreshCalls.load(std::memory_order_acquire) >= 5);
  REQUIRE(fifthRefresh.wait_for(0s) == std::future_status::ready);
  REQUIRE(fifthRefresh.get() - startedAt < 500ms);
  REQUIRE(sentFrames.load(std::memory_order_acquire) >= TARGET_SENT_FRAMES);
  REQUIRE(streamer.playedAudio());
  REQUIRE(!streamer.completedNaturally());
}

void testPauseResumeAndEarlyStartupStopJoinProducer()
{
  using namespace std::chrono_literals;

  // Part 1: pause/resume invokes trySetAudioPaused(true) -> waitWhilePaused() -> trySetAudioPaused(false).
  {
    std::atomic<bool> paused{false};
    std::atomic<size_t> sentFrames{0};
    std::binary_semaphore enteredPause(0);
    std::binary_semaphore releasePause(0);
    std::mutex eventsMutex;
    std::vector<std::string> pauseEvents;

    auto decode = [](
                    const MediaStreamInput&,
                    const std::stop_token& stopToken,
                    const std::function<bool(std::span<const int16_t>)>& onSamples)
      -> std::expected<void, std::string> {
      const std::vector<int16_t> frame(static_cast<size_t>(audio::TOTAL_SAMPLES), 100);
      for (size_t index = 0; index < audio::PREBUFFER_FRAMES + 5; ++index)
      {
        if (stopToken.stop_requested() || !onSamples(frame))
        {
          return {};
        }
      }
      return {};
    };

    auto controller = makeController();
    controller.isPaused = [&] { return paused.load(std::memory_order_acquire); };
    controller.trySetAudioPaused = [&](bool value) {
      std::lock_guard lock(eventsMutex);
      pauseEvents.push_back(value ? "pause:true" : "pause:false");
      return true;
    };
    controller.waitWhilePaused = [&] {
      {
        std::lock_guard lock(eventsMutex);
        pauseEvents.push_back("wait");
      }
      enteredPause.release();
      releasePause.acquire();
      paused.store(false, std::memory_order_release);
      return true;
    };
    controller.trySendAudioOpus = [&](const uint8_t*, size_t) {
      if (sentFrames.fetch_add(1, std::memory_order_acq_rel) == 1)
      {
        paused.store(true, std::memory_order_release);
      }
      return true;
    };

    audio::AudioStreamer streamer(
      makeStreamInput(),
      "pause resume fixture",
      false,
      {},
      std::move(controller),
      std::move(decode));
    auto playback = std::async(std::launch::async, [&] { streamer.start(); });

    enteredPause.acquire();
    const size_t pausedAtCount = sentFrames.load(std::memory_order_acquire);
    std::this_thread::sleep_for(40ms);
    REQUIRE(sentFrames.load(std::memory_order_acquire) == pausedAtCount);

    releasePause.release();
    REQUIRE(playback.wait_for(3s) == std::future_status::ready);
    playback.get();

    REQUIRE(sentFrames.load(std::memory_order_acquire) == audio::PREBUFFER_FRAMES + 5);
    REQUIRE(streamer.playedAudio());
    REQUIRE(streamer.completedNaturally());
    std::lock_guard lock(eventsMutex);
    REQUIRE((pauseEvents == std::vector<std::string>{"pause:true", "wait", "pause:false"}));
  }

  // Part 2: aborting during prebuffer joins producer before start() returns.
  {
    std::binary_semaphore firstFrameQueued(0);
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> producerStopObserved{false};
    std::atomic<bool> producerExited{false};
    std::atomic<bool> startReturned{false};
    std::atomic<bool> callbackAfterStartReturned{false};

    auto decode = [&](
                    const MediaStreamInput&,
                    const std::stop_token& stopToken,
                    const std::function<bool(std::span<const int16_t>)>& onSamples)
      -> std::expected<void, std::string> {
      const std::vector<int16_t> frame(static_cast<size_t>(audio::TOTAL_SAMPLES), 100);
      if (onSamples(frame))
      {
        firstFrameQueued.release();
      }
      const auto deadline = std::chrono::steady_clock::now() + 300ms;
      while (!stopToken.stop_requested() && std::chrono::steady_clock::now() < deadline)
      {
        std::this_thread::sleep_for(5ms);
      }
      if (stopToken.stop_requested())
      {
        producerStopObserved.store(true, std::memory_order_release);
      }
      if (startReturned.load(std::memory_order_acquire))
      {
        callbackAfterStartReturned.store(true, std::memory_order_release);
      }
      (void)onSamples(frame);
      producerExited.store(true, std::memory_order_release);
      return {};
    };

    auto controller = makeController();
    controller.shouldStop = [&] {
      if (startReturned.load(std::memory_order_acquire))
      {
        callbackAfterStartReturned.store(true, std::memory_order_release);
      }
      return stopRequested.load(std::memory_order_acquire);
    };

    audio::AudioStreamer streamer(
      makeStreamInput(),
      "early prebuffer abort fixture",
      false,
      {},
      std::move(controller),
      std::move(decode));
    auto playback = std::async(std::launch::async, [&] {
      streamer.start();
      startReturned.store(true, std::memory_order_release);
    });

    firstFrameQueued.acquire();
    stopRequested.store(true, std::memory_order_release);

    REQUIRE(playback.wait_for(3s) == std::future_status::ready);
    playback.get();

    REQUIRE(producerExited.load(std::memory_order_acquire));
    REQUIRE(producerStopObserved.load(std::memory_order_acquire));
    REQUIRE(!callbackAfterStartReturned.load(std::memory_order_acquire));
    REQUIRE(!streamer.playedAudio());
    REQUIRE(!streamer.completedNaturally());
    REQUIRE(!streamer.voiceUnavailable());
  }
}

void testVoiceUnavailableTracksSendFailureOnly()
{
  using namespace std::chrono_literals;

  auto produceFrames = [](
                         const MediaStreamInput&,
                         const std::stop_token& stopToken,
                         const std::function<bool(std::span<const int16_t>)>& onSamples)
    -> std::expected<void, std::string> {
    const std::vector<int16_t> frame(static_cast<size_t>(audio::TOTAL_SAMPLES), 100);
    for (size_t index = 0; index < audio::PREBUFFER_FRAMES; ++index)
    {
      if (stopToken.stop_requested() || !onSamples(frame))
      {
        return {};
      }
    }
    return {};
  };

  // 1. trySendAudioOpus returns false while shouldStop is false -> voiceUnavailable() == true.
  // Also verifies calling start() again resets _voiceUnavailable to false.
  {
    std::atomic<bool> sendShouldSucceed{false};
    auto controller = makeController();
    controller.trySendAudioOpus = [&](const uint8_t*, size_t) {
      return sendShouldSucceed.load(std::memory_order_acquire);
    };

    audio::AudioStreamer streamer(
      makeStreamInput(),
      "voice unavailable send failure fixture",
      false,
      {},
      std::move(controller),
      produceFrames);

    auto firstRun = std::async(std::launch::async, [&] { streamer.start(); });
    REQUIRE(firstRun.wait_for(3s) == std::future_status::ready);
    firstRun.get();
    REQUIRE(!streamer.playedAudio());
    REQUIRE(!streamer.completedNaturally());
    REQUIRE(streamer.voiceUnavailable());

    sendShouldSucceed.store(true, std::memory_order_release);
    auto secondRun = std::async(std::launch::async, [&] { streamer.start(); });
    REQUIRE(secondRun.wait_for(3s) == std::future_status::ready);
    secondRun.get();
    REQUIRE(streamer.playedAudio());
    REQUIRE(streamer.completedNaturally());
    REQUIRE(!streamer.voiceUnavailable());
  }

  // 2. trySendAudioOpus returns false because playback was stopped -> voiceUnavailable() == false.
  {
    std::atomic<bool> stopRequested{false};
    auto controller = makeController();
    controller.shouldStop = [&] { return stopRequested.load(std::memory_order_acquire); };
    controller.trySendAudioOpus = [&](const uint8_t*, size_t) {
      stopRequested.store(true, std::memory_order_release);
      return false;
    };

    audio::AudioStreamer streamer(
      makeStreamInput(),
      "stopped during send fixture",
      false,
      {},
      std::move(controller),
      produceFrames);
    auto playback = std::async(std::launch::async, [&] { streamer.start(); });
    REQUIRE(playback.wait_for(3s) == std::future_status::ready);
    playback.get();
    REQUIRE(!streamer.playedAudio());
    REQUIRE(!streamer.completedNaturally());
    REQUIRE(!streamer.voiceUnavailable());
  }

  // 3. Normal decoder failure -> voiceUnavailable() == false.
  {
    auto failingDecode =
      [](
        const MediaStreamInput&,
        const std::stop_token&,
        const std::function<bool(std::span<const int16_t>)>&) -> std::expected<void, std::string> {
      return std::unexpected("decoder failed");
    };

    audio::AudioStreamer streamer(
      makeStreamInput(),
      "decoder failure fixture",
      false,
      {},
      makeController(),
      std::move(failingDecode));
    auto playback = std::async(std::launch::async, [&] { streamer.start(); });
    REQUIRE(playback.wait_for(3s) == std::future_status::ready);
    playback.get();
    REQUIRE(!streamer.playedAudio());
    REQUIRE(!streamer.completedNaturally());
    REQUIRE(!streamer.voiceUnavailable());
  }
}

}  // namespace

int main()
{
  testPrebufferThresholdAndProducerJitter();
  testFullRingWaitsAndWakesOnPopOrStop();
  testFramePacerUsesDeadlinesAndCapsCatchUp();
  testInitialVolumeAppliesToFirstFrameWithoutBurst();
  testBrokenLiveStreamStopsAfterBoundedRefreshes();
  testHealthyLiveStreamRefreshesWithoutBackoff();
  testPauseResumeAndEarlyStartupStopJoinProducer();
  testVoiceUnavailableTracksSendFailureOnly();
  return 0;
}
