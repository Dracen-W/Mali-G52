<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Remaining Unverified Paths (`UNVERIFIED(XNU)`)

Earlier versions of this file marked the entire `xnu/` directory as unverified paper code. As of Step 3c on iOS 16.7.16 (`20H392`) `merlinx` hardware, the core path (`M1`–`M8`, power/DVFS, MMU/L3-batched VM, 4096-entry BO table, zero-copy host import, EL1 cache ops, lock-free JM submit, MT6768 `intpol` `INTID 308` IRQ wakeups, and `native_adreno_fences_detail` display VSync sync) is **hardware-verified under live `backboardd` / `SpringBoard` workloads (0 panics, 0 tearing)**.

The following edge cases remain unverified or only partially exercised on hardware:

1. **GPU Fault & Soft-Reset Recovery (`NativeMaliMethodReset`)**: Fault decoding is host-tested (`tests/test_fault.cpp`), but live recovery of a wedged JS0/JS1 job chain under active multi-client `SpringBoard` + `backboardd` load has not been stress-tested.
2. **GPU DVFS Ramp Under Interactive Load**: Hardware IRQ wakeups (`5c802ca`, `INTID 308`) are verified active (`6418+` IRQs / `6500+` wakeups), but GPU DVFS currently caps around `586 MHz` during touch/animation boosts instead of stepping to `850 MHz` (tracked for Step 4).
3. **Post-GPU `invalidateForCpu` Coverage on Zero-Copy `IOSurface`s**: Pre-submit CPU-to-GPU clean is verified (`594d548`, `4b916c2`), but GPU-to-CPU invalidate coverage across all shared `IOSurface` scanout paths is still under active audit (suspect for horizontal black-line flashes during App Switcher transitions).
4. **Abrupt Client Teardown Under In-Flight Jobs**: `NativeMaliGpuService` waits/drains fences on client close, but killing a client mid-job during a Jetsam `R1:4` storm needs dedicated stress testing to confirm zero leaked AS/BO slots.
5. **Concurrent Multi-Client Lock Contention**: `free()` / `importHost()` / `submit()` contention across 4+ concurrent Metal clients under heavy memory pressure.
