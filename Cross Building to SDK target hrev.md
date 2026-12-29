# Cross building against a pinned Haiku hrev

How to freeze a copy of the Haiku SDK (headers, `_KERNEL_`, `libroot.so`) from the test box, keep building against it, and still update the box to a newer Haiku. Everything here was checked against the repo scripts, the box `haiku780` (read-only ssh) and the official docs; items that could not be checked are marked **Unverified**.

## 1. Why pin the SDK

The driver is cross-built on a PC against files copied from the box (`tools/sync_haiku_sysroot.sh`): `headers/`, `lib/_KERNEL_`, `lib/libroot.so`, `etc/makefile-engine`. `check_build.sh` tests every undefined symbol of the add-on against that `_KERNEL_` and every symbol of the accelerant against that `libroot.so`. If the sysroot is always "whatever the box has now", updating the box silently changes the build inputs, and a driver that passes the offline gates may have been built against a different kernel ABI than the one you debug. A per-hrev sysroot makes the build reproducible and lets the box move freely. The box can always be asked again for a new snapshot after an update, giving a second sysroot next to the first.

## 2. Taking a snapshot

The snapshot is `sysroot/<hrevNAME>/`. `sysroot/` is gitignored, so snapshots are local files (61 MB for the first one). Name the directory after the hrev the box reports in `uname -a` with `+` replaced by `_`, for example `hrev59866_79` for `R1~beta6 hrev59866+79`. This matches the hpkg file names, which carry `r1~beta6_hrev59866_79`.

```
D=sysroot/hrev59866_79
sh tools/sync_haiku_sysroot.sh haiku780 $D
mkdir -p $D/packages
scp -q 'haiku780:/boot/system/packages/haiku*-r1~beta6_hrev59866_79-1-x86_64.hpkg' $D/packages/
ssh haiku780 'ls /boot/system/packages; echo; cd /boot/system/packages && sha256sum haiku*-r1~beta6_hrev59866_79-1-x86_64.hpkg' > $D/PACKAGES.txt
(cd $D/packages && shasum -a 256 *.hpkg)
```

Compare the `shasum` output (Mac; use `sha256sum` on Linux) with the hash lines at the end of `$D/PACKAGES.txt`. They must be identical, otherwise the copy is corrupt. Nothing is written on the box: `sync_haiku_sysroot.sh` is scp and `ssh uname -a` only.

What each piece is for:

| Path in the snapshot | Used by | Purpose |
|---|---|---|
| `headers/{config,os,posix,private}` | the compile (`-Dhaiku_sysroot`) | Haiku public and private headers, including `os/drivers` and `private/kernel` used by the driver |
| `lib/_KERNEL_` | `tools/link_addon.py`, `check_build.sh` | the kernel's export list; add-on undefined symbols must all be in it |
| `lib/haiku_version_glue.o` | the kernel add-on link | glue object that Haiku's own `makefile-engine` links into add-ons |
| `lib/libroot.so` | the accelerant link and the accelerant check in `check_build.sh` | user-space libc/runtime of that hrev |
| `etc/makefile-engine` | the box-side parity build (`driver/p1b`) | reference only |
| `VERSION` | you | the `uname -a` line of the box at sync time (`Haiku shredder R1~beta6 hrev59866+79 Aug 25 2026 03:02: ...`) |
| `packages/*.hpkg` | rebuilding or extending the snapshot later | the four system packages of that hrev: `haiku`, `haiku_devel`, `haiku_loader`, `haiku_datatranslators` |
| `PACKAGES.txt` | you | `ls /boot/system/packages` at the time (172 entries) plus the sha256 of the four hpkgs: a record of what the box had installed |

Not included: libbe, libtracker, libnetwork and the rest of the user-space libraries and their headers beyond the four directories above. The driver does not link them (the add-on uses only `_KERNEL_`, the accelerant only `libroot.so`). The libraries live in the saved `haiku` package and the development headers/stubs in `haiku_devel` (the `/boot/system/develop` tree that `sync_haiku_sysroot.sh` copies is the content of `haiku_devel`; the saved hpkg is therefore the same data in package form plus the runtime). Third-party libraries from other packages (for example a `libfoo_devel` package) are not in the snapshot at all; the sysroot only has what the four hpkgs and `/boot/system/develop` provide.

