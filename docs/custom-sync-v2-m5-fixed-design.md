# Isaac Sync V2/M5-fixed：确定性玩家主体映射

## 1. 背景与问题

M5 的 `senderSlot` 是按 SteamID64 升序排列后的确定性网络槽位；它不是
`Isaac.GetPlayer(index)` 的玩家索引，也不是 `EntityPlayer.ControllerIndex`。
在已复现的两人会话中，同一 Steam roster 曾分别出现正序与反序的玩家映射。
Mod 若把 sender slot、玩家索引或本端 HUD slot 互相代用，会让
不同 endpoint 对不同玩家执行 `TakeDamage`、血量检查或移速计时，并最终触发
原版联机 desync。

M5-fixed 必须提供经过握手验证的双向语义边界：传输仍使用排序后的 Steam
sender slot，Lua 游戏行为则通过冻结的映射解析到同一个
`Isaac.GetPlayer(index)`。无法证明映射一致时必须 fail closed，不能扫描输入、
HUD slot 或 ControllerIndex 进行猜测。

## 2. 新增 Lua API

### `Isaac.Sync.GetPlayerIndexForSlot`

```lua
local playerIndex = Isaac.Sync.GetPlayerIndexForSlot(senderSlot)
```

- 接受且只接受一个 Lua integer。
- stable roster 尚未冻结时返回 `nil`。
- roster 已冻结时，`senderSlot` 必须位于
  `0 .. GetPeerCount() - 1`；越界、类型、Lua state 或调用线程错误返回
  `nil, error`。roster 未冻结仍只返回单个 `nil`。
- 成功时返回该 sender 在所有 endpoint 上对应的
  `Isaac.GetPlayer(playerIndex)` 索引。
- M5 当前布局仍限定一个 Steam peer 对应一个游戏玩家，因此返回值范围为
  `0 .. GetPeerCount() - 1`。同一 Steam peer 的多个本地 co-op 玩家仍不支持。
- ACTIVE 生命周期内映射不可改变；发生变化时结束当前 session，重新发现并完成
  新握手前不得再次 ACTIVE。

本端玩家通过现有接口组合取得：

```lua
local localSlot = Isaac.Sync.GetLocalSlot()
local localPlayerIndex = localSlot ~= nil
    and Isaac.Sync.GetPlayerIndexForSlot(localSlot)
    or nil
```

不新增仅返回本端玩家的重复接口。

## 3. Roster 与映射模型

读取原版 `NetInputDevice*` vector 时同时保留两种视图：

1. `steam_ids`：按 SteamID64 升序排列，继续定义 sender slot、mesh 路由和原有
   canonical roster。
2. `player_slots_in_game_order`：按 NetInputDevice 原始 vector 顺序，将每个 Steam
   身份转换成其 canonical sender slot。数组下标就是候选 Isaac player index，
   数组值是 sender slot。

由第二个数组构造逆表 `player_index_by_slot`，供 Lua API 查询。例如原始游戏顺序
为 `[slot 1, slot 0]` 时，逆表为 `slot 0 -> player 1`、
`slot 1 -> player 0`。

### 3.1 `slot -> playerIndex` 的冻结构建算法

在每次 roster 观察中，必须先保留原始 vector 位置，再生成 canonical roster；不得先
排序再试图恢复玩家顺序。以 `N = peer_count`、`i` 为原始 device vector 下标、`s` 为
canonical slot，步骤固定如下：

```text
raw_steam_ids[i] = SteamID64(NetInputDeviceVector[i])       // i = 0 .. N - 1
steam_ids        = sort_ascending(copy(raw_steam_ids))      // canonical slot 的定义

for each playerIndex i in 0 .. N - 1:
    s = index_of(steam_ids, raw_steam_ids[i])
    player_slots_in_game_order[i] = s
    player_index_by_slot[s] = i
```

因此 `player_slots_in_game_order` 的下标是 `playerIndex`，值是 `senderSlot`；
`player_index_by_slot` 的下标是 `senderSlot`，值是 `playerIndex`。生产代码使用
`player_index_by_slot` 回答 `GetPlayerIndexForSlot(slot)`，不得在 Lua API 调用时重新
读取 vector。

构建一次候选映射时必须同时验证：

- `N` 位于 2–4；每个 `raw_steam_ids[i]` 非零；
- 排序后的 `steam_ids` 严格递增，且本端 SteamID64 恰好出现一次；
- 每个计算出的 `s` 位于 `0 .. N - 1`，且 `player_index_by_slot[s]` 之前未赋值；
- 构建完成后两个数组均为长度 `N` 的排列；
- 连续两次候选的 `steam_ids`、`local_slot`、`player_slots_in_game_order` 和逆表完全
  相同，才允许冻结并公开给 Lua。

