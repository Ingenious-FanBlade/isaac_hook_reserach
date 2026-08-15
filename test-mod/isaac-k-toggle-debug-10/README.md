# K Toggle Debug 10

这是一个用于 Isaac Sync 多人链路验收的最小测试 Mod。任意 endpoint 按下 K 后，Mod 会把目标状态作为 `Int32` 操作发送；所有 endpoint 在同一个同步帧执行 `Isaac.ExecuteCommand("debug 10")`，左上角持续显示当前 Mod 管理的状态。

## 使用

1. 把整个 `isaac-k-toggle-debug-10` 目录复制到每一端的 Mods 目录，并保证文件字节相同。
2. 在每一端启用相同的 Mod 集，然后通过 Isaac Sync 进入同一个 2–4 人 session。
3. 等左上角显示绿色 `SYNC: ACTIVE` 后，在任意一端按 K。
4. 验证所有端在同一时刻显示绿色 `DEBUG 10: ON`；再次按 K 后应同时变为红色 `OFF`。

原版 Lua API 可以执行 `debug 10`，但不能读取 debug flag。测试应从游戏默认的 `DEBUG 10 = OFF` 状态开始，并且不要在 Mod 运行期间手动从开发者控制台执行 `debug 10`，否则外部切换不会反映到这个状态标识中。
