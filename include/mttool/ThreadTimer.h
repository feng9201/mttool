#ifndef SIGM_SBDC_THREAD_TIMER_H
#define SIGM_SBDC_THREAD_TIMER_H

#include <chrono>
#include <condition_variable>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

// One thread serves all timers. Callbacks must be short and must not stop or
// destroy this service. Serialize service start/stop; timer operations are safe
// from other threads and from callbacks. Cancellation does not join an already
// selected callback: users must invalidate their own callback state on teardown.
class ThreadTimer {
 public:
  enum { INVALID_TIMER_ID = -1 };
  ThreadTimer() = default;
  ThreadTimer(const ThreadTimer&) = delete;
  ThreadTimer& operator=(const ThreadTimer&) = delete;
  ~ThreadTimer() { stopThread(); }

  // Legacy tick is accepted for source compatibility, but no longer quantizes
  // timers. Scheduling uses each timer's absolute steady-clock deadline.
  void startThread(int /*tick*/ = 500, std::function<void()> onStart = nullptr,
                   std::function<void()> onStop = nullptr) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return;
    stopping_ = false;
    thread_ = std::thread([this, onStart, onStop] {
      invoke(onStart);
      run();
      invoke(onStop);
    });
    running_ = true;
  }

  void stopThread() {
    std::thread worker;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!thread_.joinable()) return;
      if (thread_.get_id() == std::this_thread::get_id())
        throw std::logic_error("ThreadTimer cannot stop itself");
      stopping_ = true;
      worker = std::move(thread_);
    }
    ready_.notify_one();
    worker.join();
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
  }

  // Compatibility no-op. Change timer intervals by canceling/re-registering.
  void setTick(int /*tick*/) {}

  bool IsThreadRuning() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ && !stopping_;
  }

  int startTimer(int delay, int interval, std::function<void(void*)> cb,
                 void* params = nullptr, bool singleShot = false) {
    if (delay < 0 || interval <= 0 || !cb) return INVALID_TIMER_ID;
    std::unique_lock<std::mutex> lock(mutex_);
    if (!running_ || stopping_ || nextId_ == std::numeric_limits<int>::max())
      return INVALID_TIMER_ID;
    const int id = nextId_++;
    auto node = std::make_shared<Node>();
    node->id = id;
    node->interval = std::chrono::milliseconds(interval);
    node->next = Clock::now() + std::chrono::milliseconds(delay ? delay : interval);
    node->callback = [cb = std::move(cb), params] { cb(params); };
    node->singleShot = singleShot;
    timers_.emplace(id, std::move(node));
    lock.unlock();
    ready_.notify_one(); // Empty wait, or a newly earlier deadline.
    return id;
  }

  void singleShot(int interval, std::function<void(void*)> cb, void* params = nullptr) {
    startTimer(0, interval, std::move(cb), params, true);
  }

  bool isActive(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ && !stopping_ && timers_.find(id) != timers_.end();
  }

  void stopTimer(int id) {
    std::shared_ptr<Node> removed;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto found = timers_.find(id);
      if (found == timers_.end()) return;
      removed = std::move(found->second);
      removed->active = false;
      timers_.erase(found);
    }
    ready_.notify_one(); // Recompute if the earliest timer was canceled.
    // Callback captures may run destructors; release them outside our lock.
  }

  void stopAllTimer() {
    decltype(timers_) removed;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto& item : timers_) item.second->active = false;
      removed.swap(timers_);
    }
    ready_.notify_one();
  }

 private:
  using Clock = std::chrono::steady_clock;
  struct Node {
    int id{};
    Clock::time_point next;
    Clock::duration interval{}; // Preserve the clock's native precision.
    std::function<void()> callback;
    bool active{true}, singleShot{false};
  };

  static void invoke(const std::function<void()>& callback) noexcept {
    // A failing client callback must not terminate the timer thread. Clients
    // that need diagnostics should log exceptions in their own callback.
    try { if (callback) callback(); } catch (...) {}
  }

  void run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
      if (timers_.empty()) {
        ready_.wait(lock, [this] { return stopping_ || !timers_.empty(); });
        continue;
      }
      const auto now = Clock::now();
      auto next = Clock::time_point::max();
      std::vector<std::shared_ptr<Node>> due;
      for (auto& item : timers_) {
        auto& node = item.second;
        if (now >= node->next) {
          due.push_back(node);
        }
        if (node->next < next) next = node->next;
      }
      if (due.empty()) {
        // No stop-only predicate: notifications for an earlier registration or
        // cancellation must return to the loop and recompute the deadline.
        ready_.wait_until(lock, next);
        continue;
      }
      lock.unlock();
      for (auto& node : due) {
        bool execute;
        {
          std::lock_guard<std::mutex> guard(mutex_);
          execute = !stopping_ && node->active;
          if (execute && node->singleShot) {
            node->active = false;
            timers_.erase(node->id);
          }
        }
        if (execute) invoke(node->callback);
      }
      {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto completed = Clock::now();
        for (auto& node : due) {
          if (!node->active) continue;
          // Stay on the original phase, but skip slots missed during wakeup or
          // callbacks. Every next deadline is strictly after completion: no
          // catch-up burst, expired-deadline spin, or manual consume/modulo tick.
          const auto periods = (completed - node->next) / node->interval + 1;
          node->next += node->interval * periods;
        }
      }
      due.clear(); // Release captures outside the lock, including single shots.
      lock.lock();
    }
    lock.unlock();
    stopAllTimer();
  }

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  std::map<int, std::shared_ptr<Node>> timers_;
  std::thread thread_;
  int nextId_{0};
  bool running_{false}, stopping_{false};
};

#endif // SIGM_SBDC_THREAD_TIMER_H
