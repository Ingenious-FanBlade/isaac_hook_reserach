# Isaac Sync V2/M6 Native candidate

`codex/dll` 已在 M5-fixed 的 2–4 peer full-mesh 与冻结玩家映射基础上实现 M6 Native：protocol 5、16-byte typed operation、Int32/Float64 payload、`syncId` 派生 port、IPC ABI 5，以及保留 `GetPlayerIndexForSlot` 的七项 Lua API。

本分支是 Native-only 交付。`v2/online-sync` 中的 Rust/GPUI 注入器仍为 M5-fixed，不能与 M6 DLL 配套运行，也不在本分支构建。完整设计见 [M6 设计](../docs/custom-sync-v2-m6-design.md)，注入器同步见 [M6 适配交接](../docs/custom-sync-v2-m6-injector-adaptation.md)。

## 构建与离线门禁

在仓库根目录的 Developer PowerShell 中只构建两个 C++ 项目，不构建会带入旧 Rust wrapper 的完整 solution：

```powershell
& msbuild.exe v2\native-tests\IsaacSyncV2.Native.Tests.vcxproj /m /p:Configuration=Debug /p:Platform=Win32
& .\out\M6\Debug\IsaacSyncV2.Native.Tests.exe
& msbuild.exe v2\native\IsaacSyncV2.Native.vcxproj /m /p:Configuration=Debug /p:Platform=Win32

& msbuild.exe v2\native-tests\IsaacSyncV2.Native.Tests.vcxproj /m /p:Configuration=Release /p:Platform=Win32
& .\out\M6\Release\IsaacSyncV2.Native.Tests.exe
& msbuild.exe v2\native\IsaacSyncV2.Native.vcxproj /m /p:Configuration=Release /p:Platform=Win32
```

本分支只交付：

- `out/M6/<Configuration>/IsaacSyncV2.Native.dll`
- `out/M6/<Configuration>/IsaacSyncV2.Native.Tests.exe`

`IssacOnlineSync.exe` 与 `IssacOnlineSync.Helper.x86.exe` 的 M6 版本由 `codex/injector` 同步后生成。构建不得改变 `out/M4`、`out/M5` 或 `out/M5-fixed`。

## Lua API 与 smoke Mod

M6 暴露七项 API：

```lua
Isaac.Sync.Register(syncId, version, handler)  -- port | nil, error
Isaac.Sync.Start()
Isaac.Sync.IsActive()
Isaac.Sync.GetLocalSlot()                      -- 0..peerCount-1 | nil
Isaac.Sync.GetPeerCount()                      -- 2..4 | nil
Isaac.Sync.GetPlayerIndexForSlot(senderSlot)   -- playerIndex | nil[, error]
Isaac.Sync.Send(port, opcode, payload)          -- targetFrame | nil, error
```

`Register` 从严格 UTF-8 `syncId` 派生非零 port；不同 ID 的派生碰撞使 manifest 粘性失效。`Send` 根据 Lua 数值子类型编码：Lua integer 只能在 int32 范围内，Lua float 必须有限；本地负零规范为正零，NaN/Infinity 被拒绝且不占 target、不推进 sequence。同一 simulation frame 内多个 Mod 的合法 `Send` 按 Lua 调用顺序排入连续未来帧，并分别返回实际 target；队列达到 1024 帧 future window 后，新调用返回 `nil, "send queue full"`，不会阻塞当前原版帧。

`Start` 保持无参与幂等，但第一次成功调用只记录 Start 意图，不在 Mod 回调中立即冻结 manifest。Native 会在包含该调用的完整 simulation Lua callback 成功返回后统一冻结；同一 callback sweep 中后执行的其它 Mod 仍可以 `Register`，并自动进入最终 canonical manifest。callback 返回错误时保持收集状态，等待下一次成功边界。manifest 真正冻结后的晚到注册仍返回 `manifest frozen`。

测试 Mod 位于 `v2/test-mod/isaac-sync-v2-m6-typed-payload-smoke`。它验证派生 port `57458`、M5-fixed 玩家映射、integer/float 子类型、连续 ordinal，以及三次非法浮点发送不会污染后续合法发送。只有在 ABI 5 注入器同步完成后，才能把该 Mod 用于真实联机会话。

## 隔离与后续验收

- wire：protocol `5`，required capabilities `0b1111`，最大 packet `312` bytes。
- IPC：`ISM6`、ABI `5`、`Local\IsaacSyncV2.M6.<pid>`、mapping `1,967,200` bytes。
- operation：`CustomFrameOpV2` 16 bytes；None 只允许全零 no-op，Int32 高 32 位为零，Float64 只允许规范有限值和正零。
- output：`out/M6`；旧 M4/M5/M5-fixed 产品与日志不得混用。

当前完成标准是 Win32 Debug/Release Native 与 Native.Tests 项目级离线门禁。Rust self-test、fixture、fmt/clippy/test、完整产品构建、JSONL group analyzer，以及真实 Steam 2/3/4 peer 的延迟、退出和新局重建测试，均留给注入器同步后的联合发布验收。
