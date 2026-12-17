// 现代版 ObserverList：复刻 Chromium 最新 base/observer_list.h 的核心逻辑，
// C++20 可用时走 concepts 路径，否则自动降级到 C++17 SFINAE 路径（语义一致）。
//
// 与旧版（notify_depth_ + 置空槽）相比的核心差异：
//   * live_iterators_ 侵入式链表登记存活迭代器，最后一个迭代器析构时才压缩
//   * 迭代中删除 -> MarkForRemoval()，结束后 Compact() 统一清除
//   * range-for 迭代 + Notify() 成员函数，替代 FOR_EACH_OBSERVER 宏
//   * 默认 CheckedObserver 防悬垂（析构未注销即断言暴露）
//   * 重入策略：默认禁止在迭代中再次迭代同一列表（kDisallow）
//
// 明确舍弃（C++17 无等价物或属 Chromium 存量治理）：
//   raw_ptr/MiraclePtr、DUMP_WILL_BE_* 灰度断言、sequence 粒度检查（降级为
//   thread 粒度）、NotifyAllowReentrancyUntriaged、注册栈符号化。
#ifndef OBSERVER_LIST_OBSERVER_LIST_H_
#define OBSERVER_LIST_OBSERVER_LIST_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "observer_list/port.h"
#include "observer_list/observer_list_internal.h"
#include "observer_list/observer_list_types.h"

#ifdef OBS_HAS_CPP20
#include <concepts>
#endif

namespace observer_list {

// 通知范围策略
enum class ObserverListPolicy {
  kAll,          // 通知进行中新增的观察者本轮即会收到
  kExistingOnly, // 通知进行中新增的观察者下一轮才收到
};

// 重入策略
enum class ObserverListReentrancy {
  kDisallow,  // 已处于迭代中时再次迭代将触发 DCHECK（默认）
  kAllow,     // 允许重入迭代
};

template <class ObserverType,
          bool check_empty = false,
          ObserverListReentrancy reentrancy_policy =
              ObserverListReentrancy::kDisallow,
          class StorageAdapter = internal::CheckedObserverAdapter>
class ObserverList {
 public:
  // 裸指针观察者别名：无防悬垂，等价旧版行为；CheckedObserver 派生类型禁用
  //（RawObserverAdapter::Get 中 static_assert 拦截）
  using Unchecked = ObserverList<ObserverType, check_empty,
                                 reentrancy_policy, internal::RawObserverAdapter>;

  using value_type = ObserverType;

  // -------------------------------------------------------------------------
  // 迭代器：正规 forward iterator，支持 range-for。
  //   * 构造/拷贝时向 live_iterators_ 注册（栈上 WeakLinkNode）
  //   * 跳过 MarkForRemoval 的槽位
  //   * 是最后一个存活迭代器时，析构触发 Compact()
  // -------------------------------------------------------------------------
  template <bool check_reentrancy = true>
  class Iter {
   public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = ObserverType;
    using difference_type = std::ptrdiff_t;
    using pointer = ObserverType*;
    using reference = ObserverType&;

    Iter() = default;

    explicit Iter(const ObserverList* list)
        : index_(0),
          max_index_(list->policy_ == ObserverListPolicy::kAll
                         ? std::numeric_limits<std::size_t>::max()
                         : list->observers_.size()) {
      // kDisallow 时重入迭代触发 DCHECK；check_reentrancy=false 用于显式
      // 允许重入的范围（GetReentrantRange / NotifyAllowReentrancy）
      if constexpr (check_reentrancy &&
                    reentrancy_policy != ObserverListReentrancy::kAllow) {
        OBS_DCHECK(list->live_iterators_.empty());
      }
      node_.SetList(const_cast<ObserverList*>(list));
      EnsureValidIndex();
    }

    ~Iter() {
      // node_.get() 为空说明列表已先析构，不可再触碰
      if (node_.get() && node_.IsOnlyRemainingNode()) {
        node_.get()->Compact();
      }
      // node_ 析构时自动从链表摘除
    }

    Iter(const Iter& other)
        : index_(other.index_), max_index_(other.max_index_) {
      if (other.node_.get()) {
        node_.SetList(other.node_.get());
      }
    }

    Iter& operator=(const Iter& other) {
      if (this != &other) {
        if (node_.get() && node_.IsOnlyRemainingNode()) {
          node_.get()->Compact();
        }
        node_.Invalidate();
        index_ = other.index_;
        max_index_ = other.max_index_;
        if (other.node_.get()) {
          node_.SetList(other.node_.get());
        }
      }
      return *this;
    }

    Iter& operator++() {
      if (node_.get()) {
        ++index_;
        EnsureValidIndex();
      }
      return *this;
    }

