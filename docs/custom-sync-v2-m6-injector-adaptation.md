# Isaac Sync V2/M6 注入器适配交接

## 交接范围

本文是 `codex/dll` 向 `codex/injector` 的逐字段适配契约。Native 分支已经实现 protocol 5、typed numeric payload、派生 port、IPC ABI 5、Native.Tests 和 M6 smoke Mod；本分支不修改 `v2/online-sync` 中任何 Rust 文件。注入器分支需要在保留 M5-fixed 玩家映射语义的前提下，同步 Rust core、GPUI、JSONL、analyzer、fixture、自测和构建输出。

合并前不得把 M6 DLL 与现有 ABI 4/M5-fixed 注入器混用。Native-only 完成只表示 `IsaacSyncV2.Native.dll` 与 `IsaacSyncV2.Native.Tests.exe` 的 Win32 Debug/Release 离线门禁通过，不表示完整产品或真实 Steam 会话已经通过。

## 版本与产品隔离

注入器必须使用以下精确常量：

| 项目 | M6 值 |
| --- | --- |
| wire protocol | `5` |
| required capabilities | `0b1111` |
| operation size | `16` |
| 最大 packet | `312` bytes |
| IPC magic | `0x364D5349`（`ISM6`） |
| IPC ABI | `5` |
| mapping prefix | `Local\\IsaacSyncV2.M6.<pid>` |
| mapping size | `1,967,200` bytes |
| event offset | `1120` |
| event size | `240` bytes |
| event capacity | `8192` |
| JSONL 前缀 | `isaac-sync-v2-m6-` |
| 输出目录 | `out/M6/<Configuration>/` |

`IssacOnlineSync.exe` 和 `IssacOnlineSync.Helper.x86.exe` 必须进入 M6 输出目录。不能覆盖或复用 `out/M4`、`out/M5`、`out/M5-fixed`，也不能继续把 M6 产物写到旧里程碑目录。GUI、日志和 `--self-test` 必须显示 protocol 5、ABI 5、`ISM6` 和 M6 mapping，不能只改文件路径。

## IPC ABI 5

### Shared control block

ABI 5 保留 ABI 4 在 event ring 之前的前 1104 bytes 及其 offset。不要移动旧字段，也不要删除 offset `860` 的 `last_dispatch_payload:int32` 兼容摘要。只在尾部追加：

| Offset | 字段 | Rust 表示 | 规则 |
| ---: | --- | --- | --- |
| 1104 | `last_dispatch_payload_kind` | `u32` | `0=None, 1=Int32, 2=Float64` |
| 1108 | `reserved_m6` | `u32` | 必须为零 |
| 1112 | `last_dispatch_payload_bits` | `u64` | authoritative typed bits |
| 1120 | `events` | `[IpcEventV5; 8192]` | release-publish ring |

offset `860` 的兼容摘要只在 kind 为 Int32 时保存实际 `i32`；Float64 和 None 固定为 `0`。GPUI、JSONL 和 analyzer 必须以新增 kind/bits 为准，不能由该摘要反推类型。

### `IpcEventV5`

event 前 96 bytes 继承 ABI 4 的字段与语义。typed 尾部布局固定为：

| Offset | 字段 | 类型 |
| ---: | --- | --- |
| 80 | `operationFrame` | `u32` |
| 84 | `senderSlot` | `u32` |
| 88 | `recipientSlot` | `u32` |
| 92 | `port` | `u16` |
| 94 | `opcode` | `u16` |
| 96 | `payloadKind` | `u32` |
| 100 | `reserved_m6` | `u32`，必须为零 |
| 104 | `payloadBits` | `u64` |
| 112 | `message` | `[u8; 128]` |

`size_of::<IpcEventV5>()` 必须为 `240`。普通状态、握手和错误事件使用 `payloadKind=0`、`payloadBits=0`；operation 事件按实际 record 写入 kind/bits。reader 必须保留现有 sequence 双读规则：先 acquire 读取已发布 sequence，复制 event，再 acquire 重读 sequence；两次不一致时丢弃该快照，不得输出撕裂事件。Native 先清零整条 event/padding、填入字段，最后 release-publish sequence。

新增 Native 错误码：

```text
315 ManifestDerivedPortCollision
316 FramePayloadInvalid
```

Rust 的枚举、名称映射、日志、GUI 错误显示和自测都要覆盖这两个值；既有 `0..314` 数值不得重排。

## Typed payload 解码

Rust 侧建立单一、可复用的 canonical decoder，并让 IPC reader、JSONL 序列化、GUI 与 analyzer 共享结果。不要分别猜测 payload 类型。

| kind | 名称 | canonical bits | JSON `payload` |
| ---: | --- | --- | --- |
| 0 | None | `0000000000000000` | `null` |
| 1 | Int32 | 高 32 位为零；低 32 位按二补码解释为 `i32` | JSON integer |
| 2 | Float64 | 有限 IEEE-754 binary64，且不得为负零 | 有限 JSON number |

以下情况必须拒绝事件或让 analyzer 失败，不能静默修复：未知 kind、非零 reserved、None 非零 bits、Int32 高 32 位非零、Float64 NaN、正负 Infinity、wire 负零。Float64 用 `f64::from_bits` 解码并验证 `is_finite()`；`0x8000000000000000` 单独拒绝。Native 已把本地 Lua `-0.0` 规范为正零，所以合法 wire 只有 `0000000000000000`。

