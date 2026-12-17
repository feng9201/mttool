# observer_list

## 背景

`observer_list` 是 mttool 内的 header-only 观察者 / 事件通知组件，参考 Chromium
`base/observer_list.h` 的现代实现设计，用于替代手写观察者数组、裸回调与全局
NotificationService。同一个头文件同时支持 C++17 与 C++20：编译器支持 C++20 时
`Notify` 走 concepts 约束路径，否则自动降级为 SFINAE 路径，语义一致。

## 包含文件

| 头文件 | 职责 |
|---|---|
| `observer_list/port.h` | C++ 标准探测宏、`OBS_CHECK` / `OBS_DCHECK` 与可配置断言裁决 |
| `observer_list/observer_list_types.h` | `CheckedObserver`（防悬垂基类）、`Connection`（RAII 连接句柄） |
| `observer_list/observer_list.h` | `ObserverList` 主体 |
| `observer_list/observer_list_internal.h` | 侵入式链表节点与存储适配器（内部实现） |
| `observer_list/scoped_observation.h` | `ScopedObservation` / `ScopedMultiSourceObservation` |
| `observer_list/event_channel.h` | `Channel<Msg>` typed EventBus 与 `Subscription<Msg>` |

## 功能

- **ObserverList** — 观察者列表。`Notify(&Observer::OnFoo, args...)` 批量通知，
  也支持以 `ObserverType*` 为参数的自由函数或 lambda；迭代中增删安全
  （延迟删除 + 最后迭代器析构时 `Compact()`）；支持 range-for 迭代。
- **通知策略与重入控制** — `ObserverListPolicy::kAll / kExistingOnly` 控制通知
  期间新增观察者是否本轮收到；默认禁止重入（`kDisallow`），可用
  `GetReentrantRange()` / `NotifyAllowReentrancy()` 显式允许，或使用
  `ReentrantObserverList` 别名。
- **防悬垂** — 继承 `CheckedObserver` 的观察者析构时会标记生命周期失效，若未注销仍
  留在列表中，迭代或压缩时会被断言检测并安全跳过；`InvalidateObserver()` 可在
  派生类析构起始处提前失效。旧式裸指针观察者通过 `ObserverList::Unchecked` 使用。
- **Connection** — `Subscribe()` 返回只可移动的 RAII 连接句柄，析构自动断开；
  带独立注册 ID，可感知列表析构与 `Clear()`，旧句柄不会误删同一观察者的新注册。
  断开后 `IsConnected()` 为 false。
- **ScopedObservation / ScopedMultiSourceObservation** — RAII 观察注册：
  `Observe()` / `AddObservation()` 注册，析构或 `Reset()` / `RemoveAll()` 自动注销；
  Source 提供 `Subscribe()` 时自动获得连接语义，异常回滚与析构期防重注册均已处理。
- **Channel<Msg>** — 按消息结构体类型隔离的强类型发布/订阅总线。`Publish()` 同步
  分发，回调内嵌套发布同频道消息时进入有界 FIFO 队列（默认最多排队 1024 条、单轮
  最多分发 4096 条，可由构造参数调整）；超限按断言策略处理。
- **可配置断言** — 通过 `SetAssertHandler()` 安装自定义处理器，返回
  `AssertAction::kAbort`（默认，终止进程）或 `AssertAction::kContinue`（记录后继续；
  悬垂观察者等场景会安全跳过）。

## 主要用法

### 1. 基本通知

```cpp
#include "observer_list/observer_list.h"
#include "observer_list/scoped_observation.h"

class FooObserver : public observer_list::CheckedObserver {
 public:
  void OnFoo(int value) { /* ... */ }
};

observer_list::ObserverList<FooObserver> source;
FooObserver observer;

source.AddObserver(&observer);
source.Notify(&FooObserver::OnFoo, 42);

// 推荐：RAII 自动注册/注销
observer_list::ScopedObservation<
    observer_list::ObserverList<FooObserver>, FooObserver> sub(&observer);
sub.Observe(&source);
```

`AddObserver()` 对空指针或重复注册返回 false（默认断言终止）；`RemoveObserver()`
在未注册或传入空指针时安全无操作。

### 2. 使用连接句柄

```cpp
auto conn = source.Subscribe(&observer);
conn.Disconnect();                  // 立即断开
bool active = conn.IsConnected();   // 列表销毁 / Clear() 后自动变为 false
conn.Disconnect();                  // 重复断开无副作用
```

### 3. 多源观察

```cpp
observer_list::ScopedMultiSourceObservation<
    observer_list::ObserverList<FooObserver>, FooObserver> multi(&observer);
multi.AddObservation(&source_a);
multi.AddObservation(&source_b);
multi.RemoveObservation(&source_a);
multi.RemoveAll();
```

### 4. 频道发布 / 订阅

```cpp
#include "observer_list/event_channel.h"

struct GiftMsg {
  int gift_id = 0;
  int coin = 0;
};

class GiftObserver : public observer_list::Channel<GiftMsg>::Subscriber {
 public:
  GiftObserver() { sub_.Observe(&observer_list::GetChannel<GiftMsg>()); }
  void OnEvent(const GiftMsg& msg) override { /* ... */ }

 private:
  // 声明在依赖成员之后，确保先退订再析构其余状态
  observer_list::Subscription<GiftMsg> sub_{this};
};

observer_list::GetChannel<GiftMsg>().Publish({7, 100});
```

`GetChannel<Msg>()` 是进程级不析构单例（避免静态 `Subscription` 析构顺序问题）；
如需隔离状态，可直接构造局部 `Channel<Msg>` 实例。`Subscription<Msg>` 是
`ScopedObservation<Channel<Msg>, Channel<Msg>::Subscriber>` 的别名。

## 使用约定

- **线程**：`ObserverList` 与 `Channel` 均非线程安全，注册、通知、退订须在同一线程
  （通常是 UI 线程）。`ThreadChecker` / 重入检查依赖 `OBS_DCHECK`，普通 Release 下
  默认不触发后者，但仍需遵守单线程约定。
- **Source 存活**：Source 提供 `Subscribe() -> Connection` 时可自动感知销毁；
  若第三方 Source 仅有 `AddObserver` / `RemoveObserver`，调用方必须保证 Source
  存活到 `Reset()` / `RemoveAll()` / RAII 对象析构完成。`AddObserver` 返回值仅支持
  `bool` 或 `void`，返回 `void` 时无法反馈注册被拒绝。
- **失效观察者**：`InvalidateObserver()` 永久生效，之后 `AddObserver()` 返回 false、
  `Subscribe()` 返回空连接；若析构期间可能触发同步通知，应在派生类析构起始处注销或
  调用 `InvalidateObserver()`。
- **断言与宏一致**：普通构建默认关闭 `OBS_DCHECK`，定义
  `OBSERVER_LIST_ENABLE_DCHECK` 可强制开启；同一程序的所有翻译单元应保持相同的
  `OBSERVER_LIST_DISABLE_CPP20` 与 `OBSERVER_LIST_ENABLE_DCHECK` 配置。
