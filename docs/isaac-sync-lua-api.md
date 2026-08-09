# Isaac Sync Lua API 参考

本文面向编写 Isaac Sync Mod 的 Lua 作者，说明 `Isaac.Sync` 的 M6 公开接口、生命周期和确定性约束。

当前适配目标是 **V2/M6**：wire protocol 5、IPC ABI 5、2–4 个 Steam peer、由 `syncId` 派生的 port、`Int32`/`Float64` typed payload，以及冻结的 `senderSlot -> Isaac.GetPlayer(index)` 映射。Native M6 契约与 Rust/GPUI 注入器适配均已落地到各自分支；完整产品仍须在分支合并后完成 Native.Tests 和真实 Steam 2/3/4 peer 联合验收。

M6 是独立协议里程碑，不兼容 M4、M5 或 M5-fixed。所有 endpoint 必须同时部署同一套 M6 Native DLL、`IssacOnlineSync.exe`、x86 Helper 和 Mod；不得在同一联机会话混用旧 DLL、注入器、日志或 smoke Mod。

完整协议规则以 [M6 设计](custom-sync-v2-m6-design.md) 为准；注入器、typed JSONL 与 analyzer 规则见 [IssacOnlineSync 设计](issac-online-sync-design.md)。M5-fixed 的历史接口见 [M5-fixed 设计](custom-sync-v2-m5-fixed-design.md)。

旧 **V2/M5** 是 protocol v3，不包含玩家映射 API；M5-fixed 是 protocol v4 / ABI 4。当前仓库已同时包含 Native M6 与 Rust/GPUI 注入器适配，必须成套部署。

## 版本选择

| 项目 | 旧 M5 | M5-fixed | 当前 M6 |
| --- | --- | --- | --- |
| protocol / IPC | v3 / ABI 4 | v4 / ABI 4 | v5 / ABI 5 |
| `Register` | `Register(syncId, version, port, handler)` | 同 M5 | `Register(syncId, version, handler)` |
| `Register` 成功值 | `true` | `true` | 派生出的 `1..65535` port |
| 玩家映射 | 无 | `GetPlayerIndexForSlot(senderSlot)` | 保留，且继续进入 roster/handshake 契约 |
| payload | 严格 `int32` Lua integer | 严格 `int32` Lua integer | `int32` Lua integer 或 finite binary64 Lua float |
| mapping / 日志 | `M5` / `isaac-sync-v2-m5-*` | `M5Fixed` / `isaac-sync-v2-m5-fixed-*` | `M6` / `isaac-sync-v2-m6-*` |
| 产物 | `out/M5` | `out/M5-fixed` | `out/M6/<Configuration>` |

M5-fixed Mod 迁移到 M6 时必须删除手工 port 参数、保存 `Register` 返回的派生 port，并用该返回值调用 `Send`。玩家映射 API 不变，不能把 `senderSlot` 直接传给 `Isaac.GetPlayer`。

## 使用前提

`Isaac.Sync` 由 Native DLL 在已验证的游戏主 Lua state 上注入。Mod 应在正常游戏 Lua callback 中等待 `Isaac.Sync` table 出现；不要缓存来自旧 Lua state 的 function，也不要从自建线程或非游戏回调调用它。

每个联机 endpoint 必须同时满足：

- 部署字节相同的 M6 Native DLL、`IssacOnlineSync.exe`、x86 Helper 和 Isaac.Sync Mod 文件；
- 使用相同的 `syncId`、version 与 handler 实现；port 由 `syncId` 确定性派生，manifest 按规范排序，注册顺序本身不参与 manifest hash；
- 在任何 Mod 调用 `Start` 前完成该会话所需的全部 `Register`；
- 使用 Steam backend，且 roster 稳定为 2–4 个唯一 Steam peer；当前模型要求每个 peer 对应一个玩家。

`Start` 冻结 manifest 后不能再注册新的 handler。因此多个独立 Mod 若要共同使用 Isaac.Sync，必须使用共享 bootstrap，让所有 Mod 先完成注册再只调用一次 `Start`。单独 Mod 不应与 M5 或 M5-fixed smoke Mod 同时启用。

