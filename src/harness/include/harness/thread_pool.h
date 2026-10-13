#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace Harness {

class ThreadPool {
 public:
  explicit ThreadPool(std::size_t size);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  template <typename F>
  auto submit(F&& job) -> std::future<std::invoke_result_t<F>>;

  void wait_idle();
  // False if still busy at the deadline.
  bool wait_idle_for(std::chrono::milliseconds timeout);

 private:
  void worker();

  std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable idle_cv_;
  std::queue<std::function<void()>> jobs_;
  std::vector<std::jthread> threads_;
  std::size_t busy_ = 0;
  bool stop_ = false;
};

template <typename F>
auto ThreadPool::submit(F&& job) -> std::future<std::invoke_result_t<F>> {
  using Result = std::invoke_result_t<F>;
  auto task = std::make_shared<std::packaged_task<Result()>>(std::forward<F>(job));
  auto result = task->get_future();
  {
    std::lock_guard lock(mutex_);
    jobs_.emplace([task] { (*task)(); });
  }
  cv_.notify_one();
  return result;
}

}  // namespace Harness
