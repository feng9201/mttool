# observer_list_modern

对 Chromium 最新 `base/observer_list.h` 逻辑的 **C++17/C++20 双轨复刻**（header-only 库 + CMake 管理 + demo 自检）。
同一份源码：编译器支持 C++20 时走 concepts/ranges 路径，否则自动降级为 SFINAE 路径，语义完全一致。

## 计划背景

评估结论：最新逻辑约 90%+ 可用原生 C++17 实现，
仅 5 处需舍弃/降级（`raw_ptr`/MiraclePtr、`DUMP_WILL_BE_*` 灰度、SequenceChecker、concepts 报错质量、DCHECK 注册栈符号化）。

## 目录结构

```
observer_list_modern/
├── CMakeLists.txt                  # 独立工程（支持安装导出与测试分离）
├── build.bat                       # Windows 一键构建与自检脚本
├── cmake/
│   └── observer_list_modernConfig.cmake.in
├── PLAN.md                         # 多源版增强计划
├── include/observer_list/
│   ├── port.h                      # C++20 探测宏 + CHECK/DCHECK 断言宏（可配置裁决）
│   ├── observer_list_types.h       # CheckedObserver（延迟 Lifetime）+ Connection 句柄
│   ├── observer_list_internal.h    # WeakLinkNode 侵入式链表节点 + 存储适配器
│   ├── observer_list.h             # ObserverList 主体（Notify 双轨实现）
│   ├── scoped_observation.h        # ScopedObservation / ScopedMultiSourceObservation RAII
│   └── event_channel.h             # Channel<Msg> typed EventBus（含嵌套发布排队）
├── demo/
│   └── main.cpp                    # 使用 demo + 自检（140 项检查）
└── tests/
    ├── header_*.cpp                # 各头文件独立首个 #include 编译检查
    └── regression_test.cpp         # 独立回归测试与默认 abort 进程终止测试
```

## 双轨机制

1. **编译期探测（port.h）**：兼容 MSVC 的 `_MSVC_LANG`，`OBS_CXX_LANG >= 202002L` 且未定义
   `OBSERVER_LIST_DISABLE_CPP20` 时启用 `OBS_HAS_CPP20`。
2. **CMake 探针**：`check_cxx_source_compiles` 用最小 `concept` 用例探测编译器真实支持，
   比只看版本号可靠；`OBSERVER_LIST_CXX_STANDARD=auto|17|20` 可强制。
3. **`Notify()` 双轨**（其余代码两个标准共享）：

```cpp
#ifdef OBS_HAS_CPP20
  template <typename Method, typename... Args>
    requires std::invocable<Method&, ObserverType*, const Args&...>
  void Notify(Method&& m, const Args&... args);
#else
  template <typename Method, typename... Args,
            typename = std::enable_if_t<
                std::is_invocable_v<Method&, ObserverType*, const Args&...>>>
  void Notify(Method&& m, const Args&... args);
#endif
```

`Compact()` 在两种标准下均单遍保序压缩，清理结束后再报告悬垂观察者。

## 保留的 Chromium 最新机制

| 机制 | 说明 |
|---|---|
| `live_iterators_` 侵入式链表 | 替代旧版 `notify_depth_` 计数；迭代器存活期注册 `WeakLinkNode` |
| `MarkForRemoval()` 延迟删除 | 迭代中删除只标记，最后一个迭代器析构时 `Compact()` 真正清除 |
| `ObserverListPolicy::kAll / kExistingOnly` | 通知期间新增观察者是否本轮收到（对齐新版 enum class 命名） |
| `ObserverListReentrancy` | 默认禁重入（DCHECK 拦截）+ `GetReentrantRange()` 逃生口 |
| range-for 迭代器 | 标准前向迭代器，替代 `FOR_EACH_OBSERVER` 宏（宏已在 Chromium 移除） |
| `Notify(&Observer::OnFoo, args...)` | 成员函数指针及可移动 callable 批量通知，带编译期签名检查 |
| CheckedObserver 防悬垂 | 观察者按需延迟创建 `Lifetime`（`shared_ptr<atomic_bool>`），适配器持 `weak_ptr`；支持 `InvalidateObserver()` 提前失效 |
| `Connection` | 只可移动 RAII 连接句柄（`Subscribe()` 返回），含独立注册 ID，感知 Source 析构与 `Clear()` |
| `ScopedObservation` | 构造保存 observer、`Observe()` 注册 / 析构注销；支持 `Subscribe()` 源自动感知失效与身份隔离 |
| `ScopedMultiSourceObservation` | 多源 RAII：一个观察者同时观察多个 source（单个 `std::map` 保存连接），`RemoveAll` 安全交换遍历、异常回滚与析构期防重注册 |
| `check_empty` | 析构时断言列表为空 |
| `::Unchecked` 别名 | 不继承 CheckedObserver 的旧式观察者退回裸指针 |

