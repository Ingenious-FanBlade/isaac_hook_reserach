# Isaac Sync V2/M4 确定性 Lua 操作分发设计

## 文档定位

本文只描述相对 [V2/M3 增量设计](custom-sync-v2-design.md) 的 M4 改动。除非本文明确替换，V1 的目标映像、机器码校验、Steam roster、fail-closed 原则、wire 编码规则和 V2/M3 已验证的正常会话结束/tombstone 规则继续有效。

M4 的目标是首次让两个安装相同 DLL 与 Mod 的 Steam peer，在同一个 simulation frame、相同顺序执行固定整数 Lua 操作。它不是通用 Mod 联机层：不支持多操作排序、变量长度 payload、请求/响应、EOS、重连、中途加入、本地多人或第三方 Steam Hook。

M3 的 no-op ready gate、3000-frame 连续运行、延迟恢复、正常退出联机和重新建局均为已通过的回归基线。M4 必须在不改变这些行为的前提下添加非空记录与 handler 分发。

## 支持矩阵与隔离

| 项目 | M4 行为 |
| --- | --- |
| 工程 | 继续使用 `v2/IsaacSyncV2.sln` 和既有三个项目；不新建 V3 solution |
| 输出 | `out/M4/<Configuration>/`；不得覆盖 `out/v2/` 的 M3 产物 |
| DLL/GUI 名称 | 保持 `IsaacSyncV2.Native.dll`、`IsaacSyncV2.Injector.exe`，以输出目录和 IPC ABI 区分 M3 |
| Native 命名空间 | 继续为 `isaac_sync::v2` |
| 游戏与网络 | 已验证 x86 `isaac-ng.exe`、Steam backend `2`、恰好两个 peer、每 peer 一个玩家 |
| sidecar transport | `SteamNetworking006`、可靠模式 `2`、channel `0xFD`；不修改 Steam 虚表或原版 channel `0` |
| wire layout | 保持 `ISCS`、7 个 message kind、48-byte header、108-byte HELLO、40-byte ACTIVATE、8-byte record/prefix 与 184-byte 最大包 |
| protocol version | 固定为 `2`；M3 的 `protocolVersion=1` 不兼容 |
| IPC | ABI `3`，映射 `Local\\IsaacSyncV2.M4.<pid>`，独立 magic `ISM4` |
| 操作上限 | 每个 local slot 每个 absolute frame 最多一条固定 8-byte 操作 |

M4 仍使用 channel `0xFD`。因此不能通过「一端 M3、一端 M4」来测试协议不匹配：已经 ACTIVE 的 M3 可能将 protocol v2 包视为 fatal packet error。每次联机前，双方都必须先退出旧会话，再从 `out/M4` 部署同一 Release DLL、GUI 和测试 Mod；GUI 要显示“双方必须均为 M4/protocol v2”的固定提示。DLL/Mod mismatch 不得通过降级、忽略 packet 或临时改用 M3 语义继续运行。

`protocolVersion=2` 只改变 header 中现有的 16-bit 常量，不改变结构字节布局。HELLO、ACTIVATE handshake hash 与 build fingerprint 继续包含 protocol version，且 build fingerprint 同时纳入 IPC ABI 和 channel 常量。M3 产物保留原有 protocol v1 golden vectors；M4 维护对应的 protocol v2 golden vectors。

## 运行时数据流

```text
Lua MC_POST_UPDATE / 已绑定主 Lua state
  -> Isaac.Sync.Send(port, opcode, payload)
  -> LocalFrameSealer.Queue(targetFrame, operation)
  -> frame wrapper at RVA 0x50B8E5
       -> 连续 seal / FRAME_BATCH on 0xFD
       -> custom + base ready gate
       -> 原输入推进函数
            -> RVA 0x5110AB dispatch wrapper
                 -> slot 0 operation
                 -> slot 1 operation
                 -> 原 call target 一次
```

网络轮询、packet 校验、FrameStore 写入、Send 排队、seal、gate 和 dispatch 全部在游戏主线程执行。热路径只能使用固定容量存储，不能写 JSONL、等待 GUI、分配可变容量容器或从后台线程进入 Lua。

