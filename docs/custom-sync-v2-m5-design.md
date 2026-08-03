# Isaac Sync V2/M5 多 Steam Peer 确定性同步设计

## 文档定位

本文只描述相对 [V2/M4 确定性 Lua 操作分发设计](custom-sync-v2-m4-design.md) 的 M5 增量。M4 已验证的目标映像、x86 Hook callsite、主线程约束、manifest、固定整数操作、absolute-frame sealer、ready gate、Lua `pcall` fail-closed、正常新局 reset 和安全卸载规则继续有效；本文明确替换的双 peer 假设除外。

M5 的目标是让同一 Steam 联机会话中的 2–4 个游戏进程，在相同 simulation frame、按相同 sender slot 顺序执行每个 peer 提交的固定整数 Lua 操作。每个 Steam peer 仍只代表一个本地玩家。M5 不把本地多人、动态加入、原局缩容、协调端热切换或通用 Mod RPC 纳入本里程碑。

M5 是独立发布里程碑，不是 M4 的兼容模式。M4 protocol v2、IPC ABI 3、`out/M4` 产物和双机验收基线必须保留。

## 支持矩阵与版本隔离

| 项目 | M5 行为 |
| --- | --- |
| 工程 | 继续使用 `v2/IsaacSyncV2.sln` 与既有三个项目，不建立 V3 solution |
| 输出 | `out/M5/<Configuration>/`；不得覆盖 `out/M4/` 或 `out/v2/` |
| 产品 | `IsaacSyncV2.Native.dll`、`IsaacSyncV2.Injector.exe`，以 M5 输出目录、fingerprint 和 IPC 隔离 |
| Native 命名空间 | 继续为 `isaac_sync::v2` |
| 游戏与网络 | 已验证 x86 `isaac-ng.exe`、Steam backend `2`、2–4 个 Steam peer、每 peer 一个玩家 |
| transport | `SteamNetworking006`、可靠模式 `2`、channel `0xFD`；不修改 Steam 虚表或原版 channel `0` |
| topology | 全互联 FRAME_BATCH；slot 0 协调群组握手，不中继其他 slot 的数据 |
| protocol | version `3`、magic `ISCS`；M4 protocol v2 不兼容 |
| IPC | ABI `4`、magic `ISM5`、映射 `Local\\IsaacSyncV2.M5.<pid>` |
| 操作上限 | 每个 sender slot 每个 absolute frame 最多一个 8-byte operation |

M5 与 M4 继续共用 channel `0xFD`，因此所有端必须在进入联机前部署完全相同的 M5 Release DLL 与 Mod。收到 protocol v2、未知 protocol、错误 peer count、不同 roster/build/manifest 或未知 capability 时必须 fail closed；不得协商降级、忽略包或让部分 peer 继续 ACTIVE。GUI 固定显示“M5 / protocol v3 / 全部 2–4 端必须一致”的部署警告。

build fingerprint 与 handshake hash 必须纳入 M5 产品标识、protocol `3`、IPC ABI `4`、channel `0xFD`、最大 peer 数 `4`、full-mesh topology ID、Hook build/callsite 信息和必需 capability mask。M4 protocol v2 golden vectors 原样保留，M5 另建 protocol v3 golden vectors。

## 冻结 roster、slot 与协调端

发现阶段从游戏 sync manager 读取 2–4 个 device identity。候选 roster 必须满足：

- 每个 SteamID64 非零且互不相同；
- 本地 SteamID64 恰好出现一次；
- peer count 在 `[2, 4]`；少于 2 时保持 `WaitingForRoster`，多于 4 时为 `Unsupported/RosterShape`；
- 连续两次读取到完全相同的集合后才允许冻结，瞬时空指针、vector 变化或 identity 未初始化只记为等待。

冻结前将 SteamID64 按无符号数值升序排列，数组下标即 sender slot `0..peerCount-1`。最低 SteamID64 固定为 slot 0 和协调端；所有 peer 独立计算相同结果，不通过网络接受对方指定的 slot。协调端只创建 session、收集握手状态和发布 activation commit，FRAME_BATCH 不经过协调端中继。

roster hash 的输入固定为小端编码：

```text
peerCount : u16
peer[0]   : u64
...
peer[N-1] : u64
```