    Iter operator++(int) {
      Iter it(*this);
      ++(*this);
      return it;
    }

    ObserverType* operator->() const { return GetCurrent(); }
    ObserverType& operator*() const { return *GetCurrent(); }

    bool operator==(const Iter& other) const {
      const bool lhs_end = is_end();
      const bool rhs_end = other.is_end();
      if (lhs_end || rhs_end) {
        return lhs_end && rhs_end;
      }
      return node_.get() == other.node_.get() && index_ == other.index_ &&
             max_index_ == other.max_index_;
    }
    bool operator!=(const Iter& other) const { return !(*this == other); }

   private:
    friend class ObserverList;

    ObserverType* GetCurrent() const {
      ObserverList* list = node_.get();
      if (!list || index_ >= list->observers_.size()) {
        HandleInvalidIterator();
      }
      const auto& adapter = list->observers_[index_].adapter;
      ObserverType* observer = StorageAdapter::template Get<ObserverType>(adapter);
      if (!observer) {
        if (adapter.TryMarkDangling()) ObserverList::ReportDanglingAssertions(1);
        HandleInvalidIterator();
      }
      return observer;
    }

    // 解引用无效迭代器（列表已析构或槽已删除）没有任何安全返回值，
    // 报告后无论断言裁决如何都终止，避免返回悬垂/空指针。
    [[noreturn]] static void HandleInvalidIterator() {
      internal::HandleAssert(__FILE__, __LINE__,
                             "dereference invalidated observer iterator",
                             "iterator points to a removed or destroyed "
                             "observer / destroyed list");
      std::abort();
    }

    void EnsureValidIndex() {
      ObserverList* list = node_.get();
      if (!list) {
        return;
      }
      for (;;) {
        std::size_t dangling_reports = 0;
        const std::size_t max_index =
            std::min(max_index_, list->observers_.size());
        while (index_ < max_index) {
          const auto& slot = list->observers_[index_];
          if (slot.adapter.TryMarkDangling()) {
            ++dangling_reports;
            ++index_;
          } else if (slot.adapter.IsMarkedForRemoval()) {
            ++index_;
          } else {
            break;
          }
        }
        if (dangling_reports == 0) {
          break;
        }
        // 在不持有任何容器元素引用且 marked_ 已更新后统一触发断言回调
        ObserverList::ReportDanglingAssertions(dangling_reports);
        list = node_.get();
        if (!list) {
          return;
        }
      }
    }

    std::size_t clamped_max_index() const {
      ObserverList* list = node_.get();
      return std::min(max_index_,
                      list ? list->observers_.size() : std::size_t{0});
    }

    // 列表析构后弱链接被置空，迭代器表现为 end（不持有裸指针真值，无 UAF）
    bool is_end() const { return !node_.get() || index_ >= clamped_max_index(); }

    internal::WeakLinkNode<ObserverList> node_;
    std::size_t index_ = 0;
    std::size_t max_index_ = 0;
  };

  using iterator = Iter<true>;
  using const_iterator = Iter<true>;

  explicit ObserverList(ObserverListPolicy policy = ObserverListPolicy::kAll)
      : policy_(policy) {}

  ObserverList(const ObserverList&) = delete;
  ObserverList& operator=(const ObserverList&) = delete;

  ~ObserverList() {
    // 使所有存活迭代器及连接句柄失效
    while (!live_iterators_.empty()) {
      live_iterators_.head()->Invalidate();
    }
    if (control_block_) {
      control_block_->list = nullptr;
    }
    if constexpr (check_empty) {
      Compact();
      OBS_ASSERT_MESSAGE(observers_.empty(),
                         "ObserverList destroyed with observers still "
                         "registered");
    }
  }

  // -------------------------------------------------------------------------
  // 注册管理
  // -------------------------------------------------------------------------

  // 前置条件：observer 非空、未注册过。重复注册默认 abort，自定义 handler
  // 裁决 kContinue 时忽略本次添加（与 Chromium 行为一致）。
  // 返回 true 表示本次实际完成注册；false 表示被拒绝（空指针或重复注册）。
  bool AddObserver(ObserverType* observer) {
    return AddObserverInternal(observer, nullptr);
  }

  // 返回可单独断开并自动感知列表销毁 / Clear() 的 RAII 连接句柄；
  // 注册被拒绝时返回未连接句柄（IsConnected() == false）。
  [[nodiscard]] Connection Subscribe(ObserverType* observer) {
    auto control = GetOrCreateControlBlock();
    std::uint64_t id = 0;
    if (!AddObserverInternal(observer, &id)) {
      return Connection();
    }
    return internal::MakeConnection(control, id);
  }

