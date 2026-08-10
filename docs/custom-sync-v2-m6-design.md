# Isaac Sync V2/M6 浮点 Payload 与派生 Port 设计

## 文档定位

本文描述当前 [V2/M5-fixed 玩家主体映射设计](custom-sync-v2-m5-fixed-design.md) 之上的 M6 增量。M5 的 2–4 peer full-mesh 同步规则与 M5-fixed 冻结的 `senderSlot -> Isaac.GetPlayer(index)` 映射继续有效；本文没有明确替换的内容一律保持 M5-fixed 当前实现。

M6 完成两个新增产品目标，同时保留 M5-fixed 玩家映射：

1. `CustomFrameOp` 在既有 `int32` payload 之外增加 IEEE-754 binary64 payload，并在所有端保留 Lua integer/float 子类型；
2. Lua Mod 不再手工分配 port，`Isaac.Sync.Register` 根据规范 `syncId` 派生稳定的非零 `uint16` port 并返回给调用方。

M6 不是通用 variant/RPC 里程碑，不增加字符串、table、blob、数组、同 frame 多 operation、请求/响应或动态 roster。浮点支持不得削弱 M5 的 bit-exact duplicate/conflict、all-peer exactly-once 和 fail-closed 保证。

M6 是独立发布里程碑，不是 M5 的兼容模式。M4/M5 的 wire、IPC、构建产物、日志和实机验收基线必须保留且不得覆盖。

## 支持矩阵与版本隔离

| 项目 | M6 行为 |
| --- | --- |
| 工程 | Native 分支只构建 `v2/native` 与 `v2/native-tests` 项目；注入器同步后再恢复完整 solution 门禁 |
| 输出 | `out/M6/<Configuration>/`；不得覆盖 `out/M5-fixed/`、`out/M5/`、`out/M4/` 或 `out/v2/` |
| 产品 | `IsaacSyncV2.Native.dll`、`IssacOnlineSync.exe`、`IssacOnlineSync.Helper.x86.exe`，以 M6 输出目录、fingerprint 和 IPC 隔离 |
| Native 命名空间 | 继续为 `isaac_sync::v2` |
| 游戏与网络 | 已验证 x86 `isaac-ng.exe`、Steam backend `2`、2–4 个 Steam peer、每 peer 一个玩家 |
| transport | `SteamNetworking006`、可靠模式 `2`、channel `0xFD`；不修改 Steam 虚表或原版 channel `0` |
| topology | M5 full mesh；slot 0 只协调群组握手，不中继其它 slot 的 FRAME_BATCH |
| protocol | version `5`、magic `ISCS`；生产 decoder 不接受 protocol v1/v2/v3/v4 |
| IPC | ABI `5`、magic `ISM6`、映射 `Local\\IsaacSyncV2.M6.<pid>` |
| Lua API | M5-fixed 七项 API；`Register` 改为派生 port，`Send` 增加 typed payload |
| Lua payload | 每个 sender slot/frame 最多一个 `Int32` 或 `Float64` operation |

M6 与 M5/M5-fixed 继续使用相同 Steam channel，因此所有端必须在进入联机前部署字节相同的 M6 Release DLL 与 Mod。收到 protocol v1/v2/v3/v4、未知 protocol、错误 record size、未知 payload kind、不同 build/manifest/roster/capability 或旧版本 packet 时必须 fail closed；不得协商整数降级、忽略浮点字段或让部分 peer 继续 ACTIVE。

当前实现采用分支交接：`codex/dll` 只修改 Native、Native.Tests、smoke Mod 与契约文档，不修改 `v2/online-sync`；`codex/injector` 按适配交接文档同步 Rust/GPUI、JSONL、analyzer、fixture 和 M6 输出。两个分支合并前的 Native DLL 不能与仍创建 ABI 4/M5-fixed mapping 的旧注入器配套运行。