`NetInputDeviceVector[i] -> Isaac.GetPlayer(i)` 是当前实机证据支持的映射假设；它不是
由 SteamID、房主身份、ControllerIndex 或 HUD 推导出来的。冻结后每次 runtime 环境复验
仍要重建候选映射并逐字段比较；不同即停止当前 sidecar session、清空冻结映射，等待
新 roster 完成两次一致观察和新握手。

映射只有满足以下条件才有效：

- peer 数为 2–4；
- 每个设备身份为非零 SteamID64；
- SteamID64 全部唯一且本地身份只出现一次；
- 原始顺序包含每个 canonical slot 且恰好一次；
- 连续两次观察得到完全相同的 canonical roster 和玩家顺序；
- ACTIVE 后每次环境复验仍得到同一映射。

`GroupRoster::operator==` 和稳定性跟踪必须包含玩家顺序。session reset、Lua state
切换和 roster 退役必须同时清除映射，禁止复用上一局的 player index。

## 4. 双人实机证据（2026-08-06）

两轮实验使用同一对 Steam 身份，匿名 roster token 均为 `0xCE0846E9`。两轮中
A 始终为 canonical slot 0，B 始终为 canonical slot 1，证明 canonical slot 没有
随 endpoint 视角或本局玩家顺序改变。

### 4.1 反序会话

- A/B 的 `local_slot` 分别为 0/1。
- A 的 24,112 次、B 的 23,343 次 post-frame 稳定观测全部得到相同原始顺序：
  `device index 0 -> slot 1`、`device index 1 -> slot 0`。
- 两端 Lua 身份一致：player 0 为 ControllerIndex 1、InitSeed 4187071164；player 1
  为 ControllerIndex 2、InitSeed 2314112793。
- mapping analyzer PASS；两端各自对每个 slot 得到 6 个独占输入相关性票：
  `slot 0 -> player 1`、`slot 1 -> player 0`。

对应数组为：

```text
player_slots_in_game_order = [1, 0]
player_index_by_slot       = [1, 0]
```

### 4.2 正序会话（A 房主、B 加入）

- A/B 的 `local_slot` 仍分别为 0/1。
- A 的 2,512 次、B 的 2,537 次 post-frame 观测全部得到：
  `device index 0 -> slot 0`、`device index 1 -> slot 1`。
- 两端 Lua 身份一致：player 0 为 ControllerIndex 3、InitSeed 2383649148；player 1
  为 ControllerIndex 4、InitSeed 3221493058。
- 两端记录了完全相同的四个独占长脉冲：player 0 的 204/300-frame 脉冲只对应
  slot 0，player 1 的 178/218-frame 脉冲只对应 slot 1。
- 稳定跨度分别为 2,511/2,536 frame，因此未达到 analyzer 的 3,000-frame 发布门禁；
  此次结果属于强映射证据，但不记作完整 gate PASS。

对应数组为：

```text
player_slots_in_game_order = [0, 1]
player_index_by_slot       = [0, 1]
```

### 4.3 当前结论与边界

1. canonical slot 由 SteamID64 升序定义；它与房主/加入者身份、HUD 位置和本端视角
   无关。同一 roster 中 A/B 的 canonical slot 在两轮实验里保持不变。
2. 同一 canonical roster 的原始 device 顺序可以在不同会话中改变，因此绝不能假设
   `slot == playerIndex`，也不能把某次反序结果固化成 `playerIndex = 1 - slot`。
3. 两轮、两个 endpoint 的身份样本与独占输入样本均支持
   `NetInputDevice vector index i == Isaac.GetPlayer(i)`。生产实现应将该关系作为仍需
   2/3/4 peer 完整门禁验证的映射假设。
4. A 房主时观察到 A/player 0、B/player 1，但现有样本不足以把“房主恒为 player 0”
   写成契约；重连、不同加入顺序和 3/4 peer 仍必须实测。
5. ControllerIndex 在两轮中由 1/2 变为 3/4，不是稳定身份，不能作为生产映射依据。

## 5. 握手、协议与兼容性

- 将 wire `kProtocolVersion` 从 `3` 升至 `4`。协议 3 与协议 4 的 endpoint 不得
  建立 M5-fixed session。