  // 未注册时无操作。迭代中调用：标记延迟删除，迭代结束后由 Compact() 清除
  void RemoveObserver(const ObserverType* observer) {
    EnsureValidThread();
    if (observer == nullptr) {
      return;
    }
    auto it = std::find_if(observers_.begin(), observers_.end(),
                           [observer](const Slot& slot) {
                             return slot.adapter.IsEqual(observer);
                           });
    if (it == observers_.end()) {
      return;
    }
    if (!it->adapter.IsMarkedForRemoval()) {
      --observers_count_;
    }
    if (live_iterators_.empty()) {
      observers_.erase(it);
    } else {
      it->adapter.MarkForRemoval();
    }
  }

  bool HasObserver(const ObserverType* observer) const {
    EnsureValidThread();
    if (observer == nullptr) {
      return false;
    }
    return std::find_if(observers_.begin(), observers_.end(),
                        [observer](const Slot& slot) {
                          return slot.adapter.IsEqual(observer);
                        }) != observers_.end();
  }

  // 迭代中调用时全部标记延迟删除
  void Clear() {
    EnsureValidThread();
    if (live_iterators_.empty()) {
      observers_.clear();
    } else {
      for (auto& slot : observers_) {
        slot.adapter.MarkForRemoval();
      }
    }
    observers_count_ = 0;
  }

  std::size_t size() const {
    EnsureValidThread();
    return observers_count_;
  }
  bool empty() const {
    EnsureValidThread();
    return observers_count_ == 0;
  }
  bool might_have_observers() const { return !empty(); }

  // -------------------------------------------------------------------------
  // 迭代入口
  // -------------------------------------------------------------------------

  const_iterator begin() const {
    EnsureValidThread();
    if (observers_count_ == 0) {
      return const_iterator();  // 空列表不注册弱链接（快速路径）
    }
    return const_iterator(this);
  }

  const_iterator end() const { return const_iterator(); }

  // 显式允许重入的范围适配器（kDisallow 列表的合法重入口）：
  // 在 begin() 时才登记活跃迭代器并取快照，未遍历时不推迟压缩且可感知列表析构。
  class ReentrantRange {
   public:
    Iter<false> begin() const {
      auto ctrl = control_.lock();
      if (!ctrl || !ctrl->list) {
        return Iter<false>();
      }
      auto* list = static_cast<const ObserverList*>(ctrl->list);
      list->EnsureValidThread();
      if (list->observers_count_ == 0) {
        return Iter<false>();
      }
      return Iter<false>(list);
    }

    Iter<false> end() const { return Iter<false>(); }

   private:
    friend class ObserverList;
    explicit ReentrantRange(std::weak_ptr<internal::ListControlBlock> control)
        : control_(std::move(control)) {}

    std::weak_ptr<internal::ListControlBlock> control_;
  };

  ReentrantRange GetReentrantRange() const {
    EnsureValidThread();
    return ReentrantRange(GetOrCreateControlBlock());
  }

  // -------------------------------------------------------------------------
  // 通知：C++20 用 requires 约束，C++17 用 enable_if 约束，语义一致
  // -------------------------------------------------------------------------

#ifdef OBS_HAS_CPP20
  template <typename Method, typename... Args>
    requires std::invocable<Method&, ObserverType*, const Args&...>
  void Notify(Method&& method, const Args&... args) {
    NotifyImpl(method, args...);
  }

  template <typename Method, typename... Args>
    requires std::invocable<Method&, ObserverType*, const Args&...>
  void NotifyAllowReentrancy(Method&& method, const Args&... args) {
    NotifyReentrantImpl(method, args...);
  }
#else
  template <typename Method, typename... Args,
            typename = std::enable_if_t<
                std::is_invocable_v<Method&, ObserverType*, const Args&...>>>
  void Notify(Method&& method, const Args&... args) {
    NotifyImpl(method, args...);
  }

  template <typename Method, typename... Args,
            typename = std::enable_if_t<
                std::is_invocable_v<Method&, ObserverType*, const Args&...>>>
  void NotifyAllowReentrancy(Method&& method, const Args&... args) {
    NotifyReentrantImpl(method, args...);
  }
#endif

 private:
  template <typename> friend class Channel;
  friend class internal::WeakLinkNode<ObserverList>;

  struct Slot {
    StorageAdapter adapter;
    std::uint64_t id = 0;

    Slot(ObserverType* observer, std::uint64_t slot_id)
        : adapter(observer), id(slot_id) {}
  };

