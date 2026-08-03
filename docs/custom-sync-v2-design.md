# Isaac Sync V2/M3 增量设计

## 文档定位

本文只描述相对 [自定义同步 V1 实现设计](custom-sync-v1-design.md) 的增量。未在本文中明确修改的 V1 约束、wire layout、hash 规则、RVA/机器码验证和 fail-closed 原则继续有效。

V2 是工程版本而不是新 wire protocol。它以已经完成 Release 实测的 V1 M1+M2 生产骨架为基线，首次把正式握手、warmup、`FRAME_BATCH`、固定 frame store 和 custom ready gate 接入真实双机运行。V2 不执行自定义 Lua 操作，不实现 `Isaac.Sync.Send`，也不安装确定性分发 Hook。

本次 V1 Release 验收中的两份有效 JSONL 均满足：

- 事件 sequence 连续，无稳定错误码或错误事件；
- Steam backend、两 peer roster 和兼容性检查进入 `Ready`；
- online frame 正常推进；
- 卸载时输入推进 Hook 与 Steam IAT 均恢复，活动 Hook 排空后模块安全退出。

第一份日志在 roster 冻结前出现的 online frame 从 `1289` 回到 `0` 是联机会话初始化造成的正常重置，之后继续推进到 `2628`，不视为倒退故障。因此 V2 可以把当前 V1 行为作为回归基线。

## V2 支持矩阵增量

| 项目 | V2/M3 行为 |
| --- | --- |
| 工程 | 独立 `v2/IsaacSyncV2.sln`，不得引用或覆盖 `v1/` 产物 |
| 输出 | `out/v2/<Configuration>/` |
| 游戏与架构 | 与 V1 相同：仅已验证的 x86 `isaac-ng.exe` 构建 |
| 网络 | 与 V1 相同：Steam backend `2`、恰好两个 peer、每 peer 一个玩家 |
| wire protocol | 保持 `ISCS`、`protocolVersion=1` 和 V1 的七种消息类型 |
| 生产传输 | `SteamNetworking006` channel `0xFD`，可靠模式 `2`；首次真实启用 |
| manifest 启动 | Lua 显式 `Register` 后 `Start`；GUI 不提供替代入口 |
| frame record | 每 slot、每 frame 一条记录；V2 只允许 empty/no-op |
| custom gate | activation 后启用；缺记录时阻止原输入推进函数执行 |
| Lua 操作 | 不支持 `Send`，不调用 handler，不修改游戏状态 |
| 分发 Hook | 只验证 `RVA 0x5110AB`，不修改该 callsite |
| EOS、重连、本地多人、第三方 Hook | 继续不支持并 fail closed |

V2 会真实发送 channel `0xFD`，所以两端必须都使用相同的 V2 DLL 和相同 manifest。V1 生产 DLL 永远保持 DORMANT，不能作为 V2 peer；混用时 V2 必须握手超时并按激活前失败恢复原版，而不是降低协议检查。

## 工程与版本隔离

当前实现固定包含三个新项目：

- `IsaacSyncV2.Native`：C++17 Win32 DLL。
- `IsaacSyncV2.Native.Tests`：Win32 离线协议、状态机、frame store 和 gate 测试程序。
- `IsaacSyncV2.Injector`：`net8.0-windows` WinForms，`PlatformTarget=x86`。

输出文件使用带 V2 的名称，避免误选 V1 DLL：

```text
IsaacSyncV2.Native.dll
IsaacSyncV2.Native.Tests.exe
IsaacSyncV2.Injector.exe
```

Native 命名空间使用 `isaac_sync::v2`。V1 wire struct 仍保留 `SidecarHeaderV1`、`HelloPayloadV1`、`ActivatePayloadV1`、`CustomFrameOpV1` 和 `FrameBatchPrefixV1` 名称，因为其字节布局和 protocol version 没有变化。V2 不从 `v1/` 工程建立源码引用；实现时复制经验证的基线后独立演进，确保 V1 可以原样重建和复测。

DLL 继续只导出未修饰的 `IsaacSyncShutdown`。注入器只加载同目录的 `IsaacSyncV2.Native.dll`，并通过远程模块基址加本地导出 RVA 调用卸载函数。

## 运行时结构

