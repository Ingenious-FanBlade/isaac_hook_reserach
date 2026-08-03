# 自定义同步 V1 实现设计

## 目标与准入依据

V1 的目标是在不修改原版输入 payload、channel `0` 或 `NetInputFrame` 的前提下，为两个 Steam 联机客户端提供按 simulation frame 对齐的自定义整数操作，并在确定性的主线程位置调用本地 Lua handler。

实现已具备三项前置证据：

- Steam backend `2` 的 channel `0xFD` 已完成真实双机验收：每端 512 PING/PONG，两个方向的 1028 个全类型包逐包对应，无丢失、重复、乱序或 reject；原版 channel `0` 未受影响。
- 当前会话内，远端 SteamID64 与游戏 8 字节 identity、`NetInputDevice` 的关联已确认，可作为 `PeerKey`。
- `RVA 0x5110AB` 原调用前已确认是单次分发点：全部设备输入已应用，online frame 仍为 `F`，并且早于同一主线程的 `MC_POST_UPDATE`。

详细证据见 [custom-sync-runtime-analysis.md](custom-sync-runtime-analysis.md)。

## V1 支持矩阵

| 项目 | V1 状态 |
| --- | --- |
| 游戏版本 | 仅已验证的 x86 `isaac-ng.exe` 构建；所有 RVA 必须配合机器码/结构特征验证 |
| 网络后端 | 仅 Steam backend `2` / `SteamNetworking006` |
| 会话规模 | 恰好两个 Steam peer |
| 本地玩家 | 每个 peer 恰好一个玩家 |
| 自定义传输 | 原 P2P connection，channel `0xFD`，`k_EP2PSendReliable=2` |
| 原版网络 | channel `0` 完全不改写、不筛选、不包装 payload |
| 操作模型 | 每个 sender、每个 target frame 最多一条 `CustomFrameOp`；空帧发送 no-op |
| Lua 参数 | `port:uint16`、`opcode:uint16`、`payload:int32`、`frame:uint32` |
| 重连/中途加入 | 不支持；发生后本局同步扩展 fail closed |
| 单 peer 本地多人 | 不支持 |
| EOS backend `3` | 不支持 |
| TractorBeam/未知 Steam Hook | 不支持；发现后拒绝启动 |

V1 不把“首版可运行”描述为通用联机兼容。任何超出上表的会话都必须在发送 sidecar 数据前拒绝。

## 总体结构

```text
Lua Mod
  -> Isaac.Sync.Register / Isaac.Sync.Send
  -> MainThreadSyncRuntime
       ├─ ManifestRegistry
       ├─ FrozenRoster
       ├─ LocalFrameSealer
       ├─ RemoteFrameQueue
       └─ DeterministicDispatcher
  -> SteamSidecarTransport
       └─ SteamNetworking006 channel 0xFD
```

组件职责：

- `SteamSidecarTransport`：只获取当前 Steam 接口、发送/轮询 `0xFD`、验证 packet header/CRC/sequence；不持有 Lua 对象。
- `SessionHandshake`：验证游戏构建、协议、roster、显式 Mod manifest 和参数上限，协商 session 与 activation frame。
- `FrozenRoster`：把两个 SteamID64 规范化、排序并冻结为数值 `playerSlot`。
- `FrameStore`：保存本地未封存操作以及两个 slot 的已封存 frame record。
- `MainThreadSyncRuntime`：在输入推进前排空网络、封存 future frame、执行自定义 ready gate。
- `DeterministicDispatcher`：在 `RVA 0x5110AB` 原调用前按 slot 升序调用 Lua handler。
- `LuaBinding`：注册 API、保存/释放 registry reference、限制参数类型和调用阶段。

V1 不创建网络工作线程。Steam polling、队列合并、ready gate 和 Lua 调用全部发生在已确认的游戏主线程。共享日志记录器可以继续由外部控制器转存，但不能在 Hook 热路径写文件。

## 运行状态机

