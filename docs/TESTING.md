<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Testing & Hardware Verification Guide

## 1. Host Unit Test Suite

All core `NativeMali` state machines compile and run on the host without XNU using `tests/FakeMaliPlatform.h`, `tests/FakeMaliMemory.h`, and `tests/XnuMemoryFixture.h`:

```sh
./tests/run.sh
```

`tests/run.sh` performs two checks on every run:
1. **Register provenance check**: Regenerates `NativeMaliRegs.h` via `tools/generate-regs.sh` from the SHA-256-pinned `third_party/linux-panfrost/panfrost_regs.h` and `cmp`s it against the committed header.
2. **Unit tests**: Runs 17 targeted suites (`test_regs`, `test_board` against `tests/data/mt6768.dtb`, `test_pmic`, `test_power`, `test_bringup`, `test_gpu`, `test_gpu_core`, `test_mmu`, `test_vm`, `test_memory`, `test_bo_table`, `test_handle_index`, `test_job`, `test_job_slot`, `test_irq`, `test_fault`, `test_abi`, `test_service`, `test_user_client`).

## 2. On-Device Hardware Verification (`merlinx`, iOS 16.7.16 / `20H392`)

Verified bring-up milestones from live serial logs on Xiaomi Redmi Note 9 (`merlinx`):

- **Power & DVFS (`8ee351c`)**:
  - `MALI PMIC 0800`, `MALI SPM 0601042c/0601042c`, `MALI PROT 00000098/000f1098`, `MALI CLK 01010201/00000000`
  - `[GPUFREQ] Mali before: 534 MHz (CON0=0x000001e1 CON1=0x021493b1 PWR=0x80000001) VGPU=48 (800 mV) VSRAM=64 (900 mV)`
  - `[GPUFREQ] Mali after:  849 MHz (CON1=0x8220b13b) VGPU=56 (850 mV) VSRAM=72 (950 mV)`
- **GPU Identification & Service Up**:
  - `MALI ID 74021000`, `MALI SVC UP`, `MALI CLIENT`, `MALI Q ABI 2`, `MALI M1 QUERY OK`, `MALI INFO 74021000 F1 T768`, `MALI M2 INFO OK`
- **Live UI Workload**:
  - `backboardd` + `SpringBoard` Lock Screen, Home Screen, edge-swipe navigation, and App Switcher rendering over `MaliMetal` (PanVK `mesa-26.3.1` + `metal2vulkan`).

## 3. Remaining Stress Tests to Automate

- Live GPU fault & `NativeMaliMethodReset` recovery under concurrent multi-client load.
- Abrupt `SIGKILL` (Jetsam `R1:4`) client teardown mid-job to verify zero AS/BO leaks.
- IRQ-driven fence completion latency once MT6768 `intpol` (`0x0c53a650`) SPI 276 polarity is flipped.
