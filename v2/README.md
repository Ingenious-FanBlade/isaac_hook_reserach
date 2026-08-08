# Isaac Sync V2/M5-fixed

M5-fixed 在 M5 的 2–4 peer full-mesh 确定性分发上增加冻结的
`senderSlot -> Isaac.GetPlayer(index)` 映射。生产协议固定为 protocol v4，roster
hash 同时覆盖排序 Steam roster 与原始游戏玩家顺序；任一 endpoint 的映射不同都在
ACTIVE 前 fail closed。IPC 布局仍为 ABI 4，但产品 magic、mapping、日志和输出目录均与
M5 隔离。

完整规范以 [`docs/custom-sync-v2-m5-fixed-design.md`](../docs/custom-sync-v2-m5-fixed-design.md)
为准。当前只有 2 peer 正序/反序映射具备实机证据；代码继续支持 2–4 peer，3/4 peer
排列由离线测试覆盖，但尚未完成实机验收。

## 构建与离线测试

在仓库根目录的 Developer PowerShell 中运行：

```powershell
& msbuild.exe v2\IsaacSyncV2.sln /restore /m /p:Configuration=Debug /p:Platform=Win32
& .\out\M5-fixed\Debug\IsaacSyncV2.Native.Tests.exe
$p = Start-Process .\out\M5-fixed\Debug\IssacOnlineSync.exe -ArgumentList '--self-test' -Wait -PassThru
$p.ExitCode

& msbuild.exe v2\IsaacSyncV2.sln /restore /m /p:Configuration=Release /p:Platform=Win32
& .\out\M5-fixed\Release\IsaacSyncV2.Native.Tests.exe
$p = Start-Process .\out\M5-fixed\Release\IssacOnlineSync.exe -ArgumentList '--self-test' -Wait -PassThru
$p.ExitCode
```

Rust 细分门禁和真实 Helper fixture 可在 Developer PowerShell 中运行：

```powershell
Set-Location v2\online-sync
cargo fmt --all -- --check
cargo clippy --locked -p issac-online-sync-core -p issac-online-sync --target x86_64-pc-windows-msvc --all-targets -- -D warnings
cargo clippy --locked -p issac-online-sync-helper --target i686-pc-windows-msvc --all-targets -- -D warnings
cargo test --locked -p issac-online-sync-core -p issac-online-sync --target x86_64-pc-windows-msvc
cargo test --locked -p issac-online-sync-helper --target i686-pc-windows-msvc
Set-Location ..\..
& .\v2\online-sync\tests\run-win32-fixtures.ps1 -Configuration Debug
```

fixture 会在 `out/M5-fixed/obj` 构建不交付的 x86 宿主和最小 DLL，只在独立系统临时
目录中使用兼容文件名，完成后删除该临时目录。

交付文件只写入 `out/M5-fixed/<Configuration>/`：

- `IsaacSyncV2.Native.dll`
- `IsaacSyncV2.Native.Tests.exe`
- `IssacOnlineSync.exe`
- `IssacOnlineSync.Helper.x86.exe`

现有 `out/M5` 和 `out/M4` 不会被构建覆盖。Native DLL、IssacOnlineSync 和 Mod 必须来自
同一 M5-fixed 构建；GUI 显示 protocol 4、IPC ABI 4、`ISMF` 和不得与 M5 混用的警告。

## Lua API 与 smoke Mod

M5-fixed 暴露七个 API：

```lua
Isaac.Sync.Register(syncId, version, port, handler)
Isaac.Sync.Start()
Isaac.Sync.IsActive()
Isaac.Sync.GetLocalSlot()                       -- 0..peerCount-1
Isaac.Sync.GetPeerCount()                       -- 2..4（roster 冻结后）
Isaac.Sync.GetPlayerIndexForSlot(senderSlot)    -- 0..peerCount-1 | nil[, error]
Isaac.Sync.Send(port, opcode, payload)
```

`GetPlayerIndexForSlot` 只接受一个严格 Lua integer。合法调用时，roster 尚未冻结返回单个
`nil`；冻结后返回对应的 `Isaac.GetPlayer(playerIndex)` 索引。参数、范围、Lua state 或
线程错误返回 `nil, error`。该函数只读取冻结映射，不扫描 HUD、ControllerIndex 或输入。

把 `v2/test-mod/isaac-sync-v2-m5-fixed-multipeer-smoke` 以字节相同内容复制到所有机器的
Mods 目录并启用。它验证映射双射、错误返回契约、ACTIVE 内映射稳定和每个 sender slot
的连续 operation。旧 `isaac-sync-v2-m5-multipeer-smoke` 保留用于 M5，不得与 fixed DLL
混用。

## 2 peer 实机发布验收

1. 所有 endpoint 完全退出旧 M5 会话，部署相同的 `out/M5-fixed/Release` DLL、IssacOnlineSync
   和 M5-fixed smoke Mod。
2. 分别建立已知正序与反序的两人会话；确认两端日志显示相同的匿名映射，并经历
   `DISCOVERING → HELLO → WARMUP → ACTIVE`。
3. 每组连续运行至少 3000 个 ACTIVE frame；每个 sender slot 至少成功提交 1000 条
   非空 operation，且映射、received-through、packet、record 和 dispatch 无变化或失败。
4. 在每个 endpoint 上分别执行三次 250 ms 接收延迟：

   ```powershell
   $p = Start-Process .\IssacOnlineSync.exe `
       -ArgumentList @('--test-delay', '<本机 isaac-ng PID>', '250') `
       -NoNewWindow -Wait -PassThru
   $p.ExitCode
   ```

5. 分别验证 participant 与 coordinator 退出会正常结束整个群组；真正的新 manager/frame
   baseline 才能建立新 session，旧 session packet 由 tombstone 丢弃。
6. 收集两端的 `logs/isaac-sync-v2-m5-fixed-*.jsonl` 并运行：

   ```powershell
   $p = Start-Process .\IssacOnlineSync.exe `
       -ArgumentList @('--analyze-group', '.\peerA.jsonl', '.\peerB.jsonl') `
       -NoNewWindow -Wait -PassThru
   $p.ExitCode
   ```

退出码 0 表示 roster/mapping hash、slot、有向 packet sequence、operation fan-out 和逐 frame
dispatch 匹配；1 表示验收不一致；2 表示参数或文件错误。正式 Lua API 参考只在上述两种
2 peer 顺序均通过后更新。

3/4 peer runtime 能力保留，但尚未有对应实机证据，不应描述为已验证。离线测试不能替代
真实 Steam session 的映射、延迟、退出与新局重建验收。

## M5/M5-fixed 隔离

- M5-fixed mapping：`Local\IsaacSyncV2.M5Fixed.<pid>`；IPC magic：`ISMF`；ABI：4。
- M5-fixed wire 只接受 protocol v4；v1/v2/v3 golden vectors仅用于拒绝回归测试。
- M5-fixed 日志使用 `isaac-sync-v2-m5-fixed-*`，构建产物使用 `out/M5-fixed`。
- M5 使用 protocol v3、`ISM5`、`Local\IsaacSyncV2.M5.<pid>` 和 `out/M5`；两者不得在同一
  Steam 会话混用。
- `IsOnlineSession()` 仍无可靠 Native 生命周期信号，本里程碑不提供该 API，也不把
  sidecar `DORMANT` 解释为非联机。
