![A desktop stretched across two monitors](docs/images/header.jpg)

# Radeon 780M driver for Haiku

This driver lets Haiku properly use the graphics chip built into some AMD Ryzen processors. Choose your monitor's real resolutions instead of being stuck with the one your computer started in.

## Is it for my computer?

It is for AMD Radeon 780M graphics, found in many Ryzen 7000 and 8000 series laptops and mini PCs, such as those with a Ryzen 9 8945HS. Other graphics chips are left alone.

To check, open Terminal and type:

```
listdev | grep -i -A2 1002
```

If you see `1900` or `15bf` next to the word `device`, the driver is for you. It has been tested on only one computer so far, so reports are welcome.

Three close relatives, `15c8`, `1901` and `164f`, are ready to try. The driver checks whether the chip matches the 780M, and leaves the screen to Haiku if it doesn't. Nobody has tried them yet.

### Have a different AMD card?

It won't work with this driver yet, but you can help. A small tool reads your card and writes a report of what the driver would need to support it. Follow the [steps for testers](tools/ipdisc/BUILD.txt), then [open an issue](https://github.com/DruSatori/Radeon-DCN-Haiku/issues) and attach `report.txt`. The report has no personal details, and the tool installs nothing.

## Get started

1. Make sure you are running 64-bit Haiku R1/beta6 or later.
2. Open the [Releases page](https://github.com/DruSatori/Radeon-DCN-Haiku/releases) and download both `.hpkg` files from the newest release: the driver and the firmware.
3. Move both files into `/boot/system/packages/`, replacing any older version of this driver.
4. Restart with your monitor connected.
5. Open Screen preferences and pick a resolution.

### If the screen stays black

Hold Shift while the computer starts and choose "Use fail-safe video mode". To uninstall, remove both packages from `/boot/system/packages/` and restart.

## What works

In the current download (version 0.4.1-1):

* Your desktop at the resolutions your monitor offers, up to about 1920x1080 at 60 Hz. 1440p and 4K are not fully supported yet.
* Changing resolution in Screen preferences.
* A mouse pointer drawn by the graphics chip, if you [turn it on](LLM-Documented-History.md#hardware-cursor-optional). With it on, you won't see a picture of files as you drag them.

These are new and off until you turn them on:

* Letting the monitor sleep: `dpms true`
* Plugging and unplugging monitors while Haiku runs: `hotplug true`
* One desktop across two monitors: `wide_desktop true`, then pick the double-width resolution in Screen preferences.

To turn one on, add its line to the text file `/boot/home/config/settings/kernel/drivers/radeon_dcn` (create it if it isn't there) and restart. Early 3D graphics is included too, but it is for developers for now.

## A short history

* November 20, 2026: work began, building on AMD's own open-source Linux display code.
* November 23: first preview for testers.
* November 28: version 0.3.0-3, the first to install on a standard Haiku R1/beta6.
* December: early 3D graphics, then on December 29 version 0.4.0, with monitor sleep, plugging and two monitors.
* January 2027: version 0.4.1, which fixes bugs in the early 3D support.

## What is left to do

* Show a desktop even when no monitor is connected at startup.
* Make 3D graphics ready for everyday use.
* Support higher resolutions.
* Play sound over HDMI.
* Try the driver on more computers.

## Help and more

Found a problem? [Open an issue on GitHub](https://github.com/DruSatori/Radeon-DCN-Haiku/issues) with your computer, monitor and what you saw. Please attach the file made by this command:

```
grep radeon_dcn /var/log/syslog > radeon_dcn-log.txt
```

To build the driver yourself, see [DEVELOPER.md](DEVELOPER.md). For technical background, see [LLM-Documented-History.md](LLM-Documented-History.md).

## Licence

The driver is free software under the [MIT licence](LICENSE). AMD's firmware is a separate package under AMD's own licence; see [LLM-Documented-History.md](LLM-Documented-History.md#licence).
