<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Architecture & Hardware Bring-Up Deep Dive

This guide documents the end-to-end architecture of `NativeMali` and the concrete hardware lessons learned while bringing up **Mali-G52 r1 MC2 (Bifrost v7)** on **MT6768 / UniXNU (iOS 16.7.16 `20H392`)**. It is written so developers porting other Mali Bifrost / MediaTek platforms can reuse the exact patterns and avoid the same traps.

## 1. Two-Layer Split (Portable Core vs. XNU Glue)

1. **Portable Core (`NativeMali*.{h,cpp}`)**: Pure C++ with no XNU/IOKit headers. All hardware access goes through abstract platform interfaces (`NativeMaliPlatform.h`, `NativeMaliCache.h`). This lets every state machine (power, PMIC, MMU, VM, BO table, job slots, ABI validation) run under `./tests/run.sh` on any host.
2. **XNU Glue (`xnu/NativeMaliGpuService.cpp`, `xnu/NativeMaliXnuSupport.*`)**: Bridges `IOService` / `IOUserClient` to the core, wraps `IOBufferMemoryDescriptor` / `IOMemoryDescriptor`, provides EL1 cache ops (`clean_dcache64` / `flush_dcache64`), and implements `waitFenceYielding` and idle clock gating.

## 2. Bring-Up Sequence (`NativeMaliBringup`, M1–M4)

On `start()`, `NativeMaliGpuService` executes a strict fail-closed bring-up:

1. **M1 — Platform & MMIO Probe**: Map GPU (`0x13040000`), MFGCFG, SPM, TOPCKGEN, INFRACFG_AO, APMIXEDSYS, and PWRAP windows.
2. **M2 — Power, PMIC & Clocks**: Bring up MT6358 `VGPU`/`VSRAM` rails via PWRAP, handshake SPM MTCMOS domains (`MFG0`–`MFG3`), clear bus protect bits, switch MFG clock muxes, and apply `MFGPLL` DVFS (`534 -> 849 MHz`, `8ee351c`).
3. **M3 — GPU Core Init**: Read `GPU_ID` (`0x74021000`), issue soft reset, power on L2 + tiler + shader cores, wait for `*_READY` masks, and verify feature registers (`shader_present`, `l2_present`, `tiler_present`).
4. **M4 — MMU & Address Space Init**: Allocate per-client L0–L3 ARMv8 LPAE page tables, program `ASn_TRANSTAB` / `ASn_MEMATTR` / `ASn_TRANSCFG`, and flush/lock the AS before any job is accepted.

## 3. `NativeMali` ABI v2 (13 Methods)

`NativeMaliABI.h` defines the canonical wire contract shared with `MaliMetal` (userspace):

| Selector | Enum | Purpose |
| --- | --- | --- |
| `1` | `NativeMaliMethodQuery` | ABI version (`2`) and feature flags |
| `2` | `NativeMaliMethodGetDeviceInfo` | `GPU_ID`, core masks, VA range, max BO size (`128 MiB`) |
| `3` | `NativeMaliMethodBoAlloc` | Allocate wired physical pages for a GPU BO (4096-entry table, `0a30e49`) |
| `4` | `NativeMaliMethodBoMap` | Map/unmap BO into client GPU VA space (L3-batched LPAE, `594d548`) |
| `5` | `NativeMaliMethodBoFree` | Unmap & release BO once no in-flight fence references it |
| `6` | `NativeMaliMethodBoCpuMap` | Prepare user-space CPU mapping token for `clientMemoryForType()` |
| `7` | `NativeMaliMethodBoCpuUnmap` | Clean D-cache for device (`cleanForDevice`) and release CPU mapping |
| `8` | `NativeMaliMethodSubmit` | Submit a Bifrost job chain to JS0 (fragment) or JS1 (vertex/tiler) with optional `wait_fence`, returning monotonic `out_fence` |
| `9` | `NativeMaliMethodWaitFence` | Wait for `fence` completion up to `timeout_ns` via `waitFenceYielding` |
| `10` | `NativeMaliMethodGetStatus` | Read completed fence watermarks & fault state |
| `11` | `NativeMaliMethodReset` | Soft-reset GPU after unrecoverable fault |
| `12` | `NativeMaliMethodBoImportHost` | Zero-copy import of userspace host memory (`IOSurface` / `MTLBuffer` no-copy) into GPU VA space (`594d548`, `4b916c2`, `9918f7e`) |
| `13` | `NativeMaliMethodBoSync` | Explicit EL1 physical D-cache sync (`clean` / `invalidate`) for non-coherent BOs (`594d548`) |

