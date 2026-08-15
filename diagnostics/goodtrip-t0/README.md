# GoodTrip T0 Trace V2 + synchronized floor refresh

This bundle targets the loaded `GoodTrip [Fixed] For Online` 2.2.41 build only. It keeps teleport execution in the original handler and includes the fix derived from the F6101 T0 finding: every valid synchronized teleport rebuilds the floor snapshot once immediately before validation. This prevents a sender-only map-open refresh from leaving the receiver's cached `RoomDescriptor.Clear` stale.

The refresh changes only the synchronized validation input snapshot. It does not queue or retry transitions, change policy rules, duplicate validation/prepare, or move side effects to `MC_POST_UPDATE`.

## Deploy

Close the game first. Run from the Isaac Sync repository root on each endpoint, using a backup directory outside the Mod directory:

```powershell
& .\tools\deploy-goodtrip-t0.ps1 `
  -ModPath "F:\SteamLibrary\steamapps\common\The Binding of Isaac Rebirth\mods\goodtrip for online" `
  -BackupRoot "C:\path\outside-the-mod\goodtrip-t0-backups"
```

The script requires the exact 2.2.41 metadata and locked hashes in `manifest.json`. It accepts either the original baseline or the exact preceding Trace V2 overlay, backs up every replaced file, copies the overlay through same-directory temporary files, verifies target hashes, and is idempotent after a complete deployment. Unknown or partially deployed states are rejected before writing.

To restore an exact deployment backup, while the corresponding overlay is still fully installed, run:

```powershell
& .\tools\restore-goodtrip-t0.ps1 `
  -ModPath "F:\SteamLibrary\steamapps\common\The Binding of Isaac Rebirth\mods\goodtrip for online" `
  -BackupPath "C:\path\outside-the-mod\goodtrip-t0-backups\goodtrip-t0-<timestamp>"
```

Restore also verifies the deployment record, current overlay hashes, and the exact pre-deployment hashes before writing. An upgrade backup therefore restores the preceding overlay; a baseline backup restores the baseline. A trace file that did not exist before deployment is moved into the backup instead of being discarded.

Deploy the same overlay and Isaac Sync build on both endpoints. Preserve the resulting backup path and SHA-256 values with each trial.

## First investigation run

1. Start an ACTIVE two-endpoint session without pressing the map key and run at least 6000 online frames. Expect no GoodTrip teleport marker, no event 53, and no desync.
2. Clear a normal monster room, then immediately perform one eligible teleport from Endpoint A and one from Endpoint B. This is the regression case for the stale `current.clear` snapshot.
3. Save each endpoint's Sync JSONL and game/session log, then run:

```powershell
& .\out\1.0.3\Release\IssacOnlineSync.exe `
  --analyze-goodtrip-trace "<syncA.jsonl>" "<gameA.log>" `
  "<syncB.jsonl>" "<gameB.log>" `
  --session <decimal-u64> --through-frame <decimal-u32>
```

Exit code 0 means the scoped transport invariants, event 53, plan hash, execution outcome, and phase observations match. Exit code 1 is a diagnostic mismatch; stop expanding the sample and investigate its finding code. Exit code 2 means the supplied files or Trace V2 format are invalid.

For the regression smoke test, both endpoints must report validation `OK`, the same `planHash`, and six phases for each teleport. Do not enable or implement the T1 callback-stage migration in this bundle.