### Getting more files out of a saved hpkg

The saved hpkgs are the stable source of truth for the hrev, because the box will not have those files after an update. To read or extract an hpkg you need the `package` tool: it exists on the box (`package` supports `list`, `info`, `dump`, `extract`, `create`, `add`, `checksum`; checked with `package help` on haiku780). There is no Linux or macOS package for it in this project. Haiku's source tree builds a host version of `package` as a build tool (`src/tools/package/Jamfile` defines `BuildPlatformMain <build>package`), so on Linux you can get one by building Haiku's tools from the Haiku source tree. **Unverified**: the exact jam target and configure options for building only that tool on a Linux/Mac host; I did not try it. The practical route that is verified in this repo is the same one `make_hpkg.sh` uses: do the work with `package` on a Haiku machine over ssh and copy the result back, for example:

```
scp saved.hpkg haiku780:/tmp/ && ssh haiku780 'mkdir -p /tmp/x && package extract -C /tmp/x /tmp/saved.hpkg <entries>'
```

`package extract [-C <dir>] <package> [<entries>...]` is the usage printed on the box: `-C` changes to `<dir>` before extracting, and listed entries are extracted recursively (omit them to extract everything). Note this writes on the box, which is the opposite of the read-only rule for snapshotting, so keep it to scratch directories under `/tmp`.

## 3. Building against a snapshot

Pass an absolute path for `-Dhaiku_sysroot`. `tools/link_addon.py` rewrites the `DT_NEEDED` string `.../_KERNEL_` to the box path `/boot/system/develop/lib/_KERNEL_` in place inside `.dynstr`, which only works when the sysroot path is not shorter than the box path (it refuses otherwise), so a short relative path can fail. `/boot/system/develop/lib/_KERNEL_` is 33 characters; any normal absolute repo path is longer.

One build directory per hrev, so that meson does not mix configurations. The sysroot option is baked into a build directory at setup time. `.gitignore` covers `build*/`.

```
. ~/xtools/env.sh
SYS=$PWD/sysroot/hrev59866_79
meson setup build-hrev59866_79 --cross-file tools/haiku-x86_64.ini -Dhaiku_sysroot=$SYS -Dlinux_regs=$HOME/rdcn-regs
ninja -C build-hrev59866_79
REGS=$HOME/rdcn-regs tools/check_build.sh build-hrev59866_79 $SYS
```

(`REGS` and the toolchain environment come from DEVELOPER.md section 2 and 3; the third argument `REF_P1B` of `check_build.sh` is an optional box-built `radeon_dcn_p1b` for the parity check, which is box-hrev-specific too: rebuild it on the box when you move to a new hrev.)

To move to a new hrev later:

```
SYS2=$PWD/sysroot/hrev60504
meson setup build-hrev60504 --cross-file tools/haiku-x86_64.ini -Dhaiku_sysroot=$SYS2 -Dlinux_regs=$HOME/rdcn-regs
ninja -C build-hrev60504
REGS=$HOME/rdcn-regs tools/check_build.sh build-hrev60504 $SYS2
```

To change a sysroot in an existing build directory instead, use `meson configure build-hrev59866_79 -Dhaiku_sysroot=...`, but separate directories are safer and let you diff the two outputs. Do not edit a snapshot after taking it.

Packaging: `REGS=$HOME/rdcn-regs tools/make_hpkg.sh BUILDDIR FWDIR [HOST]` runs the licence gate first and needs a running Haiku box with `package` (it ssh-es, builds both hpkgs there and copies them back). The packaging step does not depend on the sysroot, but the resulting package is only meaningful on a box whose kernel matches the `_KERNEL_` you linked. The driver package declares `haiku >= r1~beta6_hrev59866` in `packaging/radeon_dcn.PackageInfo`, so it installs on the current box. When you move the SDK target to a newer hrev, raise that requirement to match the snapshot you built against, because the add-on is only known good against that `_KERNEL_`.

## 4. Updating the box afterwards

Facts from the box (checked with read-only commands): `pkgman` and `package` exist; `/boot/system/settings/package-repositories` lists two repos, `Haiku` at `https://eu.hpkg.haiku-os.org/haiku/r1beta6/x86_64/current` and `HaikuPorts` at `https://eu.hpkg.haiku-os.org/haikuports/r1beta6/x86_64/current`; `/boot/system/packages/administrative` holds `state_2026-11-28_07:12:55`, `state_2026-11-28_12:12:55`, `state_2026-11-28_12:23:50` besides `activated-packages` and `writable-files`. gcc 13.3 and binutils are installed there.

