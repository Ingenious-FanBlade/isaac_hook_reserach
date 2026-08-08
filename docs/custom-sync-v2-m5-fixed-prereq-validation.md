# M5-fixed 玩家映射与生命周期前置验证

本文只验证 M5-fixed 的两个未决前提：原始 `NetInputDevice*` vector 顺序是否稳定
对应 `Isaac.GetPlayer(index)`，以及是否存在可实现 `IsOnlineSession()` 的纯 Native
游戏会话结束信号。验证期间不得加载 `IsaacSyncV2.Native.dll`；mapping probe 会主动
拒绝与该 DLL 共存，也不会安装 Steam Send/Receive Hook 或使用 channel `0xFD`。

`DORMANT` 不能解释为“非联机”：它是 sidecar 状态，也会出现在 Steam group 已经
Ready、仅等待 Lua `Start()`，或者 manifest/session 已清理但原版联机仍存在的阶段。
因此玩家映射与 `IsOnlineSession()` 分成两个独立门禁；当前推荐先运行 mapping-only。

## 1. 构建与部署

使用 Win32 MSVC 构建独立 probe，并先运行 self-test：

```powershell
cmake -S . -B build -A Win32
cmake --build build --config Release --parallel
& .\build\Release\isaac-sync-probe-injector.exe --self-test
```

将以下内容分别部署到每台测试机器：

- `build/Release/isaac-sync-probe.dll`
- `build/Release/isaac-sync-probe-injector.exe`
- `v2/test-mod/isaac-sync-v2-m5-fixed-prereq-probe`

诊断 Mod 只读取 `ControllerIndex`、`InitSeed` 和 `GetMovementInput()`，并通过 probe
注入的 `IsaacSyncProbeMark` 发布整数样本；它不修改玩家、房间、输入或 RNG。

## 2. 推荐：只验证 NetInputDevice 与 Player 映射

每个 endpoint 启动 capture：

```powershell
& .\isaac-sync-probe-injector.exe `
  --pid <isaac-ng-pid> --mode mapping `
  --duration 900 --log .\m5-fixed-mapping-peer-<name>.jsonl
```

所有 peer 进入同一局且 roster 稳定后，只需在每个 endpoint 标记 stage 3：

```powershell
& .\isaac-sync-probe-injector.exe --mark-stage <pid> 3  # online_roster_stable
```

保持同一 roster 至少 3000 online frame，并让每个 endpoint 依次成为唯一移动者：
其它 endpoint 完全松开移动输入，当前 endpoint 朝固定方向保持 120 frame 后松开
至少 120 frame；每个 endpoint 重复两次。不同 endpoint 的 pulse 不得重叠。

收齐同一 roster 的全部 2–4 份日志后运行：

```powershell
& .\isaac-sync-probe-injector.exe `
  --analyze-m5-fixed-mapping `
  .\peer-a.jsonl .\peer-b.jsonl .\peer-c.jsonl .\peer-d.jsonl
```

只传实际 peer 数量的文件。该命令不要求 stage 1/2/4/5/6/7，不判断菜单、断线、
Lua-state 或 `IsOnlineSession()`；它只输出经过独立输入相关性验证的匿名
`slot -> playerIndex` 双射。

## 3. 可选：完整生命周期验证

只有需要继续研究 `IsOnlineSession()` 时，才执行完整阶段流程。stage 必须按顺序出现：

```powershell
& .\isaac-sync-probe-injector.exe --mark-stage <pid> 1  # single_player
& .\isaac-sync-probe-injector.exe --mark-stage <pid> 2  # online_lobby_solo
& .\isaac-sync-probe-injector.exe --mark-stage <pid> 3  # online_roster_stable
& .\isaac-sync-probe-injector.exe --mark-stage <pid> 4  # temporary_disconnect
& .\isaac-sync-probe-injector.exe --mark-stage <pid> 5  # recovered
& .\isaac-sync-probe-injector.exe --mark-stage <pid> 6  # return_menu
& .\isaac-sync-probe-injector.exe --mark-stage <pid> 7  # new_online_game
```

stage 2 必须在第二个 peer 加入前标记。stage 4 制造可恢复的 roster 暂时缺失；恢复后
标记 stage 5。退出前先标记 stage 6，再触发正常退出。新局启动前先标记 stage 7。
最后运行：

```powershell
& .\isaac-sync-probe-injector.exe `
  --analyze-m5-fixed-prereqs `
  .\peer-a.jsonl .\peer-b.jsonl .\peer-c.jsonl .\peer-d.jsonl
```

两个分析命令的退出码均为：

- `0`：所选门禁通过。
- `1`：证据门禁失败；mapping-only 不会因生命周期阶段缺失而失败。
- `2`：参数、文件或 JSONL 格式错误。

分析器要求每个 slot 至少两个连续 120 online-frame 的独占输入脉冲；脉冲期间其余
player 必须逐帧为零，onset 前后两帧内只能有一个 device 摘要发生变化。所得双射必须
等于原始 device vector 候选映射，并在所有 endpoint 完全一致。完整前置分析器还要求
stage 7 在 `MC_POST_GAME_STARTED` 后重新观测到完整双射，不能只复用 stage 3 的记录；
mapping-only 不检查这一项。

生命周期部分要求单机与退出后的首个安全 Lua callback 不满足 online start 信号，
stage 2 在第二个 peer 加入前已满足该信号，并且选择的清零信号在 stage 2–5 的任何
安全 callback 中均未出现。可接受的共同清零信号为 manager 缺失、backend 离开
Steam、manager 变化或 online frame 回退。mapping 日志只要含地址、原始身份、包前缀、
网络 Hook 事件或 channel `0xFD` 就直接失败。

## 4. 映射矩阵与结论边界

分别完成 2、3、4 peer，并至少更换一次 host/join 顺序。每个新顺序都先重启游戏进程，
每组日志单独运行 mapping-only 分析器。三种 peer 数和所有测试顺序都 PASS 后，只能
确认 `NetInputDevice` 原始 vector 下标可作为 `Isaac.GetPlayer(index)` 候选关系，并可
推进 roster mapping 的设计/实现；这不构成 `IsOnlineSession()` 的证据。生命周期 API
仍保持阻塞，不得用 `DORMANT` 代替原版联机状态，也不得使用 ControllerIndex、HUD slot
或输入扫描作为生产回退映射。

### 当前实现状态（2026-08-06）

当前只完成了 2 peer 正序/反序证据，无法组织 3/4 peer 实验。项目已明确决定基于两人结论
继续实现通用 2–4 peer 映射算法，并用离线全排列测试覆盖 3/4 peer；这是一项门禁豁免，
不是 3/4 peer PASS。本文流程继续作为未来补充实机证据的标准。`IsOnlineSession()` 没有被
此次决定解锁，生命周期研究仍保持阻塞。
