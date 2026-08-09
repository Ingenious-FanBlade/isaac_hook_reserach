# IssacOnlineSync：Rust/GPUI 自动注入器设计

## 1. 文档状态与目标

本文定义现有 `v2/injector` 从 .NET 8 WinForms 重构为 Rust/GPUI 应用的完整实现边界。
当前基线是 M6 注入器；本文只规定注入器侧的实现方案，不修改 Native DLL、联机
协议或 Lua API。

新产品名称固定为用户指定的 `IssacOnlineSync`。这是有意采用的拼写，不得自动改为
`IsaacOnlineSync`。公开交付物、窗口标题、Windows 通知、帮助文本和命令示例均使用该
名称，不再把 `V2`、`M5-fixed` 或 `Injector` 作为产品名称的一部分。

本次重构必须达到以下目标：

- GUI 使用 Rust 的 GPUI 框架，并作为 x86_64 Windows 应用发布。
- 每 1 秒枚举一次全部 `isaac-ng.exe`，对每个新进程自动注入。
- 同时管理多个游戏进程，并持续排空每个进程的 IPC 事件环。
- 注入成功且主窗口最小化或隐藏时，发送 Windows 系统通知。
- 保留安全卸载、IPC 监控、JSONL、自测、延迟测试和 group/pair 日志分析。
- 对齐 M6 Native DLL、IPC ABI 5 与 typed JSONL 数据契约。
- 保持当前 MSBuild 解决方案的一条命令构建方式。

以下内容不属于本次重构：

- 不修改 `IsaacSyncV2.Native.dll`、protocol v5、Lua API 或 Native hook。
- 不修改 `v1`，也不修改根目录下的 `isaac-sync-probe-injector`。
- 不增加自动提权、服务进程、驱动或常驻后台服务。
- 不把自动注入扩展到名称不是 `isaac-ng.exe` 的任意进程。
- 不承诺 GPUI 窗口在无可用 GPU/图形后端的机器上降级为软件渲染。

## 2. 兼容基线与命名

### 2.1 公开名称

| 项目 | 固定名称 |
| --- | --- |
| 主程序 | `IssacOnlineSync.exe` |
| x86 Helper | `IssacOnlineSync.Helper.x86.exe` |
| 窗口与通知标题 | `IssacOnlineSync` |
| Rust 主包 | `issac-online-sync` |
| Rust Helper 包 | `issac-online-sync-helper` |
| Rust 共享包 | `issac-online-sync-core` |

`IsaacSyncV2.Injector.exe` 不再作为新构建产物或命令示例出现。界面仍可展示
`protocol 5`、`IPC ABI 5` 和 `ISM6` 等技术兼容信息，但不得把 V2/M6 放进窗口
标题或产品名。

### 2.2 保留的内部兼容标识

以下名称属于 Native/IPC 兼容契约，本次不得更改：

| 项目 | 保留值 |
| --- | --- |
| Native DLL | `IsaacSyncV2.Native.dll` |
| shutdown 导出 | `IsaacSyncShutdown` |
| mapping | `Local\\IsaacSyncV2.M6.<pid>` |
| IPC magic | `ISM6` / `0x364D5349` |
| IPC ABI | `5` |
| 共享内存大小 | `1967200` |
| 事件容量/偏移/大小 | `8192 / 1120 / 240` |
| JSONL 前缀 | `isaac-sync-v2-m6-` |

保留这些名称不表示继续使用旧产品名；它们用于让新主程序直接连接当前 Native DLL，
避免同时迁移 Native ABI 和注入器造成不可控风险。

## 3. 总体架构

采用一个 Cargo workspace、三个 Rust package 和两个可执行文件：

```text
IssacOnlineSync.exe (x86_64, GPUI)
  ├─ GUI 与命令行入口
  ├─ 1 秒进程扫描与目标状态机
  ├─ 多目标 IPC/JSONL 管理
  ├─ Windows 系统通知
  └─ 启动并监督 x86 Helper
          │ stdin/stdout: 单次 JSON 请求/响应
          ▼
IssacOnlineSync.Helper.x86.exe (i686)
  ├─ 目标与 DLL 校验
  ├─ LoadLibraryW 注入
  └─ IsaacSyncShutdown 安全卸载

issac-online-sync-core
  ├─ IPC ABI 5 与 typed payload 读取及命令写入
  ├─ 事件环与 JSONL
  ├─ analyzer 与 CLI 共享模型
  └─ 可测试的扫描调和/退避逻辑
```

