# K to Treasure Room (Isaac Sync M5)

Install this exact directory on **all 2–4 peers**, enable the Mod everywhere,
inject the same M5 Release DLL, and wait until Isaac Sync becomes `ACTIVE`.
Pressing `K` on either peer queues one deterministic operation. At its target
frame, both games validate the supplied room index and teleport every local
co-op player to the Treasure Room.

This Mod registers the manifest:

```text
syncId  = dev.isaacsync.k-to-treasure-room
version = 1
port    = 0x1202
opcode  = 1
payload = Treasure Room SafeGridIndex
```

Do not enable the M5 smoke Mod at the same time: M5 freezes its manifest when
the first Mod calls `Isaac.Sync.Start`, so independent Mods cannot both
register without a shared bootstrap. This Mod is intended to be the only
Isaac.Sync Mod in the session.

If the floor has no Treasure Room, the key press is ignored. If the peers do
not have the same room layout, the receiving Mod logs a refusal instead of
teleporting to an unrelated room; repair the underlying session mismatch before
trying again.