- 尚未实现的 M6 wire 顺延至 protocol `5`，不得与 M5-fixed 共用 protocol `4`。
- roster 摘要改为同时哈希 canonical Steam roster 与
  `player_slots_in_game_order`。SHA-256 输入精确为：无 NUL 域字符串
  `IsaacSyncV2/M5-fixed/roster-v4`、LE `peerCount:u16`、LE 排序后
  `SteamID64:u64[peerCount]`、LE
  `player_slots_in_game_order:u16[peerCount]`；不混入本地 slot。
- HELLO/ACK 继续使用现有 32-byte `roster_hash` 字段，因此不扩大 wire payload。
  任一 endpoint 的玩家顺序不同会产生 roster hash mismatch，并在 ACTIVE 前失败。
- M5-fixed 使用独立输出 `out/M5-fixed/<Configuration>`、IPC magic `ISMF`、
  mapping `Local\\IsaacSyncV2.M5Fixed.<pid>` 和日志前缀
  `isaac-sync-v2-m5-fixed-`；IPC 布局版本保持 `4`。使用 roster/event 记录匿名映射，
  例如 `slot0->player1, slot1->player0`；不得在新增日志中输出原始 SteamID64。
- Lua `Isaac.Sync` table 的预分配函数容量由 6 调整为 7，并注册一个新函数。
- 由于 build fingerprint 包含 wire protocol version，协议升级会让旧、新 DLL 的
  build hash 也不一致，形成第二层混用保护。
- 当前正式文档 `isaac-sync-lua-api.md` 在实现、测试和真实联机验证完成前不更新。

## 6. Runtime 状态要求

- `GetPlayerIndexForSlot()` 仅从冻结的 roster 返回数据，不能现场重读 device vector。
- 映射变化与 roster 变化采用相同的正常 session retirement 路径；ACTIVE 中检测到
  变化时停止 sidecar frame 推进并按现有安全策略结束会话。
- 所有 Lua API 只允许绑定的主 Lua state 和主线程调用，并沿用现有 stack 恢复、
  cleanup 和错误报告约束。

## 7. 实现门禁与位置

原始设计要求玩家映射实现前先通过独立 probe 的 2、3、4 peer mapping-only 实机证据门禁。
probe 不加载 M5 DLL、不调用 Steam Send/Receive、不占用 channel `0xFD`，并通过原始
device 输入摘要与 Lua `GetMovementInput()` 的独占脉冲独立证明映射。操作流程见
[`custom-sync-v2-m5-fixed-prereq-validation.md`](custom-sync-v2-m5-fixed-prereq-validation.md)。

### 7.1 2026-08-06 实现范围决定

由于当前环境无法组织 3/4 peer 实验，项目明确豁免“3/4 peer 实机 PASS 后才能实现”的
前置条件，并以两轮 2 peer 正序/反序证据继续实现。此决定不把两人证据表述为三人或四人
证据：生产算法继续接受 2–4 peer，Native.Tests 必须枚举 2/3/4 peer 的全部玩家顺序排列，
但发布状态中必须标记 3/4 peer 玩家映射为**尚未实机验证**。未来取得 3/4 peer 条件时仍按
前置验证文档补做实验，不改变或追认当前证据范围。

证据通过后实现位置为：

- `runtime_roster.hpp/.cpp`：扩展 roster 数据结构、原始顺序采集、逆表和摘要计算。
- `runtime.cpp`：注册/清理 Lua API，冻结并返回 slot-to-player 映射，发布匿名映射事件。
- `protocol.hpp` 及相关协议测试：升级 protocol version 并验证旧协议拒绝。
- `native-tests/main.cpp`：增加 roster 排列、稳定性、hash 和 Lua 接口覆盖。

上述范围决定允许开始修改 `v2/native` 并生成隔离的 M5-fixed 候选 DLL。正式 Lua API
文档仍需等待新的 2 peer M5-fixed 正序/反序联机验收通过后再更新。

## 8. 验收测试

- 对 2、3、4 peer 的所有 roster 排列验证 `slot -> player index` 逆表。
- 覆盖已复现的反序样例：slot 0 映射 player 1、slot 1 映射 player 0。
- 重复、缺失、本地身份不唯一、映射变化和不同 endpoint 顺序必须在 ACTIVE 前失败。
- 协议 3 与协议 4、不同 mapping hash、不同 build/manifest 不得进入 ACTIVE。
- Lua API 覆盖无参/多参、非整数、越界、未冻结返回 nil、ACTIVE 冻结映射和 cleanup。
- 真实 Steam 2–4 peer 日志必须在每端显示相同匿名映射，并用 Injector
  `--analyze-group` 验证无 desync、无协议混用和无 handler 分歧。