```text
DORMANT
  -> DISCOVERING       本地 Start 已请求；解析 Steam 接口、本地/远端 PeerKey 和 manifest
  -> HELLO             coordinator 发起正式握手
  -> WARMUP            冻结 roster，交换 activationFrame 之前的 frame record
  -> ACTIVE            custom ready gate 与确定性 Lua 分发生效
  -> STOPPING          正常结束，只清理未来未消费数据
  -> STOPPED

任一阶段 -> FAILED_PRE_ACTIVE   激活前失败，保持原版游戏继续运行
ACTIVE 后 -> FAILED_FATAL       激活后失败，禁止静默回退并停止 frame 推进
```

激活前没有任何自定义操作被执行，因此握手超时或 manifest 不一致可以安全地关闭 sidecar、继续原版联机。激活后如果某一端已经执行过自定义操作，就不能只在本端关闭扩展并继续游戏；这会造成静默 desync。V1 在这种情况下保持 custom gate 关闭并显示致命错误，要求用户退出本局。

DLL 默认保持 DORMANT。至少一个 manifest entry 注册后，Lua 必须显式调用 `Isaac.Sync.Start()` 才允许 discovery 和 HELLO；Start 之前对 channel `0xFD` 的调用数必须为 0。Start 可以在进入联机前调用，此时只设置本地请求标志，直到确认 Steam backend `2`、恰好两个 peer 和 manifest 已冻结才开始握手。

## 运行时定位与 Hook 边界

所有地址均按 `moduleBase + RVA` 使用，并在写入前验证当前机器码：

| 用途 | RVA/对象 | 必须验证的特征 | V1 行为 |
| --- | --- | --- | --- |
| 输入推进包装 | `0x50B8E5` | `E8 96 50 00 00` | 进入原 `RVA 0x510980` 前轮询 sidecar、封存 local future frame、执行 custom ready gate |
| 确定性分发 | `0x5110AB` | `6A 00 8B CF E8 90 C5 FF FF 8B 8F B0 18 00 00` | 调用原 `RVA 0x50D640` 前分发 frame `F` |
| Lua 类注册 | `0x466960` | `55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 ?? ?? ?? ?? 50 81 EC 44 01 00 00 53` | 原注册完成后在同一 `lua_State*` 上增加 `Isaac.Sync` 绑定 |
| 网络后端对象 | `0x879A58` | 对象虚表必须为 `moduleBase + 0x7A2440` | 否则不是 Steam backend `2`，拒绝启动 |
| Steam 上下文 | `0x85C51C` / init `0x676090` | 描述符和 `SteamNetworking006` 字符串/接口结构一致 | 只取得接口，不改写 Steam 虚表 |

正式 V1 不沿用验证探针对 Steam Send/Available/Receive 三槽的替换：

1. 通过已验证的 `SteamInternal_ContextInit` 边界取得 `SteamNetworking006` 接口。
2. 检查接口前三个函数当前都属于 `steamclient.dll`。
3. 缓存接口和函数指针，只用它们直接发送/轮询 channel `0xFD`。
4. 不替换 Steam 虚表，因此原版 channel `0` 不经过本项目的生产 Hook。

若发现 `tractor_beam_native_hook.dll`、函数所有者不是 `steamclient.dll`，或运行中虚表发生变化，立即 fail closed。V1 不尝试盲目加入第三方 Hook 链。

Callsite 的安装和恢复继续使用已验证的 x86 `call rel32` 位移替换：写入时短暂挂起其他线程，写后刷新 instruction cache；卸载时只恢复本 DLL 确实拥有的位移。禁止使用断点、单步或调试器 patch 作为产品机制。

## PeerKey 与冻结 `playerSlot`

规范键：

```text
PeerKey = "steam:" + unsigned-decimal SteamID64
```

启动要求同时得到：

- 本地 SteamID64：从游戏当前 Steam 上下文取得，并与本地输入设备 identity 交叉检查。
- 唯一远端 SteamID64：从同步设备 identity/已确认的原版关联取得。
- 两个值非零、互不相同，且双方握手声明的集合完全一致。

