# Drag images vanish with a hardware cursor: findings and fix sketch

Researcher report. Tree read: Renku `~/renku/Source` (WSL), app_server under
`src/servers/app`. No source edited, nothing run on a test box. Line numbers are that
tree's. Abbreviations: `AHWI` = `drawing/interface/local/AccelerantHWInterface.cpp`,
`HWI` = `drawing/HWInterface.cpp`.

## 1. How the drag bitmap flows, and why it vanishes

Call chain (client to screen):

1. `BView::DragMessage(msg, bitmap, ...)` sends `AS_VIEW_DRAG_IMAGE`.
   `ServerWindow.cpp:2296-2332` reads token, offset and flattened message, looks up the
   `ServerBitmap` and calls `EventDispatcher::SetDragMessage(msg, bitmap, offset)` (:2320).
   `dragMode` is read and ignored ("TODO: flesh out"). `AS_VIEW_DRAG_RECT` (:2335) passes
   `NULL`, so rect drags have no image at all.
2. `EventDispatcher.cpp:602-619` `SetDragMessage()`: returns if no button is down, else
   `fHWInterface->SetDragBitmap(bitmap, offset)` (:615) and records `fDragMessage`,
   `fDraggingMessage`, `fDragOffset`.
3. `HWI:300-308` `HWInterface::SetDragBitmap()`: takes `fFloatingOverlaysLock`, stores
   `fDragBitmap` (ref) and `fDragBitmapOffset`, calls `_AdoptDragBitmap()`. It is virtual.
   `AccelerantHWInterface` does not override it. `RemoteHWInterface` does (:552).
4. `HWI:916-1075` `_AdoptDragBitmap()` builds `fCursorAndDragBitmap`, a new `ServerCursor`
   whose bounds are the union of the drag-bitmap frame (placed at `-offset` from the
   pointer) and the cursor frame. Its hotspot is `shift`, the pointer's position inside the
   union. It memcpys the drag bitmap in, alpha-composes the cursor on top (:984-1030) and
   premultiplies the whole buffer (:1038-1049). With no `fCursor` it is the bare drag bitmap.
   With no drag bitmap, `fCursorAndDragBitmap = fCursor` (:1058).
5. The only consumer is the software painter. `HWI:543-640` `HWInterface::_DrawCursor()`
   blends `fCursorAndDragBitmap` over the back buffer, and `HWI:890-899` `_CursorFrame()`
   sizes the damage rect from it. Both are gated on the hardware cursor being off:
   `_CursorFrame()` returns an invalid rect when `fHardwareCursorEnabled` (:894), and
   `AHWI:1386-1390` `_DrawCursor()` is a no-op when `fHardwareCursorEnabled`.
6. The accelerant never sees the composite. `AHWI:1227-1312` `SetCursor(cursor)` pushes the
   raw `cursor` argument through `fAccSetCursorBitmap(...)` (:1245), or `fAccSetCursorShape`
   (:1250-1284) as the legacy fallback. It then calls `HWInterface::SetCursor(cursor)` (:1311),
   which re-runs `_AdoptDragBitmap()` into the software state only. `MoveCursorTo` (:1333) and
   `SetCursorVisible` (:1317) just move or show the hardware cursor.

Result: once `cursorSet` is true, `fHardwareCursorEnabled` is true. The composite is built
(and rebuilt on every cursor change) but nothing draws it, and the hardware shows only the
plain cursor. So drag images vanish. The hook set changes this only for drivers that now
offer a cursor.

Why nobody hit it upstream: no stock accelerant has a real bitmap-cursor hook.
`vesa` has a fake B_OK stub under `FAKE_HARDWARE_CURSOR_SUPPORT`. `intel_extreme`, `ati`,
`s3` and `3dfx` offer `B_SET_CURSOR_SHAPE` only. app_server takes that path only when
`cursor->CursorData() != NULL`, i.e. a legacy 68-byte BeOS cursor (`AHWI:1250`). The default
system cursors are vector bitmaps with no `CursorData`, so those drivers run a software
cursor and drag images work. A legacy-cursor app hitting a hardware shape cursor shows the
same bug. radeon_dcn is the first driver to take every cursor in hardware, so it is the first
to expose it. No stock accelerant composes drag bitmaps (grep for "drag" under
`src/add-ons/accelerants` is empty). The `radeon_hd` accelerant has no cursor hooks.

## 2. Can a driver-only fix work?

No clean one.