Official repository URLs (checked with `curl -L` on 2026-11-28; the `eu.hpkg.haiku-os.org` URLs answer with a redirect to a CDN, `repo.info` returned 200):

* Nightly (master) Haiku repo: `https://eu.hpkg.haiku-os.org/haiku/master/x86_64/current` (summary at the time: "for Haiku r1~beta6_hrev60504").
* The box's current repo `https://eu.hpkg.haiku-os.org/haiku/r1beta6/x86_64/current` is the beta6 branch and moved to `r1~beta6_hrev59866_101`, a newer build of the same branch (not nightly).
* HaikuPorts: `https://eu.hpkg.haiku-os.org/haikuports/master/x86_64/current`. The `r1beta6` HaikuPorts URL the box uses redirects to the same master repo (its `repo.info` contains `baseurl .../haikuports/master/x86_64/current`).
* Pinned old builds exist under `https://eu.hpkg.haiku-os.org/haiku/r1beta6/x86_64/r1~beta6_hrev59866_79` (checked: `repo.info` returns 200). The directory listing for master/x86_64 and r1beta6/x86_64 shows one directory per hrev.

The Haiku user guide ("Updating the system") gives the nightly switch; the repository setup is the official one, the commands are as written there:

```
pkgman add https://eu.hpkg.haiku-os.org/haiku/master/$(getarch)/current
pkgman full-sync
shutdown -r
```

The guide notes that the URL must not be put in single quotes (so `$(getarch)` expands). **Unverified**: how `pkgman add` behaves when a repo named `Haiku` is already configured (the box has one). The guide does not say; if it complains, `pkgman drop-repo Haiku` first (`drop-repo <repo-name>` is in `pkgman`'s usage text on the box). Both are changes to the box, so run them yourself deliberately; I ran none of them. Back up anything that matters before a `full-sync` that crosses branches, because `full-sync` "synchronizes the installed packages with the repositories (even by downgrading)" (pkgman's own help text on the box).

Rollback: packagefs creates a `state_<date>_<time>` directory under `/boot/system/packages/administrative` for every package change; the box has three. To go back, reboot, hold Space for the boot loader, and choose the boot volume/state menu ("Select boot volume/state": "Choose which Haiku installation/state to start", from the user guide's boot loader page). The same page has "Select safe mode options" with "Safe mode" and "Disable user add-ons". The user-guide wording is those names; I did not find a menu entry literally called "disable system state", so do not rely on that name. Also, `pkgman` has no rollback subcommand (the usage list shows full-sync, info, install, search, uninstall, update and the repo commands). Permanent pinning to an older build is also documented (`pkgman add https://eu.hpkg.haiku-os.org/haiku/master/$(getarch)/r1~beta3_hrevNNNNN` then `pkgman full-sync`; the guide's example uses a master hrev, the beta6 branch equivalent is the pinned URL above).

After the update: `ssh haiku780 uname -a` to read the new hrev, run section 2 again with the new name (`hrev60504` or whatever the box reports), build in a new build directory (section 3) and keep the old snapshot as is. Mind that `sync_haiku_sysroot.sh` takes `/boot/system/develop` from the box, so it needs `haiku_devel` installed on the box, as it is now.

## 5. HaikuPorter

HaikuPorter is the tool that builds HaikuPorts recipes into hpkgs. Its README describes it as a tool that fetches the original source, applies Haiku patches, builds and packages ("a slim version of Gentoo Portage"). Normal use is native on a Haiku machine:

* Config: copy `haikuports-sample.conf` to `~/config/settings/haikuports.conf` (default of the `--config` option); required keys are `TREE_PATH` (the HaikuPorts checkout, sample: `/boot/home/haikuports`) and `PACKAGER`.
* Build: `haikuporter mesa -j4`, or `haikuporter mesa --all-dependencies -j4`; the Haiku wiki's suggested shell alias is `alias hp="haikuporter -S -j8 --no-source-packages --get-dependencies"`.
* Verified option names from `HaikuPorter/Options.py` on master: `--get-dependencies` ("install all needed dependencies, then build the port"), `--missing-dependencies`, `--update-dependencies`, `--all-dependencies`, `--nopackage`, `--nochroot` (`-C`, "meant for debugging"), `--no-system-packages`, `--no-package-obsoletion`, `--config`, `--cross-devel-package`, `--cross-tools`, `--command-package`.
* Chroot: the help text has `-E, --enter-chroot` ("just enter the chroot()-environment, do not build") and `-C` to disable it, so builds run in a chroot by default. The README does not say this. The ShellScriptlets show the build environment mounts packagefs into the chroot.