## M6 API 一览

M6 在 `Isaac.Sync` 上绑定七项 API：

```lua
Isaac.Sync.Register(syncId, version, handler)  -- port | nil, error
Isaac.Sync.Start()                             -- true | nil, error
Isaac.Sync.IsActive()                          -- boolean
Isaac.Sync.GetLocalSlot()                      -- 0..peerCount-1 | nil
Isaac.Sync.GetPeerCount()                      -- 2..4 | nil
Isaac.Sync.GetPlayerIndexForSlot(senderSlot)   -- playerIndex | nil[, error]
Isaac.Sync.Send(port, opcode, payload)          -- targetFrame | nil, error
```

所有调用都应来自 Native 绑定的游戏主 Lua state 和主线程上的正常游戏 callback。不要缓存来自旧 Lua state 的 function，也不要从自建线程调用 API。

## API 参考

### `Isaac.Sync.Register`

```lua
local port, err = Isaac.Sync.Register(syncId, version, handler)
```

注册一个确定性 operation handler。成功返回由 `syncId` 派生出的非零 port；失败返回 `nil, error`，不会保留半注册条目。

| 参数 | 类型与范围 | 说明 |
| --- | --- | --- |
| `syncId` | 1–96 bytes 的有效 UTF-8，不含 NUL | 建议使用反向域名，例如 `"com.example.my-mod"`；按原始 UTF-8 bytes 处理，不做 Unicode normalization 或大小写折叠。 |
| `version` | Lua integer，`0..4294967295` | 进入 manifest hash。任一端不同都会阻止握手。 |
| `handler` | 普通 Lua function | 在所有 peer 的同一 simulation frame 调用。不能 yield。 |

port 使用固定 `IsaacSync/port-v1` SHA-256 规则从 `syncId` 原始 bytes 派生：

```text
digest = SHA-256("IsaacSync/port-v1" || LE16(syncIdByteLength) || syncIdBytes)
port   = 1 + (LE32(digest[0..4]) % 65535)
```

结果范围为 `1..65535`；`version`、注册顺序和 handler 不影响结果。Mod 应保存实际返回值，不要保留 M5-fixed 的手工 port 常量，也不应自行重算 port 代替 `Register`。

注册只能在绑定的主 Lua state 和主线程执行。manifest 已冻结、容量达到 64 个条目、参数数量不对、类型/范围错误、非法 UTF-8 或重复 `syncId` 都会失败。同一个 `syncId` 不能重复注册。若两个不同 `syncId` 派生出同一 port，第二次调用返回 `nil, "derived port collision"`，并把 manifest 标记为粘性无效；之后 `Start` 固定返回 `nil, "manifest has derived port collision"`，直到 Lua state 完整重建或 DLL 安全卸载重载。

handler 签名固定为：

```lua
local function handler(senderSlot, opcode, payload, frame)
    -- senderSlot: 0 .. GetPeerCount() - 1
    -- opcode:     Lua integer 0 .. 65535
    -- payload:    M6 Int32 对应 Lua integer；Float64 对应 Lua float
    -- frame:      当前 absolute online frame，Lua integer
end
```

M6 保留 wire kind 对应的 Lua 数值子类型。即使值相等，`1` 与 `1.0` 也分别以 `integer` 和 `float` 到达 handler；不要根据是否含小数重新猜测类型。handler 中的任何未处理错误、yield、无效 registry ref 或 stack 失败都会使整个 ACTIVE 群组 fail closed。handler 不应读取本地时间、随机数、未同步的输入、地址或只存在于单端的游戏对象；它必须在所有端对相同 operation 得到相同行为。

### `Isaac.Sync.Start`

```lua
local ok, err = Isaac.Sync.Start()
```

`Start` 不接受参数。第一次成功调用会规范化并冻结已注册 manifest，记录 Start 意图，然后等待兼容的 Steam group。它可以在进入联机前调用；这不会立即发送 sidecar packet。

成功后返回 `true`。在同一 Lua state 上重复调用是幂等的，仍返回 `true`。manifest 为空、调用线程不正确或 manifest 不合法时返回 `nil, error`。

