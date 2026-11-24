# Drag image hardware cursor patch: review (2026-11-24)

Researcher review of the `DRAG-IMAGE-HWCURSOR.md` section 5 patch. Line numbers refer to tip
`be1d5b261d` in `~/renku/wt-drag` (checked with `git show`). `HWI` =
`src/servers/app/drawing/HWInterface.cpp`, `AHWI` =
`src/servers/app/drawing/interface/local/AccelerantHWInterface.cpp`.

## 1. Commits

Branch `drag-hwcursor` in `~/renku/wt-drag`, base Renku `origin/main` e9cb87f8c3. Patches in
`patches/upstream/0001-0004`. Not pushed, no PR.

1. `f5f7a7ef6a` app_server: copy cursor references under the overlays lock (+4/-2)
2. `cda3b6f9cf` app_server: give the cursor and drag bitmap composite an alpha space (+3/-1)
3. `97fdbd1bff` app_server: show drag bitmaps with a bitmap hardware cursor (+89/-8): the
   original fd5fac3 patch plus fixes F1, F4
4. `be1d5b261d` app_server: do not unhide a hidden cursor on a cursor change (+2/-1)

Each stage built cleanly (`jam -q -j8 app_server`). No runtime test of the fixed build yet.
`patches/app_server-drag-hwcursor.patch` is superseded by `patches/upstream/`.

## 2. Findings

| ID | Where | Sev | Scenario | Status |
|---|---|---|---|---|
| F1 | AHWI `_UpdateHardwareCursor` (:1274) | High | Original wrote `fHardwareCursorEnabled` after `UnlockExclusiveAccess()`. SetCursor (desktop thread, e.g. Tracker changing cursor over a drop target) and SetDragBitmap (event dispatcher thread, drag start/end) can both run it. A pushes (accepted), unlocks; B locks, reads stale `wasEnabled`, pushes a refused composite, shows nothing, writes false; A then writes true: flag true while the hardware cursor is hidden, so no cursor and no software fallback. Reverse order: software and hardware cursor both shown. | Fixed (3): flag set under the exclusive lock (:1289) |
| F2 | HWI `Cursor()` :148, `CursorAndDragBitmap()` :160 | Medium | Pre-existing. Both unlocked `fFloatingOverlaysLock` before copying the BReference. `HWInterface::SetDragBitmap` rebuilds `fCursorAndDragBitmap` under the overlays lock only (no parallel/exclusive lock), so the patch's call under the exclusive lock was unprotected: refcount use-after-free. Also hit RemoteHWInterface and the DrawingEngine screenshot (`Cursor()`). | Fixed (1) |
| F3 | HWI composite :958; `include/rdcn_cursor.h:69` `rdcn_cursor_convert` | Medium | Composite took the drag bitmap's color space. A B_RGB32 drag bitmap reached the accelerant as RGB32; radeon_dcn forces alpha 0xff for RGB32 (:17 of the function), so transparent padding/union showed as a black box in hardware while the software path honours the alpha bytes. | Fixed (2): composite is always B_RGBA32 |
| F4 | AHWI :1318-1321 | Low | Hotspot was checked >= 0 only before the float to uint16 cast. An out-of-range cast is UB; reachable via the no-fCursor branch of `_AdoptDragBitmap` (hotspot = -offset). | Fixed (3): added <= 0xffff |
| F5 | AHWI :1392 | Medium | Pre-existing quirk. `fAccShowCursor(cursorSet)` was unconditional: SetCursor, and with the patch drag end, re-showed a cursor hidden by `BApplication::HideCursor()` or obscured by typing. Now `cursorSet && fCursorVisible`; `SetCursorVisible()` shows it later. | Fixed (4), needs a boot test |

Note: the earlier doc cites `rdcn_cursor_convert` at `rdcn_cursor.h:82`; in the current
checkout it is at :69.

F5 notes. Startup traced: `fCursorVisible` starts false (HWI ctor), so the first SetCursor
shows nothing until Desktop's `SetCursorVisible(true)`, which calls `fAccShowCursor(true)`
because `fHardwareCursorEnabled` is set. This also changes shape-only accelerants
(intel_extreme etc., legacy 68-byte cursors), hence its own commit, droppable upstream.

Comment fix in commit 3: "last update always wins" replaced. The reasoning now stated: each
rebuild is followed by its own fetch and push under the exclusive lock, so the last push is
always at least as new as the newest completed rebuild.

## 3. Checked and accepted (no change)

- **Lock order:** exclusive then overlays (erase block, as in ObscureCursor); parallel then
  overlays in the fallback. `HWInterface::SetDragBitmap` takes overlays only. No new
  inversion; the EventDispatcher thread already takes the exclusive lock in `MoveCursorTo`.
  MultiLocker not re-entered (no caller holds the HW lock).
- **Pre-existing, untouched:** `HWInterface::SetDragBitmap` -> `_AdoptDragBitmap` ->
  Invalidate/CopyBackToFront without the parallel lock its doc requires. Old behaviour for
  all drivers, out of scope.
- **SW to HW transition** (drag end after a software drag, first cursor at boot): the base
  SetCursor/SetDragBitmap draws one software frame, which the erase block in
  `_SetHardwareCursor` then removes. Possible one-frame flash. Accepted.