build fingerprint 与 handshake hash 必须纳入产品标识 `IsaacSyncV2-M6`、protocol `5`、IPC ABI `5`、channel `0xFD`、`CustomFrameOpV2` size `16`、payload kind mask、最大 wire packet `312`、最大 peer 数 `4`、full-mesh topology ID、Hook build/callsite 信息和 required capability mask。v1/v2/v3/v4 golden vectors 只作为 decoder 回归数据保留，生产 decoder 对它们固定返回 version failure。

## `syncId` 派生 Port

### 输入规范

`syncId` 继续使用 M5 manifest 的标识约束：

- 长度为 `1..96` bytes；
- 是不含 NUL 的有效 UTF-8；
- 以 Lua string 的原始字节为准，不做 Unicode normalization、大小写折叠、路径转换或区域设置转换；
- port 派生不包含 `version`、handler ref、注册顺序、manifest 中其它条目或任何进程本地信息。

只要 `syncId` 字节相同，M6 及后续继续采用 `port-v1` 契约的协议版本都必须得到相同 port。

### 哈希与映射算法

port 输入固定为以下字节连接；域字符串不带 NUL，整数使用小端：

```text
"IsaacSync/port-v1"
syncIdLength : u16
syncIdBytes  : u8[syncIdLength]
```

计算：

```text
digest = SHA-256(input)
value  = LE32(digest[0..3])
port   = 1 + (value % 65535)
```

结果范围严格为 `1..65535`，`0` 永远保留给规范 no-op。实现必须按上述 digest 前四字节的小端值取模，不能改用 SHA 文本、主机端整数 reinterpret、digest 后两字节、CRC/FNV 或带 salt 的碰撞探测。

### 注册、重复与碰撞

M6 注册接口为：

```lua
Isaac.Sync.Register(syncId, version, handler) -> port | nil, error
```

成功时返回派生 port 的 Lua integer，不再返回 `true`，也不接受人工 port。`version` 仍要求严格 Lua integer 且位于 `0..UINT32_MAX`，handler 必须为 function。参数数量或类型错误、非法 UTF-8、NUL、长度越界、manifest 已冻结或容量耗尽继续返回 `nil, error`，不得创建 registry ref 或改变 manifest。

同一个 `syncId` 不允许重复注册，即使 version 或 handler 相同；重复调用返回 `nil, "syncId already registered"`，保留第一次成功条目。若两个不同 `syncId` 派生出相同 port：

1. 后一个 `Register` 返回 `nil, "derived port collision"`，不保存其 handler ref；
2. runtime 设置粘性的 `manifestInvalid` 和错误码 `ManifestDerivedPortCollision`；
3. 本 Lua state 上后续 `Start` 固定返回 `nil, "manifest has derived port collision"`，不能以“先注册者获胜”继续；
4. 正常 session reset 不清除此状态，只有 Lua state 完整重建或 DLL 安全卸载后重新加载才能清除。

该规则保证不同客户端即使 Mod 加载顺序不同，也不会各自选择不同的碰撞胜者并进入握手。M6 不做线性探测、二次哈希、动态 salt 或 GUI 分配。

manifest 条目仍为 `(syncId, version, derivedPort)`。规范序列化继续先按 `syncId` 原始无符号字节序、再按 version、再按 port 排序，并编码：

```text
entryCount   : u16
repeat entryCount times:
  syncIdLength : u16
  syncIdBytes  : u8[syncIdLength]
  version      : u32
  derivedPort  : u16
```

对以上精确字节做 SHA-256。`Start` 必须在 `manifestInvalid == false` 且至少有一个条目时才能接受 Start 意图，但不在该 Lua C 调用内立即冻结。Native 在包含首次成功 `Start` 的完整、已验证 simulation `lua_pcallk` 成功返回后才提交 manifest hash 与 frozen flag。在该 callback sweep 的后续 Mod 回调中，`Register` 仍可加入条目并更新待提交 hash；callback 失败、Lua state 变更或 `manifestInvalid` 粘性失效时不冻结。冻结提交只能成功一次，之后的 `Register` 返回 `manifest frozen`。正常新局继续保留冻结 manifest、handler refs、派生 port 和 Start 意图。

## Protocol v5 Wire 契约

M6 保持以下控制结构及其既有字段语义不变：

