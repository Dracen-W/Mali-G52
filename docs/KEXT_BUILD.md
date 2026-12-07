<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Kernel Build Model (Built-In Driver vs. Kext Bundle)

## Built-In XNU Driver (Active Path)

`UniXNU-merlinx` links `NativeMali` as a **built-in C++ IOKit driver** rather than a standalone `.kext` bundle:

- **Sources compiled into XNU**: Core portable files (`NativeMali*.cpp`) plus `xnu/NativeMaliGpuService.cpp` and `xnu/NativeMaliXnuSupport.cpp`.
- **Compilation flags**: Built via `UniXNU`'s `scripts/build-arm-driver.py` using the exact compiler command line recorded in XNU's `.cpo.json` build metadata (`-Werror` enabled).
- **No kext signing / trustcache required for the driver itself**: Only the userspace `MaliMetal` addon binaries (`NativeMaliMetal`, `libvulkan_panfrost.dylib`, `libnative_mali_facade.dylib`, `panvk_smoke`) need CDHashes appended to `KERNEL~1.TRU`.
- **Hardware-verified target**: iOS 16.7.16 (`20H392`, `xnu-8796.141.3`, Darwin `22.6.0`, ARMv8.2 non-PAC 4 KiB pages).

## Standalone Kext Bundle (Not Used)

`xnu/Info.plist` documents the IOKit personality (`NativeMaliGpuService`) for reference, but `merlinx` does not load `NativeMali` as an external `.kext` bundle.

## Host Syntax & Unit Test Verification

Before pushing changes to `UniXNU-merlinx`, run the host test suite (which also validates `NativeMaliRegs.h` against the pinned `panfrost_regs.h` hash):

```sh
./tests/run.sh
```