## 4. Non-Coherent Bus & EL1 Cache Maintenance

MT6768 has **no `dma-coherent`** path between CPU caches and Mali-G52, and Darwin traps `DC CVAC`/`DC CIVAC` from EL0. All coherency therefore lives in `xnu/NativeMaliXnuSupport.cpp` + `xnu/NativeMaliGpuService.cpp`:

- **Zero-initialization hygiene**: Newly allocated BOs are zeroed through kernel WB mappings and immediately cleaned+invalidated to PoC (`flush_dcache64`) so dirty zero-lines never linger in CPU D-cache and later evict over GPU writes.
- **Zero-copy host import (`4b916c2`, `9918f7e`)**: `NativeMaliMethodBoImportHost` wires the userspace `IOMemoryDescriptor` **without** creating a permanent kernel VA mapping (saving kmem VA space), falls back to `kIODirectionOut` when importing read-only host pages (e.g. `Shared` buffers backed by read-only mappings), and synchronizes pages purely by physical span via `clean_dcache64` / `flush_dcache64`.
- **Submit-time flush**: `MaliMetal` flushes pending BO cache syncs via `NativeMaliMethodBoSync` right before each native queue submission.
- **Known watch-item**: On non-coherent buses, any `IOSurface` written by Mali-G52 and subsequently read by the CPU (for example `offline-legacy-cpu-present=1` GOP scanout or `StagedScatter`) must have its CPU D-cache lines invalidated *after* GPU fence completion; missing post-GPU invalidates manifest as thin horizontal black cache-line streaks.

## 5. Lock-Free Incremental Submission & Fence Waiting

- **Job Slot Routing & Reaping (`65da94a`, `5439091`, `5d3a9c5`)**: Fragment chains target JS0; vertex/tiler/compute chains target JS1. Lock-free incremental submission avoids holding the coarse service lock across back-to-back submissions while preserving strict per-slot ordering.
- **3-Tier `waitFenceYielding` (`1f89336`, `75e4ccb`, `f4642c6`)**:
  - `0 – 500 us`: `10 us` poll (catches small vertex/tiler/blit passes immediately without scheduler jitter).
  - `500 us – 8 ms`: `50 us` poll (covers full `SpringBoard` / `backboardd` fragment passes within a 16.6 ms 60 Hz frame budget without incurring XNU `IOSleep(1)` tick overshoot).
  - `> 8 ms`: `IOSleep(1)` so genuinely heavy jobs yield cleanly to other threads.
- **Why IRQ-driven completion is next**: Polling burns CPU cycles on the waiting thread (especially noticeable before AMP 2-cluster scheduling is enabled). Flipping MT6768 `intpol` (`0x0c53a650`) for SPI 276 will let `waitFenceYielding` sleep on an interrupt-signaled condition variable instead of spinning.

## 6. Wired BO Memory Footprint on 1792 MiB Devices

Unlike Linux `panfrost` (`PAN_KMOD_BO_FLAG_ALLOC_ON_FAULT`), `NativeMali` currently wires the full physical backing of every allocated BO up front. On `merlinx` (where XNU currently owns `0x70000000` = 1792 MiB), this interacts heavily with iOS 16 Jetsam (`R1:4`) during App Switcher snapshots. Pairing `MaliMetal` patch `0024` (capping `tiler_heap` from 128 MiB to 16 MiB) with future demand-paged/purgeable BO support in `NativeMali` is the long-term fix.