排序和 slot：

```text
roster = sort_unsigned_uint64_ascending([localSteamId, remoteSteamId])
playerSlot = index_of(localSteamId or remoteSteamId in roster) // 0 或 1
rosterHash = SHA256("steam-v1" || roster[0]:u64le || roster[1]:u64le)
```

设备指针和 vector 下标不进入网络协议。会话激活后 roster 不允许变化；identity 消失、增加第三个 peer 或本地/远端角色无法唯一确定时进入 fatal failure。本局不复用 tombstone，也不实现重连恢复。

## 显式 Mod manifest

V1 不依赖尚未确认的游戏 metadata 字段。Mod 作者在 Lua 注册时显式提供稳定标识：

```lua
Isaac.Sync.Register("com.example.mod", 1, 0x1201, function(senderSlot, opcode, payload, frame)
    -- deterministic handler
end)
```

约束：

- `syncId`：1..96 字节 UTF-8，建议反向域名；不能使用显示名、本地路径或 DLL 文件名。
- `version`：`uint32`，由 Mod 作者在协议不兼容时递增。
- `port`：`1..65535`；`0` 永久保留为 empty/no-op。
- 单个 Lua state 最多 64 个注册项；同一 port 或同一 `(syncId, version, port)` 重复注册均报错。
- manifest 在握手开始时冻结；ACTIVE 后禁止新增、替换或删除 handler。

manifest 规范序列化按 `(syncId UTF-8 字节序, version, port)` 排序：

```text
entryCount:u16
repeat entryCount:
  idLength:u16 | idBytes[idLength] | version:u32le | port:u16le
```

`manifestHash = SHA256(serializedManifest)`。握手只发送 hash 和条目数，不发送 Lua closure。双方 hash 不同则激活前失败。

## 正式线协议

所有多字节整数均为小端。packet 使用 `#pragma pack(push, 1)` 等价布局，不直接发送编译器未固定布局的 C++ 对象。

### 公共 header

```cpp
struct SidecarHeaderV1 {
    uint8_t  magic[4];          // "ISCS"
    uint16_t protocolVersion;   // 1
    uint8_t  kind;
    uint8_t  headerSize;        // 48
    uint8_t  sessionId[16];
    uint64_t senderSteamId;
    uint64_t messageSequence;   // sender 的全部 kind 共用，1 开始
    uint16_t payloadSize;
    uint16_t flags;             // V1 必须为 0
    uint32_t crc32;             // header[0..43] + payload
};
```

固定大小 48 字节。CRC32 覆盖 header 的前 44 字节和 payload；不覆盖 `crc32` 字段自身。Steam 可靠有序仍是传输要求，CRC 用于检测实现错误、错误 session 和异常 payload，不作为对抗性认证。

通用校验顺序：packet 总长、magic、version、header size、kind、flags、payload size、session、sender SteamID、CRC、`messageSequence`。尚未绑定 session 时，来自唯一远端 PeerKey 且 `messageSequence=1` 的首个 HELLO 是唯一例外：先完成其余校验，再把 header 中的 session 设为候选 session；此后所有 packet 都必须精确匹配。任一失败不得把数据交给 frame queue 或 Lua。

### 消息类型

| 值 | kind | 用途 |
| ---: | --- | --- |
| 1 | `HELLO` | coordinator 提出 session、构建/roster/manifest 和能力参数 |
| 2 | `HELLO_ACK` | responder 回显自身参数并确认 session |
| 3 | `ACTIVATE` | coordinator 固定 `activationFrame` 和最终 handshake hash |
| 4 | `ACTIVATE_ACK` | responder 确认双方的 activation frame record 已进入本地队列 |
| 5 | `FRAME_BATCH` | 发送连续的 local `CustomFrameOp` |
| 6 | `ABORT` | 激活前可安全关闭；激活后仅作为错误通知，不能触发静默回退 |
| 7 | `GOODBYE` | 正常对局结束后的 best-effort 通知 |