对以上精确字节做 SHA-256。不得序列化容器容量、原游戏 vector 顺序、指针、玩家昵称或其它进程本地字段。

ACTIVE 期间每帧重新核对 exact roster set。本次读取暂时不可用时维持现有 gate；连续两次观察到集合增减、替换或本地身份不再唯一时，整个 M5 sidecar 正常进入 `STOPPING`，向仍可达的旧 roster 成员 best-effort 发送 GOODBYE，清除本局状态。即使变化后的集合仍有 2–4 人，也不得在同一 game/session-manager 与 frame baseline 上原地重组。只有 session manager 改变或 online frame 回退形成新基线后，冻结 manifest 与 Start 意图才可用于新群组握手。协调端退出不触发选举。

## Protocol v3 wire 契约

以下结构大小保持 M4 不变：

| 结构 | 大小 |
| --- | ---: |
| `SidecarHeaderV1` | 48 bytes |
| `HelloPayloadV1` | 108 bytes |
| `ActivatePayloadV1` | 40 bytes |
| `FrameBatchPrefixV1` | 8 bytes |
| `CustomFrameOpV1` | 8 bytes |
| 最大 16-record FRAME_BATCH | 184 bytes |

message kind 固定为：

```text
1 HELLO
2 HELLO_ACK
3 ACTIVATE
4 ACTIVATE_READY
5 FRAME_BATCH
6 ABORT
7 GOODBYE
8 ACTIVATE_COMMIT
```

HELLO 的 `capabilities` 必须包含且仅包含当前 M5 必需位：

```text
bit 0  MultiPeerMesh
bit 1  GroupActivationCommit
bit 2  SenderCommittedFrameBatch
```

`SidecarHeaderV1.flags` 的 bit 0 在 protocol v3 中命名为 `SenderCommitted`，只允许用于 FRAME_BATCH；控制消息 flags 必须为零，FRAME_BATCH 的其它 flag 位也必须为零。WARMUP sender 发送的 batch 使用 flags 0；本端收到 ACTIVATE_COMMIT 并进入 committed 状态后发送的 batch设置 `SenderCommitted`。

`CustomFrameOpV1`、规范 no-op、port/opcode/payload 范围保持 M4 定义。FRAME_BATCH 不增加 sender slot 字段；接收方在 packet header 的 sender SteamID64 通过冻结 roster 映射出唯一 slot。来自本地 slot、roster 外 SteamID64 或 header sender 与 Steam transport sender 不一致的包一律拒绝。

每条有向链路 `(senderSlot, recipientSlot)` 拥有独立、从 1 开始的 message sequence。控制消息和 FRAME_BATCH 共享该有向链路的 sequence；发送端只有在 Steam reliable send 接受该目的端 packet 后才推进对应 sequence。接收端按 sender slot 保存独立 `nextReceiveSequence`。不同 sender 的包允许交错抵达，但同一 sender 不允许 gap、回退或重复 packet sequence。

握手 hash 固定为以下字节连接后做 SHA-256；所有整数使用小端，域字符串不带 NUL：

```text
"IsaacSyncV2/M5/handshake-v3"
protocolVersion:u16
sessionId:16 bytes
peerCount:u16
sortedSteamIds:u64[peerCount]
buildHash:32 bytes
manifestHash:32 bytes
activationFrame:u32
leadFrames:u16
maxBatchRecords:u16
capabilities:u32
maxPeerCount:u16
topologyId:u16          // 1 = full mesh
```

activation frame 尚未选择时不得生成或接受 ACTIVATE hash。加法 `maxOnlineFrame + 60` 溢出必须在 pre-active fail closed。

## 群组握手与 activation barrier

所有端在 roster 与 manifest 冻结后进入 `DISCOVERING`。群组流程固定为：