| 结构 | 大小 |
| --- | ---: |
| `SidecarHeaderV1` | 48 bytes |
| `HelloPayloadV1` | 108 bytes |
| `ActivatePayloadV1` | 40 bytes |
| `FrameBatchPrefixV1` | 8 bytes |

operation 替换为：

```cpp
#pragma pack(push, 1)
struct CustomFrameOpV2 {
    std::uint16_t port;
    std::uint16_t opcode;
    std::uint8_t payload_kind;
    std::uint8_t reserved[3];
    std::uint64_t payload_bits;
};
#pragma pack(pop)
```

`sizeof(CustomFrameOpV2)` 必须为 `16`，`payload_bits` offset 必须为 `8`。FRAME_BATCH 仍最多包含 16 条连续 frame record，因此最大包为：

```text
48-byte header + 8-byte prefix + 16 * 16-byte record = 312 bytes
```

既有 512-byte `PacketBuffer` 足够容纳该上限。`FrameBatchPrefixV1.record_size` 在 protocol v5 中必须精确为 `16`；M5 的 `8` 或其它值一律拒绝。message kind、`SenderCommitted` flag、控制包零 flags、逐有向链路 sequence 和 CRC coverage 保持 M5。

required capabilities 在 M5 三个 bit 后追加：

```text
bit 0  MultiPeerMesh
bit 1  GroupActivationCommit
bit 2  SenderCommittedFrameBatch
bit 3  TypedNumericPayload
```

required mask 固定为 `0b1111`。握手域改为 `IsaacSyncV2/M6/handshake-v5`；握手继续覆盖 M5-fixed 的玩家顺序映射。peer token 域改为 `IsaacSyncV2/M6/peer-token`，roster 域改为 `IsaacSyncV2/M6/roster-v5`，并继续对排序 Steam roster 与原始游戏玩家顺序共同取 hash。

## Typed Payload 规范

### Payload kind

`payload_kind` 只允许：

| 值 | 名称 | `payload_bits` 语义 |
| ---: | --- | --- |
| 0 | `None` | 只用于全零 no-op |
| 1 | `Int32` | 低 32 位为二补码位模式，高 32 位为零 |
| 2 | `Float64` | 规范 IEEE-754 binary64 位模式 |

值 `3..255` 保留并固定拒绝。所有 `reserved` bytes 必须为零。

规范 no-op 是 `CustomFrameOpV2` 的 16 字节全零。`port == 0` 时 opcode、kind、reserved 和 payload bits 任一非零都属于 `FramePayloadInvalid`。非空 operation 必须满足 `port != 0`、kind 为 `Int32` 或 `Float64`；opcode 继续允许 `0..65535`。

### Int32

Int32 payload 的低 32 位保存 `int32` 的二补码原始位，高 32 位必须为零。例如 `-1` 编码为 `0x00000000FFFFFFFF`，不能符号扩展为 `0xFFFFFFFFFFFFFFFF`。decode 后以低 32 位重建 `int32`，不得经过浮点转换。

### Float64

Float64 使用 IEEE-754 binary64：sign 1 bit、exponent 11 bits、fraction 52 bits。wire 按项目其它整数相同的小端规则保存 `payload_bits`。实现用字节复制在 `double` 与 `uint64` 间转换，不允许违反 strict-aliasing 的指针 reinterpret。

允许：

- 正负有限正规值；
- 正负有限次正规值；
- 规范 `+0.0`。

不允许在线路上出现：

- exponent 全 1 的 NaN 或正负 Infinity；
- 位模式 `0x8000000000000000` 的负零；
- 任何未知 kind 或非零 reserved。

本地 Lua `-0.0` 在 queue 前规范化为 `+0.0` 并正常发送。远端 decoder 不做修复：收到负零 wire 表示发送端违反 protocol v5，必须以 `FramePayloadInvalid` 拒绝整个 packet。这样一个数值只有一种合法 wire 表示。

### Batch、FrameStore 与相等性