coordinator 固定为 roster 中较小的 SteamID64。它生成 128 位随机 `sessionId`；responder 只有在本地也处于 armed/DISCOVERING 且 sender 等于唯一远端 PeerKey 时才接受 HELLO。

### HELLO / HELLO_ACK payload

```cpp
struct HelloPayloadV1 {
    uint8_t  buildHash[32];
    uint8_t  rosterHash[32];
    uint8_t  manifestHash[32];
    uint32_t onlineFrame;
    uint16_t leadFrames;        // V1 默认 12
    uint16_t maxBatchRecords;   // V1 固定 16
    uint32_t capabilities;      // V1 必须为 0
};
```

`buildHash = SHA256(PE TimeDateStamp || SizeOfImage || 磁盘映像中 .text 的 raw bytes || V1 关键 RVA/协议常量)`。不能直接 hash 已加载的 `.text`，因为 ASLR relocation 和其他运行时 patch 会造成两机无意义差异；实现应以 `isaac-ng.exe` 的只读磁盘映像计算，随后再用当前内存机器码检查关键 Hook 点。所有 hash、lead 和上限必须完全相同。

### ACTIVATE / ACTIVATE_ACK payload

```cpp
struct ActivatePayloadV1 {
    uint32_t activationFrame;
    uint16_t leadFrames;
    uint16_t reserved;          // 0
    uint8_t  handshakeHash[32];
};
```

coordinator 在收到有效 HELLO_ACK 后按以下规则选择：

```text
activationFrame = max(localOnlineFrameNow, remoteHelloOnlineFrame) + 60
```

responder 收到 ACTIVATE 时必须满足 `activationFrame >= localOnlineFrame + leadFrames`，否则激活前失败。`handshakeHash` 覆盖 protocol、session、两个 PeerKey、三个 hash、lead、batch limit 和 activation frame。

收到/发出 ACTIVATE 后双方进入 WARMUP，但仍透明执行原版 frame。responder 只有在本地已经封存并发送 `activationFrame`、同时已经收到 coordinator 的 `activationFrame` record 时才发送 ACTIVATE_ACK；coordinator 只有在收到 ACK 且本地也具备两个 slot 的 activation record 后才把握手标为 committed。双方只有在 committed 且到达 activation frame 时启用 custom ready gate。若在 activation frame 前没有完成该条件，按激活前失败处理，不允许单边进入 ACTIVE。

### FRAME_BATCH payload

```cpp
struct CustomFrameOpV1 {
    uint16_t port;       // 0 = empty/no-op
    uint16_t opcode;
    int32_t  payload;
};

struct FrameBatchPrefixV1 {
    uint32_t firstFrame;
    uint16_t recordCount; // 1..16
    uint16_t recordSize;  // 8
};
// 后接 recordCount 个 CustomFrameOpV1
```

最大 packet 为 `48 + 8 + 16*8 = 184` 字节。senderSteamId 唯一决定记录属于哪个 slot，payload 不再携带可伪造的 playerSlot。batch 中记录对应 `[firstFrame, firstFrame + recordCount)` 的连续 frame。

记录校验：

- 接受窗口固定为 `[currentFrame - 32, currentFrame + 1024]`。
- 同一 `(senderSlot, frame)` 首次写入；完全相同的重复记录可计数后忽略，内容不同立即 fatal。
- `port=0` 时 opcode 和 payload 必须都为 0。
- 非零 port 必须存在于冻结 manifest；未知 port fatal。
- 已消费 frame 的迟到数据不得再次分发。

## future frame 封存与发送

V1 参数：

```text
leadFrames = 12
maxBatchRecords = 16
maxFutureWindow = 1024
maxPendingLocalOps = 256
```

`leadFrames` 是握手一致的调度提前量，不保证网络总能在 12 帧内到达；迟到时 custom ready gate 会 stall，因此只影响流畅度，不改变执行顺序。