1. slot 0 生成非零 128-bit session ID，并分别向 slot `1..N-1` 发送 HELLO；参与者不互发 HELLO。
2. 参与者验证本地 roster/build/manifest/capabilities 后绑定 session，并只向 slot 0 发送 HELLO_ACK。HELLO_ACK 携带参与者当前 online frame。
3. slot 0 收齐所有 slot 的唯一 HELLO_ACK，取本地与所有参与者 frame 的最大值，加 60 得到 activation frame，计算 handshake hash，并分别发送 ACTIVATE。
4. 收到 ACTIVATE 的参与者验证 activation frame、hash 和全部固定参数，然后进入 WARMUP。slot 0 在所有 ACTIVATE 发送被 transport 接受后进入 WARMUP。
5. WARMUP 中每端连续封存 no-op records，并将同一 batch full-mesh 发送给其余所有 slot。每端只有在本地 sealer 与所有远端 store 都含 activation frame 时，才设置自己的 activation-ready bit。参与者随后向 slot 0 发送一次 ACTIVATE_READY；slot 0 同时等待自己的 all-slot ready。
6. slot 0 收齐 `0..N-1` 的 ready bits 后，分别向所有参与者发送 ACTIVATE_COMMIT；所有目的端发送成功后，slot 0 标记 committed。参与者收到匹配的 COMMIT 且本地仍 all-slot ready 后标记 committed。
7. 各端只有在 `frame >= activationFrame`、committed、当前 frame 所有 slot records ready 且原版 base ready 时才进入 ACTIVE/推进。COMMIT 到达较晚的一端在 activation frame 上 stall，不得提前分发。

ACTIVATE 向不同 participant 的抵达也没有跨链路顺序保证：已经收到 ACTIVATE 的 sender 可能向另一个仍处 HELLO 的 participant 发送 WARMUP no-op batch。participant 在发送 HELLO_ACK 时即初始化所有 slot store；此后允许在 HELLO 状态接收已绑定 session、冻结 roster sender、sequence/CRC/window 全部合法且记录全部为规范 no-op 的 FRAME_BATCH，并只做预缓存。HELLO 状态的任何非空记录，无论 flag 如何，均进入 `FAILED_PRE_ACTIVE`。

协调端发 COMMIT 到不同 participant 的抵达时间同样没有跨链路顺序保证。因此，一个已经 committed 的 sender 可能先向尚处 WARMUP 的另一端送达非空 future record。接收方只在以下全部满足时允许缓存该记录：session 已绑定、sender 属于冻结 roster、packet/batch/sequence/CRC 合法、`SenderCommitted` 已设置、frame 位于 future window、operation 规范且 port 存在于冻结 manifest。记录仍不得在本地 COMMIT 前分发。WARMUP 中不带 `SenderCommitted` 的非空记录继续进入 `FAILED_PRE_ACTIVE`；未知 port、冲突或伪造 flag 组合也不得静默接受。

HELLO/ACTIVATE/READY/COMMIT 的重复语义只由严格有向 sequence 决定，不增加业务层重复 ACK。协调端不得在缺少任意 slot 状态时按多数派提交。

## Full-mesh transport 与 fan-out transaction

单一 `SteamSidecarTransport(remote)` 替换为固定 4-slot mesh transport。它保存冻结 peer ID、slot、每目的端 next-send sequence，并从 channel `0xFD` drain 任意冻结 remote sender。每次 Read 返回的 transport sender 必须先映射为非本地 slot，再交给 group protocol engine；roster 外消息是 `WrongPeer`，不能污染任意已知 sender sequence。

一个本地 `SealedFrameBatch` 在所有目的端共享相同 `firstFrame/count/records/SenderCommitted`，但每个目的端使用该有向链路自己的 sequence，因此 packet header 与 CRC 分别编码。sealer 发送使用固定状态：

```text
PreparedFanoutBatch {
    batch
    recipientMask       // frozenMask without local slot
    sentMask
    firstAttemptMs
}
```

对 `recipientMask & ~sentMask` 中的 slot 按升序调用 send。某目的端成功后立即设置该 bit 并推进该链路 send sequence；随后发生失败时不得重发已成功目的端，也不得重新生成 batch 内容。只有 `sentMask == recipientMask` 才调用 `CommitBatch`、推进 `localNextUnsealedFrame`、发布一次 logical sealed event 并开始下一个 batch。

失败目的端在后续 frame hook 中继续重试，ready gate 保持关闭。首次失败起 5000 ms 内恢复时，远端已收到记录不得产生 duplicate，失败链路收到的 packet sequence 连续。超过 5000 ms：WARMUP/HELLO 阶段进入 `FAILED_PRE_ACTIVE`；ACTIVE 阶段向所有尚可达 peer best-effort 发送 ABORT 后进入 `FAILED_FATAL`。ABORT fan-out 本身不要求原子成功。

