<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Roadmap & TODO

## Completed Milestones (Hardware-Verified on `merlinx` iOS 16.7.16)

- **M1–M4 Bring-Up** (`NativeMaliBringup`): Platform MMIO probe, SPM/MTCMOS MFG power-up, MT6358 PMIC rails, `GPU_ID = 0x74021000` init, and ARMv8 LPAE 48-bit GPU MMU.
- **M5 Memory & Cache** (`594d548`, `4b916c2`, `9918f7e`, `0a30e49`): 4096-entry BO table, L3-batched page-table mapping, zero-copy `NativeMaliMethodBoImportHost` (12) without kernel VA bloat, read-only `kIODirectionOut` fallback, and EL1 physical `clean_dcache64`/`flush_dcache64` via `NativeMaliMethodBoSync` (13).
- **M6 Job Manager & Performance** (`65da94a`, `75e4ccb`, `1f89336`, `5439091`, `5d3a9c5`, `f4642c6`): Correct JS0/JS1 slot routing and fence reaping, lock-free incremental submission, quiet hot-path logging (`9218f9f`), and 3-tier `waitFenceYielding` (8 ms fast-poll window).
- **M7 ABI v2 & DVFS** (`cd9ead0`, `8ee351c`): 13-method `IOUserClient` ABI v2, `CONFIG_XNU_DW_*` config integration, `534 -> 849 MHz` GPU DVFS with VGPU/VSRAM scaling, and 50 ms idle clock gating.
- **M8 Hardware IRQ & Display VSync Fence Sync** (`5c802ca`, `4cfef99`, `8ce3e1b`, `cd31fe9`, `a8efb46`): MT6768 `intpol` (`0x0c53a650`) polarity inversion + GIC `JOB` IRQ (`INTID 308`) event-driven wakeups, plus global monotonic `native_adreno_fences` / `native_adreno_fences_detail` hooks wired to `NativeLegacyDisplay::gpuWrote()` (zero screen tearing verified on `merlinx`: `sync=600 tmo=0`, `gpu_waits=436/600`).

## Active Backlog (Prioritized)

1. **GPU DVFS Touch-Boost & Responsiveness (Step 4)**
   - Investigate why GPU DVFS caps at `586 MHz` (`tr=7`) during active SpringBoard touch/animation instead of ramping to `850 MHz`, causing `gpu_waits` spikes up to `75–203 ms`.
2. **Non-Coherent GPU-to-CPU Cache Invalidation Audit**
   - Audit `NativeMaliMethodBoSync` and fence completion paths to guarantee every GPU-written imported `IOSurface` BO is invalidated before CPU scanout (`offline-legacy-cpu-present=1`) or `StagedScatter::drain`, eliminating transient black cache-line streaks.
3. **Wired Memory Reduction / On-Demand BO Backing**
   - Investigate lazy / purgeable page allocation for large BOs (e.g. `tiler_heap`, scratch buffers) to cut wired RAM pressure under iOS 16 Jetsam.
4. **Live Fault Recovery & Abrupt Client Teardown Stress Testing**
   - Exercise `NativeMaliMethodReset` and mid-job `SIGKILL` (Jetsam `R1:4`) cleanup paths under real multi-client load to ensure zero leaked AS/BO handles.
5. **Phase 2 GPU DVFS (Dynamic Load Scaling)**
   - Extend fixed active `849 MHz` + idle gate into load-aware OPP stepping with thermal throttling once Step 3 stability is locked in.