x64 主程序不得直接计算 32 位目标中的 `kernel32!LoadLibraryW` 地址，也不得尝试在 x64
进程中加载 32 位 Native DLL。所有依赖目标位数的远程线程操作都封装在 i686 Helper
中。共享内存和 JSON 文本与位数无关，继续由主程序管理。

### 3.1 Cargo 与依赖固定

- `gpui = "=0.2.2"`。
- `gpui_platform = "=0.1.0"`。
- Windows API 统一通过 `windows` crate 调用，不混用手写 FFI 与多个 Win32 wrapper。
- 提交 `Cargo.lock`，所有 CI 与正式构建使用 `cargo ... --locked`。
- 增加 `rust-toolchain.toml`，固定已验证的 Rust `1.96.0`，包含 `rustfmt`、`clippy`、
  `x86_64-pc-windows-msvc` 和 `i686-pc-windows-msvc`。
- GPUI 仍为 pre-1.0 依赖；升级 GPUI 或 `gpui_platform` 必须重新验证 Windows 启动、
  窗口最小化判断、系统通知和 CLI 无窗口入口，不能只更新版本约束。

### 3.2 包职责

`issac-online-sync-core` 不依赖 GPUI，包含：

- IPC 常量、显式 little-endian 字段读取、snapshot/event 类型和 test-delay 命令。
- 每个 session 的 JSONL writer、事件 ring 游标和覆盖处理。
- group/pair analyzer 及其合成日志自测。
- `ProcessKey`、`TargetState`、扫描结果调和和重试调度等纯逻辑。
- Helper 请求/响应 serde 类型和稳定结果码。

`issac-online-sync` 包含：

- 无参数时的 GPUI 应用入口。
- 有参数时的兼容 CLI 入口及父控制台连接。
- Win32 进程发现、目标身份读取、模块枚举和单实例互斥量。
- Helper child process 调用、多 session 调度、窗口状态和系统通知。
- GPUI view model、进程列表、状态监控和事件显示。

`issac-online-sync-helper` 只包含必须在 i686 进程执行的操作。它不得创建 GUI、写业务
JSONL、扫描其它目标或常驻等待下一次请求。

## 4. 进程发现与自动注入

### 4.1 扫描周期与目标身份

GUI 启动完成后立即执行一次扫描，之后以前一次扫描开始时间为基准，每 1 秒执行一次。
扫描任务不可重入；若上一轮仍在枚举，只跳过该 tick，不并发启动第二轮。

枚举候选时先按可执行文件名进行不区分大小写的 `isaac-ng.exe` 筛选，再读取完整映像路径
和进程创建时间。内部身份固定为：

```rust
struct ProcessKey {
    pid: u32,
    creation_time_100ns: u64,
}
```

仅使用 PID 不足以区分 Windows 的 PID 复用。后续注入完成通知、卸载抑制、重试计数和
session 都必须以 `ProcessKey` 为键。

### 4.2 状态模型

每个目标使用以下状态之一：

```rust
enum TargetState {
    Discovered,
    Injecting,
    Attached,
    RetryWaiting,
    Suppressed,
    Exited,
}
```

状态附带的数据至少包括：

- `Discovered`：发现时间和完整映像路径。
- `Injecting`：任务 ID、开始时间和本次创建/打开的 mapping 所有权。
- `Attached`：`IpcSession`、JSONL 路径、最近 snapshot、通知是否已发送。
- `RetryWaiting`：失败次数、下一次允许时间、错误详情和 `Automatic/Manual` 重试类别。
- `Suppressed`：用户安全卸载的时间和原因。
- `Exited`：最后状态，用于释放资源和更新 UI；下一次调和后可移除。

同一个 `ProcessKey` 任意时刻最多有一个 Helper 请求或 IPC attach 任务。所有后台结果都
必须带原始 `ProcessKey` 和任务 ID；结果回到 GPUI 主线程时若目标身份或任务 ID 已变化，
结果作废并只记录诊断日志。

### 4.3 调和顺序

每轮扫描按以下固定顺序调和：

1. 将不再存在或创建时间改变的旧目标标记为 `Exited`，停止 IPC 轮询并释放 mapping、
   view 和日志文件；对应的 `Suppressed` 状态同时删除。