decode FRAME_BATCH 时必须先把最多 16 条 record 复制到固定预检数组，逐条完成结构、kind 和浮点规范验证；任何一条非法都不得向任何 sender store 插入部分记录。

duplicate/conflict 比较覆盖 `CustomFrameOpV2` 全部 16 bytes。合法 Float64 的相等性以规范位模式为准，不使用 C/C++ 浮点 `==`、epsilon、Lua number 文本或 JSON 文本。local sealer、remote stores、fan-out retry 和 tombstone 都保存不可变的规范 record；失败重试不得重新进行浮点转换或改变 payload bits。

all-slot ready、原子 Consume、stall timeout、ABORT/GOODBYE 和旧 session packet 验证完全继承 M5。

## Lua 公开契约与确定性分发

M6 暴露 M5-fixed 的七项 API：

```lua
Isaac.Sync.Register(syncId, version, handler) -> port | nil, error
Isaac.Sync.Start()                             -> true | nil, error
Isaac.Sync.IsActive()                          -> boolean
Isaac.Sync.GetLocalSlot()                      -> 0..peerCount-1 | nil
Isaac.Sync.GetPeerCount()                      -> 2..4 | nil
Isaac.Sync.GetPlayerIndexForSlot(senderSlot)   -> 0..peerCount-1 | nil[, error]
Isaac.Sync.Send(port, opcode, payload)         -> targetFrame | nil, error
```

`Send` 继续要求 port 和 opcode 为严格 Lua integer。payload 必须为 Lua 5.3 number，并按 Lua 数值子类型选择 wire kind：

- `lua_isinteger(payload) != 0`：要求 `INT32_MIN..INT32_MAX`，编码为 `Int32`；超范围不自动转成 Float64；
- 否则通过 `lua_tonumberx` 读取 `lua_Number`，要求成功且为有限 binary64，编码为 `Float64`；
- 源码或运算得到的 `1` 是 Int32，`1.0` 是 Float64；数值恰好为整数不会改变其 Lua 子类型；
- NaN 和正负 Infinity 返回 `nil, "float payload must be finite"`；本地 `-0.0` 规范化后接受。

任何参数/范围/浮点失败都不得占用 target、增加 pending、推进 queue cursor/sealer、生成 FRAME_BATCH、推进链路 sequence 或更新成功计数。一个 local slot/target 仍只能有一条 operation，但 M6 的合法 `Send` 不再因多个 Mod 竞争同一初始 target 而返回 `frame already occupied`：local sealer 保存单调 queue cursor，实际 target 取 `max(onlineFrame + leadFrames, nextUnsealedFrame, queueCursor)`，成功后 cursor 推进到 target 的下一帧。因此同一 simulation callback 中的调用按 Lua 实际调用顺序获得连续未来帧，handler 内 Send 也追加到已有队尾。target 计算使用 64-bit 中间值；超出 1024 帧 future window 时返回 `nil, "send queue full"`，到达 `uint32` 上限时返回 target overflow，二者都不改变队列。ACTIVE 限制与每个 sender/frame 的单 operation wire 结构保持 M5。

Lua adapter 必须同时解析并验证 `lua_tonumberx` 与 `lua_pushnumber`，并以 `static_assert(sizeof(double) == 8)` 锁定 native 假设。任一 export 缺失时 M6 不绑定不完整 API。

dispatcher 继续按 sender slot `0..peerCount-1` 升序调用：

```lua
handler(senderSlot, opcode, payload, frame)
```

Int32 使用 `lua_pushinteger`，Float64 从 payload bits 重建 `double` 后使用 `lua_pushnumber`。handler 收到的数值子类型由 wire kind 决定，不能根据数值是否含小数重新推断。handler/ref/stack/pcall/yield 失败后的停止顺序、原 target 恰好调用一次和群组 fatal 规则保持 M5。

## 失败码与状态传播

既有错误码 `0..314` 不改数值，M6 只追加：

```text
315 ManifestDerivedPortCollision
316 FramePayloadInvalid
```