- **HW to SW fallback:** draws `_DrawCursor(r); Invalidate(r)` like
  `HWInterface::SetCursorVisible`. `AccelerantHWInterface::SetMode` always creates a back
  buffer, so `fCursorAreaBackup` (single-buffer path) is unused and a double draw cannot save
  a ghost.
- **Drag end/cancel:** the only end path is `EventDispatcher::_DeliverDragMessage`
  (EventDispatcher.cpp:744, on last button up, cf. :971), which calls `SetDragBitmap(NULL)`.
  Esc does not end a drag in app_server. App quit mid-drag: HWInterface holds a BReference to
  the ServerBitmap and the composite is a copy, so nothing dangles; the drag ends on button
  up as usual. Workspace switch does not touch drag state.
- **Mode change mid-drag:** `SetMode` holds the write lock and does not touch the cursor;
  cursor hooks are not reloaded in `_UpdateHooksAfterModeChange`. Keeping the cursor plane
  across a mode set is the accelerant's job (radeon_dcn: check in test).
- **Reference counting:** the `ServerCursorReference` is held across the push; the accelerant
  copies the bits synchronously (radeon_dcn static buffer), so no lifetime issue.
- **No-hook accelerants (every stock one):** commit 3 keeps the identical call sequence
  (lock, `_SetHardwareCursor` = old body, unlock, set flag, base SetCursor); the new
  size/hotspot guard sits inside `fAccSetCursorBitmap != NULL`. Only commit 4 changes them
  (F5). A hook that refuses falls back to software, verified in run 2 (large drags).
- **Pre-existing, not fixed:** double premultiplication of the cursor edge in the composite
  (doc section 3); the no-fCursor composite branch is not premultiplied and is created
  without nothrow; ServerWindow ignores drag mode; `fCursorLocation` cast to uint16 for
  negative positions.
- **Style:** Haiku guidelines (tabs, `/*!` docs, < 100 cols, indented trailing comments);
  subjects `app_server: ...` with a body saying why, like 82873c6ece.

## 4. Watched retest plan (behaviour changed: F1, F3, F5), haiku780

Preconditions: ask the user first. Binary:
`~/renku/wt-drag/generated.x86_64/objects/haiku/x86_64/release/servers/app/app_server`,
copied to the box. Method: `launch_roster disable x-vnd.Haiku-app_server`, `kill -9` the
stock team id from `ps`, `nohup` the test binary. ALWAYS roll back (kill the test team,
`launch_roster enable`, `launch_roster start x-vnd.Haiku-app_server`) before any reboot, or
shutdown hangs.

- **Run A**, `hw_cursor` off (settings file comment-only): drag icon, drop, cancel; same as
  before.
- **Run B**, `hw_cursor true` + `cursor_tint true` (reboot after rolling back):
  1. One small icon drag shown magenta (hardware).
  2. Drag over folders (cursor change mid-drag): image stays.
  3. Large multi-icon drag: software; at drop clean, no stray image, cursor back in hardware.
  4. Type in a Terminal so the cursor is obscured, then start/end a drag or move over a
     window that changes the cursor: cursor stays hidden until the mouse moves (F5).
  5. Restart the test app_server: cursor appears at desktop start (F5 startup path).
  6. Change resolution in Screen prefs while idle, and once mid-drag if feasible: cursor
     still shown.
  7. Workspace switch (Alt+F1/F2) mid-drag: no leftover image.

F3 has no stock app producing a B_RGB32 drag bitmap; not directly tested.

## 5. Retest results (2026-11-24)

Binary: tip be1d5b261d, md5 63d51903123a05ac5400088cfa2603ef, `~/drag-test/app_server-r2` on
haiku780 (Renku hrev60072+1188, radeon_dcn 0.3.0-1). Method as in section 4; rolled back
before the reboot and at the end. Logs: `patches/logs/runA.log`, `patches/logs/runB.log`.

- **Run A** (settings comment-only, so no cursor hooks): drag, drop and cancel look normal
  (user check). Deskbar was missing after the swap (team 145 still running, never
  reconnected); a restarted Deskbar showed. Not a patch issue: Deskbar intermittently fails
  to reconnect after any app_server restart, stock included (see End state). The first start
  also failed (`nohup: Permission denied`, scp dropped the exec bit), a 20 s gap with no
  app_server, which may have contributed, but run B survived with an immediate start.
  Lesson: `chmod +x` after scp.
- **Run B** (`hw_cursor true`, `cursor_tint true`, after a reboot): all 7 plan checks pass
  (user check, `runB.log`): cursor shown at start; small drag tinted magenta (hardware);
  image kept over folders; large drag in software, clean drop, cursor back in hardware;
  cursor stays hidden after typing through a drag or cursor change (F5); workspace switch
  mid-drag clean; cursor kept across a resolution change.
- **Not covered:** F3 (no B_RGB32 drag source). The driver cursor-stats line in `runB.log` is
  the boot-time one (the dev stats command produced no new line), so no counters for this run.
- **End state:** stock app_server enabled and running (team 1078, `launch_roster start`);
  driver settings restored to the comment-only original (backup
  `~/drag-test/radeon_dcn.settings.bak-r2`). After this rollback Deskbar (team 145, 5
  threads) was again running but not shown; a restarted Deskbar (team 1153, 6 threads) fixed
  it. Intermittent, also with the stock app_server, so not the patch. Workaround: `kill -9`
  the Deskbar team, then `nohup /boot/system/Deskbar &`.
