# radeon_dcn for Haiku

`radeon_dcn` is a 2D display driver for Haiku for the AMD Radeon 780M integrated GPU (Phoenix, display engine DCN 3.1.4). The display code is ported from the Linux `amdgpu` display stack (DC and DMUB). It is installed as a package onto a running Haiku system; the firmware it needs is a second package, `radeon_dcn_firmware`.

## Status

As of November 28, 2026 the 2D work is complete and a release for x86_64 is available on the [Releases page](https://github.com/DruSatori/Radeon-DCN-Haiku/releases). The current package is `radeon_dcn` 0.3.0-3 (features as 0.3.0-1: 2D desktop, any mode in the monitor's EDID list up to a 165 MHz pixel clock, optional hardware cursor, firmware package `radeon_dcn_firmware-20261019-1`). The source also contains experimental 3D support, off by default (driver setting `gfx_bringup`) and not in any release, see [3D-PROJECT.md](3D-PROJECT.md).

This project is kept out of the Haiku source tree and is installed as a package. The reason is not that the code is under the GPL: the code taken from Linux `amdgpu` is MIT (and a few files HPND) licensed, and the driver's own code is MIT. The reasons are the size of the port (a vendored subset of about 640 files from the Linux tree, plus a Linux API shim) which is too large to merge into Haiku in pieces, and that the AMD firmware is not open source (see Licence). Whether to propose it for Haiku is a separate decision for later, once the driver is stable.

## Supported hardware

Only AMD GPUs with the PCI ID `1002:1900` or `1002:15bf` (Radeon 780M, Phoenix / Hawk Point APUs). Anything else is ignored by the driver and keeps using Haiku's stock driver. To check yours, run in Terminal:

```
listdev | grep -i -B2 -A2 1002
```

and look for a display controller with vendor `1002` and device `1900` or `15bf`, for example:

```
device Display controller (VGA compatible controller, VGA controller) [3|0|0]
  vendor 1002: Advanced Micro Devices, Inc. [AMD/ATI]
  device 1900: Phoenix3
```

It has been tested on one machine: Ryzen 9 8945HS (PCI `1002:1900`, revision c4) with a Samsung C27F591 monitor over HDMI. Other machines with these IDs should work but have not been tested, so please say which machine you used when you report results.

## Requirements

* Haiku R1/beta6 (`r1~beta6_hrev59866`) or later, x86_64.
* The packages `radeon_dcn` and `radeon_dcn_firmware` (the driver package requires the firmware package).
* A monitor connected before you boot (hotplug is not supported yet).

## Download

Go to the [Releases page](https://github.com/DruSatori/Radeon-DCN-Haiku/releases) and download, from the newest release:

* `radeon_dcn-0.3.0-3-x86_64.hpkg`
* `radeon_dcn_firmware-20261019-1-any.hpkg`

The release notes list an md5 for each file; compare it with `md5sum` after downloading.

## Install

1. Move both `.hpkg` files into `/boot/system/packages/` (replace an older `radeon_dcn` package if you have one). Both are needed: the firmware package carries the AMD firmware files, `/boot/system/data/firmware/amdgpu/`.
2. Before you reboot, check that `/boot/system/packages/administrative/activated-packages` lists both packages.
3. Reboot. The driver takes over the display at the first start of the desktop.

To check that it loaded, open the syslog (`/var/log/syslog`) and look for lines containing `radeon_dcn`:

```
grep radeon_dcn /var/log/syslog | tail -40
```

You should see the bring-up complete and the accelerant `radeon_dcn.accelerant` in use.

Change the screen resolution with Screen preferences or the `screenmode` command. The list contains the modes the monitor reports in its EDID (up to a 165 MHz pixel clock). A mode change causes one short blink. Saved modes are restored at boot.

## Hardware cursor (optional)

The mouse pointer can be drawn by the display hardware. It is off by default. Create or edit the file `/boot/home/config/settings/kernel/drivers/radeon_dcn` and add this line:

```
hw_cursor true
```

then reboot. To go back, remove the line (or set it to `hw_cursor false`) and reboot.

Why it is off: with a hardware cursor, stock Haiku `app_server` draws no drag image while you drag a file or a Tracker item. A patch for `app_server` exists in this repository (`patches/app_server-drag-hwcursor.patch`, background in `docs/DRAG-IMAGE-HWCURSOR.md`) but it is not in Haiku yet. The default will change once it is.

Optional: `cursor_tint true` tints the hardware cursor magenta so you can tell it from the software cursor.

## If the screen is wrong or black

* At boot, hold Shift for the boot menu and enable "Use fail-safe video mode". The standard framebuffer driver takes over and `radeon_dcn` is not started.
* To disable the driver without removing it: put `disabled true` in `/boot/home/config/settings/kernel/drivers/radeon_dcn` and reboot.
* To uninstall: remove both packages (`radeon_dcn` and `radeon_dcn_firmware`) from `/boot/system/packages/` and reboot.
* To turn off only the hardware cursor: remove `hw_cursor true` and reboot.

## What works and what does not

Works (tested on the one machine above):

* The desktop on the integrated GPU in any mode from the monitor's EDID list, up to a 165 MHz pixel clock, 32-bit colour.
* Mode switching through Screen preferences and `screenmode`; saved modes restored at boot.
* Optional hardware cursor (ARGB shapes up to 128x128; larger cursors fall back to software by themselves), surviving mode changes and an `app_server` restart.
* A fail-safe path: if the driver cannot bring the display up, Haiku falls back to the framebuffer driver by itself.

Known limitations (from the 0.3.0-1 release notes; 0.3.0-3 has the same features):

* No 3D acceleration, no page flipping.
* No DPMS (the monitor does not go to sleep), no hotplug (connect the monitor before booting), no multi-monitor, no HDMI audio, no 16-bit or 8-bit colour modes. This describes the released package: the source also has DPMS, hotplug and an extended desktop over two monitors behind driver settings, all off by default ([DEVELOPER.md](DEVELOPER.md)). The extended desktop (`wide_desktop true`) works with the stock `app_server` as one wide screen: both monitors run the same mode and the first monitor is the left half.
* Under load, a rare hardware-cursor move can take longer than 2 ms (a single late pointer frame). The cause is not confirmed.
* Video playing under the hardware cursor has not been tested.
* With the hardware cursor, drag images do not appear unless `app_server` is patched (see above).

## Reporting problems

Please open an issue on GitHub and attach the `radeon_dcn` lines of the syslog:

```
grep radeon_dcn /var/log/syslog > radeon_dcn-log.txt
```

Include: the output of `listdev` for the GPU (PCI IDs), the monitor and how it is connected, the Haiku revision (`uname -a`), the package version, and what you saw (black screen, wrong colours, blink, hang). If the machine went to the kernel debugger, a photo of the screen helps.

## Licence

The driver code written for this project is MIT licensed (see `LICENSE`, Copyright 2026 Druware). The display code vendored from Linux `amdgpu` keeps its upstream notices: it is MIT, plus two header files from Linux's DRM display helpers under the HPND licence (Keith Packard). A few fixed-point helpers in the shim come from an MIT licensed Linux header (Red Hat). The notices travel with the binary package in `data/licenses/radeon_dcn/THIRD-PARTY-NOTICES` and `data/licenses/HPND`. Two files of the Linux display code that carry no licence grant or a proprietary AMD licence are deliberately not used (see `upstream/EXCLUDED.txt`).

The firmware is AMD's, taken unmodified from `linux-firmware`, and is covered by AMD's `LICENSE.amdgpu` (redistribution in binary form only). It is not MIT and is shipped only in the separate `radeon_dcn_firmware` package.

## More

* [DEVELOPER.md](DEVELOPER.md): building the driver, architecture, packaging, and how to add another DCN chipset.
* [3D-PROJECT.md](3D-PROJECT.md): the 3D work, its status and the original plan.
* Plans of the earlier development phases are retired from the tree; they are available at the tag `v0.3.0-1`.
