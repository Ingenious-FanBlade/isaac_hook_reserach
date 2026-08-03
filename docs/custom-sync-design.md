# 自定义同步操作设计

## 已固定的三个前置决策

| 主题 | 设计决策 | 验证状态 |
| --- | --- | --- |
| 消息承载 | 按运行时网络后端复用原 P2P connection；Steam/EOS 都使用独立 channel `0xFD` | Steam backend `2` 已完成真实双机验收：两个方向 512 PING/PONG 无丢失、重复、乱序，原版 channel `0` 不受影响；EOS 仍待验证 |
| 玩家键 | 带后端标签的 `PeerKey`；当前 Steam 后端使用 `steam:<SteamID64>`，由冻结 roster 派生 session `playerSlot` | Steam 会话内关联已确认；重连待验证 |
| Lua 分发 | `RVA 0x5110AB` 调用原函数之前 | stall、成功推进、实际输入应用及相对 `MC_POST_UPDATE` 的主线程顺序均已确认 |

这三个决策不修改原版 kind `1`、`0x20` 输入 payload 或 16 字节 `NetInputFrame`，也不假设游戏存在可注册的自定义消息类型。

## 传输分区

游戏存在至少两个网络后端：枚举 `2` 为 Steam `SteamNetworking006`，枚举 `3` 为 EOS。正式 sidecar 先读取运行时后端类型，再选择适配器；不得把某个后端的 peer ID 或参数传给另一个后端。

当前激活的 Steam 分区：

```text
Steam ISteamNetworking P2P connection
├─ channel 0x00 -> 原版 Send/IsAvailable/Read
└─ channel 0xFD -> sidecar Send/IsAvailable/Read
```