```text
Lua callback / late-injection bootstrap
  -> Isaac.Sync.Register / Start
  -> MainThreadSyncRuntime
       ├─ ManifestRegistry
       ├─ FrozenRoster
       ├─ SessionProtocolEngine
       ├─ LocalFrameSealer
       ├─ FrameStore[2]
       └─ CustomReadyGate
  -> SteamSidecarTransport
       └─ SteamNetworking006 channel 0xFD
```

`SessionProtocolEngine` 是每个方向 message sequence 的唯一所有者。握手包和 `FRAME_BATCH` 共用同一严格递增序列，不能由 transport、handshake 和 frame sealer 各自维护序号。

V2 不创建网络线程。Steam polling、packet 校验、frame 合并、封存和 gate 都在 `RVA 0x50B8E5` 的主线程包装函数中执行。Hook 热路径只更新固定容量内存和 IPC 环，不写文件、不访问 WinForms，也不分配可变容量容器。

## 状态机增量

```text
DORMANT
  -> DISCOVERING       manifest 已冻结且 Start 已请求，等待兼容环境
  -> HELLO             开始调用 channel 0xFD，交换 HELLO/ACK
  -> WARMUP            已知 activationFrame，交换 no-op FRAME_BATCH
  -> ACTIVE            custom ready gate 生效，仍只交换 no-op
  -> STOPPING
  -> DORMANT

DISCOVERING/HELLO/WARMUP -> FAILED_PRE_ACTIVE
ACTIVE                   -> STOPPING       (有效 GOODBYE 或原版 roster 确认缩减)
ACTIVE                   -> FAILED_FATAL
```

状态规则：

1. DLL 初始化后保持 DORMANT。没有 Lua `Start()` 时，发送、available 查询和 receive 的 channel `0xFD` 调用计数都必须为零。
2. `Start()` 原子地冻结至少包含一个 entry 的 manifest。它可以在进入联机前调用，但在 backend、Steam interface 和两 peer roster 全部 Ready 前仍不得调用 `0xFD`。
3. 兼容环境 Ready 后进入 DISCOVERING；coordinator 生成 session 并发送 HELLO，responder 从进入 DISCOVERING 的首个 frame 起就调用 `Available/Read`，轮询唯一远端 peer 的首个 HELLO。若 responder 不 drain，coordinator 的 HELLO 永远无法启动握手，因此 DISCOVERING 明确属于允许 drain 的状态。
4. 收到 ACTIVATE 后进入 WARMUP，初始化 frame store 并只交换 no-op record。
5. activation commit 完成且当前 frame 到达 `activationFrame` 时进入 ACTIVE。
6. 激活前失败清空 session、队列和冻结 roster，停止一切 `0xFD` 调用并继续原版推进。相同 session 不自动重试；返回菜单或发现新的 runtime generation 后回到 DORMANT。
7. ACTIVE 后协议、frame 或身份一致性失败进入 FAILED_FATAL，禁止调用原输入推进函数，不允许静默回到原版。有效 GOODBYE，或连续两次观察到原版 roster 从两个 peer 缩减为不足两个 peer，属于原版联机会话正常结束：停止 sidecar、清空 gate 并在同一次 wrapper 中恢复原版推进。

HELLO 开始到收到有效 ACTIVATE、以及 activation barrier 的最长等待时间都固定为 10 秒，使用单调 QPC 计时。系统时间变化不得影响超时。

## 最小 Lua 启动面

### 公开 API

V2 只注册以下四项：

```lua
Isaac.Sync.Register(syncId, version, port, handler) -> true | nil, error
Isaac.Sync.Start()                                   -> true | nil, error
Isaac.Sync.IsActive()                                -> boolean
Isaac.Sync.GetLocalSlot()                            -> 0 | 1 | nil
```

`Isaac.Sync.Send` 在 V2 中必须为 `nil`，不能提供会静默丢弃操作的临时实现。它只在后续确定性分发里程碑中加入。

`Register` 的参数范围、manifest 排序与 hash 规则沿用 V1。handler 必须是普通 Lua function，V2 会用 `luaL_ref` 保存引用以验证最终 API 的注册和清理生命周期，但任何运行路径都不得通过该 handler ref 将函数取回栈顶或调用 handler。manifest 冻结后再次 Register 返回 `nil, "manifest frozen"`。

`Start` 规则：