4 peer 时每个 logical batch 有 3 个发送副本，整个群组最多 12 条有向发送；这是 M5 接受的固定上限。每个主线程 poll 周期最多 drain 256 个 sidecar packet，并继续受现有 Hook 时间预算约束；不得创建后台 Lua 或网络线程。

## 多 slot FrameStore、ready gate 与分发

M5 保留一个 `LocalFrameSealer`，并按 sender slot 维护最多四个 frame source：本地 slot 由 sealer 提供，其余 slot 各有独立 2048-entry `FrameStore`。每个远端 store 独立执行 window、duplicate、conflict、capacity 和 `ReceivedRemote -> Consumed` 状态检查；一个 sender 的合法 duplicate 不得影响其它 sender。

FRAME_BATCH validation 顺序固定为：transport sender、protocol/header/session、按 sender 的 sequence、CRC/kind/flags、batch 精确大小、frame overflow/window、pre-active flag 规则、operation/no-op/manifest port、该 sender ring 状态。只有整包验证成功后才推进该 sender receive sequence；batch 中途失败不得留下部分插入。

frame F 的 custom ready 条件为：

```text
localSealer.Contains(F)
&& for every remote slot S: remoteStore[S].Contains(F)
```

`receivedThrough` 的公共汇总值定义为所有远端 slot `DisplayThrough()` 的最小值；IPC 同时公开逐 slot 值。任意 slot 缺失都会让整组在 F stall，延迟恢复后仍从同一 F 继续。5 秒 ready timeout 沿用 M4 fatal 语义并广播 ABORT。

dispatch wrapper 将 F 的所有操作装入固定 `std::array<CustomFrameOpV1, 4>`，只遍历 `[0, peerCount)`，严格按 slot 升序跳过 no-op、解析 handler 并调用：

```lua
handler(senderSlot, opcode, payload, frame)
```

一个 frame 每端最多进入一次 dispatcher；每条非空 operation 在每端最多调用一次；任意 handler/ref/stack/pcall/yield/guard 失败后停止剩余更高 slot handler，当前 wrapper 仍恰好调用一次原 target，随后整组 fatal。原 frame update 成功后必须一次性 Consume 本地 sealer 与所有远端 slot 的 F；任何一个 Consume 失败都是 `FrameStateViolation`。

## 失败传播、结束与 tombstone

任意 peer 在 ACTIVE 遇到 packet、frame、dispatch、Lua 或 fan-out fatal 时，使用各有向链路当前 sequence 向其余 frozen peers best-effort 发送 ABORT。任何端收到合法 ABORT 后立即停止 Send、seal、ready 和后续 handler，进入 `FAILED_FATAL`；不等待其它 peer 投票或协调端确认。

正常 GOODBYE、稳定 roster 变化、session manager 切换、online frame 回退、新局基线和 Lua state transition 会清除：

- prepared fan-out 与 sent mask；
- 所有有向 send/receive sequence；
- local pending/sealed ring 和全部 remote rings；
- activation/ready/commit masks、stall 与 dispatch guard；
- 本 session 的逐 slot packet/record/dispatch 统计。

正常新局继续保留冻结 Lua manifest、handler registry refs 和 Start 意图；roster 必须重新发现和排序。旧 session 的 pending operation 不得迁移。

tombstone 保存最近退休的 session ID、旧 peer count、旧 slot-to-SteamID 映射及每个旧 remote sender 的 `nextReceiveSequence`。来自任意旧 sender 的迟到包必须先按旧 session/旧有向 sequence 完整验证，再作为 retired packet 丢弃；未知 sender、CRC/sequence 无效或旧 session 非法包不能借 tombstone 绕过当前 session 校验。协调端退出只结束旧 session，不在旧 baseline 上选出新 slot 0。

## Lua 公开契约与 Mod 迁移

M5 暴露六项 API：

```lua
Isaac.Sync.Register(syncId, version, port, handler) -> true | nil, error
Isaac.Sync.Start()                                  -> true | nil, error
Isaac.Sync.IsActive()                               -> boolean
Isaac.Sync.GetLocalSlot()                           -> 0..peerCount-1 | nil
Isaac.Sync.GetPeerCount()                           -> 2..4 | nil
Isaac.Sync.Send(port, opcode, payload)              -> targetFrame | nil, error
```

