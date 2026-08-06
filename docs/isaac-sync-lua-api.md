# Isaac Sync Lua API 参考

本文面向编写 Isaac Sync Mod 的 Lua 作者，说明 `Isaac.Sync` 的公开接口、生命周期和确定性约束。

当前可运行的发布接口是 **V2/M5**：protocol v3、2–4 个 Steam peer、固定整数 payload。本文也包含 **V2/M6 设计预览**，但 M6 的 protocol v4、派生 port 和浮点 payload 尚未包含在 M5 DLL 中。不要把 M6 调用方式用于 M5，也不要在同一联机会话混用 M4、M5 与未来 M6 的 DLL 或 Mod。

完整协议规则以 [M5 设计](custom-sync-v2-m5-design.md) 为准；M6 的未来契约以 [M6 设计](custom-sync-v2-m6-design.md) 为准。

## 版本选择

| 项目 | 当前 M5（可运行） | M6（设计中） |
| --- | --- | --- |
| protocol / IPC | v3 / ABI 4 | v4 / ABI 5 |
| `Register` | `Register(syncId, version, port, handler)` | `Register(syncId, version, handler)` |
| `Register` 成功值 | `true` | 派生出的 port |
| payload | 严格 `int32` Lua integer | `int32` Lua integer 或 finite binary64 Lua float |
| 产物 | `out/M5` | 计划为 `out/M6` |

本文的“当前 API”章节只描述 M5。M6 预览不改变 M5 的源码兼容性结论。

## 使用前提

`Isaac.Sync` 由 Native DLL 在已验证的游戏主 Lua state 上注入。Mod 应在正常游戏 Lua callback 中等待 `Isaac.Sync` table 出现；不要缓存来自旧 Lua state 的 function，也不要从自建线程或非游戏回调调用它。

每个联机 endpoint 必须同时满足：

- 部署完全相同版本的 Native DLL、Injector 和 Isaac.Sync Mod 文件；
- 使用相同的 `syncId`、version、port 与 handler 实现；manifest 按规范排序，注册顺序本身不参与 manifest hash；
- 在任何 Mod 调用 `Start` 前完成该会话所需的全部 `Register`；
- 使用 Steam backend，且 M5 roster 稳定为 2–4 个唯一 Steam peer。

`Start` 冻结 manifest 后不能再注册新的 handler。因此多个独立 Mod 若要共同使用 Isaac.Sync，必须使用共享 bootstrap，让所有 Mod 先完成注册再只调用一次 `Start`。单独 Mod 不应与 M5 smoke Mod 同时启用。

## 当前 M5 API

### `Isaac.Sync.Register`

```lua
local ok, err = Isaac.Sync.Register(syncId, version, port, handler)
```

注册一个确定性 operation handler。成功返回 `true`；失败返回 `nil, error`，不会抛出 Lua exception。

| 参数 | 类型与范围 | 说明 |
| --- | --- | --- |
| `syncId` | 1–96 bytes 的稳定 UTF-8 标识 | 建议使用反向域名，例如 `"com.example.my-mod"`；不能使用昵称、安装路径或随机值。 |
| `version` | Lua integer，`0..4294967295` | 进入 manifest hash。任一端不同都会阻止握手。 |
| `port` | Lua integer，`1..65535` | Mod 的 operation namespace；`0` 保留为 no-op。所有已注册 Mod 中必须唯一。 |
| `handler` | 普通 Lua function | 在所有 peer 的同一 simulation frame 调用。不能 yield。 |

注册只能在绑定的主 Lua state 和主线程执行。manifest 已冻结、容量达到 64 个条目、port 重复、参数数量不对或类型/范围错误都会失败。

handler 签名固定为：

```lua
local function handler(senderSlot, opcode, payload, frame)
    -- senderSlot: 0 .. GetPeerCount() - 1
    -- opcode:     Lua integer 0 .. 65535
    -- payload:    M5 中为 Lua integer INT32_MIN .. INT32_MAX
    -- frame:      当前 absolute online frame，Lua integer
end
```

handler 中的任何未处理错误、yield、无效 registry ref 或 stack 失败都会使整个 ACTIVE 群组 fail closed。handler 不应读取本地时间、随机数、未同步的输入、地址或只存在于单端的游戏对象；它必须在所有端对相同 operation 得到相同行为。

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