- app_server never calls `SetCursor` / `B_SET_CURSOR_BITMAP` with the composite. No
  accelerant call at all happens at drag start (`SetDragBitmap` is not overridden). The
  accelerant has no drag-begin or drag-end signal, and the drag pixels are not reachable
  from the accelerant. It is loaded into app_server's address space but the bitmap lives
  in app_server's private `HWInterface`.
- If the accelerant refuses a bitmap (any non-B_OK return, e.g. too large), app_server does
  fall back to software for that cursor: `cursorSet` false, `fHardwareCursorEnabled`
  false, `_DrawCursor` paints `fCursorAndDragBitmap`, composite included. But the refused
  bitmap is the plain cursor, and the decision is made at `SetCursor` time. The driver
  cannot refuse "just while dragging".
- Driver-side options and their cost:
  - Refuse every cursor (offer no `B_SET_CURSOR_BITMAP`): drag images work, but all cursors
    are software again, which defeats P2c. This is the behaviour before the hardware
    cursor was added.
  - Raise `RDCN_CURSOR_MAX` to 256 (the DCN limit): does nothing, since the composite is
    never pushed.
  - Guess a drag from button state and refuse the next `SetCursor`: no safe way to read
    button state, no trigger at drag start, flaky. Not recommended.
- Conclusion: a fix needs an app_server change. It is small, and it has a precedent in the
  tree (see 3).

## 3. Smallest app_server fix (all hardware-cursor drivers)

Precedent in the tree: `RemoteHWInterface` already does exactly this. It overrides
`SetDragBitmap` (`RemoteHWInterface.cpp:552-559`) and sends `CursorAndDragBitmap()` instead
of `Cursor()` from `SetCursor`. Commit `82873c6ece` ("Fix lost drag bitmap on cursor change")
is the same bug in the remote interface, fixed the same way. `AccelerantHWInterface` is
the one that was missed.

Sketch (two files, about 40 changed lines):

`AccelerantHWInterface.h` (near :80, :92):
```
virtual void SetDragBitmap(const ServerBitmap* bitmap, const BPoint& offsetFromCursor);
    // new override
void _UpdateHardwareCursor();    // new private helper
```

`AHWI:1227-1312`, restructure `SetCursor` to this shape:
```cpp
void AccelerantHWInterface::SetCursor(ServerCursor* cursor)
{
    if (cursor == NULL) return;
    HWInterface::SetCursor(cursor);   // sets fCursor, rebuilds fCursorAndDragBitmap
    _UpdateHardwareCursor();
}

void AccelerantHWInterface::SetDragBitmap(const ServerBitmap* b, const BPoint& off)
{
    HWInterface::SetDragBitmap(b, off);   // composite rebuilt (HWI:300)
    _UpdateHardwareCursor();
}

void AccelerantHWInterface::_UpdateHardwareCursor()
{
    ServerCursorReference shape = CursorAndDragBitmap();   // composite, or fCursor
    if (!shape.IsSet() || !LockExclusiveAccess()) return;
    bool was = fHardwareCursorEnabled, cursorSet = false;
    // existing :1235-1285 body, with `shape` in place of `cursor`:
    //  - fAccSetCursorBitmap(width, height, hot, cs, bpr, bits) == B_OK
    //  - legacy fAccSetCursorShape ONLY when shape == fCursor (no drag active)
    //  - guard: skip the hook if Width()/Height()/BytesPerRow() > 0xFFFF (uint16 casts wrap)
    // existing SW->HW erase block (:1287-1303) unchanged; _CursorFrame() is still valid
    // because fHardwareCursorEnabled is still false at that point
    if (fAccShowCursor) fAccShowCursor(cursorSet);
    UnlockExclusiveAccess();
    fHardwareCursorEnabled = cursorSet;
    if (was && !cursorSet) {
        // HW->SW (a drag image bigger than the hardware limit): paint the software cursor.
        // _AdoptDragBitmap() restores/invalidates/redraws; needs parallel + overlays lock.
        if (LockParallelAccess()) {
            if (fFloatingOverlaysLock.Lock()) {
                _AdoptDragBitmap();
                fFloatingOverlaysLock.Unlock();
            }
            UnlockParallelAccess();
        }
    }
}
```
Notes on why this order. In the old code the hardware push happened before
`HWInterface::SetCursor`, so the composite did not yet exist. Calling the base first is
safe: for software-to-software it behaves as before. For software-to-hardware, the base
paints one software frame that the erase block then removes. For hardware-to-hardware,
`_CursorFrame()` is invalid so nothing is painted. The base call and the exclusive lock were
already sequential in the old code, so lock order (exclusive, then overlays) is unchanged.

