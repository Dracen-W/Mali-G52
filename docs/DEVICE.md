<!-- SPDX-License-Identifier: GPL-2.0-only -->
# MT6768 / Mali-G52 r1 MC2 Hardware Facts (`merlinx`)

This document records hardware-verified facts for the Xiaomi Redmi Note 9 (`merlinx`, MediaTek MT6768 / Helio G85) observed from `/proc/iomem`, the device tree (`tests/data/mt6768.dtb`), and live XNU bring-up logs on iOS 16.7.16 (`20H392`).

## 1. SoC & GPU Identity

| Property | Verified Value | Notes |
| --- | --- | --- |
| SoC | MediaTek MT6768 (Helio G85) | 6×Cortex-A55 + 2×Cortex-A75, ARMv8.2 non-PAC, 4 KiB XNU pages |
| GPU | Arm Mali-G52 r1 MC2 (Bifrost v7) | Job Manager (JM) architecture |
| `GPU_ID` | `0x74021000` | Product `0x7402` (G52 r1), revision `r1p0` |
| DMA Coherency | **Non-coherent** | No `dma-coherent` property in DT; both MMU page-table walks and all GPU/CPU shared BOs require explicit EL1 D-cache maintenance |
| Physical RAM (Board / XNU) | 4 GiB DRAM (`0x40000000` base) / `0x70000000` (1792 MiB) currently owned by XNU | Fragmented by MTK TEE/MD/framebuffer carveouts (`MerlinxBootMemoryDxe`) |

## 2. MMIO Windows & Subsystems

| Block | Physical Base | Purpose in `NativeMali` |
| --- | --- | --- |
| Mali-G52 GPU Core | `0x13040000` | GPU control, JM slots (JS0/JS1/JS2), MMU/AS registers, L2/shader/tiler power (`NativeMaliRegs.h`) |
| MFG Config (`mfgcfg`) | `0x13000000` | MFG subsys clock gating & bus config |
| TOPCKGEN | `0x10000000` | `CLK_CFG` muxes feeding `mfg_sel` |
| INFRACFG_AO | `0x10001000` | Bus protect (`PROT_EN` / `PROT_STA1`) during MFG domain power transitions |
| SPM | `0x10006000` | MTCMOS power-domain handshake (`MFG0` / `MFG1` / `MFG2` / `MFG3` -> verified `0x0601042c`) |
| APMIXEDSYS | `0x1000C000` | `MFGPLL` (`CON0`, `CON1`, `PWR_CON0`) frequency control |
| PMIC Wrapper (`pwrap`) | `0x1000D000` | SPI bridge to MT6358 PMIC (`VGPU` and `VSRAM_GPU` buck rails) |
| MT6768 `intpol` | `0x0c53a650` | GIC SPI active-low-to-active-high polarity inverter register (used for SPI 276) |

> Note on `arm-io` ADT window: `0x13040000` sits above the `arm-io` sub-window used by some low peripherals, so `NativeMali` maps its MMIO windows directly via explicit physical ranges in the ADT / board config (see `docs/INTEGRATION.md`).

## 3. Power, Clocks & GPU DVFS (Hardware-Verified)

Early bring-up ran Mali-G52 at the bootloader's fixed `534 MHz` operating point. Commit `8ee351c` (`DVFS build`) implemented full `MFGPLL` + MT6358 PMIC rail scaling, verified on hardware:

- **Boot default**: `534 MHz` (`CON0=0x000001e1`, `CON1=0x021493b1`, `PWR=0x80000001`), `VGPU=48 (800 mV)`, `VSRAM=64 (900 mV)`.
- **Active target**: **`849 MHz`** (`CON1=0x8220b13b`), `VGPU=56 (850 mV)`, `VSRAM=72 (950 mV)`.
- **Voltage ordering**: When stepping frequency **up**, raise `VSRAM` and `VGPU` *before* reprogramming `MFGPLL_CON1`; when stepping **down**, lower frequency before lowering voltage.
- **Idle clock gating**: `xnu/NativeMaliGpuService.cpp` gates MFG clocks after `CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS` (default `50 ms`) of GPU inactivity and un-gates cleanly before the next submission.

## 4. Interrupts & GIC Polarity Quirk

- The MT6768 DTB declares the Mali Job/MMU/GPU interrupts as **active-low level (`IRQ_TYPE_LEVEL_LOW`)**, whereas ARM GICv3 only natively accepts active-high level SPIs.
- MediaTek SoCs sit an external polarity inverter bank (`intpol`, `0x0c53a650` for SPI 276) between peripheral IRQ lines and the GIC Distributor.
- Until `intpol` is explicitly flipped for the Mali Job IRQ in `NativeMaliIrq` / `NativeMaliGpuService`, XNU cannot rely on hardware IRQ delivery for job completion and uses the 3-tier `waitFenceYielding` poller (`f4642c6`).

## 5. Device Tree Reference (`tests/data/mt6768.dtb`)

`tests/data/mt6768.dtb` is the reference Linux DTB captured for MT6768 and hash-verified via `tests/data/SHA256SUMS`. Host unit tests (`tests/test_board.cpp`) validate register bases and IRQ metadata against it so regressions are caught without flashing a phone.