kind/bits 是 operation identity 的权威字段。JSON 数字和 GUI 文本只是显示值，不能用 epsilon、格式化字符串或解析后的浮点相等替代 bit-exact 比较。

## JSONL 契约

M6 日志名固定为：

```text
isaac-sync-v2-m6-<pid>-<timestamp>.jsonl
```

每个 event 都输出以下字段；普通 event 也不得省略：

```json
{
  "payloadKind": 2,
  "payloadBits": "3ff8000000000000",
  "payload": 1.5
}
```

- `payloadKind` 是 JSON integer `0..2`。
- `payloadBits` 始终是恰好 16 个小写十六进制字符，不含 `0x`。
- None 输出全零 bits 与 JSON `null`。
- Int32 输出规范 64-bit bits 与有符号 JSON integer。
- Float64 只输出有限 JSON number，并必须能 round-trip 回相同 `u64` bits；序列化库若不能保证，应在测试中锁定边界、次正规和大指数样例。
- 非规范 IPC payload 不得写成看似合法的 JSONL；记录明确的读取/验证失败并使该运行不可验收。

既有 session、roster、mapping、slot、packet sequence、event sequence、error 和 message 字段继续保留。不要用 `payload` 替换 `payloadKind`/`payloadBits`。

## Group analyzer

M6 analyzer 只接受同一组 `2..4` 份 protocol 5/ABI 5 日志。M4、M5、M5-fixed、字段缺失、混合 session 或重复 endpoint 都应在读取阶段失败。

非空 operation identity 固定为：

```text
(sessionToken, operationFrame, senderSlot,
 port, opcode, payloadKind, payloadBits)
```

继续执行 M5-fixed 的共同 roster/mapping hash、local slot 双射、逐有向 packet sequence、logical seal、`N-1` receive、N 次按 slot dispatch、event gap、activation、ABORT 和 fatal 检查。一次成功 operation 必须对应：

```text
1 accepted + 1 logical sealed + (N-1) received + N dispatched
```

新增离线 analyzer 用例至少覆盖：

- 2、3、4 peer 的混合 Int32/Float64 committed batch；
- 任一 endpoint kind 不同、bits 不同或显示数字相同但 bits 不同；
- None 非零 bits、Int32 高位非零、Float64 NaN/Infinity/负零、未知 kind；
- 缺失 typed 字段、bits 非小写/非 16 位、payload 与 kind/bits 不一致；
- duplicate、conflict、fan-out 缺边、dispatch 缺失/重复/顺序错误；
- capability mismatch、activation 不完整、packet/event sequence gap 与 ABORT。

M6 typed smoke 首次 ACTIVE 会故意调用 NaN、正 Infinity、负 Infinity 三次非法 `Send`，随后立即提交合法 operation，以验证非法参数无 queue/sequence 副作用。analyzer 只可豁免错误为 `LuaSendArgument`、无已分配 operation identity、且本地未出现 accepted/sealed/packet 的这三类探针；任何其它 rejection、fatal/pre-active failure 或带 operation frame 的拒绝仍须失败。

## GPUI 显示

最后 dispatch 使用 ABI 5 快照字段显示：

```text
none [0000000000000000]
int32 -1 [00000000ffffffff]
float64 1.5 [3ff8000000000000]
```

port 保持四位小写十六进制显示。Float64 文本应使用可 round-trip 的格式，负零不会出现。保留当前进程列表、状态、roster/mapping、错误和 counters；不新增手工 port、Start、Send、payload 或 roster 控件。遇到未知/non-canonical typed snapshot 时显示明确协议错误，不回退到 offset 860 的 int32 摘要。

## 构建、fixture 与自测

注入器分支需要把下列内容一起迁移到 M6：

1. Rust IPC 结构与所有 `size_of`/`offset_of`/常量测试；
2. JSONL event schema、typed decoder 与文件名前缀；
3. 2–4 peer analyzer fixtures及所有负例；
4. GPUI 最后 dispatch typed 格式；
5. x64 `IssacOnlineSync.exe` 与 x86 Helper 的 mapping/magic/ABI 检测；
6. solution/项目输出，使完整产品进入 `out/M6/<Configuration>`；
7. `--self-test` 对 magic、ABI、mapping size、event offset/size/capacity、全部新字段 offset、padding、sequence wrap 和 canonical payload 的断言；
8. Win32 fixture 对 M6 mapping 创建、Helper 读取、重连、事件发布以及 M5-fixed/M6 隔离的验证。

合并验收在 Developer PowerShell 中至少运行：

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

随后用项目/solution 的 Debug 与 Release Win32 配置构建完整 M6 产品，分别运行 Native.Tests、`IssacOnlineSync.exe --self-test` 和 fixture，要求 warnings-as-errors、退出码 0，且 `out/M4`、`out/M5`、`out/M5-fixed` 不变。

最后才执行真实 Steam 2/3/4 peer 联合发布测试：相同 M6 DLL、注入器、Helper 与 smoke Mod；覆盖 typed fan-out、250 ms 延迟、participant/coordinator 退出、新局重建和全部 JSONL group analyzer。该实机阶段属于合并后的联合验收，不是 `codex/dll` Native-only 分支的完成条件。
