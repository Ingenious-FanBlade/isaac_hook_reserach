# Isaac Sync V2/M4

M4 在已验证的 M3 Steam sidecar/ready gate 基线上启用 protocol v2、固定整数 `Isaac.Sync.Send`、PendingLocal frame record 和确定性 Lua handler 分发。Wire 布局仍为 48-byte header、最多 16 个 8-byte record 和 184-byte 最大包；M4 使用独立的 IPC ABI 3 与输出目录，不兼容 M3 在线会话。

## 构建与离线测试

在仓库根目录的 Developer PowerShell 中运行：

```powershell
& msbuild.exe v2\IsaacSyncV2.sln /restore /m /p:Configuration=Debug /p:Platform=Win32
& .\out\M4\Debug\IsaacSyncV2.Native.Tests.exe
$p = Start-Process .\out\M4\Debug\IsaacSyncV2.Injector.exe -ArgumentList '--self-test' -Wait -PassThru
$p.ExitCode

& msbuild.exe v2\IsaacSyncV2.sln /restore /m /p:Configuration=Release /p:Platform=Win32
& .\out\M4\Release\IsaacSyncV2.Native.Tests.exe
$p = Start-Process .\out\M4\Release\IsaacSyncV2.Injector.exe -ArgumentList '--self-test' -Wait -PassThru
$p.ExitCode
```

三个交付文件位于 `out/M4/<Configuration>/`，原 `out/v2/` M3 产物不会被覆盖：

- `IsaacSyncV2.Native.dll`
- `IsaacSyncV2.Native.Tests.exe`
- `IsaacSyncV2.Injector.exe`

## Lua API 与 smoke Mod

M4 暴露：

```lua
Isaac.Sync.Register(syncId, version, port, handler)
Isaac.Sync.Start()
Isaac.Sync.IsActive()
Isaac.Sync.GetLocalSlot()
Isaac.Sync.Send(port, opcode, payload)
```

把 `v2/test-mod/isaac-sync-v2-m4-smoke` 以字节相同的内容复制到两台机器的 Mods 目录并启用。它注册 `dev.isaacsync.v2.m4-smoke / 1 / 0x1201`，ACTIVE 后每三个 callback 提交一个连续整数，并验证两个 sender slot 的 handler payload 无缺口。每次重新进入 ACTIVE 都从 ordinal 1 重新开始：正常结束上一局时未来帧尾部记录会被有意丢弃，不能跨 session 延续 smoke ordinal。

## 双机验收

1. 双方完全退出旧 M3 会话，从同一 `out/M4/Release` 部署 DLL、GUI 和 smoke Mod；GUI 必须显示 protocol v2、ABI 3 和 M4 双端部署警告。
2. 进入恰好两个 Steam peer、每端一个玩家的会话，观察 `DISCOVERING → HELLO → WARMUP → ACTIVE`，并确认 manifest/session/activation 一致。
3. 连续运行至少 3000 ACTIVE frame；每个 sender slot 至少成功提交 1000 条非空操作，handler 和最后分发 tuple 持续更新且无 reject/failure。
4. 两端分别执行三次 250 ms 接收延迟：

   ```powershell
   $p = Start-Process .\IsaacSyncV2.Injector.exe `
       -ArgumentList @('--test-delay', '<本机isaac-ng PID>', '250') `
       -NoNewWindow -Wait -PassThru
   $p.ExitCode
   ```

   stall 期间 frame、sequence 和 dispatch 不得重复；恢复后从同一 frame 继续。

5. 双方退出当前联机会话后创建第二局，确认冻结 manifest 自动复用、旧 session 包按 tombstone 丢弃，Send/receive/dispatch 恢复。返回菜单后再执行安全卸载。
6. 收集两端 `logs/isaac-sync-v2-m4-*.jsonl` 并运行：

   ```powershell
   $p = Start-Process .\IsaacSyncV2.Injector.exe `
       -ArgumentList @('--analyze-pair', '.\hostA.jsonl', '.\hostB.jsonl') `
       -NoNewWindow -Wait -PassThru
   $p.ExitCode
   ```

   退出码 0 表示 packet、非空 tuple 和两端 exactly-once dispatch 全部匹配；1 表示验收不一致；2 表示参数或文件错误。

完整约束见 [`docs/custom-sync-v2-m4-design.md`](../docs/custom-sync-v2-m4-design.md)。真实双机 3000-frame/延迟/重建局验收不能由离线测试替代。

## M5 多 Steam Peer 设计

M4 当前实现继续限定恰好两个 Steam peer。后续 V2/M5 的 2–4 peer、protocol v3、full-mesh FRAME_BATCH、群组 activation barrier、IPC ABI 4 与 group analyzer 设计见 [`docs/custom-sync-v2-m5-design.md`](../docs/custom-sync-v2-m5-design.md)。该文档是实现规范；当前 `out/M4` 产物仍不支持第三个 peer。