## EventChannel：typed EventBus（替代 NotificationService）

NotificationService（`int` 频道号 + `void*` details）在 Chromium main 已被整体删除（`base/notification/notification_service.h` 已 404）。
`event_channel.h` 提供等价的"按消息类型发布/订阅"能力，但全部强类型化：

```cpp
#include "observer_list/event_channel.h"

struct GiftMsg {
  int gift_id = 0;
  int coin = 0;
};

class GiftObserver : public observer_list::Channel<GiftMsg>::Subscriber {
 public:
  GiftObserver() {
    sub_.Observe(&observer_list::GetChannel<GiftMsg>());
  }
  void OnEvent(const GiftMsg& msg) override {
    (void)msg;
  }

 private:
  // 声明在依赖成员之后，确保先退订再析构其余状态
  observer_list::Subscription<GiftMsg> sub_{this};
};

int main() {
  GiftObserver observer;
  observer_list::GetChannel<GiftMsg>().Publish({7, 100});
  return 0;
}
```

| 维度 | NotificationService | `Channel<Msg>` |
|---|---|---|
| 消息标识 | `int` 常量（枚举顺序敏感） | 消息结构体类型（编译期） |
| 载荷 | `Details<T>(void*)` 强转 | `OnEvent(const Msg&)` 签名检查 |
| 解耦方式 | 全局总线 + 集中常量表 | 每类型一条频道，双方只共享结构体定义 |
| 注销 | `NotificationRegistrar` 手动管理 | `Subscription<Msg>` RAII |
| 防悬垂 | 依赖单例存活期覆盖 | CheckedObserver CHECK-on-dangling |

`GetChannel<Msg>()` 是进程级不析构单例（`new` 分配，进程结束时由系统回收），
避免静态/全局 `Subscription<Msg>` 晚于函数局部静态频道析构时在 `Reset()` 中访问已销毁频道。
若需在多 DLL 间共享同一频道，应由单一模块显式导出频道访问入口；测试建议直接构造局部 `Channel<Msg>` 实例以保持隔离。`Channel<Msg>::Publish()` 对回调内的嵌套同频道发布采用有界 FIFO 排队。默认最多排队 1024 条，单轮最多分发 4096 条（含外层，传 0 按 1 处理）。两个上限可由构造参数分别设置。超限默认中止，使用 kContinue 时队满拒绝新消息，达到总量上限则丢弃剩余消息。异常或频道销毁会结束本轮并清空队列。嵌套发布不可复制消息时须传右值。

多源 size() 和 GetSourcesForTest() 会清理已断开连接，后者返回集合快照。也可手动调用 PruneDisconnected()。InvalidateObserver() 永久生效，后续 AddObserver 返回 false，Subscribe 返回空连接。

## 使用契约与边界说明