- manifest 为空时失败；
- 首次成功调用冻结 manifest 并设置 `startRequested`；
- 重复调用只返回当前启动状态，不生成新 session；
- 它不直接发送 packet，真实 discovery 仍由下一次主线程 frame wrapper 驱动。

`IsActive` 只在状态严格等于 ACTIVE 时返回 true。`GetLocalSlot` 在 roster 冻结后返回 0 或 1，此前返回 nil。

### 晚注入与 Lua state 绑定

V2 保留对 `LuaEngine::RegisterClasses()` RVA `0x466960` 的构建特征校验，但运行时必须支持游戏已经完成类注册后的 GUI 注入。为此复用探针已经动态验证的 `lua_pcallk` IAT 边界：

1. 包装 `lua_pcallk`，只接受已确认主线程、调用返回地址 RVA `0x4729D1` 的 simulation callback。
2. 在调用原 `lua_pcallk` 前取得本次真实 `lua_State*`，创建或更新全局 `Isaac.Sync` table，再执行原 callback。因此测试 Mod 可以在该 callback 内首次看见 API。
3. 绑定完成后仍保留轻量 wrapper，用于主线程清理请求和 Lua state 变化检测；不得拦截或修改 callback 参数、返回值和错误码。
4. 若 ACTIVE 前观察到不同的 `lua_State*`，先停止 sidecar，并等待旧 state 在其下一次 pcall 中清除 C closure 和 refs；清理完成前不绑定新 state。
5. ACTIVE 后出现 state 变化立即进入 FAILED_FATAL。
6. 若旧 state 的清理无法确认，DLL 必须保持加载，不能留下指向已卸载模块的 Lua C closure。

晚注入绑定必须先用 `lua_checkstack` 预留空间，并从 registry 的 `LUA_RIDX_GLOBALS` 通过 `lua_rawgeti/lua_rawget` 取得 `Isaac`。创建、挂接和移除 `Isaac.Sync` 一律使用 `lua_rawset`，不得在尚未进入原 `lua_pcallk` 的无保护边界对 `Isaac` 调用 `lua_setfield`；后者可能触发 API 表的 `__newindex` 并让 Lua panic 直接 `abort()` 整个游戏进程。

V2 只支持一个有效游戏 Lua state。多 state 并存、Mod 热重载和无法再次进入 pcall 的旧 state 不在本里程碑兼容范围；它们必须表现为明确错误，而不是丢弃旧引用。

### Lua 卸载清理

卸载请求只设置 `luaCleanupPending`。下一次目标主线程 pcall 在调用原函数前执行：

1. 对当前 manifest 的所有 handler `luaL_unref`；
2. 把 `Isaac.Sync` 设为 nil；
3. 清空 native manifest 和 state 指针；
4. 发布 `lua_cleanup_complete` 事件。

只有清理完成后才能恢复 `lua_pcallk` IAT、frame callsite 和 Steam context IAT。若 5 秒内没有安全 pcall，`IsaacSyncShutdown` 返回拒绝卸载，DLL 保持加载。

## SteamSidecarTransport

取得 `SteamNetworking006` 后读取其前三个虚表槽：

```cpp
SendP2PPacket(interface, remoteSteamId, data, size, 2, 0xFD)
IsP2PPacketAvailable(interface, &size, 0xFD)
ReadP2PPacket(interface, buffer, capacity, &size, &remoteSteamId, 0xFD)
```

捕获时和每次进入 WARMUP/ACTIVE 的 frame wrapper 时都验证：

- interface 指针和前三个函数指针没有变化；
- 三个函数仍属于 `steamclient.dll`；
- backend 对象虚表仍为 `moduleBase + 0x7A2440`；
- remote SteamID64 仍等于冻结 roster 中的唯一远端 peer。

生产实现只缓存并直接调用原函数，绝不修改 Steam 虚表。每次 frame wrapper 最多完成 64 次成功 receive；available 返回 false 时立即停止本轮 drain。packet size 为 0、超过 512、remote 不匹配或 Read 返回的长度与 Available 不一致时按当前阶段失败。

计数定义：

- `channelFdCalls`：Send、Available 和 Read 的总调用数；
- `channelFdSends`、`channelFdPolls`、`channelFdReceives`：按函数分别计数；
- `packetsRejected`：Steam 已交付但未通过 V1 packet 校验的包；
- Start 前和 compatibility Ready 前四项调用计数必须全部为零。