On the box right now: `which haikuporter` finds nothing, no package matching `porter` or `haikuports` is installed (checked with `ls /boot/system/packages | grep -i`), and `~/config/settings` has no `haikuports.conf`. HaikuPorter would have to be installed and set up there if you want it.

### Relation to the cross build

HaikuPorter's cross-related options are for building Haiku itself and its bootstrap, not a general mode: `--cross-devel-package` ("Sets the path to the cross-development sysroot package. When cross-building, it defaults to the matching package in `/boot/system/develop/cross`"), `--cross-tools` ("path to the cross-tools directory created by the Haiku configure script") and `--do-bootstrap`. The ShellScriptlets symlink `haiku_cross_devel_sysroot_<arch>.hpkg` from `/boot/system/develop/cross` into a chroot. That `haiku_cross_devel_sysroot` is a package produced by Haiku's own build, and it is not the same thing as this project's `sysroot/hrevXXXX` directory. The box has no `/boot/system/develop/cross` (checked). So there is no documented option to point HaikuPorter at an arbitrary sysroot directory; **do not expect `--cross-devel-package` to take `sysroot/hrev...`**.

How it fits in practice:

1. Build a port that you need as a dependency (for example a user-space library for the accelerant, if ever needed) natively on a Haiku machine that is at the same hrev as the snapshot. A VM or the box, before you update it. That machine builds against its own installed `haiku` and `haiku_devel` packages, which are exactly the ones saved in `packages/`. **Unverified**: that HaikuPorter can be forced to use older `haiku` packages from a local directory. The options `--no-system-packages` and `--system-packages-directory` exist, but I did not test them or find documentation of how they pick packages; the simplest verified way is to run it on a box that actually has that hrev installed.
2. HaikuPorter writes its hpkgs into the output of its packages path (config keys `OUTPUT_DIRECTORY`, `PACKAGES_PATH` exist in `Configuration.py`; their defaults I did not verify). Copy the resulting `*_devel*.hpkg` back to the PC.
3. To use it in the cross build, extract headers and `.so`/`.a` stubs from the hpkg with `package extract` (on a Haiku machine, see section 2), place them in a separate directory, for example `sysroot/hrev59866_79-extra/`, and add `-I`/`-L` flags for it. This repo's `meson.build` has no hook for an extra include or library directory; adding one would be a code change, not currently possible with the existing options (`haiku_sysroot` and `linux_regs`). The kernel add-on does not need any ports; at the moment only the accelerant links user-space code, and only `libroot.so`.

### The driver's own hpkg versus HaikuPorter

`tools/make_hpkg.sh` builds `radeon_dcn` and `radeon_dcn_firmware` hpkgs directly with `package create` from `packaging/*.PackageInfo` and a staging directory; it does not use HaikuPorter or a `.recipe`. A HaikuPorter recipe would be a different route (recipe in the haikuports tree that downloads source and builds natively on Haiku). That would conflict with this project's cross-build design (the box is not used to build), so it is not set up here. If you ever want the driver in HaikuPorts or HaikuDepot, a recipe would have to either build from source on Haiku (needs the full meson toolchain and the cross-only steps rewritten) or package a pre-built binary; **Unverified**: whether HaikuPorts accepts binary-only recipes or what its policy says, I did not look. The firmware package has licence implications too (`LICENSE.amdgpu`).

## 6. Quick checklist

1. `ssh haiku780 uname -a` and note the hrev.
2. Section 2 commands with the matching `D=sysroot/hrev...`, verify the hashes.
3. Update the box (section 4), reboot, read the new hrev.
4. Section 2 again for the new hrev; section 3 with a fresh build directory.
5. Keep old snapshots until a driver build against the new hrev has passed `check_build.sh` and run on the box.