M3 的 `SessionProtocolEngine` 继续是双向 message sequence 的唯一所有者。HELLO/ACK、ACTIVATE/ACK echo、ABORT、GOODBYE 和 `FRAME_BATCH` 仍共享每方向严格递增 sequence；`Send`、pending store、sealer 和 dispatch hook 都不得自行递增 sequence。

## Wire 与 FrameStore 增量

`CustomFrameOpV1` 的布局不变：

```cpp
struct CustomFrameOpV1 {
    uint16_t port;
    uint16_t opcode;
    int32_t  payload;
};
```

`{0, 0, 0}` 是唯一合法 no-op。任何 `port == 0` 但其余字段非零的记录无效；任何非空记录必须有 `port != 0`，并且 port 必须出现在冻结 manifest。`opcode` 可为完整 `uint16_t` 范围，`payload` 为完整 `int32_t` 范围。

每 slot 的 2048 项 absolute-frame ring 增加 `PendingLocal` 状态：

```text
Empty -> PendingLocal -> SealedLocal -> Consumed
Empty -> ReceivedRemote -> Consumed
```

`PendingLocal` 只存在本地 sealer，尚不满足 custom ready gate，也不计入已发送记录。`NextBatch` 从 `localNextUnsealedFrame` 向 `F + leadFrames` 连续推进：遇到 pending 操作时将其封存为该记录；没有 pending 操作时封存 no-op。一个 batch 仍最多 16 条，发送成功前不得推进 `localNextUnsealedFrame` 或改变 packet sequence；stall 重试必须复用同一 batch 内容。

远端 `FRAME_BATCH` 的每条记录在插入前按以下顺序验证：公共 packet/session/sender/sequence/CRC、batch 精确长度和 frame window、no-op 规范性或 manifest port、absolute-frame ring 状态及内容一致性。相同 key/内容是 duplicate；同 key/不同内容是 conflict。WARMUP 收到非空记录是 pre-active failure；ACTIVE 下非法 port、非规范 no-op、冲突、容量/窗口或状态违规是 fatal failure。

在正常 session reset、GOODBYE、确认 roster 缩减或 Lua state transition 时，必须一起清空 local pending、local/remote frame ring、`localNextUnsealedFrame`、已分发 frame guard 和本局 dispatch 统计。冻结 manifest、handler refs 和 Start 意图沿用 M3 的跨正常新会话保留语义；旧 session 的 pending 操作绝不能进入新 session。

## Lua 公开契约

M3 的四项 API 保持不变，M4 追加唯一的新 API：

```lua
Isaac.Sync.Register(syncId, version, port, handler) -> true | nil, error
Isaac.Sync.Start()                                  -> true | nil, error
Isaac.Sync.IsActive()                               -> boolean
Isaac.Sync.GetLocalSlot()                           -> 0 | 1 | nil
Isaac.Sync.Send(port, opcode, payload)              -> targetFrame | nil, error
```

`Send` 的成功条件是：调用来自已绑定的主 Lua state/主线程；manifest 已冻结；runtime 为 ACTIVE；参数为严格整数；`port` 已注册；当前 online frame 和 local sealer 可用；且该 target 未被本地 slot 占用。失败统一返回 `nil, error`，不抛出 Lua exception，也不改变 pending 内容、sealed-through、FRAME_BATCH 或 sequence。

目标帧固定为：

```text
targetFrame = max(onlineFrame + leadFrames, localNextUnsealedFrame)
```

该定义同时覆盖普通 `MC_POST_UPDATE` 调用、dispatch handler 内的二次 Send 和短暂 stall：目标永远是尚未连续封存的 future frame。`onlineFrame + leadFrames` 溢出、frame store 容量不足或本地 target 已有 pending/封存记录均返回明确错误；不尝试改写既有 no-op。

一个 local slot 在同一 target 只能有一条操作。不同 Mod/port 在同一 target 竞争时，最先成功的 `Send` 获得该记录，后续调用返回 `nil, "frame already occupied"`。M4 不引入 action sequence、操作数组或自动重排。