## 正式握手与 activation barrier

HELLO、HELLO_ACK 和 ACTIVATE 的 payload、hash、coordinator 选择及 activation frame 公式沿用 V1。V2 对 `ACTIVATE_ACK` 增加一个不改变 wire layout 的确认回显阶段，关闭 responder 只因“已经发送 ACK”就单边 committed 的风险。

### 准备条件

进入 WARMUP 后，每端持续封存和发送 no-op frame。对本端而言，`activationFrame` 准备完成要求：

```text
local FrameStore contains activationFrame
remote FrameStore contains activationFrame
local activationFrame record has been sent successfully
```

### ACK 回显

1. responder 达到准备条件后发送一次 `ACTIVATE_ACK`，设置 `responderPrepared=true`，但仍未 committed。
2. coordinator 收到有效 ACK 后设置 `peerPrepared=true`。只有 coordinator 自身也达到准备条件时，才回显一次完全相同的 `ACTIVATE_ACK` payload。
3. coordinator 成功发送回显后设置 committed。
4. responder 收到来自 coordinator 的有效 ACK 回显后设置 committed。
5. 双方收到重复 ACK 时只允许内容完全相同；角色、hash、activation frame 或阶段不符均为握手错误。

所有 ACK 仍使用各 sender 跨消息类型的正常递增 `messageSequence`。回显不是 packet 重放，不能复用 responder 的 sequence 或原始 packet bytes。

### Barrier 行为

知道 activation frame 后，双方在每次 frame wrapper 中执行：

```text
if state == WARMUP and F < activationFrame:
    call original frame update

if state == WARMUP and F >= activationFrame and !committed:
    drain network
    do not call original frame update
    return 0

if committed and F >= activationFrame:
    state = ACTIVE
    apply CustomReady(F)
```

coordinator 可能比 responder 更早收到最后确认并先执行同一个 simulation frame；这是原 lockstep 允许的墙钟差异。关键不变量是双方都在相同的 `activationFrame` 开始 custom gate，且任何一端都不能在未接受 ACTIVATE 的情况下执行自定义操作。V2 没有非空操作，因此 activation 失败前从未改变游戏状态。

barrier 等待超过 10 秒时 best-effort 发送一次 ABORT，清空未激活 sidecar 状态，并在本次 wrapper 中恢复调用原 frame update。远端收到 ABORT 后执行相同的激活前回退。

## FrameStore 与 FRAME_BATCH

### 固定数据结构

每个 slot 使用 2048 个槽位：

```cpp
enum class FrameSlotState : uint8_t {
    Empty,
    SealedLocal,
    ReceivedRemote,
    Consumed,
};

struct FrameSlotV2 {
    uint32_t absoluteFrame;
    FrameSlotState state;
    CustomFrameOpV1 op;
};
```

实际结构必须显式初始化 padding，并以 `static_assert` 固定大小；它只在进程内使用，不直接上网。查找必须同时比较 `absoluteFrame` 和 state，禁止仅以 `frame % 2048` 判断命中。

每个 store 维护：

- `sealedThrough`：本地已经永久封存的最大连续 frame；
- `receivedThrough`：远端已经连续存在的最大 frame，不等于最高观察 frame；
- `consumedThrough`：成功推进后已经释放的最大 frame；
- `highestObserved`：仅用于窗口和诊断。

未初始化值在 native 内部使用独立 bool，不把 `UINT32_MAX` 当作可参与普通 frame 算术的哨兵。

### Warmup 初始化和封存

首次进入 WARMUP、当前 online frame 为 `F` 时：

- 清空两个 store；
- `nextLocalFrame=F`；
- 封存 `[F, F+leadFrames]`；
- 每条记录固定为 `{port=0, opcode=0, payload=0}`；
- 按连续 frame、每批最多 16 条立即发送。

后续每次 wrapper 在 drain 后执行：

```text
sealTarget = F + leadFrames
while nextLocalFrame <= sealTarget:
    seal no-op(nextLocalFrame)
    nextLocalFrame++
send each newly sealed record exactly once
```

整数加法先做溢出检查。`sealTarget` 超过当前 frame 加 1024、环槽仍保存未消费的不同 absolute frame、或发送队列无法在固定上限内表示时按当前阶段失败。