每次进入输入推进包装函数、当前 online frame 为 `F` 时：

1. 排空最多 64 个 `0xFD` packet，并把 FRAME_BATCH 合并到 remote frame store。
2. 若 `F + leadFrames` 尚未封存，封存从 `sealedThrough + 1` 到 `F + leadFrames` 的所有本地 frame。
3. 有 pending op 的 frame 写入该操作；没有操作的 frame 写入 `{port=0, opcode=0, payload=0}`。
4. 把新封存的连续记录按最多 16 条组成 FRAME_BATCH，并立即发送。
5. 已封存内容永久不可修改。

Lua 提交操作时：

```text
candidate = CurrentOnlineFrame() + leadFrames
targetFrame = max(candidate, sealedThrough + 1, lastAssignedLocalFrame + 1)
```

若 target 超过 future window、pending 容量耗尽或 session 未 ACTIVE，返回 `nil, error`。多次 Lua 调用按主线程调用顺序分配到递增 target frame，因此 V1 始终保持“每 sender 每 frame 最多一条”。提交时不调用 handler。

stall 重试同一个 `F` 时，`sealedThrough` 不变，不重复封存、不重复发送，也不递增 operation sequence。本行为已经由 2026-08-03 active 测试中 A 的 657 次 stall 与恰好 512 个 PING验证了限流基础，正式 frame record 仍需单独验收。

## custom ready gate

握手完成但 `F < activationFrame` 时，只 warmup 队列并无条件执行原版路径。到 activation frame 后：

```cpp
bool CustomReady(uint32_t frame) {
    return localFrames.contains(frame) && remoteFrames.contains(frame);
}
```

输入推进包装流程：

```text
FrameUpdateHook(F)
  -> drain channel 0xFD
  -> seal/send local F+lead
  -> if ACTIVE && F>=activationFrame && !CustomReady(F): return 0
  -> call original RVA 0x510980
```

只有 sidecar ACTIVE 后才允许提前返回 0；DORMANT、握手和 warmup 阶段必须透明调用原函数。原函数自身仍负责 base input ready gate。结果组合为：

- custom 未 ready：不调用原函数，不进入 candidate，不推进 frame。
- custom ready、base 未 ready：原函数返回 0，不进入 candidate，不推进 frame。
- 两者都 ready：原函数应用设备输入、进入 candidate、推进到 `F+1`。

连续 5 秒仍缺少当前 frame record 时进入 `FAILED_FATAL`。激活后不得通过“禁用 custom gate”恢复原版推进。

## 确定性分发

`RVA 0x5110AB` Hook 在调用原 `RVA 0x50D640` 之前读取当前 frame `F`：

```text
for senderSlot in [0, 1]:
    op = customFrames[senderSlot][F]
    if op.port != 0:
        handler = frozenManifest.handler(op.port)
        call handler(senderSlot, op.opcode, op.payload, F)
call original RVA 0x50D640
```

约束：

- 每个成功 frame 恰好分发一次；保存 `lastDispatchedFrame`，重复进入即 fatal。
- slot 顺序固定为 0 后 1；V1 每 slot 每 frame 最多一条，不需要额外 action sequence。
- 两端都执行本地和远端操作，发起者不能提前执行。
- handler 再次调用 `Isaac.Sync.Send` 只能安排 future frame，不能重入或改写当前 frame。
- 分发完成且原输入推进成功返回后，才删除 frame `F`；保留最近 32 帧摘要用于诊断。

## Lua API

V1 在 `Isaac.Sync` table 下注册五个函数：

```lua
Isaac.Sync.Register(syncId, version, port, handler) -> true | nil, error
Isaac.Sync.Start()                                   -> true | nil, error
Isaac.Sync.Send(port, opcode, payload)               -> targetFrame | nil, error
Isaac.Sync.IsActive()                                -> boolean
Isaac.Sync.GetLocalSlot()                            -> 0 | 1 | nil
```

handler 签名：

```lua
function(senderSlot, opcode, payload, frame)
end
```