每个 manifest 项仍保存一个 registry ref。非空记录抵达分发点时，按 port 取得对应 ref，并使用固定签名调用：

```lua
handler(senderSlot, opcode, payload, frame)
```

`senderSlot` 固定为冻结 SteamID64 roster 排序后的 `0` 或 `1`。`port` 对注册 handler 是隐式的，不作为重复参数传入。handler 不允许 yield；不得依赖本地时间、UI/渲染状态、未同步 RNG、实体/指针地址或其它本地状态。handler 可以 Send，但只能获得新的 future target，不能修改正在执行的 frame。

## 确定性分发 Hook

M4 在已验证 callsite `RVA 0x5110AB` 的原 call 前安装第二个 call wrapper。安装前必须同时验证当前 build hash 与完整机器码上下文：

```text
6A 00 8B CF E8 90 C5 FF FF 8B 8F B0 18 00 00
```

wrapper 使用经当前 x86 callsite 验证的 thunk，保留 ECX、栈参数、返回地址、寄存器清理和原 target 的调用次数。安装/恢复与 M3 frame hook 一样短暂挂起其他线程、只恢复仍由本 DLL 持有的 rel32 位移并刷新 instruction cache。任何验证、安装或恢复失败均不能尝试猜测调用约定。

frame wrapper 仅在 ACTIVE、base ready 与两个 sidecar records 都 ready 时为 frame `F` 设置 dispatch guard。dispatch wrapper 到达时必须确认 guard 对应当前 online frame `F`，且尚未分发；否则记录 `DispatchStateViolation` 并停止后续同步推进。它按 sender slot `0`、`1` 的固定顺序读取记录，跳过 no-op，并对每条非空记录：验证 manifest port/ref、将 handler 和四个整数参数压栈、调用已解析的原始 `lua_pcallk`、更新 IPC/JSONL dispatch 计数。

每一个 active frame 最多调用一次 dispatch wrapper，每个非空 operation 最多调用一次 handler。成功分发后 wrapper 必须恰好调用一次原 target，保持该 frame 的原版游戏逻辑路径。handler `pcall` 失败、registry ref 无效、Lua stack 不足或 guard 异常时，wrapper best-effort 发送 ABORT、发布稳定错误码并进入 `FAILED_FATAL`；为避免在半帧破坏栈，当前 wrapper 仍调用一次原 target，之后的 frame wrapper 返回 `0` 且不再分发。远端收到 ABORT 后同样停止 sidecar 运行。

新增错误码必须只追加，不重排 M3 数值：`LuaSendInactive`、`LuaSendArgument`、`LuaSendPort`、`LuaSendFrameOccupied`、`LuaSendFrameOverflow`、`FrameUnknownPort`、`DispatchStateViolation`、`DispatchLuaFailure` 与 `DispatchRefInvalid`。其中 WARMUP 错误保持可恢复，ACTIVE 记录/dispatch 错误保持 fatal。

## IPC、GUI、JSONL 与分析器

M4 使用 ABI 3 的 C++/C# 共享声明，双方使用编译期/运行时大小与 offset 自检。ABI 3 不复用 M3 mapping；公共状态、兼容性、帧进度、session、stall、channel `0xFD` 与 M3 统计保持同义，新字段追加在事件环之前：

- Send accepted/rejected、pending local record、non-empty sent/received；
- handler invocation、dispatch failure、last dispatched `(frame, slot, port, opcode, payload)`；
- 最近 Send target、最近 Send 拒绝原因和本局 dispatch guard 状态。

事件环保持 4096 项、publish/commit 顺序和 SteamID64 脱敏规则。事件与 JSONL 为 packet、Send、seal、receive、stall、dispatch、ABORT/GOODBYE 记录具名字段；不写完整 SteamID64、Lua closure、payload 之外的 Mod 内存或游戏对象地址。

WinForms GUI 不增加 Start、Send、manifest 编辑或操作按钮。它显示 protocol v2/M4 部署警告、ABI 3、pending/非空/dispatch 统计和最后分发记录，并继续异步轮询与 JSONL 转存。`--test-delay` 保留只对 M4 smoke manifest/ACTIVE 生效的约束。`--analyze-pair` 升级为配对 M4 JSONL：除 session、sender、message sequence、kind、CRC 和 frame range 外，还必须比较每条非空 `(frame, senderSlot, port, opcode, payload)` 与每端 dispatch exactly-once 结果；0 为通过、1 为验收不一致、2 为参数/文件错误。