本地非法 Float64 参数继续使用 `LuaSendArgument`；`ManifestDerivedPortCollision` 专用于两个合法、不同 syncId 的派生 port 碰撞；`FramePayloadInvalid` 用于已经进入 wire/frame decode 的非法 kind、reserved、no-op、Int32 高位或 Float64 位模式。

M6 不新增 IPC event type。现有 Lua Send、record sealed/received、dispatch 和 failure event 通过 ABI 5 的 typed payload 字段表达新语义。pre-active 与 ACTIVE 的错误传播、ABORT fan-out 和 fatal gate 保持 M5。

## IPC ABI 5、GUI 与 JSONL

M6 IPC 固定为：

```text
magic          = 0x364D5349  // "ISM6"
abiVersion     = 5
mappingPrefix  = "Local\\IsaacSyncV2.M6."
eventCapacity  = 8192
```

ABI 5 保留 ABI 4 在 event ring 之前的前 1104 bytes 和全部既有 offset。在 M5 `fanout_retry_count` 后追加：

| Offset | 字段 | 类型 | 语义 |
| ---: | --- | --- | --- |
| 1104 | `last_dispatch_payload_kind` | `uint32` | `0=None, 1=Int32, 2=Float64` |
| 1108 | `reserved_m6` | `uint32` | 必须为零 |
| 1112 | `last_dispatch_payload_bits` | `uint64` | authoritative typed bits |
| 1120 | `events` | `IpcEventV5[8192]` | publish/commit ring |

ABI 4 的 `last_dispatch_payload:int32` 仍位于 offset 860：Int32 时写实际值，Float64/None 时写 0，仅用于兼容摘要；M6 GUI 和 analyzer 必须使用新增 kind/bits。

`IpcEventV5` 在 `opcode` 前保持 ABI 4 offset：

| Offset | 字段 | 类型 |
| ---: | --- | --- |
| 80 | `operationFrame` | `uint32` |
| 84 | `senderSlot` | `uint32` |
| 88 | `recipientSlot` | `uint32` |
| 92 | `port` | `uint16` |
| 94 | `opcode` | `uint16` |
| 96 | `payloadKind` | `uint32` |
| 100 | alignment padding | 4 bytes，必须为零 |
| 104 | `payloadBits` | `uint64` |
| 112 | `message` | `char[128]` |

`sizeof(IpcEventV5) == 240`，event offset 为 `1120`，mapping size 精确为：

```text
1120 + 8192 * 240 = 1,967,200 bytes
```

C++ static assertions 与 Rust self-test 必须锁定 magic、ABI、mapping size、event offset/size/capacity 和所有 M6 字段 offset。publish 时先写 payload、清零 padding，最后 release-publish sequence；Injector 读取前后两次核对 sequence 的规则不变。

M6 JSONL 文件名为 `isaac-sync-v2-m6-<pid>-<timestamp>.jsonl`。每个 event 增加或替换为：

```json
{
  "payloadKind": 2,
  "payloadBits": "3ff8000000000000",
  "payload": 1.5
}
```

`payloadBits` 固定为 16 个小写十六进制字符、无 `0x`；Int32 使用规范 64-bit bits，None 为全零。`payload` 对 Int32 为 JSON integer、Float64 为可 round-trip 的有限 JSON number、None 为 `null`。JSONL/analyzer 的一致性依据是 kind/bits，不以浮点文本或解析后的近似值配对。

GUI 显示最后 dispatch 的类型、可读值和 bits，例如 `float64 1.5 [3ff8000000000000]`；port 仍显示四位十六进制。GUI 不增加手工 port、Start、Send、payload 或 roster 控件。Rust/GPUI 侧的逐字段适配契约见 [M6 注入器适配交接](custom-sync-v2-m6-injector-adaptation.md)。

## Group Analyzer

M6 继续使用：

```text
IssacOnlineSync.exe --analyze-group <log1> <log2> [log3] [log4]
IssacOnlineSync.exe --analyze-pair <logA> <logB>
```

analyzer 只接受 2–4 份 M6/ABI 5 日志，不与 M5 日志混合。M5 的 roster、slot、session、逐有向 packet sequence、fan-out、all-slot dispatch 和 event gap 校验全部保留。每条非空 operation 的 identity 扩展为：