- **Source 存活要求**：若 `Source` 提供 `Subscribe(Observer*) -> Connection`（如 `ObserverList`、`Channel`），`ScopedObservation` / `ScopedMultiSourceObservation` 可自动感知 Source 析构、`Clear()` 及注册代次；若第三方 `Source` 仅提供 `AddObserver` / `RemoveObserver`，调用方必须保证 Source 活到 `Reset()` / `RemoveAll()` / 析构完成。
- **`void` 注册返回值限制**：`AddObserverChecked` 仅允许 `AddObserver` 返回 `bool` 或 `void`。若第三方 Source 返回 `void` 且在重复注册时静默忽略，RAII 句柄无法感知注册失败，建议优先返回 `bool` 或提供 `Subscribe()`。
- **自定义断言回调约束**：`SetAssertHandler()` 注册的处理器仅允许记录日志并返回 `AssertAction::kAbort` 或 `kContinue`，禁止抛异常、递归触发断言（`HandleAssert` 已内置递归保护并中止）以及在回调内修改/销毁正在检查的列表。
- **计数修正时机**：`RemoveObserver()` / `Connection::Disconnect()` 立即递减 `size()`；`Clear()` 立即归零；未注销而静默析构的 `CheckedObserver` 在迭代跳过或最后一个迭代器析构执行 `Compact()` 时清理并最终对账 `size()`。
- **Release 行为**：普通 Release（未定义 `OBSERVER_LIST_ENABLE_DCHECK`）默认关闭 `OBS_DCHECK`，因此 `ObserverListReentrancy::kDisallow` 与 `ThreadChecker` 仅在 Debug 或显式开启 DCHECK 时触发断言；`Channel<Msg>::Publish()` 的嵌套排队在普通 Release 下同样生效，不会因无 DCHECK 而无限递归爆栈。
- **多目标与 ODR**：同一程序内所有翻译单元应保持相同的 `OBSERVER_LIST_DISABLE_CPP20` 与 `OBSERVER_LIST_ENABLE_DCHECK` 宏配置。

## Review 修复记录

初版实现 review 后发现并修复 3 处边界正确性缺陷（均有对应 demo 场景背书）：

1. **迭代器在列表析构后使用 UAF**（[12]）：`Iter` 曾同时持有弱链接与裸指针，
   裸指针不随列表析构失效 → 所有访问改经 `WeakLinkNode` 判活，列表先析构后迭代器表现为 end
2. **`IsEqual` 只比裸指针**（[13]）：同地址 ABA 误判重复注册、迭代中移除后无法立即重注册
   → `IsEqual` 增加存活判断（排除已标记删除与悬垂槽）
3. **`ThreadChecker` 语义偏差**（[14]）：曾构造即绑定线程且 detach 后永真
   → 对齐 Chromium：构造即 detach、首次使用绑定，允许"构造在 A、使用在 B"

### 第二轮边界加固（深度 review 后）

4. **空指针防护**：`AddObserver` / `ScopedObservation::Observe` /
   `ScopedMultiSourceObservation::AddObservation` 对空指针断言后安全返回；
   `RemoveObserver(nullptr)` 与 `HasObserver(nullptr)` 一致为无操作；
   `RawObserverAdapter::IsEqual` 不再命中 `MarkForRemoval` 后的空槽
5. **悬垂/失效解引用防护**：`CheckedObserverAdapter::Get` 在槽已标记/悬垂时返回
   `nullptr`，不再在 `kContinue` 下返回已析构对象指针；`Iter` 解引用失效槽或已析构
   列表时报告后终止，消除空指针解引用（列表析构后仅比较/`++` 表现为 end）
6. **`Notify` 约束与实现一致**：实现改为 `std::invoke(method, &observer, args...)`，
   与 `std::invocable<Method, ObserverType*, const Args&...>` 一致，自由函数/lambda
   以 `ObserverType*` 为参数可正常通过编译
7. **RAII 注册状态一致**：`AddObserver` 返回 `bool`（空指针/重复注册返回 false）；
   `ScopedObservation` / `ScopedMultiSourceObservation` 仅在源接受注册后记录，
   避免注册被 `kContinue` 忽略后析构误删同一观察者的已有注册
8. **静态生命周期与线程检查**：`GetChannel` 改为进程级不析构单例，消除静态
   `Subscription` 析构顺序 UAF；`ThreadChecker` 不再被 `OBS_DCHECK` 短路，
   Release 下仍完成首次使用绑定（仅断言结果受 DCHECK 控制）

## 断言行为可配置（对 Chromium 的增强）

Chromium 的 `CHECK` 直接崩溃。本库经 `SetAssertHandler()` 允许安装自定义裁决：

- `AssertAction::kAbort` —— 等价 Chromium：直接终止进程
- `AssertAction::kContinue` —— 记录后继续；**悬垂观察者被"吞断言"时安全跳过该槽位**，
  不解引用已析构对象；`Compact()` 清理悬垂槽并对账 `observers_count_`，计数不漂移

demo 用 `kContinue` 验证悬垂检测与重入断言（断言计数 +1 后安全继续）：悬垂槽在迭代中
被跳过、重入嵌套迭代仍安全完成。解引用失效迭代器/已标记槽没有安全返回值，
无论裁决如何均报告后终止。