Lua 约束：

- 所有数值必须能无损转换到指定整数范围；不接受 table、userdata、浮点 payload 或 string payload。
- handler 必须是普通不可 yield 的函数。
- Register 只允许在 manifest 冻结前调用；Start 原子地冻结 manifest，重复 Start 只返回当前状态，不重建 session。
- Send 只允许在 ACTIVE 且当前线程为已确认主线程时调用。
- handler 不得依赖本地时间、渲染状态、未同步 RNG、指针或只在一端存在的实体。
- Lua 错误记录 port、senderSlot、frame 和错误文本，并把本局同步扩展置为 `FAILED_FATAL`；不得只在一端吞错继续。
- 对局结束或 Lua state 销毁时对所有 handler 执行 `luaL_unref`。

注册应复用游戏现有 Lua 调用包装和错误处理上下文。裸 `lua_pcall` 仅可在确认与游戏 wrapper 等价后使用；否则通过已逆向的原生 callback 调用边界执行。

## 固定容量与内存模型

V1 热路径不分配内存。建议固定上限：

| 资源 | 上限 |
| --- | ---: |
| manifest entries | 64 |
| pending local operations | 256 |
| 每 slot frame ring | 2048 条 |
| 单次 drain packet | 64 |
| packet buffer | 512 字节；V1 合法 packet 最大 184 字节 |
| 最近诊断事件 | 4096 条共享环形缓冲 |

frame ring 的槽位必须同时保存绝对 frame、状态和 record，不能仅用 `frame % capacity` 判断命中。写入冲突、窗口越界或容量不足都是协议错误，不能覆盖尚未消费的数据。

## 失败策略

激活前可恢复失败：

- 游戏构建、backend、peer 数、Steam 函数所有者或机器码不匹配。
- manifest、roster、lead、capability 或 handshake hash 不一致。
- HELLO/ACTIVATE 超时。

处理：记录原因、停止 `0xFD`、清空未激活数据，继续原版 channel `0`。

激活后致命失败：

- session/sender/CRC/sequence/kind 异常。
- frame record 缺失超时、冲突、未知 port 或窗口越界。
- roster/Steam 虚表运行中变化。
- Lua handler 缺失、异常或尝试 yield。
- 同一 frame 重复分发。

处理：best-effort 发送一次 ABORT，停止新增操作和 frame 推进，持续显示/记录错误，要求退出本局。不得静默回退到原版推进。

## 生命周期与卸载

会话对象绑定以下 generation：

```text
manager pointer + Steam interface pointer + sorted roster + Lua state + activation sessionId
```

任一成员变化都视为会话切换。V1 生命周期规则：

- DORMANT/握手阶段发现变化：清空状态并重新 discovery。
- ACTIVE 后发现变化：fatal，不尝试重连。
- 正常对局结束：停止发送、释放 Lua refs、清空 frame rings 和 manifest freeze，再回到 DORMANT。
- DLL 卸载：ACTIVE/FAILED_FATAL 或 Hook 尚未排空时拒绝卸载；只有主线程清理 Lua refs、恢复 callsite/IAT 且活动 Hook 连续为 0 后释放。

正式实现必须补测对局创建、正常退出、返回菜单、Mod reload 和异常断线；通过前不能把生命周期写成动态已确认。

## 可观测性

保留现有 JSONL 基础字段，并新增：

- `sync_state_change`：旧/新状态、原因、session 截断、online frame。
- `sync_handshake`：build/roster/manifest hash 截断、lead、activation frame。
- `sync_frame_send/receive`：sender slot、first frame、count、message sequence、CRC。
- `sync_ready_stall`：frame、缺失 slot、持续时间和重试次数。
- `sync_dispatch`：frame、sender slot、port、opcode；payload 可配置脱敏。
- `sync_failure`：阶段、稳定错误码、最后连续 message/frame sequence。
- `sync_summary`：收发、stall、dispatch、最大队列深度、恢复结果。