从正常联机退出、收到 `GOODBYE` 或 roster 缩减后，当前 sidecar session 会结束，但已冻结 manifest、handler refs 和 Start 意图会保留。进入真正的新联机 session 并重新发现稳定 roster 后，runtime 会自动建立新的 session；Mod 不应重复 `Register` 或 `Start`。

### `Isaac.Sync.IsActive`

```lua
local active = Isaac.Sync.IsActive()
```

不接受参数，始终返回 boolean。只有群组已完成 HELLO、WARMUP 和 activation commit，并且 runtime 正在执行确定性 sidecar 时才返回 `true`。

`false` 不一定表示配置错误：它也可能表示仍在等待 Steam、稳定 roster、其它 peer 的 handshake、正常 session 结束后的新 baseline，或 pre-active failure。用 `IssacOnlineSync` 状态和 JSONL 确认具体原因。

### `Isaac.Sync.GetLocalSlot`

```lua
local slot = Isaac.Sync.GetLocalSlot()
```

不接受参数。stable roster 已冻结时返回 Lua integer `0..GetPeerCount()-1`；未进入稳定 2–4 peer roster、正常 reset 后或 session 尚未重新发现 roster 时返回 `nil`。

slot 来自排序后的 Steam roster，是该 session 内确定性 sender 顺序的一部分。它不是本地 co-op 玩家编号，也不能用来推导或暴露 SteamID64。需要定位游戏玩家时必须调用 `GetPlayerIndexForSlot`。

### `Isaac.Sync.GetPeerCount`

```lua
local peerCount = Isaac.Sync.GetPeerCount()
```

不接受参数。stable roster 已冻结时返回 Lua integer `2`、`3` 或 `4`；其它阶段返回 `nil`。它在 HELLO/WARMUP/ACTIVE 均可用，不应假设只有两个 peer。

handler 中应始终按返回值验证 `senderSlot`：

```lua
local peerCount = Isaac.Sync.GetPeerCount()
if peerCount == nil or senderSlot < 0 or senderSlot >= peerCount then
    error("invalid Isaac.Sync sender slot")
end
```

### `Isaac.Sync.GetPlayerIndexForSlot`

```lua
local playerIndex, err = Isaac.Sync.GetPlayerIndexForSlot(senderSlot)
```

把确定性的网络 `senderSlot` 转换为本局冻结的 `Isaac.GetPlayer(playerIndex)` 索引。它只查询已经冻结的 roster 映射，不会在调用时重新读取原版 device vector。

调用必须且只能提供一个严格 Lua integer：

- stable roster 尚未冻结时，合法调用只返回一个 `nil`，没有第二个 error 值；
- roster 已冻结且 slot 合法时，返回 Lua integer `0..GetPeerCount()-1`；
- 参数数量错误、非 integer、slot 越界、Lua state 或线程错误时返回 `nil, error`；
- 同一 ACTIVE session 内结果固定不变；roster 或映射发生稳定变化时 runtime 会结束当前 session，并在新 roster 冻结前重新返回 `nil`。

当前模型要求一个 Steam peer 对应一个游戏玩家。不要使用 `ControllerIndex`、HUD 顺序、输入相关性或房主身份自行推导映射，也不要假设 `senderSlot == playerIndex`。本端玩家索引同样通过组合查询取得：

```lua
local localSlot = Isaac.Sync.GetLocalSlot()
local localPlayerIndex = localSlot ~= nil
    and Isaac.Sync.GetPlayerIndexForSlot(localSlot)
    or nil
```

Mod 可以在进入 ACTIVE 时缓存整数映射，但不应跨 session 缓存映射或 `EntityPlayer` 对象。需要操作玩家时用本 session 的映射重新调用 `Isaac.GetPlayer(playerIndex)`。

### `Isaac.Sync.Send`

```lua
local targetFrame, err = Isaac.Sync.Send(port, opcode, payload)
```

在 future absolute frame 安排一个本地 operation。成功返回目标 frame 的 Lua integer；失败返回 `nil, error`，不会部分入队或推进 sidecar sequence。

