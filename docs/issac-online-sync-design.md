# IssacOnlineSync 1.0.0 设计

## 目标与公开名称

`IssacOnlineSync` 是 Isaac Sync 1.0.0 的 Rust/GPUI 自动注入器。`Issac` 拼写是固定的公开产品名称，不自动改为 `IsaacOnlineSync`。

| 组件 | 名称与架构 |
| --- | --- |
| 主程序 | `IssacOnlineSync.exe`，x86_64，Windows GUI subsystem |
| Helper | `IssacOnlineSync.Helper.x86.exe`，i686，隐藏 console |
| Native | `IsaacSync.Native.dll`，i386 |
| Rust 主包 | `issac-online-sync` |
| Rust Helper 包 | `issac-online-sync-helper` |
| Rust 共享包 | `issac-online-sync-core` |

三个本地 Cargo package 的版本均继承 workspace `1.0.0`。根 `VERSION`、Cargo package version、MSBuild 输出路径和运行时产品身份必须一致。

## 总体架构

```text
IssacOnlineSync.exe
├─ GPUI 主窗口与 Windows 通知
├─ Steam App 250900 定位、联机 Mod 静态补丁检查与确认窗口
├─ 每秒扫描 isaac-ng.exe 进程
├─ Supervisor：目标状态机、重试与多进程协调
├─ IPC reader：IS10 / ABI 5 snapshot 与 event ring
├─ JSONL writer 与 group analyzer
└─ Helper client：JSON line 请求/响应
       │
       ▼
IssacOnlineSync.Helper.x86.exe
├─ 目标架构与 DLL 校验
├─ LoadLibraryW 注入
└─ IsaacSyncShutdown 安全卸载
       │
       ▼
IsaacSync.Native.dll
└─ Local\IsaacSync.1.0.0.<pid>
```

`issac-online-sync-core` 不依赖 GPUI，负责 PE 校验、Helper 私有协议、IPC ABI、typed payload、状态模型、JSONL 和 analyzer。主包只拥有 UI、进程扫描、Supervisor 与 CLI。Helper 包不创建 GUI、不写业务日志，也不持有跨请求状态。

## 联机 Mod 静态补丁

无参数 GUI 启动在取得单实例互斥量后、创建 Supervisor 前执行一次联机 Mod preflight。带参数 CLI 不执行该流程。主程序从当前用户及 32/64 位系统 Steam 注册表取得 Steam 根目录，解析 `steamapps/libraryfolders.vdf` 与 `appmanifest_250900.acf`；最终 canonical `isaac-ng.exe` 必须唯一、位于 manifest 对应 library 的 `steamapps/common` 下，并通过 i386 PE EXE 校验。

补丁状态由两组原始/已补丁完整机器码判定：Mod 门禁中的三条条件跳转替换为六个 NOP，analytics 函数首字节由 `PUSH EBP` 替换为 `RET`。每个 site 必须处于“原始恰好一次”或“已补丁恰好一次”；两处均已补丁时静默继续，两处均原始时为 disabled，一原始一已补丁时为 partial，其余均为 unsupported。disabled/partial 每次启动都询问，拒绝不保存偏好；unsupported 每次启动只报告，不写文件。

确认窗口必须包含“请先关闭游戏，再点击‘是’。”，默认按钮为“否”。用户确认后重新枚举 `isaac-ng.exe` 并重新读取、分类目标文件；游戏仍运行、目标变化、权限不足或特征不唯一时立即停止。提交顺序固定为：保留完整备份、在同目录写入并 `sync_all` 临时文件、`ReplaceFileW(REPLACEFILE_WRITE_THROUGH)` 原子替换、重新读取并验证最终文件与预期补丁字节完全相同。首个备份使用 `isaac-ng.exe.bak`；同名备份内容不同则保留并创建时间戳备份。程序不自动提升权限，也不提供恢复按钮。

## 进程发现与目标状态

主程序每秒枚举 `isaac-ng.exe`，以 `(pid, creationTime)` 作为目标键，避免 PID 复用。每个目标独立经历：

```text
Discovered -> Inspecting -> Injecting -> Monitoring
                         \-> RetryableFailure
                         \-> PermanentFailure
Monitoring -> Exited | Unloading -> Suppressed
```

调和顺序固定为：

1. 验证目标仍存活且创建时间未改变。
2. 检查 PE machine、目标路径和已加载模块。
3. 若已加载 `IsaacSync.Native.dll`，直接尝试连接 1.0.0 IPC。
4. 若未加载，通过同目录 x86 Helper 注入固定 DLL。
5. 等待 `Local\IsaacSync.1.0.0.<pid>` 并验证 magic、ABI、size 和 PID。
6. 进入 monitoring，周期读取 snapshot/event 并写 JSONL。

目标退出、PID 复用、DLL/IPC 不匹配和永久兼容错误必须清除当前监控状态。普通扫描失败使用有界退避；用户请求安全卸载后，该进程在本次生命周期内进入 suppressed，不能被扫描器立即重新注入。

## Helper 私有协议

主程序通过隐藏 stdin/stdout 与 Helper 交换单行 JSON。私有协议版本为 `1`，与产品版本和 wire protocol 无关。

请求：

```json
{
  "protocol": 1,
  "operation": "inject | unload",
  "pid": 1234,
  "dllPath": "C:\\path\\IsaacSync.Native.dll"
}
```

响应：

