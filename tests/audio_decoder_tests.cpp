#include "audio/audio_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <numbers>
#include <poll.h>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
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

class UniqueFd
{
  int _fd{-1};

public:
  explicit UniqueFd(int fd = -1) noexcept : _fd(fd)
  {}

  ~UniqueFd()
  {
    if (_fd >= 0)
    {
      ::close(_fd);
    }
  }

  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;

  UniqueFd(UniqueFd&& other) noexcept : _fd(std::exchange(other._fd, -1))
  {}

  UniqueFd& operator=(UniqueFd&& other) noexcept
  {
    if (this != &other)
    {
      if (_fd >= 0)
      {
        ::close(_fd);
      }
      _fd = std::exchange(other._fd, -1);
    }
    return *this;
  }

  [[nodiscard]] int get() const noexcept
  {
    return _fd;
  }
};

[[noreturn]] void throwSystemError(std::string_view operation)
{
  throw std::system_error(errno, std::generic_category(), std::string(operation));
}

void appendLittleEndian16(std::vector<std::uint8_t>& bytes, std::uint16_t value)
{
  bytes.push_back(static_cast<std::uint8_t>(value & 0xffU));
  bytes.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
}

void appendLittleEndian32(std::vector<std::uint8_t>& bytes, std::uint32_t value)
{
  bytes.push_back(static_cast<std::uint8_t>(value & 0xffU));
  bytes.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
  bytes.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xffU));
  bytes.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xffU));
}

void appendText(std::vector<std::uint8_t>& bytes, std::string_view text)
{
  bytes.insert(bytes.end(), text.begin(), text.end());
}

[[nodiscard]] std::vector<std::uint8_t> makeTinyWav()
{
  constexpr std::uint32_t SAMPLE_RATE = 8000;
  constexpr std::uint16_t CHANNELS = 1;
  constexpr std::uint16_t BITS_PER_SAMPLE = 16;
  constexpr std::uint32_t SAMPLE_COUNT = 1600;
  constexpr std::uint32_t DATA_SIZE = SAMPLE_COUNT * CHANNELS * (BITS_PER_SAMPLE / 8U);

  std::vector<std::uint8_t> wav;
  wav.reserve(44U + DATA_SIZE);
  appendText(wav, "RIFF");
  appendLittleEndian32(wav, 36U + DATA_SIZE);
  appendText(wav, "WAVEfmt ");
  appendLittleEndian32(wav, 16U);
  appendLittleEndian16(wav, 1U);
  appendLittleEndian16(wav, CHANNELS);
  appendLittleEndian32(wav, SAMPLE_RATE);
  appendLittleEndian32(wav, SAMPLE_RATE * CHANNELS * (BITS_PER_SAMPLE / 8U));
  appendLittleEndian16(wav, CHANNELS * (BITS_PER_SAMPLE / 8U));
  appendLittleEndian16(wav, BITS_PER_SAMPLE);
  appendText(wav, "data");
  appendLittleEndian32(wav, DATA_SIZE);

  for (std::uint32_t i = 0; i < SAMPLE_COUNT; ++i)
  {
    const auto sample =
      static_cast<std::int16_t>(static_cast<std::int32_t>(i % 200U) * 100 - 10000);
    appendLittleEndian16(wav, static_cast<std::uint16_t>(sample));
  }
  return wav;
}

[[nodiscard]] std::string receiveHttpRequest(int clientFd)
{
  constexpr size_t MAX_REQUEST_SIZE = 128 * 1024;
  std::string request;
  request.reserve(4096);
  while (request.find("\r\n\r\n") == std::string::npos)
  {
    char buffer[4096];
    const ssize_t received = ::recv(clientFd, buffer, sizeof(buffer), 0);
    if (received == 0)
    {
      break;
    }
    if (received < 0)
    {
      if (errno == EINTR)
      {
        continue;
      }
      throwSystemError("recv");
    }
    request.append(buffer, static_cast<size_t>(received));
    if (request.size() > MAX_REQUEST_SIZE)
    {
      throw std::runtime_error("HTTP request exceeded test fixture limit");
    }
  }
  return request;
}

void sendAll(int clientFd, std::span<const std::uint8_t> bytes)
{
  size_t offset = 0;
  while (offset < bytes.size())
  {
    const ssize_t sent = ::send(
      clientFd,
      bytes.data() + static_cast<std::ptrdiff_t>(offset),
      bytes.size() - offset,
      MSG_NOSIGNAL);
    if (sent < 0)
    {
      if (errno == EINTR)
      {
        continue;
      }
      throwSystemError("send");
    }
    if (sent == 0)
    {
      throw std::runtime_error("send returned zero bytes");
    }
    offset += static_cast<size_t>(sent);
  }
}

