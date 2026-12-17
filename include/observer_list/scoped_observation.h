// RAII 观察注册（对应 Chromium base::ScopedObservation / base::ScopedMultiSourceObservation）：
// Observe()/AddObservation() 时注册，析构或 Reset()/RemoveAll() 时自动注销，
// 从根上消灭"忘记 RemoveObserver"。
#ifndef OBSERVER_LIST_SCOPED_OBSERVATION_H_
#define OBSERVER_LIST_SCOPED_OBSERVATION_H_

#include <cstddef>
#include <map>
#include <set>
#include <type_traits>
#include <utility>

#include "observer_list/observer_list_types.h"
#include "observer_list/port.h"

namespace observer_list {

namespace internal {

template <typename Source, typename Observer, typename = void>
struct HasSubscribeMethod : std::false_type {};

template <typename Source, typename Observer>
struct HasSubscribeMethod<
    Source, Observer,
    std::void_t<decltype(std::declval<Source*>()->Subscribe(
        std::declval<Observer*>()))>>
    : std::is_same<decltype(std::declval<Source*>()->Subscribe(
                       std::declval<Observer*>())),
                   Connection> {};

// 兼容 void / bool 两种 AddObserver 返回类型：
// 返回 false 表示源拒绝了本次注册（如空指针或重复注册被 kContinue 忽略）
template <typename Source, typename Observer>
inline bool AddObserverChecked(Source* source, Observer* observer) {
  using Result = decltype(source->AddObserver(observer));
  static_assert(std::is_same_v<Result, bool> || std::is_void_v<Result>,
                "Source::AddObserver must return bool or void");
  if constexpr (std::is_same_v<Result, bool>) {
    return source->AddObserver(observer);
  } else {
    source->AddObserver(observer);
    return true;
  }
}

}  // namespace internal

// 单源版：一次只观察一个 source。
// 若 Source 提供 Subscribe(Observer*) -> Connection（如 ObserverList / Channel），
// 句柄自动感知 Source 销毁、Clear() 与注册身份，旧句柄不会误删新注册；
// 若 Source 仅提供 AddObserver(Observer*) / RemoveObserver(const Observer*)，
// 调用方须确保 Source 存活至 Reset() / 析构完成。
template <typename Source, typename Observer>
class ScopedObservation {
 public:
  explicit ScopedObservation(Observer* observer) : observer_(observer) {
    OBS_CHECK(observer != nullptr);
  }

  ScopedObservation(const ScopedObservation&) = delete;
  ScopedObservation& operator=(const ScopedObservation&) = delete;

  ~ScopedObservation() {
    is_destroying_ = true;
    Reset();
  }

  // 若已观察同一有效源，直接返回；切换源时先尝试注册新源，成功后再断开旧源，
  // 避免新源拒绝注册导致旧观察关系也丢失。
  void Observe(Source* source) {
    if (is_destroying_) {
      OBS_DCHECK_FAILED("Observe called during destruction");
      return;
    }
    OBS_CHECK(source != nullptr);
    OBS_CHECK(observer_ != nullptr);
    if (source == nullptr || observer_ == nullptr) {
      return;
    }
    if (source == source_ && IsObserving()) {
      return;
    }
    if constexpr (internal::HasSubscribeMethod<Source, Observer>::value) {
      Connection next_conn = source->Subscribe(observer_);
      if (!next_conn.IsConnected()) {
        return;
      }
      Reset();
      source_ = source;
      connection_ = std::move(next_conn);
    } else {
      if (!internal::AddObserverChecked(source, observer_)) {
        return;
      }
      Reset();
      source_ = source;
    }
  }

  // 注销当前观察；未在观察或连接已失效时无操作。
  void Reset() {
    if constexpr (internal::HasSubscribeMethod<Source, Observer>::value) {
      source_ = nullptr;
      connection_.Disconnect();
    } else {
      if (source_) {
        Source* source = std::exchange(source_, nullptr);
        source->RemoveObserver(observer_);
      }
    }
  }

  // Returns true if any source is being observed.
  bool IsObserving() const {
    if constexpr (internal::HasSubscribeMethod<Source, Observer>::value) {
      return source_ != nullptr && connection_.IsConnected();
    } else {
      return source_ != nullptr;
    }
  }