`Register`、manifest freeze、`Start`、严格 Lua integer、port/opcode/payload 范围、Send target 公式、同 target 竞争和 handler 内 Send 语义均保持 M4。`GetPeerCount()` 在 stable roster 已冻结后返回 Lua integer `2..4`，包括 HELLO/WARMUP/ACTIVE；尚未冻结或 session reset 后返回 nil。`GetLocalSlot()` 在同一时间范围返回 `0..peerCount-1`，不得暴露完整 SteamID64 或 roster table。

handler 的 senderSlot 范围扩展到 `[0, GetPeerCount()-1]`。M4 Mod 中写死 `senderSlot == 0 or senderSlot == 1` 的检查必须迁移为冻结 peer count 检查，例如：

```lua
local peerCount = Isaac.Sync.GetPeerCount()
if peerCount == nil or senderSlot < 0 or senderSlot >= peerCount then
    error("invalid sender slot")
end
```

所有 peer 必须安装字节相同、按相同顺序规范化后 manifest hash 相同的 Mod。M5 不解决多个独立 Mod 争先调用 Start 导致 manifest 提前冻结的问题；部署仍应使用约定的共同 bootstrap 或单一 Isaac.Sync Mod。

## IPC ABI 4、GUI 与 JSONL

M5 IPC 固定为：

```text
magic          ISM5 / 0x354D5349
ABI            4
mapping        Local\\IsaacSyncV2.M5.<pid>
event size     232 bytes
event capacity 8192
event offset   1104
mapping size   1901648 bytes
```

ABI 3 的前 864 bytes 保留原 offset；其中 `local_peer_token` 改为本 session 的本地脱敏 token，`remote_peer_token` 固定为 slot 升序中第一个非本地 peer token，仅用于兼容摘要，M5 GUI 和分析器不得据此推导完整 roster。M5 的完整语义来自新增数组。ABI 4 在事件环前追加：

| Offset | 字段 | 类型/数量 | 语义 |
| ---: | --- | --- | --- |
| 864 | `peer_count` | `uint32` | 0 或 2–4 |
| 868 | `local_slot` | `uint32` | 未冻结时 `UINT32_MAX` |
| 872 | `coordinator_slot` | `uint32` | 冻结后固定 0 |
| 876 | `frozen_slot_mask` | `uint32` | 低 peerCount bits |
| 880 | `activation_ready_mask` | `uint32` | 已确认 activation record ready 的 slots |
| 884 | `fanout_pending_mask` | `uint32` | 当前 batch 尚未发送成功的 recipients |
| 888 | `peer_tokens` | `uint64[4]` | session-scoped 脱敏 token |
| 920 | `received_through_by_slot` | `LONG[4]` | 本地项镜像 sealed-through，远端项为 receive-through |
| 936 | `next_receive_sequence_by_slot` | `LONG64[4]` | 本地项为 0 |
| 968 | `packets_sent_by_slot` | `LONG64[4]` | 按 recipient slot，local 项为 0 |
| 1000 | `packets_received_by_slot` | `LONG64[4]` | 按 sender slot，local 项为 0 |
| 1032 | `records_received_by_slot` | `LONG64[4]` | 按 sender slot，local 项为 0 |
| 1064 | `handler_invocations_by_slot` | `LONG64[4]` | 按 operation sender slot |
| 1096 | `fanout_retry_count` | `LONG64` | 本 session 重试次数 |
| 1104 | `events` | `IpcEventV4[8192]` | publish/commit ring |

`IpcEventV4` 在 M4 `senderSlot` 后增加 `recipientSlot:uint32`，随后为 port/opcode/payload/message；对应 offset 为 operationFrame 80、senderSlot 84、recipientSlot 88、port 92、opcode 94、payload 96、message 100，总大小按 8-byte 对齐为 232。非定向事件、Lua Send、logical sealed 和 dispatch 的 recipientSlot 使用 `UINT32_MAX`；每个 packet sent/received 事件必须同时写明确 senderSlot 与 recipientSlot。

peer token 固定为 SHA-256 以下输入的前 8 bytes（按小端解释）：

```text
"IsaacSyncV2/M5/peer-token" || sessionId || steamId64:u64
```