Edge cases:

- Composite larger than the hardware limit (`rdcn_cursor_ok`: 128 per axis, hotspot
  inside the shape and <= 255). The hook returns an error, `cursorSet` is false, and app_server
  draws the composite in software for the drag. At drag end `SetDragBitmap(NULL, B_ORIGIN)`
  (`EventDispatcher.cpp:744`) rebuilds `fCursorAndDragBitmap = fCursor`, the helper pushes the
  plain cursor, and the SW-to-HW erase block removes the software drag image. That is the
  "restore on drag end" path. It needs no extra state.
- Hotspot offset: the composite hotspot is `shift`, which is at most the pointer's offset
  inside the union. If the union is <= 128 the hotspot is < 128, so the 255 limit cannot
  trigger. A large drag bitmap fails on size first. A hotspot outside the shape cannot occur
  (the union contains the cursor frame at the pointer).
- Cursor change mid-drag (Tracker changes cursor over drop targets): `Desktop::SetCursor`
  (`Desktop.cpp:717-731`) goes to `SetCursor`, the base rebuilds the composite, and the helper
  pushes it. Without the reorder this would show the plain cursor and lose the drag image
  (the remote bug above).
- Drag end or cancel: always via `_DeliverDragMessage` (`EventDispatcher.cpp:744`) ->
  `SetDragBitmap(NULL, ...)`, so the helper runs and the hardware gets the plain cursor.
  Check the abort paths that clear `fDraggingMessage` without calling it (`EventDispatcher.cpp`
  around :729-745, :776); if any exist they already leave a stale bitmap in the software
  path.
- Thread and lock: `SetDragBitmap` is called with the EventDispatcher lock held. The helper
  takes exclusive access like `MoveCursorTo` already does from that thread, so no new order
  inversion is expected. Test it. `ServerWindow.cpp:2318-2323` already drops the desktop
  lock around the call ("possible deadlock").
- Visibility: the old code calls `fAccShowCursor(cursorSet)` unconditionally, so a
  `SetDragBitmap(NULL)` after a key press obscured the cursor would re-show it. Either guard
  with `fCursorVisible` in the helper (check startup, where `fCursorVisible` starts false and
  `SetCursorVisible(true)` follows at `Desktop.cpp:613`), or accept this as a pre-existing
  quirk. Recommend `cursorSet && fCursorVisible`, verified at boot.
- Pre-existing, not a regression: `_AdoptDragBitmap` treats `fCursor` as straight alpha
  (:1000-1030) and then premultiplies the composite, but `CursorManager` cursors are
  already premultiplied (`CursorManager.cpp:454`), so the cursor's anti-aliased edge is
  double-darkened during a drag. The software path does this too. Leave it. Also
  `ServerWindow` ignores the `B_OP_*` drag mode.
- Driver: `rdcn_cursor_convert(..., premul=false)` copies bits as is, which matches the
  composite (premultiplied, `>>8`). No driver change needed. `fAccSetCursorBitmap` copies
  into the driver's static buffer synchronously, so there is no lifetime issue with the
  app_server-owned composite.

Testing:

1. Hardware cursor on, drag a Tracker icon (32px, then 64px, then a large icon-size
   setting): image visible and follows the pointer; cursor shape correct.
2. Drag over a drop target that changes the cursor: image stays.
3. Drag a multi-selection or a large bitmap (> 128 after union): software fallback, then
   at drop the cursor returns to hardware and no stray image remains.
4. Drop, Esc / cancel, drag outside the window, drag between workspaces: no leftover image.
5. Press a key mid-drag (obscure) and end the drag: cursor stays hidden until moved.
6. Fresh boot: cursor visible, no flash or hang. Repeat on a software-cursor driver
   (vesa) to check that nothing regressed.
7. A host test is not possible (app_server code). Visual check on the 780M box, with
   `ffmpeg` frame grabs via the Kiwi capture if wanted.

## 4. Upstream status

From the tree only: no ticket number or comment mentions this. The nearest history is
`82873c6ece` (RemoteHWInterface, same class of bug), `a48ef9e817` / `c247a73bea` (drag
bitmap NULL and empty handling) and `32a55535a4` (bitmap hardware cursor size fix, Gerrit
change 10456, Mar 2026), plus `30cb44085c` (shape fallback). Whether an open Haiku ticket
exists I cannot tell from the tree. Searching Trac for "drag bitmap hardware cursor" would
settle it.