## M4 Smoke Mod

测试 Mod 固定 manifest：

```text
syncId  = dev.isaacsync.v2.m4-smoke
version = 1
port    = 0x1201
```

它在首次可用 `MC_POST_UPDATE` 完成 Register/Start。ACTIVE 后每三个成功 callback 尝试一次：

```lua
target = Isaac.Sync.Send(0x1201, 1, localSubmissionOrdinal)
```

只有成功 Send 才递增 `localSubmissionOrdinal`。handler 验证 opcode、按 `senderSlot` 递增 Lua 整数计数器、检查同一 sender 的 payload 单调连续，并按每 100 次输出聚合日志。它不创建实体、不修改房间/角色/存档、不读取时间/随机数，也不改变任何游戏状态。任何 Send 失败、参数不一致、payload 缺口或 handler 异常必须显式报错，使测试立即暴露。

两端必须使用字节相同的 Mod 文件。测试证据以 native JSONL/成对分析器为准；Mod 日志只用于人工诊断，不作为 packet 或 frame 的唯一来源。

## 测试与验收

### 离线与 ABI

- V1/M3 既有 CRC、SHA、roster、manifest 和 struct regression 原样通过；M4 protocol v2 golden vectors 验证相同 layout、不同 version。
- ABI 3 C++/C# mapping size、offset、magic、mapping name、4096 event 覆盖与 GUI 重连自测通过。
- 两个内存 endpoint 覆盖完整 handshake/ACK echo、非空 batch、message sequence、unknown port、非法 port-zero、duplicate、conflict、window、overflow、ring capacity 和 ABORT。
- 验证 `PendingLocal -> SealedLocal`、连续 batch 边界 `1/16/17`、Send target 公式、同帧竞争、handler 内 Send、stall 重试和 session reset 均不重复封存、发送或递增 sequence。
- mock Lua invoker 覆盖 handler 参数顺序、slot 0/1 顺序、no-op 跳过、exactly-once、Lua failure、无效 ref 和原 dispatch target 恰好一次调用。

### 构建与真实双机

1. 构建 Debug/Release Win32；Native.Tests 和 Injector `--self-test` 均通过，产物只进入 `out/M4`。
2. 双方完全退出旧 M3 会话后，从同一 M4 Release 目录注入，并安装相同 smoke Mod；确认 GUI 显示 protocol v2、ABI 3、ACTIVE、两个 peer 与同一 manifest/session。
3. 连续运行至少 3000 ACTIVE frame；双方各至少成功提交和分发 1000 条非空操作。pair analyzer 必须验证 packet sequence、frame key、operation tuple 与 handler dispatch 全部无缺口、重复或冲突。
4. ACTIVE/non-empty 操作期间在每一端分别插入三段 250 ms receive delay。stall 时 frame 不推进，pending/封存/sequence/dispatch 不重复；恢复后从同一 frame 继续。
5. 覆盖一方退出联机、双方返回菜单、新建第二局、tombstone 丢弃旧包和安全卸载；M3 已解决的“退出后另一方卡住”和“新会话不再 send/recv”不得回归。
6. 确认原版 channel `0` 未改写、Steam 虚表未修改、M4 callsite/IAT 均恢复；ACTIVE 或 fatal 状态仍拒绝卸载，完成正常 session cleanup 后才允许卸载。

## 明确不包含

- 每 slot/frame 多条操作、排序键、字符串/table/blob payload、RPC 或请求/响应。
- 自动发现/处理 M3/M4 混用、M3 在线升级、降级协商或其他 sidecar channel。
- EOS、Steam reconnect/中途加入、一个 peer 多本地玩家、第三方网络 Hook 协作。
- 任何以 M4 smoke Mod 为依据的游戏状态同步承诺；可见或持久游戏效果必须在 M4 exactly-once 验收稳定后另立设计与测试。
