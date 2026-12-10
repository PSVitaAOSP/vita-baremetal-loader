# vita-baremetal-loader (PSVitaAOSP)

Fork of xerpi's [vita-baremetal-loader](https://github.com/xerpi/vita-baremetal-loader) with Android handoff support (`android.c` / `handoff.h`) and a VPK wrapper (`vpk/`, title ID `BMLD00001`).

Both firmware 3.60 (`baremetal-loader.skprx`) and 3.63+ (`baremetal-loader_363.skprx`) kernel modules are packaged into the VPK; the launcher selects the matching module at runtime.

In Android mode (`-DBAREMETAL_ANDROID_DIR=ux0:data/android`), the loader resolves the extents of `emmc.img` (or `emmc.parts`, raw or Android sparse images) and `sdcard` on the card holding `ux0:` (Sony Memory Card or SD2Vita), reads Sony's wireless/media firmware blobs and optional `cmdline.txt`, and hands them to the bare-metal payload (`vita-android-bootloader.bin`) before resuming into bare metal.

## Building

Requires [VitaSDK](https://vitasdk.org/) (`arm-vita-eabi-gcc`, `vita-elf-create`, `vita-make-fself`, `cmake`).

```bash
# 1. Build the 3.60 and 3.63+ kernel loader modules
make all

# 2. Build the BMLD00001 VPK with the Android bootloader payload
cmake -S vpk -B build \
  -DBAREMETAL_PAYLOAD=/path/to/vita-android-bootloader.bin \
  -DBAREMETAL_ANDROID_DIR=ux0:data/android
cmake --build build
```

This produces `build/bmboot.vpk`. Install it via VitaShell on a HENkaku/Enso Vita and launch **Bare-metal Boot** from LiveArea.