该 token 在同一 session 的所有端一致、跨 session 改变。IPC/JSONL 不记录完整 SteamID64、Lua ref/closure、游戏或 Lua 对象地址。`GroupRosterFrozen` 事件使用 `count=peerCount`、`senderSlot=localSlot`、`value0=rosterHash` 的前 64 bits、`value1=frozenSlotMask`，供 group analyzer 验证所有日志来自同一 roster。

C++ 与 C# 必须同时对 magic、ABI、mapping size、event size/capacity/offset 和所有新增字段 offset 做编译期或 self-test 自检。GUI 显示 peer count、本地/协调 slot、frozen/ready/fan-out masks、逐 slot token/through/packet/record/dispatch 和最后 operation；不提供 Start、Send、roster 编辑或踢人按钮。

M4 已有错误码 `0..309` 不改数值，M5 只追加：

```text
310 GroupPeerCountMismatch
311 GroupHandshakeMismatch
312 GroupActivationMismatch
313 GroupFanoutTimeout
314 GroupCoordinatorLost
```

稳定 roster 变化导致的正常 group end 不设置错误码。事件类型从 47 追加：

```text
47 GroupRosterFrozen
48 GroupPeerLink
49 GroupFanoutProgress
50 GroupActivationReady
51 GroupActivationCommit
52 GroupSessionEnded
```

现有 Send/record/dispatch 事件 `41..46` 保持数值。所有 record 事件继续写明确 `(frame,senderSlot,port,opcode,payload)`。

## Group analyzer

M5 Injector 新增：

```text
--analyze-group <log1> <log2> [log3] [log4]
```

参数必须是 2–4 个不同文件；`--analyze-pair <logA> <logB>` 是相同分析器的两文件别名。退出码保持 `0=PASS`、`1=验收不一致`、`2=参数/IO/JSON 错误`。

分析器先从 `GroupRosterFrozen` 验证相同 session/roster token/peer count、每份日志唯一 local slot、slot 集合完整，再执行：

- 每个有向 packet key `(session,senderSlot,recipientSlot,messageSequence,kind,crc32,frameFirst,recordCount)` 恰有一个 sent 和一个 receive；每条有向 sequence 从 1 连续；末尾 GOODBYE 允许按现有 best-effort 规则缺 receive。
- 每条非空 operation key `(session,frame,senderSlot,port,opcode,payload)` 在 sender 日志恰有一次 accepted 和一次 logical sealed，在其余 `N-1` 份日志各有一次 received，在全部 N 份日志各有一次 dispatch。
- 每份日志同一 frame 的 dispatch event sequence 按 sender slot 非递减；同 slot/frame 不得出现第二条 operation。
- 任意 error、FAILED_FATAL、Send rejected、dispatch failure、event ring gap、缺失 slot、错误 recipient 或多余日志都令验收失败。

packet 事件按目的端分别记录；logical sealed 只在 fan-out 全部完成后记录一次，避免将 N-1 个网络副本误计为 N-1 条操作。

## M5 multi-peer smoke Mod

新增独立测试 Mod，固定 manifest：

```text
syncId  = dev.isaacsync.v2.m5-multipeer-smoke
version = 1
port    = 0x1201
```

Mod 在 API 可用后 Register/Start；每次进入 ACTIVE 使用 `GetPeerCount()` 创建 `[0..N-1]` 的 expected/handled 数组，并将本地 ordinal 重置为 1。每三个 ACTIVE callback 调用：

```lua
Isaac.Sync.Send(0x1201, 1, localSubmissionOrdinal)
```

只有 Send 成功才递增。handler 验证 peer count、senderSlot 范围、opcode、integer frame/payload 和每 sender 连续 ordinal；每个 sender 每 100 次输出聚合日志。Mod 不读取时间或 RNG，不创建实体、不切换房间、不修改角色/存档。任何 gap、重复、越界或 Send 失败必须显式报错。

M4 smoke 和现有宝箱房 Mod 目录保留。宝箱房示例迁移到 M5 时必须用 `GetPeerCount()` 验证任意 `0..N-1` sender，并依赖 M5 handler 在所有 N 端分发；不得继续忽略 slot 2/3。

## 测试与验收

### Native.Tests 与协议模拟

