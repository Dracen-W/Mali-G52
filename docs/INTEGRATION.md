<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Integrating `Mali-G52` into `UniXNU-merlinx`

This document covers the kernel-side integration points in [UniXNU-merlinx](https://github.com/Dracen-W/UniXNU-merlinx) so `NativeMaliGpuService` is compiled as a built-in XNU IOKit driver and matched during boot.

## 1. Submodule Layout

`Mali-G52` is mounted at `drivers/MaliG52` in `UniXNU-merlinx` (`.gitmodules`):

```ini
[submodule "drivers/MaliG52"]
    path = drivers/MaliG52
    url = https://github.com/Dracen-W/Mali-G52.git
```

## 2. Board & Component Registration (`board.toml`)

In `UniXNU-merlinx/board.toml`, include `MaliG52` in the board component list so the build system compiles `NativeMali*.cpp` and `xnu/NativeMaliGpuService.cpp` / `xnu/NativeMaliXnuSupport.cpp` into a static archive linked into the XNU kernelcache, and ensure `com.apple.iokit.IOGPUFamily` / `sheng-gpu-addon=1` are enabled for userspace `MaliMetal`.

## 3. Configuration Knobs (`CONFIG_XNU_DW_*`)

Commit `cd9ead0` unified all build-time switches under `CONFIG_XNU_DW_*` (see `configs/example.config`):

- `CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS` (default `50`): milliseconds of GPU inactivity before `NativeMaliGpuService` gates MFG clocks (un-gated automatically on the next submission).
- Hardware bring-up, DVFS (`534 -> 849 MHz`), MMU, and JM submission are active by default in the `merlinx_defconfig` iOS 16.7.16 (`20H392`) profile.

## 4. ADT Node (`scripts/make-merlinx-adt.py`)

`NativeMaliGpuService` matches on the root-level Mali ADT node emitted by `scripts/make-merlinx-adt.py`. Because Mali's `0x13040000` MMIO window lies outside the low `arm-io` sub-window, the node is placed at root level with absolute physical ranges rather than under `arm-io`.

## 5. Built-In Personality

Because `NativeMali` is linked directly into the XNU kernelcache (not loaded as a separate `.kext` bundle), its matching personality (`IOClass = NativeMaliGpuService`, `IONameMatch = mediatek,mali`) is registered in XNU's built-in config tables; `xnu/Info.plist` is kept as a reference manifest.
