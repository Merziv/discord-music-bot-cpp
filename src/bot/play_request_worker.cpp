#include "bot/play_request_worker.h"

#include <utility>

PlayRequestWorker::PlayRequestWorker(size_t capacity, ErrorHandler errorHandler)
  : _capacity(capacity)
  , _errorHandler(std::move(errorHandler))
  , _thread([this](const std::stop_token& stopToken) { run(stopToken); })
{}

PlayRequestWorker::~PlayRequestWorker()
{
  shutdown();
}

bool PlayRequestWorker::submit(Task task)
{
  if (!task)
  {
    return false;
  }

  {
    std::lock_guard lock(_mutex);
    if (_stopped || _tasks.size() >= _capacity)
    {
      return false;
    }
    _tasks.push_back(
      PendingTask{
        .generation = _generation.load(std::memory_order_acquire),
        .task = std::move(task),
      });
  }
  _cv.notify_one();
  return true;
}

bool PlayRequestWorker::commit(uint64_t generation, std::function<void()> action)
{
  std::lock_guard lock(_mutex);
  if (_stopped || _generation.load(std::memory_order_acquire) != generation)
  {
    return false;
  }
  action();
  return true;
}

void PlayRequestWorker::cancelPending()
{
  {
    std::lock_guard lock(_mutex);
    _generation.fetch_add(1, std::memory_order_acq_rel);
    _tasks.clear();
  }
  _cv.notify_all();
}

void PlayRequestWorker::shutdown()
{
  {
    std::lock_guard lock(_mutex);
    if (_stopped)
    {
      return;
    }
    _stopped = true;
    _tasks.clear();
    _generation.fetch_add(1, std::memory_order_acq_rel);
  }

  _thread.request_stop();
  _cv.notify_all();
  if (_thread.joinable())
  {
    _thread.join();
  }
}

bool PlayRequestWorker::isCancelled(
  const std::stop_token& stopToken, uint64_t generation) const noexcept
{
  return stopToken.stop_requested() || _generation.load(std::memory_order_acquire) != generation;
}

void PlayRequestWorker::run(const std::stop_token& stopToken)
{
  while (!stopToken.stop_requested())
  {
    PendingTask pending{};
    {
      std::unique_lock lock(_mutex);
      if (!_cv.wait(lock, stopToken, [this] { return _stopped || !_tasks.empty(); }))
      {
        return;
      }
      if (_stopped)
      {
        return;
      }

      pending = std::move(_tasks.front());
      _tasks.pop_front();
    }

    if (!isCancelled(stopToken, pending.generation))
    {
      try
      {
        pending.task(stopToken, pending.generation);
      }
      catch (...)
      {
        if (_errorHandler)
        {
          try
          {
            _errorHandler(std::current_exception());
          }
          catch (...)
          {}
        }
      }
    }
  }
}