2. 新 `ProcessKey` 进入 `Discovered`，校验目标仍可打开、完整文件名正确且为 x86。
3. 查询 `IsaacSyncV2.Native.dll` 是否已经加载。
4. 若已加载，尝试打开并校验既有 IPC：
   - IPC 有效则进入 `Attached`，属于重连，不发送“注入成功”系统通知。
   - mapping 缺失或 header 不兼容时进入 `RetryWaiting(Manual)`；不得再次 LoadLibrary。
5. 若未加载，校验当前配置的 DLL 和 Helper，然后创建/清空共享 mapping，启动 Helper
   的 `inject` 操作。
6. Helper 成功后，主程序最多等待 10 秒，直到 runtime 不再是 `Empty/Initializing`；
   成功则进入 `Attached`，超时按不确定失败处理。

“一个扫描周期内自动注入”指目标正常可访问时在发现后的 1 秒内开始注入。Native 初始化
仍沿用最长 10 秒的完成期限，不把它误写成 1 秒内必须完成。

### 4.4 失败与重试

明确可安全重试的失败按以下延迟调度：

```text
第 1..6 次失败：1s, 2s, 4s, 8s, 16s, 30s
后续失败：固定 30s
```

发现新的 `ProcessKey`、DLL 路径改变或用户点击“立即重试”时，失败次数清零。自动重试
期间 1 秒扫描仍继续，但未到 `retry_at` 不启动 Helper。

以下失败必须归类为 `Manual`，禁止自动重试：

- 远端线程等待超时，无法证明 `LoadLibraryW` 是否仍会完成。
- 目标已加载同名 DLL，但 mapping 缺失或 ABI 不兼容。
- Helper 协议版本不匹配或响应截断。
- shutdown 返回非零，或 Helper 报告卸载结果不确定。

权限不一致、目标在操作前退出、DLL/Helper 暂时缺失等未启动远端线程的失败可以自动
重试。错误状态必须同时包含用户可读消息和原始 Win32 error code。

### 4.5 安全卸载与抑制

“安全卸载”只作用于当前选中的 `ProcessKey`：

1. 暂停该目标的 IPC polling，发送 Helper `unload` 请求。
2. Helper 调用远端 `IsaacSyncShutdown`，等待模块消失并返回结构化结果。
3. 成功后释放 session，清空界面 snapshot，并进入 `Suppressed`。
4. `Suppressed` 目标仍每秒验证是否存在，但即使模块已经卸载也不得自动注入。
5. 用户点击“恢复自动注入”后状态回到 `Discovered`；若进程退出，抑制自动失效。

若卸载失败，保留原 session 并恢复 polling；不得把失败目标误标记为已卸载。

## 5. Helper 私有协议

主程序使用绝对路径启动同目录的 `IssacOnlineSync.Helper.x86.exe`，设置隐藏窗口并通过
stdin 写入恰好一行 UTF-8 JSON。Helper 在 stdout 输出恰好一行 JSON，诊断信息不得混入
stdout；必要的调试信息写 stderr，由主程序收集到应用日志。

### 5.1 请求

```json
{
  "protocol": 1,
  "operation": "inject",
  "pid": 1234,
  "dllPath": "C:\\path\\IsaacSyncV2.Native.dll"
}
```

`operation` 只允许：

- `inject`：验证目标和 DLL 后执行 `LoadLibraryW`。
- `unload`：解析 `IsaacSyncShutdown` RVA，在远端调用并等待模块消失。
- `selfTest`：不打开游戏进程，只验证 Helper 位数、JSON 协议和必要 Win32 API。

`dllPath` 必须是规范化绝对路径；除 `selfTest` 外不能为空。Helper 必须再次执行全部安全
校验，不能信任主程序已经验证。

### 5.2 响应

```json
{
  "protocol": 1,
  "ok": false,
  "code": "remote_thread_timeout",
  "win32Error": 258,
  "retry": "manual",
  "message": "等待目标进程中的远端线程超时。"
}
```

字段语义固定如下：

- `protocol`：必须为 `1`。
- `ok`：操作是否完整成功。
- `code`：稳定、可测试的 snake_case 机器码。
- `win32Error`：没有 Win32 error 时为 `null`。
- `retry`：`automatic` 或 `manual`，由 Helper 根据是否已经启动远端线程决定。
- `message`：面向用户的中文摘要，不用于程序分支。

Helper 退出码固定为：

| 退出码 | 含义 |
| ---: | --- |
| 0 | 操作成功，`ok=true` |
| 1 | 操作失败，已输出完整结构化响应 |
| 2 | 参数、JSON 或协议错误 |
| 3 | 远端结果不确定，禁止自动重试 |
| 4 | Helper 内部错误或 panic |

