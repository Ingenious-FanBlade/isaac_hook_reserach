# Isaac Sync 1.0.0

Isaac Sync 为《以撒的结合：忏悔》提供确定性的 2–4 人自定义同步操作。正式版包含 Win32 Native DLL、Rust/GPUI 自动注入器、x86 Helper、JSONL group analyzer、Native.Tests 和两个示例 Mod。

产品版本由根目录 [VERSION](VERSION) 统一声明。当前版本为 `1.0.0`，后续迭代使用语义化版本，不再使用里程碑编号。

## 工程结构

- `native`：注入游戏的 Win32 Native DLL。
- `native-tests`：wire、frame store、session、IPC ABI 和 fail-closed 回归测试。
- `online-sync`：`IssacOnlineSync`、x86 Helper、IPC reader、JSONL 与 analyzer。
- `test-mod`：typed payload smoke 与 K-to-Treasure-Room 示例。
- `docs`：正式协议、Lua API、注入器设计与逆向研究记录。

## 构建与测试

在仓库根目录的 Developer PowerShell 中执行：

```powershell
& msbuild.exe .\IsaacSync.sln /restore /m /p:Configuration=Debug /p:Platform=Win32
& .\out\1.0.0\Debug\IsaacSync.Native.Tests.exe
& .\out\1.0.0\Debug\IssacOnlineSync.exe --self-test
& .\online-sync\tests\run-win32-fixtures.ps1 -Configuration Debug

& msbuild.exe .\IsaacSync.sln /restore /m /p:Configuration=Release /p:Platform=Win32
& .\out\1.0.0\Release\IsaacSync.Native.Tests.exe
& .\out\1.0.0\Release\IssacOnlineSync.exe --self-test
```

Rust 门禁：

```powershell
Set-Location .\online-sync
cargo fmt --all -- --check
cargo clippy --locked -p issac-online-sync-core -p issac-online-sync --target x86_64-pc-windows-msvc --all-targets -- -D warnings
cargo clippy --locked -p issac-online-sync-helper --target i686-pc-windows-msvc --all-targets -- -D warnings
cargo test --locked -p issac-online-sync-core -p issac-online-sync --target x86_64-pc-windows-msvc
cargo test --locked -p issac-online-sync-helper --target i686-pc-windows-msvc
```

正式交付目录为 `out/1.0.0/<Configuration>`，包含：

- `IsaacSync.Native.dll`
- `IsaacSync.Native.Tests.exe`
- `IssacOnlineSync.exe`
- `IssacOnlineSync.Helper.x86.exe`

## 启用联机 Mod

无参数启动 `IssacOnlineSync.exe` 时，主程序会从 Steam 注册表、`libraryfolders.vdf` 和 App `250900` manifest 自动定位 `isaac-ng.exe`。若两处联机 Mod 静态补丁尚未完整启用，程序会在启动 Supervisor 前弹窗询问；选择“否”只跳过本次操作，下次启动仍会重新检查和询问。

启用前必须完全关闭游戏。程序只接受唯一的已知原始/已补丁机器码，未知游戏版本或重复特征会 fail closed，不会猜测地址。确认启用后，程序先在游戏目录保留 `isaac-ng.exe.bak`；若该名称已有不同备份，则创建带时间戳的新备份，再通过同目录临时文件原子替换并复验。Steam 更新或验证游戏文件可能还原补丁，之后再次启动注入器即可重新检查。

该功能参考 [Isaac-Online-Modded](https://github.com/xADDBx/Isaac-Online-Modded) 的 game/analytics 双补丁，只修改游戏可执行文件；不修改 External Item Descriptions、Mod Config Menu 或其它第三方 Mod。所有联机端仍必须使用相同的 Mod 文件和 manifest，否则 Isaac Sync 会 fail closed，普通 Mod 本身也可能造成原版联机不同步。

## Lua API

1.0.0 暴露七项 API：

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

测试 Mod 位于 `test-mod/isaac-sync-typed-payload-smoke`，固定 sync ID 为 `dev.isaacsync.typed-payload-smoke`，派生 port 为 `43000`。`test-mod/isaac-k-to-treasure-room` 展示了如何保存 `Register` 返回的 port 并发送确定性操作。

## 正式身份

- wire：protocol `5`，required capabilities `0b1111`，最大 packet `312` bytes。
- IPC：`IS10`、ABI `5`、`Local\IsaacSync.1.0.0.<pid>`、mapping `1,967,200` bytes。
- fingerprint：`IsaacSync-1.0.0`。
- JSONL：`isaac-sync-1.0.0-<pid>-<timestamp>.jsonl`。
- operation：`CustomFrameOpV2` 16 bytes；None 只允许全零 no-op，Int32 高 32 位为零，Float64 只允许规范有限值和正零。
- output：`out/1.0.0`。

所有 endpoint 必须部署字节相同的 1.0.0 DLL、注入器、Helper 和 Mod。产品身份不同、protocol 不为 5、IPC ABI 不为 5、manifest/roster/capability 不一致时均 fail closed。

## 文档

- [正式同步协议](docs/custom-sync-design.md)
- [Lua API 参考](docs/isaac-sync-lua-api.md)
- [IssacOnlineSync 设计](docs/issac-online-sync-design.md)
- [运行时逆向证据](docs/custom-sync-runtime-analysis.md)
- [完整研究记录](docs/isaac-hook-research.md)