port 和 opcode 必须是严格 Lua integer；payload 必须是 Lua 5.3 number：

| 参数 | 类型与范围 | 说明 |
| --- | --- | --- |
| `port` | `1..65535` | 必须是当前冻结 manifest 中已注册的 port。 |
| `opcode` | `0..65535` | 由 Mod 自行定义并在 handler 中验证。 |
| `payload`（integer） | `-2147483648..2147483647` | 编码为 `Int32`；超范围不会自动转成 Float64。 |
| `payload`（float） | 有限 IEEE-754 binary64 | 编码为 `Float64`；允许正负有限正规值、次正规值和 `+0.0`。 |

Lua 数值子类型决定 wire kind：

```lua
Isaac.Sync.Send(port, 1, 1)       -- Int32，handler 中 math.type(payload) == "integer"
Isaac.Sync.Send(port, 2, 1.0)     -- Float64，handler 中 math.type(payload) == "float"
Isaac.Sync.Send(port, 3, -0.0)    -- Float64；发送前规范化为 +0.0
```

NaN 和正负 Infinity 返回 `nil, "float payload must be finite"`。字符串、boolean、table、超出 int32 的 Lua integer 以及缺失 payload 都会失败。参数验证失败不得占用 target、增加 pending、推进 sealer 或 packet sequence。

成功条件还包括：调用来自绑定主 Lua state/主线程、manifest 已冻结、runtime 为 ACTIVE、当前 online frame 和 local sealer 可用，并且计算出的 target 尚未被该本地 slot 的另一条 operation 占用。target 总在未来并受 lead-frame 约束；不要假设它恰好等于某个常量偏移。

每个 local sender slot 在同一个 target frame 最多只能提交一条 operation。两个 Mod 或同一 Mod 的两次 Send 竞争同一个 frame 时，最先成功者保留，后续调用返回 `nil, "frame already occupied"`。只有 Send 成功后才递增本地 ordinal、修改 Mod 的提交状态或显示“已同步”。

调用方不会立即执行自己的 handler。operation 在目标 frame 与每个远端 operation 一起，严格按 sender slot 升序分发给所有 peer；本地发起端也在同一时机执行 handler。handler 内允许再次调用 `Send`，但它只能安排更晚的 future frame，不能修改当前正在分发的 frame。

## M6 推荐模板

下面的模板演示等待七项 API、保存派生 port、一次注册/冻结、构建 slot/player 双射、交替提交 Int32/Float64，以及只在成功 `Send` 后递增 ordinal。

