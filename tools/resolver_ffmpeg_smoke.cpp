#include "audio/audio_decoder.h"
#include "core/audio_logging.h"
#include "core/config_manager.h"
#include "resolver/extractor.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

namespace {

constexpr size_t REQUIRED_AUDIO_SECONDS = 5;
constexpr size_t REQUIRED_PCM_SAMPLES = static_cast<size_t>(audio::SAMPLE_RATE)
                                        * static_cast<size_t>(audio::CHANNELS)
                                        * REQUIRED_AUDIO_SECONDS;
constexpr size_t MAX_SEARCH_CANDIDATES = 10;

static_assert(audio::SAMPLE_RATE == 48000);
static_assert(audio::CHANNELS == 2);

[[nodiscard]] std::string joinQuery(int argc, char* argv[], int startIndex)
{
  std::string query;
  for (int index = startIndex; index < argc; ++index)
  {
    if (!query.empty())
    {
      query.push_back(' ');
    }
    query.append(argv[index]);
  }
  return query;
}

[[nodiscard]] int runSmoke(std::string_view configPath, std::string query)
{
  auto configResult = config::ConfigManager::loadFromFile(configPath);
  if (!configResult)
  {
    std::cerr << "Failed to load config: " << configResult.error() << '\n';
    return 1;
  }
  config::setGlobalConfig(std::move(*configResult));

  audio::logging::setMinLevel(config::getConfig().bot().logLevel);

  auto runtime = validateResolverRuntime();
  if (!runtime)
  {
    std::cerr << "Resolver runtime validation failed: " << runtime.error().message << '\n';
    return 1;
  }

  const ExtractorCancelPredicate neverCancel = [] { return false; };
  auto candidates = searchCandidateUrls(query, neverCancel, MAX_SEARCH_CANDIDATES);
  if (!candidates)
  {
    std::cerr << "Candidate discovery failed: " << candidates.error().message << '\n';
    return 1;
  }
  if (candidates->empty())
  {
    std::cerr << "Candidate discovery returned no videos\n";
    return 1;
  }

  for (size_t index = 0; index < candidates->size(); ++index)
  {
    std::cout << "Trying candidate " << (index + 1) << '/' << candidates->size() << '\n';
    auto extracted = extractStreamInfo((*candidates)[index], neverCancel);
    if (!extracted)
    {
      std::cerr << "Candidate " << (index + 1)
                << " resolution failed: " << extracted.error().message << '\n';
      continue;
    }

    std::cout << "Resolved title '" << extracted->title << "' with format '"
              << extracted->stream.formatId << "' over protocol '" << extracted->stream.protocol
              << "'\n";

    size_t decodedSamples = 0;
    FFmpegAudioDecoder decoder;
    auto decoded = decoder.decode(
      extracted->stream, std::stop_token{}, [&](std::span<const std::int16_t> samples) {
        const size_t remaining = REQUIRED_PCM_SAMPLES - decodedSamples;
        decodedSamples += std::min(samples.size(), remaining);
        return decodedSamples < REQUIRED_PCM_SAMPLES;
      });

    if (decodedSamples >= REQUIRED_PCM_SAMPLES)
    {
      const double decodedSeconds = static_cast<double>(decodedSamples)
                                    / static_cast<double>(audio::SAMPLE_RATE * audio::CHANNELS);
      std::cout << "Smoke succeeded for '" << extracted->title << "': decoded " << decodedSeconds
                << " seconds of stereo 48 kHz PCM\n";
      return 0;
    }

    if (!decoded)
    {
      std::cerr << "Candidate " << (index + 1) << " decode failed: " << decoded.error() << '\n';
    }
    else
    {
      const double decodedSeconds = static_cast<double>(decodedSamples)
                                    / static_cast<double>(audio::SAMPLE_RATE * audio::CHANNELS);
      std::cerr << "Candidate " << (index + 1) << " ended after " << decodedSeconds
                << " seconds, before the 5-second threshold\n";
    }
  }

  std::cerr << "Live smoke failed: no candidate produced 5 seconds of stereo 48 kHz PCM\n";
  return 1;
}

}  // namespace

int main(int argc, char* argv[])
{
  if (argc < 3)
  {
    std::cerr << "Usage: resolver_ffmpeg_smoke <config-path> <YouTube URL or search query>\n";
    return 2;
  }

  try
  {
    return runSmoke(argv[1], joinQuery(argc, argv, 2));
  }
  catch (const std::exception& error)
  {
    std::cerr << "Live smoke failed unexpectedly: " << error.what() << '\n';
    return 1;
  }
}