stall 重试同一 `F` 时，`nextLocalFrame` 和 `sealedThrough` 已经超过相同 target，因此不会生成 batch、不会递增 message sequence，也不会重复 Send。

### Batch 接收

`FRAME_BATCH` 继续使用 V1 的 8 字节 prefix 和最多 16 个 8 字节 record。校验顺序：

1. packet 公共 header、session、sender、message sequence 和 CRC；
2. payload 至少包含 prefix，且精确等于 `8 + recordCount*8`；
3. `recordCount` 为 `1..16`、`recordSize=8`；
4. `firstFrame + recordCount - 1` 无溢出并位于 `[F-32, F+1024]`；
5. V2 每条 op 必须严格等于 `{0,0,0}`；
6. 写入 remote store。

同一 absolute frame 的完全相同记录计入 `duplicateRecords` 后忽略。内容不同、槽位仍被另一个未消费 absolute frame 占用、已消费 frame 再次出现或 batch 内 frame 重叠冲突均按当前阶段失败。

V2 不主动重传 application packet；Steam reliable transport 负责可靠有序交付。完全相同 frame duplicate 仍需被安全处理，以覆盖未来重传和错误注入测试。

## Custom ready gate

`RVA 0x50B8E5` 的包装流程固定为：

```text
FrameUpdateHook(F)
  -> validate runtime generation / Steam function ownership
  -> if HELLO/WARMUP/ACTIVE: drain up to 64 channel 0xFD packets
  -> if WARMUP/ACTIVE: seal and send through F+12
  -> activation barrier check
  -> if ACTIVE and !CustomReady(F): return 0
  -> call original RVA 0x510980
  -> if original returned success and frame became F+1:
         mark both records for F consumed
  -> otherwise retain records unchanged
```

```cpp
bool CustomReady(uint32_t frame) {
    return localStore.Contains(frame) && remoteStore.Contains(frame);
}
```

行为组合：

| custom 状态 | 原版调用 | 结果 |
| --- | --- | --- |
| DORMANT/DISCOVERING/HELLO | 总是调用 | 完全透明 |
| WARMUP 且早于 activation | 总是调用 | 只预热队列 |
| activation barrier 未 committed | 不调用 | 返回 0，继续 drain/seal |
| ACTIVE、custom 未 ready | 不调用 | 返回 0，记录 stall |
| ACTIVE、custom ready、base 未 ready | 调用且原函数返回 0 | 不消费 custom record |
| ACTIVE、custom 与 base 都 ready | 调用且推进到 F+1 | 消费两个 slot 的 F |

ACTIVE 下同一 frame 首次缺失时记录 QPC 起点。每次重试只增加 retry count；恢复后发布一条包含持续时间的结束事件。连续 5 秒仍缺失时进入 FAILED_FATAL，之后所有 frame wrapper 都返回 0。

V2 不修改 `RVA 0x5110AB`，也不调用任何 Lua handler。构建校验仍验证该位置，确保后续 M4 使用的基线没有漂移。

## IPC ABI 2 与 GUI

共享映射改为：

```text
name: Local\IsaacSyncV2.<pid>
magic: ISV2
abiVersion: 2
eventCapacity: 4096
```

`SharedControlBlockV2` 使用 `#pragma pack(push, 8)`，所有跨 C++/C# 字段固定宽度，并对总大小和关键 offset 做 native `static_assert` 与 C# self-test。除 V1 字段外增加：

- flags：`LuaBound`、`StartRequested`、`ManifestFrozen`、`SessionBound`、`Coordinator`、`ActivationCommitted`、`LuaCleanupPending`；
- manifest entry count、完整 manifest hash；
- session ID、activation frame；
- local `sealedThrough`、remote `receivedThrough`、`consumedThrough`；
- channel `0xFD` calls/send/poll/receive；
- packet sent/received/rejected；
- batch sent/received、record sent/received、duplicate record；
- current stall frame、retry count、累计和最长 stall 毫秒；
- handler invocation count，V2 验收值必须为 0。

SteamID64 仍只通过六位 token 展示。JSONL 不写完整 SteamID64，session 只写截断值。

新增事件类型：

