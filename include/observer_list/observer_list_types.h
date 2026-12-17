// 防悬垂观察者基类（对应 Chromium base::CheckedObserver）。
// 观察者析构后若仍注册在任一 ObserverList，下一次迭代/压缩将通过断言暴露，
// 默认 abort；安装 kContinue 的 handler 时该槽位被安全跳过（不解引用死对象）。
#ifndef OBSERVER_LIST_OBSERVER_LIST_TYPES_H_
#define OBSERVER_LIST_OBSERVER_LIST_TYPES_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

#include "observer_list/port.h"

namespace observer_list {

class Connection;

namespace internal {
class CheckedObserverAdapter;

struct ListControlBlock {
  void* list = nullptr;
  bool (*has_registration)(const void* list, std::uint64_t id) = nullptr;
  void (*remove_registration)(void* list, std::uint64_t id) = nullptr;
};

inline Connection MakeConnection(std::weak_ptr<ListControlBlock> control,
                                 std::uint64_t id);
}  // namespace internal

// 轻量只可移动注册连接句柄：析构自动断开，Source 销毁或 Clear 后自动失效，
// 重复断开与失效后断开均安全无副作用。
class Connection {
 public:
  Connection() = default;
  ~Connection() { Disconnect(); }

  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  Connection(Connection&& other) noexcept
      : control_(std::move(other.control_)),
        id_(std::exchange(other.id_, 0)) {}

  Connection& operator=(Connection&& other) noexcept {
    if (this != &other) {
      Disconnect();
      control_ = std::move(other.control_);
      id_ = std::exchange(other.id_, 0);
    }
    return *this;
  }

  bool IsConnected() const {
    if (id_ == 0) {
      return false;
    }
    auto ctrl = control_.lock();
    return ctrl && ctrl->list != nullptr &&
           ctrl->has_registration(ctrl->list, id_);
  }

  void Disconnect() {
    if (id_ == 0) {
      return;
    }
    const std::uint64_t id = std::exchange(id_, 0);
    auto ctrl = control_.lock();
    control_.reset();
    if (ctrl && ctrl->list != nullptr) {
      ctrl->remove_registration(ctrl->list, id);
    }
  }

  explicit operator bool() const { return IsConnected(); }

 private:
  friend Connection internal::MakeConnection(
      std::weak_ptr<internal::ListControlBlock> control, std::uint64_t id);

  Connection(std::weak_ptr<internal::ListControlBlock> control,
             std::uint64_t id)
      : control_(std::move(control)), id_(id) {}

  std::weak_ptr<internal::ListControlBlock> control_;
  std::uint64_t id_ = 0;
};

namespace internal {
inline Connection MakeConnection(std::weak_ptr<ListControlBlock> control,
                                 std::uint64_t id) {
  return Connection(std::move(control), id);
}
}  // namespace internal

class CheckedObserver {
 public:
  CheckedObserver() = default;

  virtual ~CheckedObserver() { InvalidateObserver(); }

  CheckedObserver(const CheckedObserver&) = delete;
  CheckedObserver& operator=(const CheckedObserver&) = delete;

  // 提前将观察者标记为失效：可在派生类析构起始处调用，防止析构链触发
  // 同步通知时仍通过存活检查。
  void InvalidateObserver() {
    invalidated_ = true;
    if (lifetime_) {
      lifetime_->alive.store(false, std::memory_order_release);
    }
  }

 private:
  friend class internal::CheckedObserverAdapter;

  struct Lifetime {
    std::atomic_bool alive{true};
  };

  std::shared_ptr<Lifetime> GetOrCreateLifetime() const {
    if (!lifetime_) {
      lifetime_ = std::make_shared<Lifetime>();
      if (invalidated_) {
        lifetime_->alive.store(false, std::memory_order_release);
      }
    }
    return lifetime_;
  }

  mutable std::shared_ptr<Lifetime> lifetime_;
  bool invalidated_ = false;
};

}  // namespace observer_list

#endif  // OBSERVER_LIST_OBSERVER_LIST_TYPES_H_