`false` 不一定表示配置错误：它也可能表示仍在等待 Steam、稳定 roster、其它 peer 的 handshake、正常 session 结束后的新 baseline，或 pre-active failure。用 Injector 状态和 JSONL 确认具体原因。

### `Isaac.Sync.GetLocalSlot`

```lua
local slot = Isaac.Sync.GetLocalSlot()
```

不接受参数。stable roster 已冻结时返回 Lua integer `0..GetPeerCount()-1`；未进入稳定 2–4 peer roster、正常 reset 后或 session 尚未重新发现 roster 时返回 `nil`。

slot 来自排序后的 Steam roster，是该 session 内确定性 sender 顺序的一部分。它不是本地 co-op 玩家编号，也不能用来推导或暴露 SteamID64。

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

### `Isaac.Sync.Send`

```lua
local targetFrame, err = Isaac.Sync.Send(port, opcode, payload)
```

在 future absolute frame 安排一个本地 operation。成功返回目标 frame 的 Lua integer；失败返回 `nil, error`，不会部分入队或推进 sidecar sequence。

M5 的参数全部必须为严格 Lua integer：

| 参数 | 范围 | 说明 |
| --- | --- | --- |
| `port` | `1..65535` | 必须是当前冻结 manifest 中已注册的 port。 |
| `opcode` | `0..65535` | 由 Mod 自行定义并在 handler 中验证。 |
| `payload` | `-2147483648..2147483647` | 传输为固定 `int32`。 |

成功条件还包括：调用来自绑定主 Lua state/主线程、manifest 已冻结、runtime 为 ACTIVE、当前 online frame 和 local sealer 可用，并且计算出的 target 尚未被该本地 slot 的另一条 operation 占用。target 总在未来，至少受 M5 lead frame 约束；不要假设它恰好等于某个常量偏移。

每个 local sender slot 在同一个 target frame 最多只能提交一条 operation。两个 Mod 或同一 Mod 的两次 Send 竞争同一个 frame 时，最先成功者保留，后续调用返回 `nil, "frame already occupied"`。只有 Send 成功后才递增本地 ordinal、修改 Mod 的提交状态或显示“已同步”。

调用方不会立即执行自己的 handler。operation 在目标 frame 与每个远端 operation 一起，严格按 sender slot 升序分发给所有 peer；本地发起端也在同一时机执行 handler。handler 内允许再次调用 `Send`，但它只能安排更晚的 future frame，不能修改当前正在分发的 frame。

## M5 推荐模板

下面的模板只使用当前 M5 API。它演示等待 API、一次注册/冻结、动态 peer count 验证和只在成功 Send 后递增 ordinal。

```lua
local mod = RegisterMod("Example Isaac Sync Mod", 1)

local SYNC_ID = "com.example.isaac-sync-mod"
local SYNC_VERSION = 1
local PORT = 0x4201
local OPCODE_INCREMENT = 1

local registered = false
local activeSession = false
local localOrdinal = 1
local expectedBySender = {}

local function onOperation(senderSlot, opcode, payload, frame)
    local peerCount = Isaac.Sync.GetPeerCount()
    if peerCount == nil or senderSlot < 0 or senderSlot >= peerCount then
        error("invalid sender slot")
    end
    if opcode ~= OPCODE_INCREMENT or math.type(payload) ~= "integer" then
        error("unexpected Isaac.Sync operation")
    end
    if payload ~= expectedBySender[senderSlot] then
        error("sender ordinal gap")
    end
    expectedBySender[senderSlot] = payload + 1

    -- 在此只执行双方都可重复得到相同结果的游戏逻辑。
end

function mod:PostUpdate()
    local sync = Isaac.Sync
    if type(sync) ~= "table" or type(sync.Register) ~= "function" or
       type(sync.Start) ~= "function" or type(sync.Send) ~= "function" then
        activeSession = false
        return
    end

    if not registered then
        local ok, err = sync.Register(SYNC_ID, SYNC_VERSION, PORT, onOperation)
        if not ok then error("Isaac.Sync.Register failed: " .. tostring(err)) end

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
        for slot = 0, peerCount - 1 do expectedBySender[slot] = 1 end
        localOrdinal = 1
        activeSession = true
    end

    local target, err = sync.Send(PORT, OPCODE_INCREMENT, localOrdinal)
    if target == nil then error("Isaac.Sync.Send failed: " .. tostring(err)) end
    localOrdinal = localOrdinal + 1
end

mod:AddCallback(ModCallbacks.MC_POST_UPDATE, mod.PostUpdate)
```