```lua
local mod = RegisterMod("Example Isaac Sync Mod", 1)

local SYNC_ID = "com.example.isaac-sync-mod"
local SYNC_VERSION = 1
local OPCODE_INTEGER = 1
local OPCODE_FLOAT = 2

local registered = false
local port = nil
local activeSession = false
local localOrdinal = 1
local expectedBySender = {}
local playerIndexBySlot = {}

local function onOperation(senderSlot, opcode, payload, frame)
    local peerCount = Isaac.Sync.GetPeerCount()
    if peerCount == nil or senderSlot < 0 or senderSlot >= peerCount then
        error("invalid sender slot")
    end
    local ordinal = expectedBySender[senderSlot]
    if ordinal % 2 == 1 then
        if opcode ~= OPCODE_INTEGER or math.type(payload) ~= "integer" or
           payload ~= ordinal then
            error("unexpected Int32 operation")
        end
    else
        if opcode ~= OPCODE_FLOAT or math.type(payload) ~= "float" or
           payload ~= ordinal + 0.5 then
            error("unexpected Float64 operation")
        end
    end
    expectedBySender[senderSlot] = ordinal + 1

    local playerIndex = Isaac.Sync.GetPlayerIndexForSlot(senderSlot)
    if playerIndex ~= playerIndexBySlot[senderSlot] then
        error("frozen player mapping changed")
    end
    local player = Isaac.GetPlayer(playerIndex)
    if player == nil then error("mapped player is unavailable") end

    -- 在此只对 player 执行所有端都可重复得到相同结果的游戏逻辑。
end

function mod:PostUpdate()
    local sync = Isaac.Sync
    if type(sync) ~= "table" or type(sync.Register) ~= "function" or
       type(sync.Start) ~= "function" or type(sync.IsActive) ~= "function" or
       type(sync.GetLocalSlot) ~= "function" or
       type(sync.GetPeerCount) ~= "function" or
       type(sync.GetPlayerIndexForSlot) ~= "function" or
       type(sync.Send) ~= "function" then
        activeSession = false
        return
    end

    if not registered then
        local err
        port, err = sync.Register(SYNC_ID, SYNC_VERSION, onOperation)
        if port == nil then
            error("Isaac.Sync.Register failed: " .. tostring(err))
        end
        if math.type(port) ~= "integer" or port < 1 or port > 65535 then
            error("Isaac.Sync.Register returned invalid port")
        end

        local started, startErr = sync.Start()
        if not started then error("Isaac.Sync.Start failed: " .. tostring(startErr)) end

        registered = true
        return
    end

    if not sync.IsActive() then
        activeSession = false
        return
    end

    if not activeSession then
        local peerCount = sync.GetPeerCount()
        if peerCount == nil then error("ACTIVE without frozen roster") end
        expectedBySender = {}
        playerIndexBySlot = {}
        local seenPlayers = {}
        for slot = 0, peerCount - 1 do
            expectedBySender[slot] = 1
            local playerIndex, mappingErr = sync.GetPlayerIndexForSlot(slot)
            if playerIndex == nil then
                error("player mapping unavailable: " .. tostring(mappingErr))
            end
            if playerIndex < 0 or playerIndex >= peerCount or
               seenPlayers[playerIndex] then
                error("player mapping is not a bijection")
            end
            seenPlayers[playerIndex] = true
            playerIndexBySlot[slot] = playerIndex
        end
        localOrdinal = 1
        activeSession = true
    end

    local opcode = localOrdinal % 2 == 1 and OPCODE_INTEGER or OPCODE_FLOAT
    local payload = opcode == OPCODE_INTEGER and localOrdinal or localOrdinal + 0.5
    local target, err = sync.Send(port, opcode, payload)
    if target == nil then error("Isaac.Sync.Send failed: " .. tostring(err)) end
    localOrdinal = localOrdinal + 1
end

mod:AddCallback(ModCallbacks.MC_POST_UPDATE, mod.PostUpdate)
```

实际 Mod 应限制提交频率，避免和自身其它 operation 争用 target。M6 typed smoke 的权威实现位于 `v2/test-mod/isaac-sync-v2-m6-typed-payload-smoke`（随 Native M6 分支合并进入工作树）；旧 M5/M5-fixed smoke 不得用于 M6 适配验收。

## 常见错误与排查

| 现象或错误 | 常见原因 | 处理 |
| --- | --- | --- |
| `Isaac.Sync` 为 `nil` | M6 Native DLL 尚未在可验证 Lua callback 绑定，或 DLL/游戏环境不兼容。 | 在后续游戏 callback 重试；检查 `IssacOnlineSync` 的 runtime 状态与 ABI 5 兼容条。 |
| `manifest frozen` | 已经调用过 `Start`。 | 不要在同一 Lua state 中再次 Register；新 Mod 必须在 Start 前由共享 bootstrap 注册。 |
| `syncId already registered` | 同一 `syncId` 在当前 Lua state 注册了两次。 | 只注册一次并保存第一次返回的 port；不要把 `Register` 当幂等查询。 |
| `derived port collision` | 两个不同 `syncId` 按 `port-v1` 派生到同一 port。 | 更改其中一个稳定 `syncId` 并让所有 endpoint 同步更新；当前 Lua state 必须完整重建。 |
| `manifest has derived port collision` | 当前 Lua state 曾发生派生 port 碰撞，粘性无效状态阻止 `Start`。 | 重建 Lua state 或安全卸载重载 DLL；仅删除后注册条目不能恢复。 |
| `integer payload out of int32 range` | Lua integer 超出 `INT32_MIN..INT32_MAX`。 | 缩小 integer；若协议确实需要 binary64，显式生成 Lua float 并让所有 handler 按 Float64 处理。 |
| `float payload must be finite` | payload 是 NaN 或正负 Infinity。 | 不发送该值；普通 Mod 不应把非法浮点探针用于业务流程。 |
| `port not registered` | `Send` 使用了手工 port、旧 M5-fixed 常量或另一条 manifest entry 的 port。 | 只使用本次 `Register` 实际返回的 port。 |
| `sync inactive` | session 尚未 ACTIVE、已经结束或已 fatal。 | 不要把 Send 当可靠队列；等待下一次 `IsActive()` 为 true。 |
| `frame already occupied` | 同一 local slot 已占用计算出的 target。 | 仅在成功 Send 后更新状态；下一 callback 重试或合并你的 Mod operation。 |
| `GetPlayerIndexForSlot` 返回单个 `nil` | stable roster 尚未冻结或 reset 后仍在等待新 roster。 | 等待 `GetPeerCount()` 和映射可用；不要猜测或复用上一局映射。 |
| `senderSlot is outside the frozen roster` | 查询了负数或 `>= GetPeerCount()` 的 slot。 | 把远端数据视为无效；handler 始终先验证 sender slot。 |
| handler 后整组停止 | handler error、yield、参数验证失败或不同端游戏状态分歧。 | 把 handler 写成纯确定性逻辑，检查所有端 JSONL 的首个 failure。 |