- 保留 M3 protocol v1、M4 protocol v2 golden vectors，新增 M5 v3 header flags、8 kinds、roster/hash/handshake golden vectors。
- roster 覆盖 2/3/4 人排序、不同原 vector 顺序得到同 slot/hash、重复/零 ID、本地缺失或重复、1 人等待和 5 人拒绝。
- 使用 2/3/4 个内存 endpoint 覆盖完整 HELLO fan-out、ACK 收集、max-frame activation、all-slot READY、COMMIT、COMMIT 到达偏斜、缺任意 slot timeout 和参数/hash/capability mismatch。
- 覆盖每条有向 sequence 独立、控制包与 batch 交错、roster 外 sender、transport/header sender 不一致、早到 committed batch、无 committed flag 的 WARMUP 非空记录。
- 覆盖 3/4 peer batch fan-out、部分发送成功后只重试失败 mask、每目的端 sequence 恰好推进一次、全成功后单次 CommitBatch，以及 fan-out timeout/ABORT。
- 覆盖逐 sender duplicate/conflict/window/capacity 隔离、all-slot ready、任意 slot 缺失 stall、所有 store 原子 Consume 与 reset/tombstone。
- dispatcher mock 覆盖 peer count 2/3/4、slot `0..N-1` 顺序、no-op、exactly-once、失败后停止更高 slot、handler 内 Send，以及所有结果下原 target 恰好一次。
- Lua 覆盖 `GetPeerCount()` 冻结前/后/reset、扩展 GetLocalSlot 范围、M4 Send 参数/目标公式回归、Lua state 切换和 handler failure 的群组 ABORT。

### IPC、GUI 与分析器 self-test

- C++/C# 验证 ABI 4 所有 size/offset、8192-event wrap、publish/commit 顺序、M5 mapping 创建/重连与 M4 mapping 隔离。
- GUI synthetic snapshot 覆盖 peer count 2/3/4、未知 slot、masks、逐 slot 统计和 coordinator 标识。
- group analyzer 合成 2/3/4 端 PASS 日志，并分别注入 packet 缺失/重复/sequence gap、错误 recipient、缺某端 receive/dispatch、重复 operation、slot 顺序倒置、roster 不同和 event gap；验证退出码 0/1/2。

### 构建与真实联机

1. 构建 Debug/Release Win32 Native.Tests 与 Injector `--self-test`，确认三个交付文件只进入 `out/M5/<Configuration>`，`out/M4` 内容不被覆盖。
2. 分别执行 2、3、4 peer 会话，全部部署相同 Release DLL 与 M5 smoke Mod；确认 protocol v3、ABI 4、peer count、slot、coordinator、roster/manifest/session/activation 在所有端一致。
3. 每个会话连续运行至少 3000 ACTIVE frame，每个 sender slot 至少成功 Send 1000 次；所有 peer 的 handler 对每个 slot 无 gap、重复、冲突或顺序差异。
4. 在每一个 endpoint 分别执行三次 250 ms receive delay。任意一个 slot 延迟期间全组在同一缺失 frame stall；恢复后 batch、sequence、seal、dispatch 均不重复。
5. 分别让非协调 participant 和 slot 0 退出，验证其余端结束整个 sidecar session、不选举、不在旧 baseline 重组；在真正的新局/session manager 与稳定 roster 下重新 ACTIVE，并丢弃旧 session 包。
6. 收集全部 2/3/4 份 JSONL，运行 `--analyze-group`；只有有向 packet 全配对、每 operation 为 `1 accepted + 1 sealed + (N-1) receive + N dispatch` 且逐 frame slot 顺序一致时退出 0。
7. 回归确认原版 channel `0`、Steam 虚表、M4 两个 Hook callsite 和卸载所有权规则未改变；正常 cleanup 后才允许安全卸载。

## 明确不包含

- 超过 4 个 Steam peer、一个 peer 多个本地玩家或 player-within-peer 身份。
- ACTIVE 原局加入、退出后缩容继续、扩大 roster、协调端选举/热切换或断线重连。
- 每 slot/frame 多条 operation、排序键、可变 payload、字符串/table/blob、RPC 或请求/响应。
- EOS backend、M4/M5 同局升级/降级、跨协议恢复、其它 sidecar channel 或第三方网络 Hook 协作。
- 通过多数派跳过慢 peer、将缺失 slot 当 no-op、在 GUI 手工修改 roster，或任何破坏全组 exactly-once 的可用性降级。