实际 Mod 应限制提交频率，避免和自身其它 operation 争用 target。测试 Mod 可参考 `v2/test-mod/isaac-sync-v2-m5-multipeer-smoke`；会改变游戏状态的示例见 `v2/test-mod/isaac-k-to-treasure-room`。

## 常见错误与排查

| 现象或错误 | 常见原因 | 处理 |
| --- | --- | --- |
| `Isaac.Sync` 为 `nil` | Native DLL 尚未在可验证 Lua callback 绑定，或 DLL/游戏环境不兼容。 | 在后续游戏 callback 重试；检查 Injector 的 runtime 状态。 |
| `manifest frozen` | 已经调用过 `Start`。 | 不要在同一 Lua state 中再次 Register；新 Mod 必须在 Start 前由共享 bootstrap 注册。 |
| `manifest port already registered` | 两个 manifest entry 使用同一 M5 port。 | 为其中一个 Mod 选择新的唯一 `1..65535` port，并在所有 endpoint 部署相同修改。 |
| `sync inactive` | session 尚未 ACTIVE、已经结束或已 fatal。 | 不要把 Send 当可靠队列；等待下一次 `IsActive()` 为 true。 |
| `frame already occupied` | 同一 local slot 已占用计算出的 target。 | 仅在成功 Send 后更新状态；下一 callback 重试或合并你的 Mod operation。 |
| handler 后整组停止 | handler error、yield、参数验证失败或不同端游戏状态分歧。 | 把 handler 写成纯确定性逻辑，检查所有端 JSONL 的首个 failure。 |

不要根据错误字符串做协议逻辑分支；错误文本供诊断使用，稳定的应用逻辑应基于返回值、`IsActive()` 和你自己的 Mod 状态。

## M6 API 预览（尚未实现）

M6 将保持六个 API 名称，但改变 `Register` 并扩展 `Send` payload。以下代码只能在未来 M6 DLL、M6 Injector 和 M6 Mod 同时部署时使用：

```lua
local port, err = Isaac.Sync.Register(
    "com.example.isaac-sync-mod", 1, onOperation)
if port == nil then error(err) end

local integerTarget = Isaac.Sync.Send(port, 1, 42)    -- Int32
local floatTarget = Isaac.Sync.Send(port, 2, 42.5)    -- Float64
```

M6 将从 `syncId` 原始 UTF-8 字节派生非零 `uint16` port；Mod 不再传入手工 port。相同 `syncId` 在采用 `IsaacSync/port-v1` 规则的后续版本中得到相同 port。不同 `syncId` 若映射到同一 16-bit port，manifest 会 fail closed，不能通过注册顺序或手工 override 解决。

M6 中 `Send` 仍要求 port/opcode 为严格 Lua integer。payload 按 Lua 5.3 数值子类型编码：`1` 是 `Int32`，`1.0` 是 `Float64`。Float64 只接受有限值，NaN/Infinity 被拒绝，`-0.0` 会在发送前规范为 `+0.0`。handler 以同一签名收到相同的 Lua integer 或 float 子类型。

M6 不支持 Float32、NaN、Infinity、保留负零、字符串/table/blob payload、多条同 frame operation 或 RPC。详细的 wire、ABI、JSONL 和测试契约见 [M6 设计](custom-sync-v2-m6-design.md)。

## 确定性编程清单

- 把 `syncId`、version、opcode 和 M5 port 当作联机协议的一部分；修改后必须让所有 endpoint 同步更新。
- 所有端启用相同 Mod 集、相同版本和相同注册顺序；不要让某端的条件分支改变 manifest。
- `Send` 是未来帧提交，不是即时远程调用；不要依赖 handler 的返回值。
- 每个 handler 对同一 `(senderSlot, opcode, payload, frame)` 必须执行相同逻辑；验证输入后遇到异常应明确报错。
- 不在 handler 中使用本地时间、RNG、未同步输入、内存地址、文件、网络请求或仅单端存在的实体选择结果。
- 不把缺失 operation 当 no-op，不手动修改 roster，不在 ACTIVE 中尝试加入/移除 peer。
- 在真实 2/3/4 peer 运行后，用 Injector 的 `--analyze-group` 分析该组全部 JSONL；离线测试不能替代实机验收。