  // Returns true if |source| is the observed source.
  bool IsObservingSource(const Source* source) const {
    return source != nullptr && IsObserving() && source_ == source;
  }

  Observer* GetObserver() { return observer_; }
  const Observer* GetObserver() const { return observer_; }

  Source* GetSource() { return IsObserving() ? source_ : nullptr; }
  const Source* GetSource() const { return IsObserving() ? source_ : nullptr; }

 private:
  Observer* observer_;
  Source* source_ = nullptr;
  Connection connection_;
  bool is_destroying_ = false;
};

// 多源版：同一观察者同时观察多个 source，
// 对应旧 NotificationRegistrar 批量 Add / RemoveAll 的场景。
// 若 Source 仅提供 AddObserver / RemoveObserver，调用方须确保各 Source 存活至
// RemoveObservation() / RemoveAll() / 析构完成；若 Source 提供 Subscribe()，
// 连接句柄将自动防护 Source 销毁与 Clear() 后重用。
template <typename Source, typename Observer>
class ScopedMultiSourceObservation {
 public:
  using Sources = std::set<Source*>;

  explicit ScopedMultiSourceObservation(Observer* observer) : observer_(observer) {
    OBS_CHECK(observer != nullptr);
  }

  ScopedMultiSourceObservation(const ScopedMultiSourceObservation&) = delete;
  ScopedMultiSourceObservation& operator=(const ScopedMultiSourceObservation&) = delete;

  ~ScopedMultiSourceObservation() {
    is_destroying_ = true;
    RemoveAll();
  }

  void AddObservation(Source* source) {
    OBS_CHECK(source != nullptr);
    OBS_CHECK(observer_ != nullptr);
    if (source == nullptr || observer_ == nullptr) {
      return;
    }
    if (is_destroying_) {
      OBS_DCHECK_FAILED("AddObservation called during destruction");
      return;
    }
    auto it = connections_.find(source);
    if (it != connections_.end()) {
      if (Active(it->second)) {
        OBS_DCHECK_FAILED("duplicate AddObservation");
        return;
      }
      connections_.erase(it);
    }
    if constexpr (internal::HasSubscribeMethod<Source, Observer>::value) {
      auto conn = source->Subscribe(observer_);
      if (conn.IsConnected()) {
        // 插入抛异常时，局部连接自动回滚。
        connections_.try_emplace(source, std::move(conn));
      }
    } else if (internal::AddObserverChecked(source, observer_)) {
      try {
        connections_.try_emplace(source);
      } catch (...) {
        source->RemoveObserver(observer_);
        throw;
      }
    }
  }

  void RemoveObservation(Source* source) {
    auto entry = connections_.extract(source);
    if constexpr (!internal::HasSubscribeMethod<Source, Observer>::value) {
      if (!entry.empty()) source->RemoveObserver(observer_);
    }
  }

  void RemoveAll() {
    decltype(connections_) pending;
    pending.swap(connections_);
    if constexpr (!internal::HasSubscribeMethod<Source, Observer>::value) {
      for (const auto& entry : pending) entry.first->RemoveObserver(observer_);
    }
  }

  bool IsObservingSource(const Source* source) const {
    auto it = connections_.find(const_cast<Source*>(source));
    return it != connections_.end() && Active(it->second);
  }

  void PruneDisconnected() const {
    if constexpr (internal::HasSubscribeMethod<Source, Observer>::value) {
      for (auto it = connections_.begin(); it != connections_.end();) {
        if (it->second.IsConnected()) ++it;
        else it = connections_.erase(it);
      }
    }
  }

  std::size_t size() const {
    PruneDisconnected();
    return connections_.size();
  }

  Sources GetSourcesForTest() const {
    PruneDisconnected();
    Sources result;
    for (const auto& entry : connections_) result.insert(entry.first);
    return result;
  }

  Observer* GetObserver() { return observer_; }
  const Observer* GetObserver() const { return observer_; }

 private:
  Observer* observer_;
  static bool Active(const Connection& conn) {
    if constexpr (internal::HasSubscribeMethod<Source, Observer>::value) {
      return conn.IsConnected();
    } else {
      return true;
    }
  }

  mutable std::map<Source*, Connection> connections_;
  bool is_destroying_ = false;
};

}  // namespace observer_list

#endif  // OBSERVER_LIST_SCOPED_OBSERVATION_H_