## 5. Results (2026-11-24)

Marks: **U** = the user at the Samsung, **(report)** = from the run report, not in the logs;
unmarked = checked against `patches/logs/` (committed with this doc; the built binary is
not committed).

### 5.1 The patch

`patches/app_server-drag-hwcursor.patch`: `AccelerantHWInterface.cpp` and `.h` only, +87/-8
(counted from the patch file). Base: Renku `origin/main` e9cb87f8c3, which is the box's
hrev60072+1188 (report). Built with jam in a separate worktree (`~/renku/wt-drag`, branch
`drag-hwcursor`, report); binary md5 `b7327a5866c690fc57f371b11f023b0c` (the same md5 is
printed at the top of `run1.log` and `run2.log`).

Design:

- Active only when the accelerant exports `B_SET_CURSOR_BITMAP`; otherwise the old code
  path runs unchanged.
- A `SetDragBitmap` override plus `_UpdateHardwareCursor` push `CursorAndDragBitmap()` (the
  composite of cursor and drag image) to the accelerant instead of the plain cursor.
- If the accelerant refuses the composite, the software cursor takes over and the
  composite is drawn at the hardware-to-software switch.
- At drag end the plain cursor is pushed again.
- The legacy 68-byte `B_SET_CURSOR_SHAPE` path never sees a composite; a `uint16` size
  guard protects the bitmap size passed down.

Compatibility (report; from reading the stock drivers): no stock Haiku accelerant exports
`B_SET_CURSOR_BITMAP`. vesa does only under `FAKE_HARDWARE_CURSOR_SUPPORT 0`;
intel_extreme, ati, s3, 3dfx, via, matrox and skeleton are shape-only; framebuffer, virtio
and radeon_hd have no cursor hooks. All of them keep today's code path.

### 5.2 Test method

No system change. `launch_roster disable x-vnd.Haiku-app_server`, `kill -9` the stock team,
start the test binary by hand with `nohup`. Rollback: kill it, `launch_roster enable`,
`launch_roster start`, or reboot. **Limitation found:** `shutdown -r` hangs while a
hand-started app_server runs (desktop drawn, pointer moves, no input), so a power-cycle is
needed. Always roll back before rebooting.

### 5.3 Runs

| Run | Setting | Result |
|---|---|---|
| Stock app_server, hw cursor on (before the swap, after the power-cycle) | `hw_cursor true` | U: "dragging has no cursor". Worse than the blank drag image of 8e in the plan. The cause was **not investigated**. |
| 1: `radeon_dcn` `hw_cursor` off (the compatibility case: no cursor hooks) | stats line: shapes 0, moves 0, `owner none`, not armed (`run1.log`) | Drag images show, drop and cancel clean, looks normal (U). |
| 2: `hw_cursor true`, `cursor_tint true` | after the drags: shapes 10, moves 4713, writes 23758, refused 0, max 153 us, lost no, frozen no, owner accelerant (`run2.log`) | Small icon drags shown magenta, so in hardware (U). Large multi-icon drags work as expected (U): software fallback, because the accelerant's 128x128 check refuses before the ioctl, so the driver's refused count stays 0. Drop and cancel clean; over folders fine (U). Shapes went from 2 before the drags to 10 after (8 uploads during drags; run2 stats lines). |

Notes:

- Both hand-started app_servers log `app_server: desktop is composited` on these boots
  (`run1.log:14`, `run2.log:16`).
- A burst of Deskbar `unhandled message code` lines follows a hand start: 90 lines in
  `run1.log`, 80 in `run2.log` (the run logs; the report said about 160). Same pattern in
  both runs, so likely the reconnect, not the patch. **Not compared against a stock
  restart.**

### 5.4 Open

- **Not upstreamed;** the user decides.
- The `fCursorVisible` guard on `fAccShowCursor` (section 3, visibility bullet) was **not
  added**: a pre-existing quirk, left as is. Test 5 above (obscure mid-drag) is therefore
  not covered by a code fix.
- A composite whose hotspot is above 255 falls back to software via the driver's limit.
- The P2c.6 `hw_cursor` default needs either this patch in the user's app_server or
  acceptance of the limitation (blank drag images with a hardware cursor). See
  `docs/AMDGPU-P2C-PLAN.md` section 8e.

## 6. Review (2026-11-24)

See `DRAG-IMAGE-HWCURSOR-REVIEW.md`: patch split into 4 commits, findings F1-F5, accepted
items, retest plan.
