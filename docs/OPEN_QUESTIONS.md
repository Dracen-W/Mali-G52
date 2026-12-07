<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Open Questions

## Active Engineering Questions

1. **MT6768 `intpol` (`0x0c53a650`) Polarity Flip for Mali Job IRQ (SPI 276)**
   - **Context**: Mali-G52 IRQ lines are active-low (`IRQ_TYPE_LEVEL_LOW`), while GICv3 expects active-high. Flipping the corresponding bit in MT6768 `intpol` will unblock true IRQ-driven fence wakeups and eliminate polling CPU burn in `waitFenceYielding`.
   - **Decision needed**: Confirm exact bit offset for SPI 276 in `0x0c53a650` and verify whether LK/UEFI leaves the register writable from EL1 NS.
2. **Non-Coherent Post-GPU CPU Invalidation for Shared `IOSurface`s**
   - **Context**: App Switcher transitions exhibit transient horizontal black-line flashes on `merlinx`. Since MT6768 Mali-G52 is non-coherent and `offline-legacy-cpu-present=1` reads `IOSurface` memory on the CPU, we need to verify whether every GPU-written imported BO is invalidated (`flush_dcache64`) after fence completion before CPU readback.
3. **Demand-Paged / Purgeable BOs vs. Full Wired Allocation**
   - **Context**: Wiring full BOs up front amplifies Jetsam `R1:4` storms on 1792 MiB RAM. Decide whether to implement fault-on-demand page backing in `NativeMaliVm` or pair XNU `Excluded`-range RAM expansion (to ~2.5–2.7 GiB) with userspace BO pooling first.

## Resolved Historical Questions (Summary)

- **GPU DVFS & PMIC rails**: Resolved in `8ee351c` — `MFGPLL` scales `534 -> 849 MHz` with MT6358 `VGPU`/`VSRAM` stepping and `50 ms` idle gating (`CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS`).
- **Zero-copy `IOSurface` / host imports**: Resolved in `594d548`, `4b916c2`, `9918f7e` via `NativeMaliMethodBoImportHost` (12) and `NativeMaliMethodBoSync` (13), dropping kernel VA mappings and supporting read-only host pages (`kIODirectionOut`).
- **BO table capacity**: Expanded to 4096 entries per client in `0a30e49`.
- **Config unification**: Unified under `CONFIG_XNU_DW_*` in `cd9ead0`.
- **Linux / Mesa reference pins**: Pinned by content hashes (`tests/data/SHA256SUMS`, `docs/UPSTREAM.md`).
