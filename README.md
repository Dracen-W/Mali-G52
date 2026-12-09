<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Mali-G52 (`NativeMali` Kernel Service for MT6768 / UniXNU)

English | [简体中文](README.zh-CN.md)

`NativeMali` is the XNU IOKit kernel driver for the **Arm Mali-G52 r1 MC2 (Bifrost v7, `GPU_ID = 0x74021000`)** on the MediaTek MT6768 (Helio G85, Xiaomi Redmi Note 9 `merlinx`). It sits inside [UniXNU-merlinx](https://github.com/Dracen-W/UniXNU-merlinx) and exposes a versioned, DRM-free `IOUserClient` ABI (`NativeMali` ABI v2, 13 methods) consumed by [MaliMetal](https://github.com/Dracen-W/MaliMetal) (Mesa PanVK + `metal2vulkan`).

## Current Status (Hardware-Verified on iOS 16.7.16 / `20H392`)

- **End-to-end iOS UI rendering**: Powers `backboardd`, `SpringBoard`, QuartzCore compositing, and App Switcher on real `merlinx` hardware (`iPhone10,6` / iOS 16.7.16 `20H392`).
- **Power, Clocks & GPU DVFS** (`8ee351c`, `cd9ead0`): Full MT6768 SPM/MTCMOS MFG power-domain bring-up, `MFGPLL` frequency scaling from boot `534 MHz` (`VGPU 800 mV` / `VSRAM 900 mV`) to **`849 MHz` (`VGPU 850 mV` / `VSRAM 950 mV`)** via MT6358 PMIC Wrapper, plus automatic idle clock gating (`CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS = 50`).
- **GPU MMU & Memory** (`594d548`, `4b916c2`, `9918f7e`, `0a30e49`): ARMv8 LPAE 48-bit stage-1 GPU page tables with L3-batched map/unmap, 4096-entry per-client BO table, zero-copy host buffer import (`NativeMaliMethodBoImportHost`, with `kIODirectionOut` fallback for read-only host pages), and EL1 physical D-cache maintenance (`NativeMaliMethodBoSync` via `clean_dcache64` / `flush_dcache64`).
- **Job Manager & Submission** (`65da94a`, `5439091`, `5d3a9c5`, `75e4ccb`, `1f89336`, `f4642c6`): Lock-free incremental job-chain submission across JM slots (JS0 fragment / JS1 vertex+tiler), fence reaping, and 3-tier `waitFenceYielding` (`0–500 us` 10 us spin, `500 us–8 ms` 50 us spin, `>8 ms` `IOSleep(1)`).
- **IRQ-Driven Job Completion & Display Fence Sync** (`5c802ca`, `cd31fe9`, `a8efb46`): Flipped MT6768 `intpol` (`0x0c53a650`) polarity for GIC `JOB` IRQ (`INTID 308` / SPI 276) to enable event-driven wakeups (`[MALI-IRQ] wakeup active intid=308`), and exported global monotonic fence counters (`native_adreno_fences` / `native_adreno_fences_detail`) so `NativeLegacyDisplay` (`gpuWrote()`) waits for Mali-G52 rendering to complete before OVL0 scanout copy — eliminating screen tearing (`sync=600 tmo=0`, `gpu_waits=436/600`).
- **Config Integration** (`cd9ead0`): Unified `CONFIG_XNU_DW_*` Kconfig/defconfig knobs (`configs/example.config`).
- **Active Next Steps (Step 4)**: Tune GPU DVFS touch-boost scaling (currently capping at `586 MHz` under touch boost instead of ramping to `850 MHz`); audit post-GPU `invalidateForCpu` on non-coherent `IOSurface` scanout; evaluate on-demand / purgeable BO paging and multi-client fault-recovery stress testing.

## Key Capabilities & ABI Surface

The driver is split into a **portable, host-testable C++ core** (top-level `NativeMali*.{h,cpp}`) and a **thin XNU IOKit glue layer** (`xnu/`). Userspace never touches GPU MMIO registers or physical memory directly.

| Layer | Files | Responsibility |
| --- | --- | --- |
| Platform & Power | `NativeMaliBoard.*`, `NativeMaliPower.*`, `NativeMaliPwrap.*`, `NativeMaliMt6358.*`, `NativeMaliBringup.*` | MT6768 MMIO windows, SPM/MTCMOS MFG power-on, clock muxes, MFGPLL DVFS (`534 -> 849 MHz`), MT6358 PMIC VGPU/VSRAM rails |
| GPU Core & Faults | `NativeMaliGpu.*`, `NativeMaliGpuCore.*`, `NativeMaliRegs.h`, `NativeMaliFault.*`, `NativeMaliIrq.*` | `GPU_ID` / feature discovery, soft reset, L2/shader/tiler power-up, MMU/job fault decoding, IRQ status/mask handling |
| MMU & Memory | `NativeMaliMmu.*`, `NativeMaliVm.*`, `NativeMaliMemory.*`, `NativeMaliBoTable.*`, `NativeMaliCache.h` | Per-client address space (AS), LPAE L0–L3 page tables (L3-batched), 4096-slot BO table, zero-copy host imports, non-coherent cache ops |
| Job Manager | `NativeMaliJob.*`, `NativeMaliJobSlot.*` | JS0/JS1 head submission, hardware queue management, monotonic fence allocation & completion reaping |
| Service & ABI | `NativeMaliService.*`, `NativeMaliUserClient.*`, `NativeMaliABI.h`, `NativeMaliAbiValidate.*` | Versioned ABI v2 validation & dispatch (13 selectors: `Query` .. `BoSync`) |
| XNU Glue | `xnu/NativeMaliGpuService.cpp`, `xnu/NativeMaliXnuSupport.*`, `xnu/Info.plist` | `IOService` / `IOUserClient` entrypoints, `IOBufferMemoryDescriptor` / `IOMemoryDescriptor`, EL1 `clean_dcache64`/`flush_dcache64`, `waitFenceYielding`, idle clock-gating |

## Host Unit Tests

All core state machines (registers, power/PMIC, MMU, VM, BO table, job slots, faults, IRQ, ABI validation, user client) run on the host without XNU:

```sh
./tests/run.sh
```

See `tests/xnu-stub/README.md` for how the XNU IOKit stubs are structured.

## Documentation

| Document | Contents |
| --- | --- |
| [docs/DEVICE.md](docs/DEVICE.md) | Hardware-verified MT6768 / Mali-G52 r1 MC2 facts, MMIO map, DVFS/PMIC rails, non-coherent bus & DTB notes |
| [docs/ARCHITECTURE_AND_BRINGUP.md](docs/ARCHITECTURE_AND_BRINGUP.md) | Deep technical guide: bring-up sequence, ABI v2, non-coherent cache model, lock-free JM submit, fence polling vs IRQ |
| [docs/INTEGRATION.md](docs/INTEGRATION.md) | Integrating `Mali-G52` into `UniXNU-merlinx` (submodule, ADT node, `board.toml`, `CONFIG_XNU_DW_*`) |
| [docs/KEXT_BUILD.md](docs/KEXT_BUILD.md) | XNU prelink / kext compilation rules and source mapping |
| [docs/MTK_SOURCES.md](docs/MTK_SOURCES.md) | Provenance of MediaTek MT6768 hardware register definitions |
| [docs/UNVERIFIED.md](docs/UNVERIFIED.md) | Remaining unverified edge cases (fault recovery, IRQ wakeups, teardown stress) |
| [docs/OPEN_QUESTIONS.md](docs/OPEN_QUESTIONS.md) | Active open engineering questions & resolved hardware decisions |
| [docs/TODO.md](docs/TODO.md) | Completed milestones (M1–M7) with commit hashes and prioritized roadmap |
| [docs/UPSTREAM.md](docs/UPSTREAM.md) | Upstream Linux panfrost / Mesa reference pins |

## License & Provenance

`GPL-2.0-only`. See [LICENSE](LICENSE), [NOTICE](NOTICE), and [docs/MTK_SOURCES.md](docs/MTK_SOURCES.md) for register/reference provenance.
