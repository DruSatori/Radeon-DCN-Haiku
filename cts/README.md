# cts/: the Khronos Vulkan CTS (deqp-vk) on RenkuOS

How deqp-vk is built natively on the box and run against RADV over the gpu3d interface.

| Path | What |
|---|---|
| `patches/0001-vk-gl-cts-haiku.patch` | Haiku portability for VK-GL-CTS itself (apply in the CTS tree) |
| `patches/0002-amber-haiku.patch` | amber: Haiku is a POSIX platform (apply in `external/amber/src` after `fetch_sources.py`) |
| `subsets.sh` | the case lists of the first and second pass, sampled from the full list |
| `run_deqp.py` | runs one case list, one deqp-vk process at a time; a crash or a hang (no status within the timeout: the process is killed) is recorded and the run resumes with the next case; a lost device ends the process (`--deqp-terminate-on-device-lost`) so the next case gets a fresh device; an interrupted run resumes from `results.txt` |
| `run_subsets.sh` | `run_deqp.py` over several lists, and the kernel's side of each: the syslog lines the run added and the driver's `gpu3d` report before and after |

## Licence

The patches in `patches/` are changes to Apache-2.0 projects (0001 to the Khronos VK-GL-CTS, 0002 to Google's amber) and are under Apache-2.0, not this repository's MIT licence. They are test-only and are not in any package.

## Version

VK-GL-CTS `vulkan-cts-1.4.7.1` (commit `0d18b347943e5e843529a05c95220e27fe30c538`), the latest 1.4 tag when
it was first run (2026-12-05); external sources at the pins of that tag's `external/fetch_sources.py`.
deqp-vk reports apiVersion 1.4.363 for RADV (Mesa 26.3.1 + `mesa/patches`), RADV PHOENIX on the 780M.

## Build (natively on Haiku, about 1 h at -j4)

Needs cmake (`pkgman install cmake`), gcc, ninja, python3, git and `vulkan_loader` (libvulkan.so.1 with
the ICD json of `mesa/README.md`). Over 4 GB of disk for sources and build.

Note: `pkgman install cmake` also updated libiconv on hrev60072+1986 and asked for a reboot; the transaction
dropped the hand-installed `radeon_dcn` package from `activated-packages` (the node and the driver were gone
after the reboot). Moving the hpkg out of `/boot/system/packages` and back in activated it again; check
`/dev/gpu` after any pkgman transaction.

```
mkdir -p ~/cts && cd ~/cts
git clone --depth 1 -b vulkan-cts-1.4.7.1 https://github.com/KhronosGroup/VK-GL-CTS.git src
cd src && python3 external/fetch_sources.py          # vulkan-validationlayers is not fetched; not needed
git apply <repo>/cts/patches/0001-vk-gl-cts-haiku.patch
(cd external/amber/src && git apply <repo>/cts/patches/0002-amber-haiku.patch)
mkdir ../build && cd ../build
cmake -G Ninja -DDEQP_TARGET=default -DDEQP_USE_HEADLESS=ON -DDEQP_DISABLE_VK_VIDEO_TESTS=ON \
      -DCMAKE_BUILD_TYPE=Release ../src
nohup ninja -j4 deqp-vk > ~/cts/ninja.log 2>&1 &   # not more than -j4
```

* `DEQP_TARGET=default` with `DEQP_USE_HEADLESS=ON` builds the Linux platform (`framework/platform/lnx`) with
  only the headless WSI: no X11, no Wayland. CMake's `UNIX` is true on Haiku, so `DE_OS` is `DE_OS_UNIX`.
  Without `DEQP_USE_HEADLESS` the default target falls back to the generic platform: "Vulkan is not
  supported".
* `DEQP_DISABLE_VK_VIDEO_TESTS=ON`: video_generator and the Vulkan-Video-Samples encoder do not build on Haiku
  (Linux-only `DumpSoLibs`, a mutex type); RADV exposes no video queue here anyway.
* The patches: `deThreadUnix.c` (no `<sys/syscall.h>` / `sched_getaffinity` on Haiku: `sysconf` as on
  FreeBSD), `deutil` links `network` instead of `rt dl` (both are in libroot), `vktMemoryMapPlacedTests.cpp`
  reports NotSupported (Haiku has no `memfd_create`), amber's `platform.h` knows `__HAIKU__`.

## Run

```
cd ~/cts
E=~/cts/build/external/vulkancts/modules/vulkan/deqp-vk
(cd $(dirname $E) && $E --deqp-runmode=txt-caselist)      # 1.1 GB; 3.2 M cases
grep '^TEST: ' $(dirname $E)/dEQP-VK-cases.txt | cut -c7- > all.txt
sh subsets.sh all.txt lists
nohup sh run_subsets.sh $E results/off 60 lists/*.txt > results/off/nohup.log 2>&1 &
cat results/off/progress.txt                              # one line per list
```

Each `results/<run>/<list>/` holds `results.txt` (`<case> <status> <detail>`), `stdout.log`, the `run*.qpa`
logs (images and shader sources off), `syslog.txt` and `gpu3d-before.txt` / `gpu3d-after.txt`.
