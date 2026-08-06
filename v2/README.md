# Isaac Sync V2/M5

M5 在 M4 的确定性整数操作模型上扩展为 2–4 个 Steam peer 的 full-mesh 同步。生产协议固定为 protocol v3，使用群组 roster、activation barrier、逐有向链路 sequence、原子 FrameStore 与 IPC ABI 4。M5 不接受 v1/v2 wire 包，也不与 M4 在线会话混用。

完整规范以 [`docs/custom-sync-v2-m5-design.md`](../docs/custom-sync-v2-m5-design.md) 为准。

## 构建与离线测试

在仓库根目录的 Developer PowerShell 中运行：

```powershell
& msbuild.exe v2\IsaacSyncV2.sln /restore /m /p:Configuration=Debug /p:Platform=Win32
& .\out\M5\Debug\IsaacSyncV2.Native.Tests.exe
$p = Start-Process .\out\M5\Debug\IsaacSyncV2.Injector.exe -ArgumentList '--self-test' -Wait -PassThru
$p.ExitCode

& msbuild.exe v2\IsaacSyncV2.sln /restore /m /p:Configuration=Release /p:Platform=Win32
& .\out\M5\Release\IsaacSyncV2.Native.Tests.exe
$p = Start-Process .\out\M5\Release\IsaacSyncV2.Injector.exe -ArgumentList '--self-test' -Wait -PassThru
$p.ExitCode
```

交付文件只写入 `out/M5/<Configuration>/`：

- `IsaacSyncV2.Native.dll`
- `IsaacSyncV2.Native.Tests.exe`
- `IsaacSyncV2.Injector.exe`

现有 `out/M4` 不会被构建覆盖。Native DLL、Injector 和 Mod 必须来自同一 M5 构建；GUI 应显示 protocol 3、IPC ABI 4、`ISM5` 和 2–4 peer 部署警告。

## Lua API 与 smoke Mod

M5 暴露六个 API：

```lua
Isaac.Sync.Register(syncId, version, port, handler)
Isaac.Sync.Start()
Isaac.Sync.IsActive()
Isaac.Sync.GetLocalSlot()  -- 0..peerCount-1
Isaac.Sync.GetPeerCount()  -- 2..4（ACTIVE 后）
Isaac.Sync.Send(port, opcode, payload)
```

把 `v2/test-mod/isaac-sync-v2-m5-multipeer-smoke` 以字节相同的内容复制到所有机器的 Mods 目录并启用。它按动态 peer 数为每个 sender slot 验证连续 ordinal。宝箱房示例 `v2/test-mod/isaac-sync-v2-m4-treasure-room` 也已改为通过 `GetPeerCount()` 校验 slot 2/3；目录名保留是为了不破坏既有测试 Mod 部署路径。

## 2–4 peer 实机验收

1. 所有 peer 完全退出旧 M4 会话，部署相同的 `out/M5/Release` DLL、Injector 和 M5 smoke Mod。
2. 分别建立恰好 2、3、4 个非零且唯一 SteamID64 的会话；1 人应继续等待，5 人应拒绝。确认各端冻结同一排序 roster，并经历 `DISCOVERING → HELLO → WARMUP → ACTIVE`。
3. 每组连续运行至少 3000 个 ACTIVE frame；每个 sender slot 至少成功提交 1000 条非空操作。确认逐 slot received-through、packet、record、dispatch 统计持续推进，且无 reject/failure。
4. 在每个 peer 上分别执行三次 250 ms 接收延迟：

   ```powershell
   $p = Start-Process .\IsaacSyncV2.Injector.exe `
       -ArgumentList @('--test-delay', '<本机 isaac-ng PID>', '250') `
       -NoNewWindow -Wait -PassThru
   $p.ExitCode
   ```

   stall 期间 frame、每条有向链路 sequence 和 dispatch 不得重复；恢复后应从同一 frame 继续。
5. 分别验证 participant 与 coordinator 退出会正常结束整个群组，不发生选举或旧 baseline 缩容继续；回到菜单或进入新局后，再由新的 manager/baseline 建立全新 session。
6. 收集该组所有 peer 的 `logs/isaac-sync-v2-m5-*.jsonl`，按任意文件顺序运行：

   ```powershell
   $p = Start-Process .\IsaacSyncV2.Injector.exe `
       -ArgumentList @('--analyze-group', '.\peerA.jsonl', '.\peerB.jsonl', '.\peerC.jsonl', '.\peerD.jsonl') `
       -NoNewWindow -Wait -PassThru
   $p.ExitCode
   ```

   只传实际 peer 数量的 2–4 个文件。两文件时也可使用兼容别名 `--analyze-pair <logA> <logB>`。退出码 0 表示 roster、slot、有向 packet sequence、operation fan-out 和逐 frame dispatch 全部匹配；1 表示验收不一致；2 表示参数或文件错误。

离线 Native.Tests 与 Injector self-test 不能替代真实多 Steam peer 的 3000-frame、延迟、退出和新局重建验收；代码完成状态与实机验收状态应分别记录。

## M4/M5 隔离

- M5 mapping：`Local\IsaacSyncV2.M5.<pid>`；IPC magic：`ISM5`；ABI：4。
- M5 wire 只接受 protocol v3，v1/v2 golden vectors 仅用于回归测试。
- M5 日志使用 `isaac-sync-v2-m5-*`，构建产物使用 `out/M5`。
- `out/M4` 与 M4 日志可保留用于历史对照，但不得与 M5 进程、DLL 或分析日志混用。