```json
{
  "protocol": 1,
  "ok": true,
  "code": "ok",
  "message": "..."
}
```

Helper 必须验证：

- 自身为 i686，目标为有效的 32-bit `isaac-ng.exe`；
- DLL 文件名精确为 `IsaacSync.Native.dll`，PE machine 为 i386；
- 注入使用目标进程中的 `LoadLibraryW`，而不是假设本进程函数地址；
- unload 只调用 DLL 导出的 `IsaacSyncShutdown`，不使用远程 `FreeLibrary` 强拆；
- stdout 只输出一行响应 JSON，诊断写 stderr。

同一 PID 的 inject/unload 串行化；多个不同 PID 可以并行。Helper 进程总是由主程序隐藏启动并设置超时。

## IPC ABI 5

1.0.0 IPC 常量：

| 字段 | 值 |
| --- | --- |
| magic | `IS10` / `0x30315349` |
| ABI | `5` |
| mapping | `Local\\IsaacSync.1.0.0.<pid>` |
| mapping size | `1,967,200` |
| event offset | `1,120` |
| event size | `240` |
| event capacity | `8,192` |

reader 每次 snapshot 前后核对 publish sequence，拒绝撕裂读取。event ring 使用单调 sequence；缺口、覆盖、未知 enum、未知 Native error、非零 `reserved_typed_payload` 或非规范 typed payload 都返回明确错误，不能静默跳过。

Native mapping 的所有权属于目标进程内 DLL；注入器只打开和读取。unload 或目标退出后 mapping 必须消失。

## JSONL 与 analyzer

每个目标进程写独立文件：

```text
<app-dir>/logs/isaac-sync-1.0.0-<pid>-<timestamp>.jsonl
```

每条记录包含 endpoint/session、event sequence、runtime state、error code、frame、sender/recipient slot、port/opcode，以及：

```json
{
  "payloadKind": "int32 | float64 | none",
  "payloadValue": 1.5,
  "payloadBits": "3ff8000000000000"
}
```

`--analyze-group` 接受同一 session 的 2–4 份日志，验证：

- protocol/ABI、endpoint 和 session 唯一性；
- roster、玩家映射、manifest、activation 与 local slot 双射；
- 每条有向链路的 packet sequence、fan-out 和 ACK；
- accepted、sealed、received 与按 slot 分发的 operation identity；
- typed kind/bits、event gap、fatal/ABORT 和 shutdown 完整性。

`--analyze-pair` 保留为双端快捷入口，内部执行同一组分析规则。

## GPUI 行为

窗口标题显示 `IssacOnlineSync 1.0.0`。单实例互斥量保持 `Local\IssacOnlineSync.Gui`，防止重复扫描器。

界面展示：

- 当前发现的 Isaac 进程及其 creation time；
- 注入、IPC、兼容和 session 状态；
- peer/slot/roster、frame、packet、dispatch 和 rejection 统计；
- 最后一次 typed dispatch 的 kind、可读值与精确 bits；
- 最近错误与日志路径。

界面不提供 DLL 浏览、手工 port、Start、Send、payload 或 roster 编辑。DLL、Helper 和主程序必须来自同一 `out/1.0.0/<Configuration>` 目录。

注入成功时发送 Windows 通知；tag 包含 PID 与 creation time，避免 PID 复用覆盖错误通知。最小化隐藏窗口，关闭按钮不等于安全卸载；显式退出时停止扫描器并释放后台任务。

## CLI

```text
IssacOnlineSync.exe --self-test
IssacOnlineSync.exe --test-delay <pid> <1-1000ms>
IssacOnlineSync.exe --analyze-group <log1> <log2> [log3] [log4]
IssacOnlineSync.exe --analyze-pair <logA> <logB>
```

`--self-test` 锁定主程序架构、package version、protocol 5、IPC ABI 5、`IS10`、mapping 大小、event 布局、typed payload、sequence wrap、analyzer 和 i686 Helper 自测。

## 构建与交付

`online-sync/build.ps1` 从根 `VERSION` 读取产品版本，校验三个 Cargo package 后分别构建 x86_64 主程序和 i686 Helper。所有路径必须位于 `out/1.0.0`，清理逻辑只允许操作该版本输出根内的精确文件。

完整 solution：

```powershell
& msbuild.exe .\IsaacSync.sln /restore /m /p:Configuration=Debug /p:Platform=Win32
& msbuild.exe .\IsaacSync.sln /restore /m /p:Configuration=Release /p:Platform=Win32
```

每个配置交付：

- `IsaacSync.Native.dll`
- `IsaacSync.Native.Tests.exe`
- `IssacOnlineSync.exe`
- `IssacOnlineSync.Helper.x86.exe`

## 测试门禁

- Cargo fmt、x64/i686 clippy 和全部 Rust tests。
- 联机 Mod 纯字节状态、partial 补齐、唯一特征、Steam VDF/manifest 定位、备份轮换和原子替换 fixture。
- `IssacOnlineSync.exe --self-test`。
- Win32 fixture：真实 LoadLibrary、typed `IS10` mapping、异构 mapping 隔离、安全卸载和多 host 清理。
- Native.Tests：wire、session、frame queue、manifest、port、typed payload 与 IPC ABI。
- 真实 Steam 2/3/4 peer：自动注入、ACTIVE、typed fan-out、延迟、成员退出、新局重建与 group analyzer。