- `lua_bound`、`lua_manifest_frozen`、`lua_cleanup_complete`；
- `sync_state_change`、`sync_handshake`、`activation_barrier`；
- `sync_frame_send`、`sync_frame_receive`；
- `sync_ready_stall_begin`、`sync_ready_stall_end`；
- `sync_failure`、`sync_summary`。

新增稳定错误码在现有数值之后追加，不重排 V1 值：

| 值 | 名称 | 阶段 |
| ---: | --- | --- |
| 110 | `HandshakeTimeout` | pre-active |
| 111 | `ActivationBarrierTimeout` | pre-active |
| 112 | `ActivationCommitMismatch` | pre-active |
| 120 | `FrameBatchSize` | 按当前状态 |
| 121 | `FrameWindow` | 按当前状态 |
| 122 | `FrameConflict` | 按当前状态 |
| 123 | `NonEmptyOperationUnsupported` | 按当前状态 |
| 124 | `FrameStoreCapacity` | 按当前状态 |
| 125 | `FrameReadyTimeout` | fatal |
| 126 | `FrameStateViolation` | 按当前状态 |
| 200 | `LuaRuntimeUnavailable` | pre-active |
| 201 | `LuaRegistrationFailed` | pre-active |
| 202 | `LuaArgumentInvalid` | Lua 调用错误 |
| 203 | `ManifestFrozen` | Lua 调用错误 |
| 204 | `LuaStateChanged` | pre-active/fatal |
| 205 | `LuaCleanupUnsafe` | 拒绝卸载 |
| 206 | `HandlerInvokedUnexpectedly` | fatal |
| 300 | `SteamFunctionsChanged` | pre-active/fatal |

GUI 继续 250 ms 异步轮询，增加状态、manifest、session 截断、activation frame、frame store、packet/batch/record 和 stall 面板。GUI 不提供 Start、Stop、arm、session 输入、manifest 编辑或非空操作测试按钮；正式启动只能来自 Lua。

注入器还提供两个不出现在 GUI 中的命令行入口：

```text
IsaacSyncV2.Injector.exe --test-delay <pid> <1..1000ms>
IsaacSyncV2.Injector.exe --analyze-pair <hostA.jsonl> <hostB.jsonl>
```

`--test-delay` 只写 ABI 2 中的 `testDelayMs` 和新的 `testCommandSequence`，随后等待 `testAckSequence`。Native 仅在固定 smoke manifest、状态严格为 ACTIVE、毫秒值合法且前一命令已确认时接受；一次命令只暂停 receive drain 一个指定时段，不暂停 Send、原版 channel `0` 或 UI。GUI 不暴露此命令。2 秒内无 ack、错误 manifest、非 ACTIVE、非法范围或未确认命令都不改变运行时，并返回非零退出码。

`--analyze-pair` 按 session token、发送者 token、message sequence、kind、CRC 与 frame range 配对两份 V2 JSONL。退出码 `0` 为通过、`1` 为验收不匹配、`2` 为参数/文件错误；它不复用旧 PING 分析器。

关闭 GUI 时若 DLL 仍加载继续警告但不强制卸载。ACTIVE、FAILED_FATAL、Lua cleanup 未完成或 Hook 未排空时，卸载按钮显示 native 返回的稳定错误和恢复建议。

## 失败与生命周期

激活前以下故障清空 sidecar 并继续原版：

- Steam send/poll/read 失败或函数所有者变化；
- HELLO、ACTIVATE、ACK 回显或 barrier 超时；
- packet、manifest、roster、session、sequence 或 frame batch 不匹配；
- 收到非 empty record；
- Lua state 在清理前发生变化。

ACTIVE 后协议、transport、frame store、Lua state、非法 roster 或冻结 peer 身份被替换仍全部 fatal。进入 FAILED_FATAL 时 best-effort 发送至多一次 ABORT，随后停止全部 channel `0xFD` Send/Available/Read；frame wrapper 始终返回 0，要求用户退出当前联机局。这样失败后的四类调用计数保持不变，诊断只依赖进入失败前已写入的事件。