不要根据错误字符串做协议逻辑分支；错误文本供诊断使用，稳定的应用逻辑应基于返回值、`IsActive()` 和你自己的 Mod 状态。

## M6 Native candidate API

M6 保留 M5-fixed 的七项 API，只改变 `Register` 并扩展 `Send` payload。以下代码必须在 M6 DLL、完成 ABI 5 适配的 M6 `IssacOnlineSync` 和 M6 Mod 同时部署后使用：

## Typed JSONL 与组分析

M6 日志名为 `isaac-sync-v2-m6-<pid>-<timestamp>.jsonl`。每条事件都包含 typed 三字段：

```json
{
  "payloadKind": 2,
  "payloadBits": "3ff8000000000000",
  "payload": 1.5
}
```

`payloadKind` 中 `0=None`、`1=Int32`、`2=Float64`；`payloadBits` 始终是 16 个小写十六进制字符。日志和 analyzer 以 kind/bits 作为 operation identity，`payload` 只是必须能逐 bit 还原的展示值。Mod 不应解析 JSON 浮点文本来实现游戏协议。

收集同一 session 的 2–4 份日志后运行：

M6 会把同一 local sender 的成功调用按 Lua 实际调用顺序排队。多个 Mod 在同一个 simulation frame 调用 `Send` 时，第一条获得当前最早可用 target，后续条目获得连续的未来 target；每次调用都返回自己实际分配到的 frame。队列只延后 operation 的执行，不会因为 backlog 主动阻止当前原版帧推进。每个 sender/target 在 wire 上仍只有一条 operation，跨 sender 的同 frame 分发仍按 sender slot 升序执行。

队列最多提前占用现有 1024 帧 future window。窗口已满时，新调用返回 `nil, "send queue full"`；随着 online frame 推进和记录封包，调用方可以再次尝试。非法参数、未注册 port、NaN/Infinity、队满和 frame overflow 都不会推进排队位置、pending 计数或 sidecar sequence。

M6 的 `Start()` 保持无参与幂等，但成功返回表示“Start 意图已接受”，不表示 manifest 已在该 C 调用内冻结。Native 会等包含首次 `Start` 的完整 simulation Lua callback 成功返回后再冻结，因此同一 callback sweep 中的多个独立 Mod 可以各自执行 `Register()` 和 `Start()`，无需共享 bootstrap。已进入后续 callback 才尝试的动态注册不在此保证内；真正冻结后仍返回 `manifest frozen`。

`GetPlayerIndexForSlot` 在 M6 中保持 M5-fixed 的参数、返回值与生命周期契约。M6 roster/handshake 继续覆盖冻结玩家顺序，因此 Mod 不得把 sender slot 直接当作 `Isaac.GetPlayer` 索引。