文档和普通日志不记录完整 SteamID64；原始诊断文件允许保留，但跨机器分析后只记录 hash 或截断值。

## 实现阶段

### M1：生产骨架和身份

- 从 active verifier 中分离通用 packet codec、CRC、共享日志和安全 Hook 恢复代码。
- 取得但不替换 `SteamNetworking006` 虚表。
- 实现本地 SteamID64 获取、设备 identity 交叉检查、两 peer roster 与所有 fail-closed 条件。
- passive 模式回归必须保持字节和原版网络完全透明。

### M2：正式握手

- 实现 build/roster/manifest hash、HELLO/ACK、ACTIVATE/ACK 和状态机模拟器。
- 激活前失败必须能无副作用回到原版游戏。
- 双机只跑握手/warmup，不执行 Lua 操作。

### M3：frame store 和 ready gate

- 实现 pending op、seal、empty record、FRAME_BATCH、固定 frame ring。
- 在 `RVA 0x50B8E5` 增加 custom ready gate。
- 用双机延迟/stall 验证不重复封存、发送、消费或推进。

### M4：Lua API 和分发

- 在真实 Lua 注册入口增加 `Isaac.Sync` table。
- 实现 registry、参数检查、manifest freeze 和五个 API。
- 在 `RVA 0x5110AB` 原调用前按 slot 分发。
- 使用测试 Mod 同步一个仅依赖整数参数的可见操作和确定性计数器。

### M5：故障与生命周期

- 覆盖错误 packet、manifest mismatch、未知 port、Lua exception、断线和虚表变化。
- 验证正常退出、返回菜单、拒绝 active unload、Lua unref 和 Hook 恢复。
- 两端保留完整 JSONL并运行成对分析器。

## 测试与验收

离线测试：

- 所有 wire struct 的大小、偏移、小端编码和 CRC golden vector。
- build/roster/manifest/handshake hash 的跨进程一致性。
- 两个内存 endpoint 的完整握手、warmup、frame seal、stall、dispatch 和 shutdown。
- 多次 Send 调用分配递增 target frame；stall 不改变 sealedThrough。
- duplicate、gap、乱序、错误 session/sender/CRC/port/frame/window 和容量耗尽。
- 激活前失败可恢复；激活后失败不能继续推进。

真实双机 V1 通过条件：

- 双方 build、roster、manifest、session 和 activation frame 一致。
- 至少连续 3000 个 ACTIVE frame，每 slot 每 frame 恰好一条 record，frame key 无缺口、重复或冲突。
- 注入至少 3 段各 250 ms 的接收延迟；stall 期间 candidate 为 0、frame 不变、seal/send 不重复，恢复后继续同一 frame。
- 至少发送 1000 个非 empty 操作；两端按 `(frame, senderSlot, port, opcode, payload)` 完全一致，handler 各执行一次。
- 原版 channel `0` 继续全部成功且不含 `ISCS`；channel `0xFD` 只含合法 V1 packet。
- 双方最终游戏状态检查 hash 一致；Lua exception、manifest mismatch 和断线 fault case 均按定义 fail closed。
- 正常结束后游戏继续运行、Lua refs 清零、探针模块消失、callsite/IAT 恢复；可访问的 x32dbg 会话确认 running、breakpoint 0、patch 0。

## V1 之后

以下项目不进入 V1 实现：

- Steam 断线重连、tombstone 恢复和中途加入。
- 单 Steam peer 多本地玩家及稳定 `localPlayerOrdinal`。
- EOS backend `3` 的 PUID、SocketId、RequestedChannel 适配。
- TractorBeam 或其他网络 Hook 的协作适配器。
- 每 slot 每 frame 多操作、字符串/table payload、请求-响应抽象。
- 从游戏 metadata 自动取得稳定 Mod ID/version。

这些扩展必须增加协议 capability/version，并重新完成握手、顺序、ready gate、生命周期和双机故障测试，不能以 V1 的 Steam 两 peer 结果直接推定兼容。
