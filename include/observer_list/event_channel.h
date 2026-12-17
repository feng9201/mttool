// typed EventBus 频道（方案 2）：显式声明"发布/订阅的消息类型"，
// 替代被 Chromium 删除的 NotificationService（int 频道号 + void* details）。
//
// 发布方与订阅方只需共享消息结构体定义，彼此零类型依赖：
//   发布：observer_list::GetChannel<GiftMsg>().Publish(msg);
//   订阅：observer_list::Subscription<GiftMsg> sub{this};
//         sub.Observe(&observer_list::GetChannel<GiftMsg>());
//
// 与 NotificationService 的本质区别：频道按 Msg 模板参数强类型化，
// 订阅接口方法签名即类型契约，编译期检查，无类型擦除强转。
#ifndef OBSERVER_LIST_EVENT_CHANNEL_H_
#define OBSERVER_LIST_EVENT_CHANNEL_H_

#include <cstddef>
#include <deque>
#include <memory>
#include <type_traits>
#include <utility>

#include "observer_list/observer_list.h"
#include "observer_list/port.h"
#include "observer_list/scoped_observation.h"

namespace observer_list {

// 每个 Msg 类型一条频道。与 ObserverList 同样非线程安全：
// 发布/订阅/退订须发生在同一线程（本工程为 UI 线程）。
// 独立测试或需隔离状态时可直接构造局部 Channel<Msg> 实例。
template <typename Msg>
class Channel {
 public:
  static constexpr std::size_t kDefaultMaxPendingMessages = 1024;

  static constexpr std::size_t kDefaultMaxDispatch = 4096;

  explicit Channel(
      std::size_t max_pending_messages = kDefaultMaxPendingMessages,
      std::size_t max_dispatch = kDefaultMaxDispatch)
      : max_pending_messages_(max_pending_messages),
        max_dispatch_(max_dispatch ? max_dispatch : 1) {}

  ~Channel() { state_->alive = false; }

  // 订阅接口：方法签名即消息类型契约
  class Subscriber : public CheckedObserver {
   public:
    virtual ~Subscriber() = default;
    virtual void OnEvent(const Msg& msg) = 0;
  };

  bool AddObserver(Subscriber* observer) {
    return list_.AddObserver(observer);
  }
  [[nodiscard]] Connection Subscribe(Subscriber* observer) {
    return list_.Subscribe(observer);
  }
  void RemoveObserver(const Subscriber* observer) {
    list_.RemoveObserver(observer);
  }
  void Clear() {
    list_.Clear();
    state_->pending.clear();
  }
  bool HasObserver(const Subscriber* observer) const {
    return list_.HasObserver(observer);
  }
  std::size_t ObserverCount() const { return list_.size(); }

  // 外层同步借用消息。嵌套发布时复制左值或移动右值。
  void Publish(const Msg& msg) { PublishImpl(msg); }
  void Publish(Msg&& msg) { PublishImpl(std::move(msg)); }

 private:
  struct PublishState {
    bool alive = true;
    bool publishing = false;
    std::deque<std::unique_ptr<Msg>> pending;
  };

  template <class T>
  void PublishImpl(T&& msg) {
    list_.EnsureValidThread();
    auto state = state_;  // 回调销毁频道后仍可安全结束本轮
    if (state->publishing) {
      if (state->pending.size() >= max_pending_messages_) {
        OBS_ASSERT_MESSAGE(false, "Channel pending message queue overflow");
        return;
      }
      if constexpr (std::is_constructible_v<Msg, T&&>) {
        state->pending.push_back(std::make_unique<Msg>(std::forward<T>(msg)));
      } else if constexpr (std::is_copy_constructible_v<Msg>) {
        state->pending.push_back(std::make_unique<Msg>(msg));
      } else {
        OBS_ASSERT_MESSAGE(false, "Nested publish requires an owned message");
      }
      return;
    }

    state->publishing = true;
    struct PublishGuard {
      PublishState& state;
      ~PublishGuard() {
        state.pending.clear();
        state.publishing = false;
      }
    } guard{*state};

    auto remaining = max_dispatch_ - 1;
    list_.Notify(&Subscriber::OnEvent, msg);
    while (state->alive && !state->pending.empty()) {
      if (!remaining) {
        OBS_ASSERT_MESSAGE(false, "Channel dispatch limit exceeded");
        return;
      }
      --remaining;
      auto next = std::move(state->pending.front());
      state->pending.pop_front();
      list_.Notify(&Subscriber::OnEvent, *next);
    }
  }

  ObserverList<Subscriber> list_;
  std::shared_ptr<PublishState> state_ = std::make_shared<PublishState>();
  const std::size_t max_pending_messages_;
  const std::size_t max_dispatch_;
};

// 每个 Msg 类型进程内唯一频道。
// 有意不析构（进程级单例，随进程结束由系统回收）：避免静态/全局 Subscription
// 在函数局部静态频道析构之后才析构，导致 Reset() 访问已销毁频道。
// 注意：频道本身非线程安全；若需跨 DLL 共享同一实例，应由单一模块显式导出访问入口。
template <typename Msg>
Channel<Msg>& GetChannel() {
  static Channel<Msg>* channel = new Channel<Msg>();
  return *channel;
}

// 订阅别名：RAII，析构自动退订（替代 NotificationRegistrar）
template <typename Msg>
using Subscription =
    ScopedObservation<Channel<Msg>, typename Channel<Msg>::Subscriber>;

}  // namespace observer_list

#endif  // OBSERVER_LIST_EVENT_CHANNEL_H_