正常退出不是一致性失败。主动结束方在仍能观察到 session generation 切换时 best-effort 发送一次空 payload GOODBYE；接收方验证 session、sender、sequence 与 CRC 后进入 STOPPING。即使 GOODBYE 因进程退出没有送达，剩余方连续两次读到原版 roster 少于两个 peer 时也执行相同清理，并立即放行原版 frame update。单次短暂 roster 读取失败只进入 pending，不结束 sidecar；两个不同但仍完整的 peer、超过两人、重复或无效身份仍按 fatal 处理。

runtime generation 仍由以下成员组成：

```text
manager pointer + Steam interface pointer + sorted roster + Lua state + sessionId
```

网络 session 与 Lua manifest 使用不同生命周期。正常返回菜单、收到 GOODBYE 或确认原版 roster 缩减时，停止 sidecar 并清空 session/frame store，但同一 `lua_State*` 上已经冻结的 manifest、handler registry refs 与 Start 意图保持有效；新的双 peer roster Ready 后自动创建全新的 sessionId 并重新握手，不要求 Mod 再次 Register/Start。只有 Lua state 更换、显式 DLL 卸载或无法继续信任旧 Lua 引用时，才在主线程 Lua pcall 中释放 refs。V2 不把下一局视为断线重连，也不复用旧 sessionId、sequence 或 frame store。

正常结束时保留最近一个已绑定 session 的 tombstone：旧 sessionId、冻结远端 SteamID64 和下一条预期 receive sequence。下一局开始 drain 后，只有同时匹配该 tombstone 且能通过 wire layout、sender、sequence 与 CRC 校验的旧 `0xFD` 残留包才会被记录并丢弃；未知 sessionId、错误 sequence 或损坏 CRC 仍交给当前状态机并按协议失败。tombstone 在再下一次正常结束时替换，不参与 handshake hash，也不允许旧 FRAME_BATCH 写入新 FrameStore。

卸载顺序固定为：

1. 拒绝 ACTIVE/FAILED_FATAL 卸载；
2. 请求并确认 Lua 主线程清理；
3. 停止 sidecar，恢复 `lua_pcallk` 与 Steam context IAT；
4. 恢复仍由本 DLL 持有的 frame call displacement；
5. 刷新 instruction cache；
6. 等待活动 Hook 连续 100 ms 为零；
7. 关闭 IPC view/handle 并释放 DLL。

任一步无法证明安全时返回拒绝，不进行部分强制卸载。

## 最小验收 Mod

当前实现随附：

```text
v2/test-mod/isaac-sync-v2-m3-smoke/
├─ metadata.xml
└─ main.lua
```

固定 manifest：

```text
syncId = "dev.isaacsync.v2.m3-smoke"
version = 1
port = 0x1201
```

Mod 在 `MC_POST_UPDATE` 中等待 `Isaac.Sync.Register` 出现，只执行一次 Register 和 Start。handler 若被调用立即抛出 `V2 M3 handler must not run`，使任何意外分发直接暴露；正常验收中 invocation count 必须始终为 0。

Mod 只在状态变化时输出：API ready、registered、Start requested、ACTIVE、local slot 和 session ended。它不生成随机数、不读取本地时间、不创建实体、不修改角色或房间状态。两端必须安装完全相同的 Mod 文件。

## 离线测试要求

### Wire 与 transport

- V1 所有 golden vector 必须原样通过，证明 layout、magic 和 protocol version 未改变。
- mock Steam interface 验证 channel `0xFD`、可靠模式 `2`、remote SteamID 和最大 64 packet drain。
- Start 前、manifest 为空、Lua bootstrap 失败和 compatibility 未 Ready 时所有 `0xFD` 计数为 0。
- Steam interface/vtable/function owner 变化按 pre-active/fatal 阶段分类。

### Handshake 与 barrier

- 双 endpoint 完整执行 HELLO/ACK、ACTIVATE、responder ACK、coordinator ACK echo。
- coordinator 在自身 activation records 未 Ready 时不得提前 echo。
- responder 发送 ACK 后仍不得 committed；只有收到 echo 才 committed。
- 任一端在 barrier 未 committed 时不调用 base frame update。
- 10 秒超时发送至多一次 ABORT，并在未执行操作的前提下恢复原版。
- 错误角色 ACK、重复内容冲突、错误 hash/frame/session/sequence 全部拒绝。

### FrameStore 与 gate