主程序首先验证 JSON 和协议，再对照退出码。两者矛盾时按协议损坏处理并进入手动重试。

### 5.3 Helper 校验

每次 `inject/unload` 必须重新验证：

- PID 仍对应同一个 `isaac-ng.exe`，完整映像文件名不区分大小写匹配。
- 目标是 x86 进程；权限级别允许请求必要的 process rights。
- DLL 文件名严格为 `IsaacSyncV2.Native.dll`，PE machine 为 i386。
- DLL 包含 `IsaacSyncShutdown` 导出。
- `inject` 前模块尚未加载；`unload` 前模块已经加载。
- 远端分配地址、写入长度、线程等待和退出码全部经过检查。

不自动启用 `SeDebugPrivilege`，不显示 UAC 对话框，也不从网络或其它目录下载 Helper/DLL。

## 6. IPC、日志与多进程监控

### 6.1 IPC 所有权

新注入时由主程序创建并持有 mapping，在写入 magic、ABI、size 和 PID 后才启动 Helper。
mapping 必须至少存活到对应 `IpcSession` 结束。重连时只打开既有 mapping，不清零内容。

IPC 读取不得把共享内存直接 transmute 为带 Rust padding 的结构体。所有字段按当前 C#
实现的显式偏移和 little-endian 类型读取，并对 header 二次验证。

### 6.2 Polling

自动扫描周期为 1 秒；IPC polling 保持独立的 250 ms 周期。每个 `Attached` session 都要
执行 snapshot 读取和 event drain，不得只轮询 UI 中当前选中的进程。这样即使同时运行
多个游戏实例，未选中目标的事件也会持续写入各自 JSONL，降低 8192 项事件环被覆盖的
风险。

单个 session 的读取和日志写入串行化；不同 session 可以并发。一次 polling 超过下一
周期时不得对同一 session 重入。

### 6.3 JSONL

日志目录和文件名保持：

```text
<app-dir>/logs/isaac-sync-v2-m6-<pid>-<timestamp>.jsonl
```

每条事件固定输出 `payloadKind`、16 位小写 `payloadBits` 与匹配的 integer、有限
round-trip float 或 `null`；kind/bits 是 analyzer 的权威 identity。每次新连接创建新日志，
不追加到旧文件。界面显示日志文件名和覆盖事件数量，但公开产品标题仍只使用
`IssacOnlineSync`。

## 7. GPUI 应用设计

### 7.1 启动模式

`IssacOnlineSync.exe` 使用 Windows GUI subsystem：

- 无参数：获取 GUI 单实例互斥量并启动 GPUI。
- 有参数：连接父控制台、运行 CLI，不创建 GPUI window，也不获取 GUI 互斥量。

GUI 互斥量名称固定为 `Local\\IssacOnlineSync.Gui`。第二个无参数实例不得启动扫描器；
它显示“程序已经运行”并退出。CLI 可在 GUI 运行期间正常执行。

### 7.2 主窗口

主窗口保留现有监控信息，但把“手动注入”区域改为自动注入状态区：

1. 顶部兼容性提示：显示 protocol、IPC ABI、magic 和 Native DLL 文件名，不使用旧产品名。
2. 目标列表：列出全部 `ProcessKey`、状态、PID 和最近错误。
3. DLL 状态：固定使用 `<app-dir>/IsaacSyncV2.Native.dll`，不提供浏览入口，也不显示文件路径。
4. 当前目标操作：安全卸载、立即重试、恢复自动注入；不提供“手动注入”按钮。
5. 当前目标 snapshot：保留 runtime、compatibility、backend、peer、manifest、frame store、
   packet、record、stall、channel、dispatch 和 error 字段。
6. 当前目标事件：显示持续写入 JSONL 的 IPC 事件和主程序诊断事件。
7. 底部状态：显示扫描器状态、发现/连接/失败/抑制数量和最近扫描时间。

默认选择规则固定为：保持当前 `ProcessKey`；它退出时选择 PID 最小的仍存活目标；没有
目标时显示等待游戏启动。列表排序先按创建时间、再按 PID。

主程序只选择自身目录下的 `IsaacSyncV2.Native.dll`。每次 Helper 操作仍重新执行文件名、
PE machine、DLL 属性和导出校验；界面不显示 DLL、进程或日志文件的绝对路径。本次重构
不新增配置文件或注册表持久化。

主窗口使用较窄的固定尺寸；Windows 样式不包含可调整边框和最大化按钮，不允许通过
拖拽、双击标题栏或系统菜单改变窗口尺寸。最小化和移动窗口仍然可用。