void sendAll(int clientFd, std::string_view text)
{
  sendAll(clientFd, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

[[nodiscard]] constexpr char asciiLower(char character) noexcept
{
  return character >= 'A' && character <= 'Z' ? static_cast<char>(character + ('a' - 'A'))
                                              : character;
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

[[nodiscard]] std::string_view trimHttpWhitespace(std::string_view value) noexcept
{
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
  {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
  {
    value.remove_suffix(1);
  }
  return value;
}

[[nodiscard]] bool containsHeader(
  std::string_view request, std::string_view expectedName, std::string_view expectedValue)
{
  size_t lineStart = request.find("\r\n");
  if (lineStart == std::string_view::npos)
  {
    return false;
  }
  lineStart += 2;

  while (lineStart < request.size())
  {
    const size_t lineEnd = request.find("\r\n", lineStart);
    if (lineEnd == std::string_view::npos || lineEnd == lineStart)
    {
      return false;
    }

    const std::string_view line = request.substr(lineStart, lineEnd - lineStart);
    const size_t delimiter = line.find(':');
    if (
      delimiter != std::string_view::npos
      && asciiCaseInsensitiveEquals(line.substr(0, delimiter), expectedName)
      && trimHttpWhitespace(line.substr(delimiter + 1)) == expectedValue)
    {
      return true;
    }
    lineStart = lineEnd + 2;
  }
  return false;
}

[[nodiscard]] bool containsExpectedHeaders(std::string_view request)
{
  return containsHeader(request, "User-Agent", "PipelineTest/1.0")
         && containsHeader(request, "Referer", "https://example.test/watch")
         && containsHeader(request, "X-Media-Test", "propagated");
}

struct BoundListener
{
  UniqueFd fd;
  std::uint16_t port{0};
};

[[nodiscard]] BoundListener createLoopbackListener()
{
  UniqueFd listener(::socket(AF_INET, SOCK_STREAM, 0));
  if (listener.get() < 0)
  {
    throwSystemError("socket");
  }

  int reuseAddress = 1;
  if (
    ::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuseAddress, sizeof(reuseAddress)) < 0)
  {
    throwSystemError("setsockopt");
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0)
  {
    throwSystemError("bind");
  }
  if (::listen(listener.get(), 8) < 0)
  {
    throwSystemError("listen");
  }

  socklen_t addressSize = sizeof(address);
  if (::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &addressSize) < 0)
  {
    throwSystemError("getsockname");
  }

  return BoundListener{
    .fd = std::move(listener),
    .port = ntohs(address.sin_port),
  };
}

class LoopbackHttpServer
{
  std::atomic<bool> _stopping{false};
  std::uint16_t _port{0};
  std::jthread _thread;

public:
  template<typename Handler>
  explicit LoopbackHttpServer(Handler handler)
  {
    auto bound = createLoopbackListener();
    _port = bound.port;
    _thread = std::jthread(
      [listener = std::move(bound.fd), this, handler = std::move(handler)]() mutable {
        while (!_stopping.load(std::memory_order_acquire))
        {
          pollfd descriptor{
            .fd = listener.get(),
            .events = POLLIN,
            .revents = 0,
          };
          const int pollResult = ::poll(&descriptor, 1, 25);
          if (pollResult < 0)
          {
            if (errno == EINTR)
            {
              continue;
            }
            break;
          }
          if (pollResult == 0)
          {
            continue;
          }

          try
          {
            UniqueFd client(::accept(listener.get(), nullptr, nullptr));
            if (client.get() < 0)
            {
              if (errno == EINTR)
              {
                continue;
              }
              break;
            }

            const std::string request = receiveHttpRequest(client.get());
            handler(client.get(), request, _port, _stopping);
          }
          catch (...)
          {
          }
        }
      });
  }

  ~LoopbackHttpServer()
  {
    stop();
  }

  LoopbackHttpServer(const LoopbackHttpServer&) = delete;
  LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

  void stop()
  {
    _stopping.store(true, std::memory_order_release);
    if (_thread.joinable())
    {
      _thread.join();
    }
  }

  [[nodiscard]] std::uint16_t port() const noexcept
  {
    return _port;
  }

  [[nodiscard]] std::string urlFor(std::string_view path) const
  {
    return std::format("http://127.0.0.1:{}{}", _port, path);
  }
};

struct TestServer
{
  std::string url;
  std::future<std::string> requests;
  std::jthread thread;
};

[[nodiscard]] TestServer startTestServer()
{
  auto bound = createLoopbackListener();
  std::promise<std::string> requestPromise;
  auto requestFuture = requestPromise.get_future();
  const std::uint16_t port = bound.port;
  std::jthread serverThread(
    [listener = std::move(bound.fd), promise = std::move(requestPromise)]() mutable {
      try
      {
        const auto wav = makeTinyWav();
        std::string allRequests;
        bool servedRequest = false;

        for (int requestNumber = 0; requestNumber < 4; ++requestNumber)
        {
          pollfd descriptor{
            .fd = listener.get(),
            .events = POLLIN,
            .revents = 0,
          };
          int pollResult = 0;
          do
          {
            pollResult = ::poll(&descriptor, 1, servedRequest ? 250 : 3000);
          } while (pollResult < 0 && errno == EINTR);

          if (pollResult < 0)
          {
            throwSystemError("poll");
          }
          if (pollResult == 0)
          {
            if (!servedRequest)
            {
              throw std::runtime_error("Decoder did not connect to loopback HTTP fixture");
            }
            break;
          }

          UniqueFd client(::accept(listener.get(), nullptr, nullptr));
          if (client.get() < 0)
          {
            throwSystemError("accept");
          }

          const std::string request = receiveHttpRequest(client.get());
          if (!allRequests.empty())
          {
            allRequests.append("\n--- next request ---\n");
          }
          allRequests.append(request);
          servedRequest = true;

          if (!containsExpectedHeaders(request))
          {
            sendAll(
              client.get(),
              "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            break;
          }

          const std::string responseHeaders = std::format(
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: audio/wav\r\n"
            "Content-Length: {}\r\n"
            "Accept-Ranges: bytes\r\n"
            "Connection: close\r\n\r\n",
            wav.size());
          sendAll(client.get(), responseHeaders);
          sendAll(client.get(), wav);
        }

        promise.set_value(std::move(allRequests));
      }
      catch (...)
      {
        promise.set_exception(std::current_exception());
      }
    });

  return TestServer{
    .url = std::format("http://127.0.0.1:{}/audio.wav", port),
    .requests = std::move(requestFuture),
    .thread = std::move(serverThread),
  };
}

void requireRejectedHeader(MediaStreamInput stream, std::string_view errorFragment)
{
  FFmpegAudioDecoder decoder;
  const auto decoded =
    decoder.decode(stream, std::stop_token{}, [](std::span<const std::int16_t>) { return true; });
  REQUIRE(!decoded);
  REQUIRE(decoded.error().find(errorFragment) != std::string::npos);
}

void testRejectsMalformedHeadersBeforeNetwork()
{
  const std::string unreachableUrl = "http://127.0.0.1:1/not-used";

  requireRejectedHeader(
    MediaStreamInput{
      .url = unreachableUrl,
      .httpHeaders = {{.name = "Bad Header", .value = "value"}},
      .formatId = {},
      .protocol = {},
    },
    "invalid HTTP header name");

  requireRejectedHeader(
    MediaStreamInput{
      .url = unreachableUrl,
      .httpHeaders = {{.name = "X-Test", .value = "ok\r\nInjected: true"}},
      .formatId = {},
      .protocol = {},
    },
    "forbidden control character");

  requireRejectedHeader(
    MediaStreamInput{
      .url = unreachableUrl,
      .httpHeaders = {{
        .name = "X-Test",
        .value = std::string("ok\0hidden", 9),
      }},
      .formatId = {},
      .protocol = {},
    },
    "forbidden control character");

  requireRejectedHeader(
    MediaStreamInput{
      .url = unreachableUrl,
      .httpHeaders = {{.name = "X-Test", .value = std::string("ok\x01hidden", 9)}},
      .formatId = {},
      .protocol = {},
    },
    "forbidden control character");
}

void testRejectsDuplicateDedicatedHeadersBeforeNetwork()
{
  requireRejectedHeader(
    MediaStreamInput{
      .url = "http://127.0.0.1:1/not-used",
      .httpHeaders =
        {
          {.name = "User-Agent", .value = "one"},
          {.name = "user-agent", .value = "two"},
        },
      .formatId = {},
      .protocol = {},
    },
    "duplicate User-Agent");

  requireRejectedHeader(
    MediaStreamInput{
      .url = "http://127.0.0.1:1/not-used",
      .httpHeaders =
        {
          {.name = "Referer", .value = "https://one.test/"},
          {.name = "REFERER", .value = "https://two.test/"},
        },
      .formatId = {},
      .protocol = {},
    },
    "duplicate Referer");
}

void testRejectsOversizedHeadersBeforeNetwork()
{
  requireRejectedHeader(
    MediaStreamInput{
      .url = "http://127.0.0.1:1/not-used",
      .httpHeaders = {{.name = "X-Large", .value = std::string(64 * 1024, 'x')}},
      .formatId = {},
      .protocol = {},
    },
    "64 KiB limit");

  requireRejectedHeader(
    MediaStreamInput{
      .url = "http://127.0.0.1:1/not-used",
      .httpHeaders =
        {
          {.name = "X-First", .value = std::string(32760, 'x')},
          {.name = "X-Second", .value = std::string(32760, 'y')},
        },
      .formatId = {},
      .protocol = {},
    },
    "64 KiB limit");
}

void testPropagatesHeadersAndDecodesPcm()
{
  auto server = startTestServer();
  MediaStreamInput stream{
    .url = server.url,
    .httpHeaders =
      {
        {.name = "User-Agent", .value = "PipelineTest/1.0"},
        {.name = "Referer", .value = "https://example.test/watch"},
        {.name = "X-Media-Test", .value = "propagated"},
      },
    .formatId = "test-wav",
    .protocol = "http",
  };

  size_t decodedSamples = 0;
  FFmpegAudioDecoder decoder;
  const auto decoded =
    decoder.decode(stream, std::stop_token{}, [&](std::span<const std::int16_t> samples) {
      decodedSamples += samples.size();
      return true;
    });

  server.thread.join();
  const std::string requests = server.requests.get();
  if (!decoded)
  {
    std::cerr << "Decoder unexpectedly failed: " << decoded.error() << '\n';
  }
  REQUIRE(decoded.has_value());
  REQUIRE(decodedSamples > 0);
  REQUIRE(containsExpectedHeaders(requests));
}

struct CodecCtxDeleter
{
  void operator()(AVCodecContext* ctx) const
  {
    if (ctx != nullptr)
    {
      avcodec_free_context(&ctx);
    }
  }
};

struct OutputFormatDeleter
{
  void operator()(AVFormatContext* ctx) const
  {
    if (ctx != nullptr)
    {
      if (ctx->pb != nullptr)
      {
        uint8_t* dummy = nullptr;
        avio_close_dyn_buf(ctx->pb, &dummy);
        av_free(dummy);
        ctx->pb = nullptr;
      }
      avformat_free_context(ctx);
    }
  }
};

struct TestFrameDeleter
{
  void operator()(AVFrame* frame) const
  {
    if (frame != nullptr)
    {
      av_frame_free(&frame);
    }
  }
};

struct TestPacketDeleter
{
  void operator()(AVPacket* packet) const
  {
    if (packet != nullptr)
    {
      av_packet_free(&packet);
    }
  }
};

class TempFileGuard
{
  std::filesystem::path _path;

public:
  explicit TempFileGuard(std::filesystem::path path) : _path(std::move(path))
  {}

  ~TempFileGuard()
  {
    std::error_code ec;
    std::filesystem::remove(_path, ec);
  }

  TempFileGuard(const TempFileGuard&) = delete;
  TempFileGuard& operator=(const TempFileGuard&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept
  {
    return _path;
  }
};

[[nodiscard]] std::string_view extractRequestPath(std::string_view request) noexcept
{
  const size_t firstSpace = request.find(' ');
  if (firstSpace == std::string_view::npos)
  {
    return {};
  }
  const size_t pathStart = firstSpace + 1;
  const size_t secondSpace = request.find(' ', pathStart);
  if (secondSpace == std::string_view::npos)
  {
    return {};
  }
  return request.substr(pathStart, secondSpace - pathStart);
}

void sendHttpResponse(
  int clientFd,
  std::string_view statusLine,
  std::string_view contentType,
  std::span<const std::uint8_t> body)
{
  const std::string headers = std::format(
    "{}\r\n"
    "Content-Type: {}\r\n"
    "Content-Length: {}\r\n"
    "Connection: close\r\n\r\n",
    statusLine,
    contentType,
    body.size());
  try
  {
    sendAll(clientFd, headers);
    if (!body.empty())
    {
      sendAll(clientFd, body);
    }
  }
  catch (const std::system_error&)
  {
    // Client closed early (for example, callback stopped or aborted on error).
  }
}

void sendHttpResponse(
  int clientFd, std::string_view statusLine, std::string_view contentType, std::string_view body)
{
  sendHttpResponse(
    clientFd,
    statusLine,
    contentType,
    std::span(reinterpret_cast<const std::uint8_t*>(body.data()), body.size()));
}

[[nodiscard]] std::vector<std::uint8_t> makeAdtsAacSegment(
  int sampleRate, int channels, int frameCount, float leftFreqHz, float rightFreqHz)
{
  const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_AAC);
  REQUIRE(encoder != nullptr);

  AVFormatContext* fmtRaw = nullptr;
  REQUIRE(avformat_alloc_output_context2(&fmtRaw, nullptr, "adts", nullptr) >= 0);
  std::unique_ptr<AVFormatContext, OutputFormatDeleter> fmtCtx(fmtRaw);

  std::unique_ptr<AVCodecContext, CodecCtxDeleter> encCtx(avcodec_alloc_context3(encoder));
  REQUIRE(encCtx != nullptr);
  encCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
  encCtx->sample_rate = sampleRate;
  av_channel_layout_default(&encCtx->ch_layout, channels);
  encCtx->bit_rate = channels == 1 ? 64000 : 128000;
  encCtx->time_base = AVRational{1, sampleRate};
  if ((fmtCtx->oformat->flags & AVFMT_GLOBALHEADER) != 0)
  {
    encCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  }

  REQUIRE(avcodec_open2(encCtx.get(), encoder, nullptr) >= 0);
  REQUIRE(encCtx->frame_size > 0);

  AVStream* stream = avformat_new_stream(fmtCtx.get(), nullptr);
  REQUIRE(stream != nullptr);
  REQUIRE(avcodec_parameters_from_context(stream->codecpar, encCtx.get()) >= 0);
  stream->time_base = encCtx->time_base;

  REQUIRE(avio_open_dyn_buf(&fmtCtx->pb) >= 0);
  REQUIRE(avformat_write_header(fmtCtx.get(), nullptr) >= 0);

  std::unique_ptr<AVFrame, TestFrameDeleter> frame(av_frame_alloc());
  std::unique_ptr<AVPacket, TestPacketDeleter> packet(av_packet_alloc());
  REQUIRE(frame != nullptr);
  REQUIRE(packet != nullptr);

  auto drainEncoded = [&]() {
    while (true)
    {
      const int rc = avcodec_receive_packet(encCtx.get(), packet.get());
      if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
      {
        break;
      }
      REQUIRE(rc >= 0);
      av_packet_rescale_ts(packet.get(), encCtx->time_base, stream->time_base);
      packet->stream_index = stream->index;
      REQUIRE(av_interleaved_write_frame(fmtCtx.get(), packet.get()) >= 0);
      av_packet_unref(packet.get());
    }
  };

  int64_t nextPts = 0;
  for (int frameIndex = 0; frameIndex < frameCount; ++frameIndex)
  {
    av_frame_unref(frame.get());
    frame->nb_samples = encCtx->frame_size;
    frame->format = encCtx->sample_fmt;
    frame->sample_rate = encCtx->sample_rate;
    REQUIRE(av_channel_layout_copy(&frame->ch_layout, &encCtx->ch_layout) >= 0);
    REQUIRE(av_frame_get_buffer(frame.get(), 0) >= 0);
    REQUIRE(av_frame_make_writable(frame.get()) >= 0);

    for (int ch = 0; ch < channels; ++ch)
    {
      const float freq = (ch == 0) ? leftFreqHz : rightFreqHz;
      auto* samples = reinterpret_cast<float*>(frame->data[ch]);
      for (int i = 0; i < frame->nb_samples; ++i)
      {
        if (freq <= 0.0F)
        {
          samples[i] = 0.0F;
        }
        else
        {
          const double t = static_cast<double>(nextPts + i) / static_cast<double>(sampleRate);
          samples[i] = static_cast<float>(0.4 * std::sin(2.0 * std::numbers::pi * freq * t));
        }
      }
    }

    frame->pts = nextPts;
    nextPts += frame->nb_samples;
    REQUIRE(avcodec_send_frame(encCtx.get(), frame.get()) >= 0);
    drainEncoded();
  }

  REQUIRE(avcodec_send_frame(encCtx.get(), nullptr) >= 0);
  drainEncoded();
  REQUIRE(av_write_trailer(fmtCtx.get()) >= 0);

  uint8_t* rawBytes = nullptr;
  const int byteCount = avio_close_dyn_buf(fmtCtx->pb, &rawBytes);
  fmtCtx->pb = nullptr;
  REQUIRE(byteCount > 0);
  REQUIRE(rawBytes != nullptr);

  std::vector<std::uint8_t> bytes(rawBytes, rawBytes + byteCount);
  av_free(rawBytes);
  return bytes;
}

void testRejectsUnsafeUrlsBeforeNetwork()
{
  std::atomic<int> acceptedConnections{0};
  LoopbackHttpServer server([&](int, std::string_view, std::uint16_t, const std::atomic<bool>&) {
    acceptedConnections.fetch_add(1, std::memory_order_acq_rel);
  });

  FFmpegAudioDecoder decoder;
  auto expectRejected = [&](std::string url, std::string_view expectedErrorFragment) {
    MediaStreamInput stream{
      .url = std::move(url),
      .httpHeaders = {},
      .formatId = {},
      .protocol = {},
    };
    const auto decoded =
      decoder.decode(stream, std::stop_token{}, [](std::span<const std::int16_t>) { return true; });
    REQUIRE(!decoded);
    REQUIRE(decoded.error().find(expectedErrorFragment) != std::string::npos);
  };

  expectRejected("file:///etc/passwd", "scheme");
  expectRejected("/etc/passwd", "scheme");
  expectRejected("concat:a|b", "scheme");
  expectRejected("ftp://127.0.0.1:1/a", "scheme");
  expectRejected(
    std::format("http://127.0.0.1:{}/a\r\nInjected: 1", server.port()), "forbidden");
  expectRejected(
    std::format("http://127.0.0.1:{}/a\x7f", server.port()), "forbidden");

  server.stop();
  REQUIRE(acceptedConnections.load(std::memory_order_acquire) == 0);
}

void testHttp403DoesNotRetryWithSlowProbe()
{
  std::atomic<int> connectionCount{0};
  std::string statusLine = "HTTP/1.1 403 Forbidden";
  std::mutex statusMutex;
  LoopbackHttpServer server(
    [&](int clientFd, std::string_view, std::uint16_t, const std::atomic<bool>&) {
      connectionCount.fetch_add(1, std::memory_order_acq_rel);
      std::string status;
      {
        std::lock_guard lock(statusMutex);
        status = statusLine;
      }
      sendHttpResponse(clientFd, status, "text/plain", "");
    });

  FFmpegAudioDecoder decoder;
  const auto decoded403 = decoder.decode(
    MediaStreamInput{
      .url = server.urlFor("/forbidden.wav"),
      .httpHeaders = {},
      .formatId = "test-403",
      .protocol = "http",
    },
    std::stop_token{},
    [](std::span<const std::int16_t>) { return true; });
  REQUIRE(!decoded403);
  REQUIRE(connectionCount.load(std::memory_order_acquire) == 1);

  connectionCount.store(0, std::memory_order_release);
  {
    std::lock_guard lock(statusMutex);
    statusLine = "HTTP/1.1 404 Not Found";
  }
  const auto decoded404 = decoder.decode(
    MediaStreamInput{
      .url = server.urlFor("/missing.wav"),
      .httpHeaders = {},
      .formatId = "test-404",
      .protocol = "http",
    },
    std::stop_token{},
    [](std::span<const std::int16_t>) { return true; });

  server.stop();
  REQUIRE(!decoded404);
  REQUIRE(connectionCount.load(std::memory_order_acquire) == 1);
}

void testAllowsHttpHlsPlaylistUnderProtocolWhitelist()
{
  const auto aacSegment = makeAdtsAacSegment(48000, 2, 15, 440.0F, 440.0F);
  const auto tempPath =
    std::filesystem::temp_directory_path()
    / std::format("music_bot_hls_whitelist_test_{}.aac", static_cast<long>(::getpid()));
  TempFileGuard tempGuard(tempPath);
  {
    std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out.write(
      reinterpret_cast<const char*>(aacSegment.data()),
      static_cast<std::streamsize>(aacSegment.size()));
    REQUIRE(out.good());
  }

  std::mutex pathMutex;
  std::vector<std::string> requestedPaths;

  LoopbackHttpServer server(
    [&](int clientFd, std::string_view request, std::uint16_t port, const std::atomic<bool>&) {
      const std::string path(extractRequestPath(request));
      {
        std::lock_guard lock(pathMutex);
        requestedPaths.push_back(path);
      }

      if (path == "/playlist.m3u8")
      {
        const std::string playlist = std::format(
          "#EXTM3U\n"
          "#EXT-X-VERSION:3\n"
          "#EXT-X-TARGETDURATION:1\n"
          "#EXTINF:0.32,\n"
          "http://127.0.0.1:{}/segment.aac\n"
          "#EXT-X-ENDLIST\n",
          port);
        sendHttpResponse(clientFd, "HTTP/1.1 200 OK", "application/vnd.apple.mpegurl", playlist);
        return;
      }
      if (path == "/segment.aac")
      {
        sendHttpResponse(clientFd, "HTTP/1.1 200 OK", "audio/aac", aacSegment);
        return;
      }
      if (path == "/evil.m3u8")
      {
        const std::string evilPlaylist =
          "#EXTM3U\n"
          "#EXT-X-VERSION:3\n"
          "#EXT-X-TARGETDURATION:1\n"
          "#EXTINF:0.32,\n"
          "file:///etc/passwd\n"
          "#EXT-X-ENDLIST\n";
        sendHttpResponse(clientFd, "HTTP/1.1 200 OK", "application/vnd.apple.mpegurl", evilPlaylist);
        return;
      }
      if (path == "/evil_aac.m3u8")
      {
        const std::string evilAacPlaylist = std::format(
          "#EXTM3U\n"
          "#EXT-X-VERSION:3\n"
          "#EXT-X-TARGETDURATION:1\n"
          "#EXTINF:0.32,\n"
          "file://{}\n"
          "#EXT-X-ENDLIST\n",
          tempGuard.path().string());
        sendHttpResponse(
          clientFd, "HTTP/1.1 200 OK", "application/vnd.apple.mpegurl", evilAacPlaylist);
        return;
      }
      sendHttpResponse(clientFd, "HTTP/1.1 404 Not Found", "text/plain", "");
    });

  FFmpegAudioDecoder decoder;
  size_t hlsSamples = 0;
  const auto hlsDecoded = decoder.decode(
    MediaStreamInput{
      .url = server.urlFor("/playlist.m3u8"),
      .httpHeaders = {},
      .formatId = "hls-aac",
      .protocol = "m3u8_native",
    },
    std::stop_token{},
    [&](std::span<const std::int16_t> samples) {
      hlsSamples += samples.size();
      return true;
    });
  if (!hlsDecoded)
  {
    std::cerr << "HLS playlist decode failed: " << hlsDecoded.error() << '\n';
  }
  REQUIRE(hlsDecoded.has_value());
  REQUIRE(hlsSamples > 0);

  size_t evilSamples = 0;
  const auto evilDecoded = decoder.decode(
    MediaStreamInput{
      .url = server.urlFor("/evil.m3u8"),
      .httpHeaders = {},
      .formatId = "hls-evil",
      .protocol = "m3u8_native",
    },
    std::stop_token{},
    [&](std::span<const std::int16_t> samples) {
      evilSamples += samples.size();
      return true;
    });
  REQUIRE(!evilDecoded);
  REQUIRE(evilSamples == 0);

  size_t evilAacSamples = 0;
  const auto evilAacDecoded = decoder.decode(
    MediaStreamInput{
      .url = server.urlFor("/evil_aac.m3u8"),
      .httpHeaders = {},
      .formatId = "hls-evil-aac",
      .protocol = "m3u8_native",
    },
    std::stop_token{},
    [&](std::span<const std::int16_t> samples) {
      evilAacSamples += samples.size();
      return true;
    });
  REQUIRE(!evilAacDecoded);
  REQUIRE(evilAacSamples == 0);

  server.stop();
  std::lock_guard lock(pathMutex);
  bool sawPlaylist = false;
  bool sawSegment = false;
  for (const auto& path : requestedPaths)
  {
    sawPlaylist = sawPlaylist || (path == "/playlist.m3u8");
    sawSegment = sawSegment || (path == "/segment.aac");
  }
  REQUIRE(sawPlaylist);
  REQUIRE(sawSegment);
}

void testStopsPromptlyOnStopTokenAndEarlyCallback()
{
  using namespace std::chrono_literals;

  std::atomic<bool> stalledClientConnected{false};
  std::atomic<bool> releaseStalledClient{false};
  LoopbackHttpServer stallServer(
    [&](int clientFd, std::string_view, std::uint16_t, const std::atomic<bool>& stopping) {
      stalledClientConnected.store(true, std::memory_order_release);
      try
      {
        sendAll(
          clientFd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: audio/wav\r\n"
          "Content-Length: 65536\r\n"
          "Connection: close\r\n\r\n");
      }
      catch (const std::system_error&)
      {
        return;
      }
      while (!stopping.load(std::memory_order_acquire)
             && !releaseStalledClient.load(std::memory_order_acquire))
      {
        std::this_thread::sleep_for(5ms);
      }
    });

  FFmpegAudioDecoder decoder;
  std::stop_source stopSource;
  std::jthread stopper([&] {
    while (!stalledClientConnected.load(std::memory_order_acquire))
    {
      std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(50ms);
    stopSource.request_stop();
  });

  const auto startedAt = std::chrono::steady_clock::now();
  const auto stoppedResult = decoder.decode(
    MediaStreamInput{
      .url = stallServer.urlFor("/stalled.wav"),
      .httpHeaders = {},
      .formatId = "stalled",
      .protocol = "http",
    },
    stopSource.get_token(),
    [](std::span<const std::int16_t>) { return true; });
  const auto elapsed = std::chrono::steady_clock::now() - startedAt;

  stopper.join();
  releaseStalledClient.store(true, std::memory_order_release);
  stallServer.stop();
  REQUIRE(stoppedResult.has_value());
  REQUIRE(elapsed < 1s);

  const auto wav = makeTinyWav();
  LoopbackHttpServer wavServer(
    [&](int clientFd, std::string_view, std::uint16_t, const std::atomic<bool>&) {
      sendHttpResponse(clientFd, "HTTP/1.1 200 OK", "audio/wav", wav);
    });

  size_t callbackCalls = 0;
  const auto earlyResult = decoder.decode(
    MediaStreamInput{
      .url = wavServer.urlFor("/audio.wav"),
      .httpHeaders = {},
      .formatId = "wav",
      .protocol = "http",
    },
    std::stop_token{},
    [&](std::span<const std::int16_t> samples) {
      REQUIRE(!samples.empty());
      ++callbackCalls;
      return false;
    });
  wavServer.stop();
  REQUIRE(earlyResult.has_value());
  REQUIRE(callbackCalls == 1);
}

void testReconfiguresResamplerOnMidStreamFormatChange()
{
  const auto monoSegment = makeAdtsAacSegment(44100, 1, 25, 440.0F, 440.0F);
  const auto stereoSegment = makeAdtsAacSegment(48000, 2, 25, 0.0F, 660.0F);
  std::vector<std::uint8_t> combinedAdts;
  combinedAdts.reserve(monoSegment.size() + stereoSegment.size());
  combinedAdts.insert(combinedAdts.end(), monoSegment.begin(), monoSegment.end());
  combinedAdts.insert(combinedAdts.end(), stereoSegment.begin(), stereoSegment.end());

  LoopbackHttpServer server(
    [&](int clientFd, std::string_view, std::uint16_t, const std::atomic<bool>&) {
      sendHttpResponse(clientFd, "HTTP/1.1 200 OK", "audio/aac", combinedAdts);
    });

  std::vector<std::int16_t> pcm;
  FFmpegAudioDecoder decoder;
  const auto decoded = decoder.decode(
    MediaStreamInput{
      .url = server.urlFor("/mixed.aac"),
      .httpHeaders = {},
      .formatId = "aac-mixed",
      .protocol = "http",
    },
    std::stop_token{},
    [&](std::span<const std::int16_t> samples) {
      pcm.insert(pcm.end(), samples.begin(), samples.end());
      return true;
    });

  server.stop();
  if (!decoded)
  {
    std::cerr << "Mid-stream format change decode failed: " << decoded.error() << '\n';
  }
  REQUIRE(decoded.has_value());
  REQUIRE(pcm.size() % 2 == 0);

  const size_t totalFrames = pcm.size() / 2;
  REQUIRE(totalFrames > 35000);

  int monoMaxLeft = 0;
  int monoMaxDiff = 0;
  for (size_t frameIdx = 3000; frameIdx < 15000; ++frameIdx)
  {
    const int left = pcm[frameIdx * 2];
    const int right = pcm[frameIdx * 2 + 1];
    monoMaxLeft = std::max(monoMaxLeft, std::abs(left));
    monoMaxDiff = std::max(monoMaxDiff, std::abs(left - right));
  }
  REQUIRE(monoMaxLeft > 3000);
  REQUIRE(monoMaxDiff < 100);

  int stereoMaxRight = 0;
  int stereoMaxDiff = 0;
  for (size_t frameIdx = 32000; frameIdx < std::min<size_t>(totalFrames, 44000); ++frameIdx)
  {
    const int left = pcm[frameIdx * 2];
    const int right = pcm[frameIdx * 2 + 1];
    stereoMaxRight = std::max(stereoMaxRight, std::abs(right));
    stereoMaxDiff = std::max(stereoMaxDiff, std::abs(right - left));
  }
  REQUIRE(stereoMaxRight > 3000);
  REQUIRE(stereoMaxDiff > 3000);
}

void testSkipsCorruptPacketsUntilTooManyInARow()
{
  constexpr size_t ADTS_HEADER_SIZE = 7;
  const auto adts = makeAdtsAacSegment(48000, 2, 100, 440.0F, 660.0F);
  std::vector<size_t> frameOffsets;
  for (size_t offset = 0; offset + ADTS_HEADER_SIZE <= adts.size();)
  {
    frameOffsets.push_back(offset);
    const size_t frameLength = (static_cast<size_t>(adts[offset + 3] & 0x03U) << 11U)
                               | (static_cast<size_t>(adts[offset + 4]) << 3U)
                               | (static_cast<size_t>(adts[offset + 5]) >> 5U);
    REQUIRE(frameLength > ADTS_HEADER_SIZE);
    offset += frameLength;
  }
  frameOffsets.push_back(adts.size());
  REQUIRE(frameOffsets.size() > 90);

  auto decodeWithCorruptFrames = [&](size_t firstFrame, size_t frameCount, size_t& decodedFrames) {
    auto corrupted = adts;
    for (size_t index = firstFrame; index < firstFrame + frameCount; ++index)
    {
      // 0x60 starts an LFE element, which a stereo layout never allocates: invalid data.
      std::fill(
        corrupted.begin() + static_cast<std::ptrdiff_t>(frameOffsets[index] + ADTS_HEADER_SIZE),
        corrupted.begin() + static_cast<std::ptrdiff_t>(frameOffsets[index + 1]),
        std::uint8_t{0x60});
    }
    LoopbackHttpServer server(
      [&](int clientFd, std::string_view, std::uint16_t, const std::atomic<bool>&) {
        sendHttpResponse(clientFd, "HTTP/1.1 200 OK", "audio/aac", corrupted);
      });

    decodedFrames = 0;
    FFmpegAudioDecoder decoder;
    auto decoded = decoder.decode(
      MediaStreamInput{
        .url = server.urlFor("/corrupt.aac"),
        .httpHeaders = {},
        .formatId = "aac-corrupt",
        .protocol = "http",
      },
      std::stop_token{},
      [&](std::span<const std::int16_t> samples) {
        decodedFrames += samples.size() / 2;
        return true;
      });
    server.stop();
    return decoded;
  };

  size_t decodedFrames = 0;
  const auto oneCorrupt = decodeWithCorruptFrames(50, 1, decodedFrames);
  if (!oneCorrupt)
  {
    std::cerr << "Decode with one corrupt packet failed: " << oneCorrupt.error() << '\n';
  }
  REQUIRE(oneCorrupt.has_value());
  REQUIRE(decodedFrames >= 95 * 1024);

  const auto manyCorrupt = decodeWithCorruptFrames(20, 60, decodedFrames);
  REQUIRE(!manyCorrupt);
  REQUIRE(manyCorrupt.error().find("Invalid data") != std::string::npos);
}

}  // namespace

int main()
{
  testRejectsMalformedHeadersBeforeNetwork();
  testRejectsDuplicateDedicatedHeadersBeforeNetwork();
  testRejectsOversizedHeadersBeforeNetwork();
  testPropagatesHeadersAndDecodesPcm();
  testRejectsUnsafeUrlsBeforeNetwork();
  testHttp403DoesNotRetryWithSlowProbe();
  testAllowsHttpHlsPlaylistUnderProtocolWhitelist();
  testStopsPromptlyOnStopTokenAndEarlyCallback();
  testReconfiguresResamplerOnMidStreamFormatChange();
  testSkipsCorruptPacketsUntilTooManyInARow();
  return 0;
}