```text
(sessionToken, operationFrame, senderSlot,
 port, opcode, payloadKind, payloadBits)
```

每次成功 operation 仍必须对应 `1 accepted + 1 logical sealed + (N-1) received + N dispatched`。任一端 payload kind/bits 不同、Float64 文本相同但 bits 不同、非规范 bits、缺失 typed 字段或 analyzer 观察到未知 kind 时失败。port 派生算法由 native golden vectors锁定；实机 group analyzer 通过共同 manifest hash 与实际 operation port 验证各端使用同一注册结果，不从日志中的显示文本反推 syncId。

typed smoke 首次 ACTIVE 会故意产生三条 `LuaSendRejected/LuaSendArgument`，分别验证 NaN 与正负 Infinity。M6 analyzer 只允许这类本地、未分配 operation frame 的参数拒绝事件作为 API 合约探针；其它 rejection、任一 fatal/pre-active failure 或带有已分配 operation identity 的拒绝仍导致验收失败。

## M6 Typed Payload Smoke Mod

新增独立目录 `v2/test-mod/isaac-sync-v2-m6-typed-payload-smoke`，不得覆盖 M5 smoke 或宝箱房示例。Mod 使用稳定常量：

```lua
local port, registerError = Isaac.Sync.Register(
    "dev.isaacsync.v2.m6-typed-payload-smoke", 1, handler)
```

注册成功后保存返回 port，并验证它是 `1..65535` 的 Lua integer；Mod 中不再定义手工 port。ACTIVE 后每个 local sender 只在前一次 Send 成功后递增 `localSubmissionOrdinal`，交替发送：

- opcode `1`：Int32 `localSubmissionOrdinal`；
- opcode `2`：Float64 `localSubmissionOrdinal + 0.5`。

`.5` 在 binary64 中可精确表示。handler 按 sender slot 保存独立期望 ordinal，使用 `math.type(payload)` 验证 opcode 1 为 `integer`、opcode 2 为 `float`，再验证精确值、frame integer、peer count、slot 范围和无 gap/重复。每个 sender 每种类型每 100 次输出聚合日志。

smoke 在首次 ACTIVE 时还必须验证 NaN 和正负 Infinity 的 Send 返回 `nil,error`，随后同一 callback 的合法 Send 仍能占用原 target，以证明非法输入没有改变 queue。`-0.0` 规范化和 wire 非规范负零由 native tests 锁定，smoke 不依赖平台格式化输出判断符号零。

Mod 不读取本地时间或 RNG，不创建实体、不修改房间/角色/存档。任何 Register、Start、Send、类型、port、ordinal 或 handler 异常必须显式报错。

## 测试与验收

### Native.Tests 与协议模拟

- 保留 protocol v1/v2/v3/v4 golden vectors，新增 protocol v5 header、capability、handshake、Int32、Float64、no-op 和最大 312-byte FRAME_BATCH golden vectors；生产 decoder 对 v1/v2/v3/v4 fail closed。
- port hash锁定 ASCII、非 ASCII UTF-8、长度边界和固定输出；验证 version 不影响 port、结果永不为零、NUL/非法 UTF-8 拒绝，并保存一对固定 `uint16` 碰撞 syncId 作为回归向量。
- manifest 覆盖派生 port 排序/hash、重复 syncId、不同 ID 碰撞、碰撞后 `Start` 粘性失败、Lua state 重建清除，以及不同注册顺序得到相同 fail-closed 结果。
- typed record 覆盖 `INT32_MIN/MAX`、负数高位为零、正负有限 Float64、正零、最小/最大次正规、最小/最大正规值和精确 `.5`；本地 `-0.0` 规范化为正零。
- decoder 拒绝 NaN、正负 Infinity、wire 负零、未知 kind、非零 reserved、port 0 非空字段、Int32 非零高位和错误 record size，且非法 16-record batch 不留下部分插入。
- FrameStore 覆盖 bit-exact duplicate/conflict、Float64 不使用 epsilon、all-slot ready、原子 Consume、reset/tombstone；fan-out 部分成功重试必须复用相同 kind/bits 和 packet bytes。
- 2/3/4 endpoint 握手覆盖 required capability bit 3、M5 capability mismatch、typed warmup/committed batch、逐链路 sequence 和 ABORT。
- dispatcher mock 覆盖 Int32/Float64 Lua push 路径、slot 顺序、no-op、exactly-once、失败后停止更高 slot、handler 内 typed Send 和原 target 恰好一次。