### 7.3 最小化、关闭和退出

- 最小化到任务栏后主程序、扫描器和所有 IPC session 继续运行。
- 不实现关闭到托盘；用户点击关闭按钮表示退出程序。
- 若任意被管理 PID 仍加载 Native DLL，关闭前显示一次汇总确认，明确关闭 GUI 不会强制
  卸载 DLL。用户取消时恢复扫描和 polling。
- 确认退出后停止新扫描、等待正在进行的纯本地任务结束、释放 IPC/log 资源；不得在退出
  路径自动卸载游戏内 DLL。

## 8. Windows 成功通知

使用 GPUI 的 system notification API，不自行绘制右下角悬浮窗口。通知显示位置由
Windows 决定。

注入成功时在 GPUI 主线程检查原生窗口句柄：

```text
should_notify = IsIconic(hwnd) || !IsWindowVisible(hwnd)
```

窗口只是失去焦点、被其它窗口遮挡但仍可见时，`should_notify` 为假。只有本次主程序实际
完成的新注入可以触发通知；连接已加载模块、IPC 重连、CLI 操作和安全卸载均不触发。

通知数据固定为：

- tag：`issac-online-sync-injected-<pid>-<creation_time>`。
- title：`IssacOnlineSync`。
- body：`已自动注入 isaac-ng.exe（PID <pid>）。`。
- action：`打开`。

每个 `ProcessKey` 只发送一次成功通知。调用通知 API 后即记录 `notification_attempted`，
避免 API 报错导致每秒重复提示。通知失败只写应用诊断日志，不回滚 `Attached` 状态。

点击通知正文或“打开”动作时，主程序恢复并激活主窗口，同时选中对应 `ProcessKey`；若
目标已经退出，则只恢复窗口并显示最近状态，不重新注入或弹错误框。

## 9. 命令行兼容

以下公开命令完整保留，只替换可执行文件名和帮助文本：

```text
IssacOnlineSync.exe --self-test
IssacOnlineSync.exe --test-delay <pid> <1-1000ms>
IssacOnlineSync.exe --analyze-group <log1> <log2> [log3] [log4]
IssacOnlineSync.exe --analyze-pair <logA> <logB>
```

兼容规则：

- `--test-delay`、group/pair analyzer 的参数范围、结果语义和退出码保持现状。
- 无效参数或文件错误返回 2；验收不一致、命令被拒绝或运行失败返回 1；成功返回 0。
- `--analyze-pair` 继续是两文件 group analyzer 的兼容别名。
- CLI 输出不得把新程序称为 V2、M6 或 Injector；协议/ABI 诊断值可以按技术字段
  输出。
- `--self-test` 在现有 IPC、event ring、test command 和 analyzer 测试之外，必须启动
  Helper 的 `selfTest` 请求并确认目标架构为 i686。

CLI 模式不得启动自动扫描器或创建 Windows 成功通知。

## 10. 构建与交付

### 10.1 MSBuild 集成

用 MSBuild wrapper 替换解决方案中的旧 C# injector project，保留命令：

```powershell
& msbuild.exe v2\IsaacSyncV2.sln /restore /m /p:Configuration=Debug /p:Platform=Win32
& msbuild.exe v2\IsaacSyncV2.sln /restore /m /p:Configuration=Release /p:Platform=Win32
```

虽然 solution platform 仍名为 `Win32`，wrapper 必须显式执行两个 Rust target：

```text
Debug:
  cargo build --locked -p issac-online-sync --target x86_64-pc-windows-msvc
  cargo build --locked -p issac-online-sync-helper --target i686-pc-windows-msvc

Release:
  cargo build --locked --release -p issac-online-sync --target x86_64-pc-windows-msvc
  cargo build --locked --release -p issac-online-sync-helper --target i686-pc-windows-msvc
```

构建成功后复制并重命名到 `out/M6/<Configuration>/`。任一 target 构建或复制失败
必须让 MSBuild 失败，不得留下看似完整的混合版本目录。

### 10.2 交付文件

正式目录包含：

- `IsaacSyncV2.Native.dll`
- `IsaacSyncV2.Native.Tests.exe`
- `IssacOnlineSync.exe`
- `IssacOnlineSync.Helper.x86.exe`

主程序和 Helper 必须来自同一 Cargo.lock 和同一次构建。旧
`IsaacSyncV2.Injector.exe` 不得复制到新交付目录。C# 源码只在 Rust 功能和测试全部通过
后删除；删除属于后续实现提交，不属于本文档落地提交。