M6 不支持 Float32、NaN、Infinity、保留负零、字符串/table/blob payload、同一 sender/target 的多 operation 或 RPC。详细的 wire、ABI、JSONL 和测试契约见 [M6 设计](custom-sync-v2-m6-design.md)。

## 确定性编程清单

- 把 `syncId`、version、opcode 和派生 port 规则当作联机协议的一部分；M5-fixed 的手工 port 在迁移 M6 后删除，修改协议字段时必须让所有 endpoint 同步更新。
- 所有端启用相同 Mod 集和相同版本。M6 允许同一 simulation callback sweep 中的后续 Mod 在 Start 意图接受后继续注册；注册顺序可以不同，但不能让条件分支改变最终 manifest。
- `Send` 是未来帧提交，不是即时远程调用；不要依赖 handler 的返回值。同帧多次调用会排到更晚的连续 target，调用方应保留返回值并控制提交速率，避免耗尽 future window。

```powershell
$p = Start-Process .\IssacOnlineSync.exe `
    -ArgumentList @('--analyze-group', '.\peerA.jsonl', '.\peerB.jsonl') `
    -NoNewWindow -Wait -PassThru
$p.ExitCode
```

3/4 peer 依次追加日志路径。退出码 `0` 表示 typed operation、fan-out、packet sequence、exactly-once 和 dispatch slot 顺序全部匹配；`1` 表示验收不一致；`2` 表示参数、文件或日志 schema 错误。

官方 M6 typed smoke 会在每个 endpoint/session 首次 ACTIVE 时故意提交 NaN、正 Infinity、负 Infinity 三个非法探针。analyzer 只豁免这三次无 operation identity 的 `LuaSendArgument(302)` 拒绝；普通 Mod 的其它 rejection、fatal 或不完整 operation 仍会使验收失败。

## 从 M5-fixed 迁移

1. 删除手工 `PORT` 常量和 `Register` 的 port 参数。
2. 保存 `Register(syncId, version, handler)` 返回的派生 port，并只用该值调用 `Send`。
3. 原有 int32 payload 可以继续使用，但必须保持 Lua `integer` 子类型和 int32 范围。
4. 新增 Float64 opcode 时，用 `math.type(payload) == "float"` 验证 handler 参数；不要把 integer/float 混为同一 schema。
5. 保留 `GetPlayerIndexForSlot`，不要退回 `senderSlot == playerIndex` 的假设。
6. 所有 endpoint 同时替换为 M6 DLL、注入器、Helper 和 Mod，并重新执行完整 group analyzer；M5-fixed 日志不能作为 M6 验收输入。

M6 不支持 Float32、NaN、Infinity、保留负零、字符串/table/blob payload、同一 sender/frame 多条 operation 或 RPC。

## 确定性编程清单

- 把 `syncId`、version、opcode、payload Lua 子类型和派生 port 规则当作联机协议的一部分；修改后必须让所有 endpoint 同步更新。
- 只使用 `Register` 返回的 port；不要硬编码、手工覆盖或自行实现碰撞探测。
- 用 `math.type` 区分 Int32 与 Float64，并拒绝 opcode/type 不匹配；不要按显示文本或 epsilon 判断 wire identity。
- `senderSlot` 是 canonical Steam sender slot，不是玩家索引；对玩家执行行为前必须通过本 session 的 `GetPlayerIndexForSlot` 映射。
- 只缓存当前 ACTIVE session 的整数映射，不跨 session 复用 player index 或 `EntityPlayer` 引用。
- 每个 handler 对同一 `(senderSlot, opcode, payload, frame)` 必须执行相同逻辑；验证输入后遇到异常应明确报错。
- 不在 handler 中使用本地时间、RNG、未同步输入、内存地址、文件、网络请求或仅单端存在的实体选择结果。
- 不把缺失 operation 当 no-op，不手动修改 roster，不在 ACTIVE 中尝试加入/移除 peer。
- 在真实 2/3/4 peer 运行后，用 M6 `IssacOnlineSync.exe --analyze-group` 分析该组全部 JSONL；离线测试不能替代实机验收。分支内 Native 与注入器测试通过不等于完整 Steam 联合发布验收完成。