### IPC、GUI 与 Analyzer Self-test

- C++ 先锁定 IPC ABI 5 的 `1967200/1120/240/8192`、所有字段 offset 与 event padding 零值；Rust 注入器同步后再锁定 publish/commit wrap、M6 mapping 创建/重连和 M4/M5/M5-fixed mapping 隔离。
- JSON round-trip 覆盖 Int32、正负 Float64、正零、次正规和最大有限值；读取后 payload bits 必须逐 bit 相同，analyzer 不依赖 locale 或显示精度。
- GUI synthetic snapshot 覆盖 None/Int32/Float64 last dispatch、peer count 2/3/4、未知 slot 和既有群组统计。
- group analyzer 合成 2/3/4 端 mixed-payload PASS 日志，并分别注入 kind mismatch、单 bit payload mismatch、文本相同/bits 不同、缺 typed 字段、未知 kind、缺 receive/dispatch、packet gap 和 slot 顺序错误；验证退出码 0/1/2。

### 构建与真实联机

1. `codex/dll` 构建 Debug/Release Win32 Native 与 Native.Tests，确认零 warning/error，且只写 `out/M6/<Configuration>`；`IssacOnlineSync --self-test`、主程序和 x86 Helper 的 M6 输出由注入器同步分支补齐。
2. 分别执行 2、3、4 peer 会话，全部部署相同 M6 Release DLL 与 typed smoke Mod；确认 protocol 5、ABI 5、派生 port、manifest、roster、slot、session 和 activation 在所有端一致。
3. 每组连续运行至少 3000 ACTIVE frame；每个 sender slot 至少成功分发 1000 条 Int32 和 1000 条 Float64 operation，所有端对每个 sender 的 Lua type、ordinal、port、kind 和 bits 无 gap、重复或差异。
4. 在每一个 endpoint 分别执行三次 250 ms receive delay。stall 期间 frame、typed batch、每条有向 sequence 和 dispatch 不得重复；恢复后从同一 frame 与相同 payload bits 继续。
5. 分别让非协调 participant 和 slot 0 退出；其余端结束整个 session，不选举或缩容。在真正的新 manager/frame baseline 下复用冻结 manifest 与派生 port 建立新 session，并按旧 session tombstone 丢弃迟到 M6 包。
6. 收集全部 2/3/4 份 M6 JSONL 并运行 `--analyze-group`；只有 packet、typed operation fan-out、逐 frame slot 顺序和 kind/bits 全部匹配时退出 0。
7. 回归确认原版 channel `0`、Steam 虚表、M5 Hook callsite 和卸载所有权规则未改变；M5 Native.Tests/golden vectors继续通过。

## 明确不包含

- 与 M5 同局协商、整数模式降级、M5/M6 热升级或跨协议恢复。
- 超过 4 个 Steam peer、一个 peer 多个本地玩家或 player-within-peer 身份。
- ACTIVE 原局加入、退出后缩容继续、扩大 roster、协调端选举/热切换或断线重连。
- 每 slot/frame 多条 operation、action sequence、自动排序或多个 payload。
- Float32、decimal、NaN、Infinity、保留负零，以及字符串/table/blob/数组/结构体 payload。
- RPC、请求/响应、远端 handler 返回值或 yield。
- 动态 port 分配、碰撞探测、人工 port override、GUI 编辑 port/manifest。
- EOS backend、其它 sidecar channel 或 TractorBeam/第三方网络 Hook 协作。
- 多数派跳过慢 peer、将缺失 slot 当 no-op，或任何破坏全组 bit-exact exactly-once 的可用性降级。