  bool AddObserverInternal(ObserverType* observer, std::uint64_t* out_id) {
    EnsureValidThread();
    OBS_CHECK(observer != nullptr);
    if (observer == nullptr) {
      return false;
    }
    if (HasObserver(observer)) {
      internal::HandleAssert(__FILE__, __LINE__,
                             "observer added twice",
                             "AddObserver called twice for the same observer");
      return false;
    }
    if (next_registration_id_ == 0) {
      OBS_ASSERT_MESSAGE(false, "Registration IDs exhausted");
      return false;
    }
    const std::uint64_t id = next_registration_id_++;
    observers_.emplace_back(observer, id);
    if (!observers_.back().adapter.IsAlive()) {
      observers_.pop_back();
      return false;
    }
    ++observers_count_;
    if (out_id) {
      *out_id = id;
    }
    return true;
  }

  static void ReportDanglingAssertions(std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
      internal::HandleAssert(
          __FILE__, __LINE__,
          "observer destroyed while still registered",
          "CheckedObserver was destructed but never removed "
          "from an ObserverList");
    }
  }

  static bool HasRegistrationThunk(const void* raw_list, std::uint64_t id) {
    return static_cast<const ObserverList*>(raw_list)->HasRegistrationImpl(id);
  }

  static void RemoveRegistrationThunk(void* raw_list, std::uint64_t id) {
    static_cast<ObserverList*>(raw_list)->RemoveRegistrationImpl(id);
  }

  bool HasRegistrationImpl(std::uint64_t id) const {
    EnsureValidThread();
    auto it = std::lower_bound(observers_.begin(), observers_.end(), id,
        [](const Slot& slot, std::uint64_t key) { return slot.id < key; });
    return it != observers_.end() && it->id == id && it->adapter.IsAlive();
  }

  void RemoveRegistrationImpl(std::uint64_t id) {
    EnsureValidThread();
    auto it = std::lower_bound(observers_.begin(), observers_.end(), id,
        [](const Slot& slot, std::uint64_t key) { return slot.id < key; });
    if (it == observers_.end() || it->id != id) {
      return;
    }
    if (!it->adapter.IsMarkedForRemoval()) {
      --observers_count_;
    }
    if (live_iterators_.empty()) {
      observers_.erase(it);
    } else {
      it->adapter.MarkForRemoval();
    }
  }

  std::shared_ptr<internal::ListControlBlock> GetOrCreateControlBlock() const {
    if (!control_block_) {
      auto block = std::make_shared<internal::ListControlBlock>();
      block->list = const_cast<ObserverList*>(this);
      block->has_registration = &HasRegistrationThunk;
      block->remove_registration = &RemoveRegistrationThunk;
      control_block_ = std::move(block);
    }
    return control_block_;
  }

  template <typename Method, typename... Args>
  void NotifyImpl(Method& method, const Args&... args) {
    for (auto& observer : *this) {
      std::invoke(method, std::addressof(observer), args...);
    }
  }

  template <typename Method, typename... Args>
  void NotifyReentrantImpl(Method& method, const Args&... args) {
    EnsureValidThread();
    if (observers_count_ == 0) {
      return;
    }
    for (auto& observer : GetReentrantRange()) {
      std::invoke(method, std::addressof(observer), args...);
    }
  }

  // 始终调用以触发 ThreadChecker 首次使用绑定；结果仅在 DCHECK 构建校验
  void EnsureValidThread() const {
    const bool valid = thread_checker_.CalledOnValidThread();
    (void)valid;
    OBS_DCHECK(valid);
  }

  // 按注册 ID 保序压缩。移动槽位时不调用用户代码。
  void Compact() {
    std::size_t dangling_reports = 0;
    auto dest = observers_.begin();
    for (auto it = dest; it != observers_.end(); ++it) {
      if (it->adapter.TryMarkDangling()) {
        ++dangling_reports;
      } else if (!it->adapter.IsMarkedForRemoval()) {
        if (dest != it) *dest = std::move(*it);
        ++dest;
      }
    }
    observers_.erase(dest, observers_.end());
    observers_count_ = observers_.size();
    if (dangling_reports > 0) {
      ReportDanglingAssertions(dangling_reports);
    }
  }

  std::vector<Slot> observers_;
  internal::IntrusiveList<internal::WeakLinkNode<ObserverList>> live_iterators_;
  std::size_t observers_count_ = 0;
  std::uint64_t next_registration_id_ = 1;
  mutable std::shared_ptr<internal::ListControlBlock> control_block_;
  const ObserverListPolicy policy_;
  internal::ThreadChecker thread_checker_;
};

// 重入允许列表的便捷别名（对应 Chromium ReentrantObserverList）
template <class ObserverType, bool check_empty = false>
using ReentrantObserverList =
    ObserverList<ObserverType, check_empty, ObserverListReentrancy::kAllow>;

}  // namespace observer_list

#endif  // OBSERVER_LIST_OBSERVER_LIST_H_
