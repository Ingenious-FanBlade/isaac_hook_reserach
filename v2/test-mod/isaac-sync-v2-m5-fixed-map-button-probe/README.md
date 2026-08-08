# M5-fixed Map Button Probe

该 Mod 不调用 `Register`、`Start` 或 `Send`，因此可以与 M5-fixed multi-peer smoke 或待适配 Mod 同时启用。

在 M5-fixed roster 映射可用后，按地图键（键盘 Tab、手柄 Select）会向 Isaac `log.txt` 写入：

```text
[IsaacSyncV2/M5-fixed-map-button] ACTION_MAP triggered slot=1 player=0 canFly=false
```

- `slot` 是 M5-fixed canonical sender slot；
- `player` 是 `Isaac.Sync.GetPlayerIndexForSlot(slot)` 返回的 `Isaac.GetPlayer` 索引；
- `canFly` 读取自触发该 action 的映射后 `EntityPlayer.CanFly`；
- `controllerIndex` 只用于调用 `Input.IsActionTriggered`，不会作为网络身份或玩家映射依据。

根据本地 Isaac Wiki，纯输入读取使用 `MC_POST_RENDER`，地图 action 为 `ButtonAction.ACTION_MAP`。