## 11. 测试设计

### 11.1 纯逻辑与 IPC 测试

- 新目标发现、扫描去重和同时发现多个目标。
- PID 相同但创建时间变化时按新进程处理。
- `Injecting` 期间多次扫描不重复启动 Helper。
- 1/2/4/8/16/30 秒退避及 DLL 路径变化后的清零。
- 自动与手动重试类别不会互相转换。
- 安全卸载成功后进入 `Suppressed`，多轮扫描不重注入，恢复后重新调和。
- 进程退出会释放 session 和抑制状态。
- IPC header、全部固定偏移、typed payload、数组长度和字符串读取与 ABI 5 一致。
- 8192 项 event ring 正常读取、回绕、覆盖和发布中记录保护。
- test-delay command/ack、超时和 busy 行为。
- JSONL typed 字段、canonical bits 与 M6 analyzer 输入兼容。
- group/pair analyzer 的通过、冲突、缺包、重复 dispatch 和文件错误。

### 11.2 Helper 测试

- JSON 请求 round-trip、未知字段兼容策略、缺失字段和协议版本拒绝。
- x86 Helper 自测返回 i686，x64 主程序能够隐藏启动并解析响应。
- DLL 不存在、错误文件名、非 PE、非 x86 和缺少 shutdown 导出。
- 非 `isaac-ng.exe` PID、已退出 PID和权限不足。
- 已加载时拒绝重复 inject，未加载时拒绝 unload。
- Win32 error 和 `Automatic/Manual` retry 分类稳定。
- 远端线程超时返回退出码 3，主程序不自动重试。

### 11.3 真实注入测试夹具

提供一次性 i686 测试宿主和测试 DLL，复用正式 Helper 路径验证：

- `LoadLibraryW` 成功并可观察模块加载。
- 测试 DLL 发布最小 mapping 状态后主程序能进入 `Attached`。
- shutdown 成功后模块消失。
- 测试宿主退出时 session 被清理。

测试夹具不得伪装成正式游戏发布，也不得写入用户游戏目录。

### 11.4 GPUI/Windows 验收

1. 启动 GUI 后再启动一个游戏：一个扫描周期内进入 `Injecting`，初始化期限内进入
   `Attached`。
2. 同时启动多个目标：全部独立注入、轮询和写日志，切换选中项不会中断其它 session。
3. 窗口可见时注入成功：界面和日志更新，但不发送 Windows 通知。
4. 窗口最小化时注入成功：只发送一次通知，点击后恢复窗口并选中正确 PID。
5. 安全卸载后等待至少三个扫描周期：该 PID 不被重新注入；恢复后可以再次注入。
6. GUI 启动前 DLL 已加载且 IPC 有效：直接重连，不重复 LoadLibrary、不发送成功通知。
7. 权限不一致、DLL/Helper 缺失和 IPC ABI 错误均显示可操作错误且不会形成注入风暴。
8. 第二个 GUI 实例不会启动第二个扫描器，CLI 在 GUI 运行时仍可执行。
9. Debug/Release 的 x64 主程序和 i686 Helper 均可启动，Helper 位数检查通过。
10. 四个既有 CLI 模式的参数、结果和退出码全部回归通过。
11. 新交付目录、窗口、通知和 CLI 帮助不再出现旧 injector 产品名称或带版本号的标题。

## 12. 实施顺序与完成门禁

后续代码实现按以下顺序推进：

1. 建立 Cargo workspace、core 类型、Helper 协议和双 target 构建。
2. 移植 IPC、JSONL、analyzer 和 CLI，并先通过现有 self-test 等价测试。
3. 实现 i686 Helper 和一次性测试夹具，验证注入/卸载。
4. 实现扫描调和、退避、抑制和多 session polling。
5. 实现 GPUI 界面、窗口生命周期和 Windows 通知。
6. 接入 MSBuild、更新交付文档，最后移除旧 C# 项目。

只有满足以下条件才能称为重构完成：

- Native DLL 与 IPC ABI 没有非预期变化。
- Rust self-test、Helper 测试、analyzer 测试及 Native.Tests 全部通过。
- Debug/Release 都能由既有 MSBuild 命令一次构建。
- 自动注入、多进程、卸载抑制和最小化通知通过 Windows 实机验收。
- 交付文件只包含新命名的注入器系列，不再生成旧 injector EXE。