## 明确舍弃项（承接评估结论）

1. `raw_ptr<>` / MiraclePtr 悬垂保护（`::Unchecked` 路径退化为裸指针 = 旧版行为；默认路径不依赖它）
2. `DUMP_WILL_BE_*` 灰度机制（直接 CHECK；demo 变体强制 `OBSERVER_LIST_ENABLE_DCHECK` 在 Release 下也生效）
3. SequenceChecker（退化为 `std::thread::id` 线程粒度检查；单线程使用场景下等价；
   线程检查仅在启用 DCHECK 的构建生效，Release 下 ThreadChecker 仍完成首次使用绑定但不主动报告）
4. DCHECK 构建下的注册栈符号化
5. `NotifyAllowReentrancyUntriaged`、`UncheckedAndDanglingUntriaged` 等 Chromium 存量治理专用别名
6. ThreadSafe 版（本工程观察者全在 UI 线程，列为后续扩展）

## 构建与验证

```powershell
cmake -S observer_list_modern -B observer_list_modern/build
cmake --build observer_list_modern/build --config Debug
ctest --test-dir observer_list_modern/build -C Debug --output-on-failure
```

或直接运行 Windows 一键脚本：

```powershell
.\build.bat clean
.\build.bat release
```

- `OBSERVER_LIST_CXX_STANDARD=auto|17|20`：控制库及变体标准；设为 `17` 时向 `observer_list_modern` 统一传递 `OBSERVER_LIST_DISABLE_CPP20`。
- 变体与测试分离：
  - `demo_cpp17` / `demo_cpp20`：强制开启 `OBSERVER_LIST_ENABLE_DCHECK`，覆盖 140 项演示与边界自检。
  - `regression_cpp17` / `regression_cpp20`：不强制开启 DCHECK，真实覆盖普通 Release 语义、6 个头文件独立编译、不可复制 callable 与 `Channel` 嵌套排队。
  - `death_*`：独立子进程验证默认 `AssertAction::kAbort` 在悬垂、重复注册与解引用失效迭代器时正确终止进程。
- 支持 `cmake --install build --prefix <dir>` 导出 `observer_list_modern::observer_list_modern` 包配置。

## demo 自检覆盖（140 项）

1. 当前编译路径打印（C++20 / C++17）
2. `Notify` 基本通知 / 重复注册拦截 / 空指针安全 / 自由函数对象通知（断言计数 +1，计数不变）
3. 回调中自注销（其余观察者照常收到，计数正确收敛）
4. 通知中新增观察者：`kAll` 本轮收到 vs `kExistingOnly` 本轮不收、下轮收到
5. `ScopedObservation` RAII + `GetSource/GetObserver/IsObservingSource` 查询接口
6. range-for 手动迭代（各观察者传不同参数）
7. 重入：默认禁重入被检测（断言 +1，嵌套迭代仍安全完成）；`GetReentrantRange()` 零断言
8. 悬垂观察者：迭代时被检测（`kContinue` 跳过悬垂槽，幸存者照常收到，`Compact` 修正计数）
9. `Unchecked` 裸指针列表（旧式观察者兼容路径）
10. `check_empty` 析构断言（干净路径无断言；故意不注销时触发断言计数 +1）
11. `ScopedMultiSourceObservation` 多源注册/重复 Add 拦截/跨源通知互不干扰/单移除/移除未观察源静默/析构全注销
12. `Channel<Msg>` typed pub/sub：双订阅者收完整强类型载荷、频道按类型隔离、单点 `Reset()` 退订、析构自动退订、悬垂订阅者检测
13. 列表析构后迭代器判活：比较/`++` 表现为 end、无 UAF；解引用失效迭代器由 `Iter` 断言后终止
14. 同地址 ABA 不误判重复注册（悬垂槽存活判断）+ 迭代中移除后立即重注册
15. `ThreadChecker` 首次使用绑定（主线程构造、工作线程使用零误报）
16. P0/P1 专项回归：Source 先销毁安全、`AssertHandler` 重入/扩容安全、`RemoveAll` 重入与析构防重注册、`InvalidateObserver()` 提前失效、`Clear()` 后旧句柄隔离、失败回滚、`std::addressof`、快照迭代器比较与 `ReentrantRange`、全入口 `ThreadChecker` 覆盖
