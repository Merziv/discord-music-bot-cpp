#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>

class PlayRequestWorker
{
public:
  using Task = std::function<void(const std::stop_token&, uint64_t)>;
  using ErrorHandler = std::function<void(std::exception_ptr)>;

  explicit PlayRequestWorker(size_t capacity = 64, ErrorHandler errorHandler = {});
  ~PlayRequestWorker();

  PlayRequestWorker(const PlayRequestWorker&) = delete;
  PlayRequestWorker& operator=(const PlayRequestWorker&) = delete;

  [[nodiscard]] bool submit(Task task);
  [[nodiscard]] bool commit(uint64_t generation, std::function<void()> action);
  void cancelPending();
  void shutdown();

  [[nodiscard]] bool
    isCancelled(const std::stop_token& stopToken, uint64_t generation) const noexcept;

private:
  struct PendingTask
  {
    uint64_t generation;
    Task task;
  };

  void run(const std::stop_token& stopToken);

  const size_t _capacity;
  ErrorHandler _errorHandler;
  mutable std::mutex _mutex;
  std::condition_variable_any _cv;
  std::deque<PendingTask> _tasks;
  std::atomic<uint64_t> _generation{0};
  bool _stopped{false};
  std::jthread _thread;
};