- 原版 416 次发送、713 次可用性查询和 413 次接收全部为 channel `0`。
- 原版发送模式 `1` 是 `k_EP2PSendUnreliableNoDelay`；sidecar 操作记录改用 `k_EP2PSendReliable=2`，不能照搬原版模式。
- Steam 原版接收已经显式筛选 channel `0`，无需修改原版 options；sidecar 只轮询 `0xFD`。
- channel 是同一底层 P2P connection 上的虚拟端口，见 [ISteamNetworking::SendP2PPacket](https://partner.steamgames.com/doc/api/ISteamNetworking?l=english)。

EOS 备用分区：

```text
EOS P2P connection / SocketId
├─ channel 0x00 -> 原版 GetNext/Receive（options 副本强制 RequestedChannel=0）
└─ channel 0xFD -> sidecar 轮询与临时队列
```

EOS sidecar 发送参数固定为：

- Local/Remote PUID：复用原连接两端 PUID。
- SocketId：复用原版 SocketId。
- Channel：`0xFD`。
- Reliability：显式可靠模式，不依据 Steam 或 EOS 原版输入包的低延迟不可靠设置推断。
- `bAllowDelayedDelivery`：`0`。

两种后端的 sidecar 接收都只在输入推进前把 `0xFD` 数据归并到独立线程安全缓冲；任何后台回调都不能直接访问 Lua、游戏对象或游戏 STL 容器。

当前实现包含 passive 探针和一个只用于验收的 Steam active 模式。active 不是正式 sidecar 协议，只在双方都加载同一 DLL、处于 backend `2`、自动发现唯一 peer、共同输入相同 session 且分别手动武装后发送 `0xFD`。它不实现 `Isaac.Sync`，也不会向未安装并武装探针的远端主动开始 PING。

active 启动要求 `SteamNetworking006` 的原始 Send/Available/Read 三槽全部属于 `steamclient.dll`。存在 TractorBeam 或未知第三方 Hook 时本轮直接拒绝，不尝试链式兼容；未来若要支持，必须把明确模块版本纳入兼容和握手边界。

## Steam active 验收协议

验收包固定为 60 字节小端布局：

```text
magic "ISCP" | version:u16 | kind:u8 | size:u8
session[16] | senderInstance:u64 | txSequence:u64 | correlation:u64
targetPingCount:u32 | senderOnlineFrame:u32 | crc32:u32
```

CRC32 覆盖前 56 字节；kind 为 HELLO、HELLO_ACK、PING、PONG、FIN、FIN_ACK。每个 sender 的 `txSequence` 跨全部 kind 严格递增，PING correlation 为从 1 开始的 nonce，PONG原样回显。

状态序列固定为：

```text
DISCOVERING（只观察 channel 0）
  -> READY-DISARMED（60 frame + 30 send + 30 receive + 唯一 peer）
  -> HANDSHAKING（双方手动 arm 后 HELLO/ACK）
  -> RUNNING（每个成功 frame 最多一个新 PING）
  -> FINISHING（双方 512 PING/PONG 完成后 FIN/ACK）
  -> POST-OBSERVE（停止 0xFD，继续检查 channel 0）
  -> PASSED / FAILED
```

在 HANDSHAKING/RUNNING/FINISHING 中，每次输入推进调用前最多读取 64 个 `0xFD` 包；PONG 立即发送，新 PING 只在成功推进后发送。因此 stall 不阻塞对已到达包的应答，也不会用 stall 重试次数制造额外 PING。任何 header、session、peer、instance、CRC、序号或状态错误都会 fail closed，之后不再发送 sidecar。

该协议和控制器先完成离线状态机测试，并于 2026-08-03 按真实双机步骤执行通过。每端恰好发送/接收 512 个 PING、发送/接收 512 个 PONG，两个方向的 1028 个全类型包均按 sender instance、`txSequence`、kind、correlation 和 CRC 逐包对应；reject 为 0。active 窗口内原版 channel `0` 的 A/B 成功收发分别为 2929/2929、1977/1977，非零原版 channel 和 `ISCP` 混入均为 0。该结果把 Steam backend `2` 的 `0xFD` 承载升级为“双端已实测”，不外推到 EOS backend `3`。

## 实现准入结论

截至 2026-08-03，消息承载、会话内 Steam PeerKey/设备关联和精确 Lua 分发时机三个核心前置条件均已满足，可以开始实现预期功能的首个受限版本。首版范围固定为：

- 仅 Steam backend `2`，恰好两个 peer，每个 peer 一个玩家。
- 复用原 P2P connection，sidecar 固定 channel `0xFD`、可靠模式 `2`，不修改原版 channel `0` 或输入 payload。
- roster 以双方规范 SteamID64 排序并冻结 `playerSlot`；本局离开后保留 tombstone，不在首版支持重连恢复或中途加入。
- 在 `RVA 0x5110AB` 原调用前执行确定性 sidecar Lua 分发；只允许整数和固定协议字段，不传本地指针、实体地址或时间。
- 对游戏构建、协议版本、roster、Mod/port 清单不一致以及 TractorBeam/未知虚表 Hook 一律 fail closed。

因此现在可以开始实现“正式 sidecar 协议、队列/ready gate、冻结 roster、Lua 注册与 `Isaac.Sync` 最小 API”。但不能把首版描述成通用联机实现：断线重连、单 peer 多本地玩家、EOS backend `3`、第三方网络 Hook 兼容仍是后续扩展。稳定 Mod ID/version 尚未从游戏元数据动态确认，首版应把显式协议/Mod 标识作为配置或编译期常量并纳入握手，不能使用显示名或本地路径代替。

## 稳定 roster 和 `playerSlot`

当前 Steam 后端中，游戏消息和 `device+0x374` 使用的 8 字节 identity 已动态确认为 SteamID64。148 次样本全部满足“最近 Receive 的远端 SteamID64 = identity-match 入参 = 设备保存值”；设备指针和 vector 下标仍只用于当前对象关联。

对局 roster 初始化：

```text
1. 读取运行时后端类型。
2. Steam：本地和远端均规范化为 `steam:<unsigned SteamID64>`；EOS：规范化为 `eos:<ProductUserId_ToString>`。
3. 用后端 tag 加规范二进制 ID 去重、按字节序排序。
4. 冻结排序下标为本局 playerSlot，并把 roster hash 放入握手。
```

生命周期规则：

- 玩家离开：slot 变为 tombstone，本局不复用。
- 同 PeerKey 重连：恢复 tombstone 对应的原 slot。
- 新 PeerKey 中途加入：只有协议明确允许时追加新 slot；不能重排既有 roster。
- 对局结束：销毁 roster、sidecar 队列和所有 Lua registry reference。

若一个 peer 能驱动多个输入设备，协议键必须扩展为 `(PeerKey, localPlayerOrdinal)`。只有原版 payload 元数据或 roster 数据能证明 ordinal 稳定时才启用；否则首版明确拒绝单 peer 多本地玩家，不能偷偷退化为指针或 vector 下标。

## Sidecar 帧模型

```text
baseFrames[playerSlot][frame]   = NetInputFrame
customFrames[playerSlot][frame] = CustomFrameRecord
```

初版单操作记录：

```cpp
struct CustomFrameOp {
    uint16_t port;    // 0 表示 empty/no-op
    uint16_t opcode;
    int32_t payload;
};
```

每个 roster slot、每个 frame 都必须有记录；没有操作也发送 empty。接收端按 `(playerSlot, frame)` 去重，同一 key 内容不同即为协议错误/desync。未来若支持一帧多操作，必须加入稳定 `actionSequence`，并固定按 `playerSlot`、再 `actionSequence` 升序执行。

## Ready gate 和精确分发

```cpp
bool ready_for_frame(uint32_t frame) {
    for (PlayerSlot player : frozenRoster) {
        if (!baseFrames[player].contains(frame)) return false;
        if (!customFrames[player].contains(frame)) return false;
    }
    return true;
}
```

原版 `RVA 0x510980` 在 ready gate 通过后应用全部设备的 frame `F` 输入；到 `RVA 0x5110AB` 时 frame 还没有递增。未来真正的 sidecar Lua 分发放在该 callsite 包装函数中、调用原 `RVA 0x50D640` 之前：

```text
轮询/归并 channel 0xFD
  -> base + custom ready gate
  -> 原版逐设备应用 frame F 输入
  -> RVA 0x5110AB: dispatch_candidate_pre
       -> 按 playerSlot/actionSequence 调 Lua handler
       -> 调用原 RVA 0x50D640
  -> 原版 onlineFrame++
  -> 后续 simulation/Lua 回调
```

这是静态上唯一满足“输入已应用、ready 已通过、frame 尚未递增”的精确位置。双客户端日志已证明：592 个成功 frame 都恰好一次进入该点并由 `F` 推进到 `F+1`；16 次 ready stall 都保持 `F`、返回 `0` 且 candidate 为零；本地设备在 45 个 frame 的 phase 0→1 出现实际按键变化，phase 1→2 始终稳定。专用 Mod marker 的后续单客户端日志又证明 601/601 次 candidate 都早于同一主线程的 `MC_POST_UPDATE`，线程同时等于窗口线程和进程最早创建线程。因此该 Hook 点已完成当前定义下的时序验收。

## Lua API 边界

本阶段不实现 `Isaac.Sync`。未来接口仍遵守以下模型：

```lua
Isaac.Sync(MY_PORT, function(senderSlot, opcode, payload, frame)
    -- deterministic handler
end)

targetFrame = Isaac.Sync(MY_PORT, OP_CALL_F, itemId)
```

- 注册 handler 只发生在本地，不把 closure 发送到网络。
- 提交操作只安排 future frame，不立即调用发起者 handler。
- 网络只传整数和规范协议字段，不传 table、函数、指针、实体地址或本地时间。
- handler 不允许 yield；异常必须终止本局同步扩展，不能只在一个客户端吞掉。
- Lua VM 和游戏对象只在主线程访问。
- `port` 是 Mod 同步命名空间，不是网络端口；稳定 Mod ID/version 尚未确认，因此 Mod 清单握手仍是实现前置项。

## 协议启动条件

active sidecar 只有在双方握手一致时启用。握手至少比较：

- 扩展协议版本和目标游戏构建指纹。
- 自定义 channel 值。
- 排序后的 PeerKey roster hash。
- Mod 稳定 ID/version 与端口表 hash。
- 是否支持单 peer 多本地玩家。

任何不一致都必须在对局推进前失败关闭；不能回退到把自定义数据塞入原版输入 payload。

## 尚需验收

已完成的动态验收：

- ready stall：双客户端实测 16 次失败尝试，frame 不变且 candidate/phase 1 均为零。
- 实际按键变化：45 个 frame 在 phase 0→1 改变，phase 1→2 保持稳定。
- 成功推进：592 个成功 frame 均恰好一次 candidate 并推进到 `F+1`。
- Steam 原版 channel：416 次成功发送、713 次可用性查询和 413 次成功接收全部为 `0`。
- Steam identity：148/148 次远端 SteamID64、游戏 8 字节 identity 与设备保存值一致。
- Lua 顺序：601/601 次 candidate 早于同一主线程的 `MC_POST_UPDATE` marker；pcall 关联、线程和顺序异常均为 `0`。
- Steam `0xFD` 双机传输：每端 512 PING/PONG、1028 个全类型 Send/Receive，两个方向逐包对应，`txSequence=1..1028`、correlation `1..512`，缺失/重复/乱序/reject 均为 0。
- active 窗口原版隔离：A/B channel `0` 成功收发分别为 2929/2929、1977/1977；原版非零 channel、`ISCP` 混入及 candidate/frame 异常均为 0。
- 无第三方虚表 Hook 的安全边界：active 启动时确认 SteamNetworking 三槽属于 `steamclient.dll`；TractorBeam/未知 Hook 固定拒绝，不宣称兼容。

仍需完成：

- 断线重连后 SteamID64 不变并恢复原 slot。
- 若声称支持本地多人，验证 `(PeerKey, localPlayerOrdinal)` 在双方一致。
- 实际启用 EOS backend `3` 时，另行完成 channel、PUID、设备和重连验收。
- 确认游戏元数据中可跨客户端稳定获取的 Mod ID/version；在此之前首版只接受显式协议标识并纳入握手。
- 补测对局创建、正常退出和异常断线时正式 sidecar roster、队列、Lua registry reference 的清理生命周期。

详细 RVA、探针事件和当前实测限制见 [custom-sync-runtime-analysis.md](custom-sync-runtime-analysis.md)。