- 1、16、17 条连续记录的 batch 切分和最大 184 字节 packet。
- 初始化 seal、逐 frame seal、frame stall 重试和 uint32 溢出。
- 相同 duplicate 忽略、不同 duplicate 冲突、环槽覆盖、过期、future window 和容量耗尽。
- warmup 非 empty 为 pre-active failure，ACTIVE 非 empty 为 fatal。
- custom ready/base not-ready 的四种组合和只在成功推进后消费。
- 当前 frame 连续缺失 5 秒进入 fatal；恢复前 seal/send/message sequence 不重复。
- ACTIVE 下有效 GOODBYE 进入 STOPPING 而不是 FAILED_FATAL；roster 单次缺失保持 pending，连续两次缺失确认正常结束。

### Lua 与 IPC

- 四项 API 的类型、范围、重复调用和 manifest freeze。
- `Isaac.Sync.Send == nil`，handler invocation count 恒为 0。
- 晚注入首次 pcall 绑定、错误线程/返回地址忽略、state 变化和安全清理拒绝。
- 同一 Lua state 的正常 session 结束保留 manifest、handler refs 与 Start 意图；下一次双 peer Ready 自动以新 sessionId 重启握手。
- C++/C# 对 IPC ABI 2 的 size、offset、flags、错误码和 4096 项事件环一致。
- GUI 重启后可重连现有映射并从正确 sequence 继续转存 JSONL。

## 真实双机验收

两端都使用 Release|Win32 V2、相同游戏构建和验收 Mod：

1. 注入后、Mod 调用 Start 前观察至少 60 秒，`channelFdCalls==0`。
2. 双方 Start 后 build、roster、manifest、session、activation frame 和 coordinator 结论一致。
3. 完成 ACK 回显，并在同一 activation frame 进入 ACTIVE。
4. 连续运行至少 3000 个 ACTIVE frame；每个 slot/frame 恰好一条 no-op，key 无缺口、冲突或未解释 duplicate。
5. 分别注入至少三段 250 ms 的 sidecar receive 延迟。stall 期间 frame 不变、原函数和 dispatch candidate 都不执行、seal/send/sequence 不重复；恢复后从同一 frame 继续。
6. 原版 channel `0` 的调用参数、成功率和 payload 保持原样；`0xFD` 只包含合法 ISCS packet，Steam 虚表始终未修改。
7. Lua handler invocation count 两端都为 0，游戏状态不因测试 Mod 改变。
8. manifest mismatch、非 empty record、错误 CRC 和 Steam 函数变化分别验证 pre-active 或 fatal 行为；任一方正常退出联机时，另一方确认 roster 缩减或收到 GOODBYE 后停止 sidecar，原版退出流程不得被 gate 卡住。
9. 第一局返回菜单后只清空 session/frame store，保留同一 Lua state 的 manifest；不重复调用 Register/Start 即进入第二局，确认使用新 sessionId 再次 ACTIVE 并恢复收发。第二局结束后执行安全卸载，确认 Lua refs、目标模块、frame callsite 与 IAT 均已清理或恢复。

V2 双日志分析器只分析新的正式协议，不移植旧 active PING 语义。它按 session、sender Steam token、message sequence、kind、CRC 和 frame range 做两个方向的逐包配对，并验证：

- JSONL sequence 无缺口；
- 两端 packet、batch 和 record 一一对应；
- activation frame、barrier stall 与 ACTIVE 切换一致；
- 每个成功 frame 的 seal、ready、base result 和 consume 关系唯一；
- channel `0` 中没有 ISCS，channel `0xFD` 中没有未知 payload；
- handler invocation、Steam vtable mutation 和恢复失败均为 0。

## V2 不包含的内容

以下能力继续留给 M4/M5 或新 wire protocol：

- `Isaac.Sync.Send` 和非 empty `CustomFrameOp`；
- `RVA 0x5110AB` 的确定性 Lua handler 分发；
- 多操作排序、字符串/table payload 或请求-响应抽象；
- Steam 断线重连、中途加入、本地多人，以及跨远端或跨进程的持久 tombstone 状态恢复；
- EOS backend `3`；
- TractorBeam 或其他网络 Hook 协作；
- 多 Lua state、Mod 热重载和无法进入安全 pcall 的强制清理。

这些能力不得通过 GUI 开关、硬编码 manifest 或临时 packet 绕过 V2 的正式 Register/Start、握手和 activation barrier。
