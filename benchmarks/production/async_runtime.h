#pragma once

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <queue>
#include <thread>
#include <utility>
#include <vector>

#include "benchmarks/production/allocation.h"

namespace vela::benchmarks::production {

// 独立的单线程执行器：此文件不引用 Vela Future、Isolate 或调度器。
template <bool Counted>
class Scheduler final {
 public:
  using Clock = std::chrono::steady_clock;
  using Handle = std::coroutine_handle<>;
  void Post(Handle handle) { ready_.push_back(handle); }
  struct Yield final {
    Scheduler* scheduler = nullptr;
    [[nodiscard]] bool await_ready() const noexcept { return false; }
    void await_suspend(Handle handle) const { scheduler->Post(handle); }
    void await_resume() const noexcept {}
  };
  struct Delay final {
    Scheduler* scheduler = nullptr;
    Clock::duration duration{};
    std::shared_ptr<std::atomic_bool> cancellation;
    [[nodiscard]] bool await_ready() const noexcept { return false; }
    void await_suspend(Handle handle) const {
      scheduler->timers_.push({
          .deadline = Clock::now() + duration,
          .sequence = scheduler->sequence_++,
          .handle = handle,
          .cancellation = cancellation,
      });
    }
    void await_resume() const noexcept {}
  };
  void Drain() {
    while (!ready_.empty() || !timers_.empty()) {
      if (!ready_.empty()) {
        const auto handle = ready_.front();
        ready_.pop_front();
        handle.resume();
      } else {
        const auto timer = timers_.top();
        timers_.pop();
        if (timer.cancellation && timer.cancellation->load()) {
          continue;
        }
        if (timer.deadline > Clock::now()) {
          std::this_thread::sleep_until(timer.deadline);
        }
        timer.handle.resume();
      }
    }
  }
  void ReleaseIdleStorage() {
    decltype(ready_) ready;
    ready_.swap(ready);
    decltype(timers_) timers;
    timers_.swap(timers);
  }

 private:
  struct Timer final {
    Clock::time_point deadline;
    std::uint64_t sequence{};
    Handle handle;
    std::shared_ptr<std::atomic_bool> cancellation;
    bool operator>(const Timer& other) const noexcept {
      return deadline > other.deadline || (deadline == other.deadline && sequence > other.sequence);
    }
  };
  std::deque<Handle, Allocator<Handle, Counted>> ready_;
  std::priority_queue<Timer, std::vector<Timer, Allocator<Timer, Counted>>, std::greater<>> timers_;
  std::uint64_t sequence_ = 0;
};

template <bool Counted, class Result = std::int64_t>
class Task final {
 public:
  struct promise_type;
  using Handle = std::coroutine_handle<promise_type>;
  struct promise_type final {
    template <class... Args>
    explicit promise_type(Scheduler<Counted>* owner,
                          [[maybe_unused]] const Args&... args /*unused*/)
        : scheduler(owner) {}
    static void* operator new(std::size_t size) {
      if constexpr (Counted) {
        return AllocateCounted(ActiveAllocationLedger(), size);
      }
      return ::operator new(size);
    }
    static void operator delete(void* pointer, [[maybe_unused]] std::size_t size) noexcept {
      if constexpr (Counted) {
        FreeCounted(ActiveAllocationLedger(), pointer);
      } else {
        ::operator delete(pointer);
      }
    }
    Task get_return_object() noexcept { return Task(Handle::from_promise(*this)); }
    [[nodiscard]] std::suspend_never initial_suspend() const noexcept { return {}; }
    struct Final final {
      [[nodiscard]] bool await_ready() const noexcept { return false; }
      void await_suspend(Handle handle) const noexcept {
        auto& promise = handle.promise();
        if (promise.continuation) {
          promise.scheduler->Post(promise.continuation);
        }
      }
      void await_resume() const noexcept {}
    };
    [[nodiscard]] Final final_suspend() const noexcept { return {}; }
    void return_value(Result result) noexcept { value = std::move(result); }
    void unhandled_exception() const noexcept { std::terminate(); }
    Scheduler<Counted>* scheduler;
    std::coroutine_handle<> continuation;
    Result value{};
  };
  explicit Task(Handle handle) noexcept : handle_(handle) {}
  ~Task() {
    if (handle_) {
      handle_.destroy();
    }
  }
  Task(Task&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
  Task& operator=(Task&& other) noexcept {
    if (this != &other) {
      if (handle_) {
        handle_.destroy();
      }
      handle_ = std::exchange(other.handle_, {});
    }
    return *this;
  }
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;
  [[nodiscard]] bool await_ready() const noexcept { return handle_.done(); }
  void await_suspend(std::coroutine_handle<> continuation) noexcept {
    handle_.promise().continuation = continuation;
  }
  [[nodiscard]] Result await_resume() noexcept { return std::move(handle_.promise().value); }
  struct QueuedAwait final {
    Task* task;
    [[nodiscard]] bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> continuation) const {
      if (task->IsDone()) {
        task->handle_.promise().scheduler->Post(continuation);
      } else {
        task->await_suspend(continuation);
      }
    }
    [[nodiscard]] Result await_resume() const noexcept { return task->await_resume(); }
  };
  [[nodiscard]] QueuedAwait AwaitQueued() & noexcept { return {.task = this}; }
  [[nodiscard]] bool IsDone() const noexcept { return handle_.done(); }
  [[nodiscard]] const Result& value() const noexcept { return handle_.promise().value; }

 private:
  Handle handle_;
};

template <bool Counted, class Result>
Task<Counted, Result> Ready([[maybe_unused]] Scheduler<Counted>* scheduler, Result result) {
  co_return result;
}

template <bool Counted>
struct Event final {
  bool ready = false;
  std::vector<std::coroutine_handle<>, Allocator<std::coroutine_handle<>, Counted>> waiters;
  [[nodiscard]] bool await_ready() const noexcept { return ready; }
  void await_suspend(std::coroutine_handle<> handle) { waiters.push_back(handle); }
  void await_resume() const noexcept {}
  void Signal(Scheduler<Counted>* scheduler) {
    ready = true;
    for (const auto handle : waiters) {
      scheduler->Post(handle);
    }
    waiters.clear();
  }
};

}  // namespace vela::benchmarks::production
