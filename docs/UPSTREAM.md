<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Upstream Provenance & Sync Policy

`NativeMali` is a clean-room XNU/IOKit implementation that extracts hardware facts from pinned upstream sources rather than forking a Linux driver verbatim.

## 1. Source Inventory

| Source | License | Location | Role | Committed |
| --- | --- | --- | --- | --- |
| Linux `panfrost` + `io-pgtable-arm` | GPL-2.0 / GPL-2.0-only | `third_party/linux-panfrost/` | GPU register offsets/bits, GPU ID discovery, LPAE page-table format, JM slot registers, `panfrost_devfreq.c` busy/idle accounting model | Yes (verbatim) |
| Linux `irq-mtk-sysirq` (`drivers/irqchip/irq-mtk-sysirq.c`) | GPL-2.0-only | Upstream `torvalds/linux` | MT6768 `intpol` (`0x0c53a650`) polarity inversion for active-low Mali SPIs 274..278 | Reference only |
| Mesa `panfrost` (`v7.xml`, `pan_jc.h`) | MIT | `third_party/mesa-panfrost/` | Bifrost v7 job/descriptor layout | Yes (verbatim) |
| `UniXNU/Adreno740` (formerly `NativeAdreno`) | MIT | Reference only (`5c8c1453c67d6ef6b10ec43ab1f8fc570a2f33e1`) | Module boundaries (`Board`/`Vm`/`Power`), `IOReturn` error conventions, ABI & host-test shape | No |
| MediaTek MT6768 Android Kernel | GPL-2.0 / GPL-2.0-only | `third_party/mtk-android/` (gitignored) | SPM/clock/PMIC offsets, bits, OPP voltages & sequencing (`docs/MTK_SOURCES.md`) | No |
| Device Tree | Board data | `tests/data/mt6768.dtb` (`tests/data/SHA256SUMS`) | Static compiled MT6768 DTB (sanitized; no runtime `/chosen` serial number) | Yes |

## 2. Hard Rules

- **Register generation**: `NativeMaliRegs.h` is generated line-by-line by `tools/generate-regs.sh` from `third_party/linux-panfrost/panfrost_regs.h` after verifying its SHA-256 hash. Never hand-edit `NativeMaliRegs.h`.
- **No Linux API leakage**: Core driver files never include Linux headers or emulate Linux DRM/DMA APIs; hardware access goes exclusively through `NativeMaliRegisterTarget` and `NativeMaliPlatform.h`.
- **Dynamic hardware feature discovery**: Do not hardcode SoC-specific `ias`/`oas` widths from Linux panfrost; read `GPU_MMU_FEATURES` at M3 bring-up and fail closed if unreadable.
- **Privacy hygiene**: Never commit raw runtime `/sys/firmware/fdt` dumps (which contain `androidboot.serialno=` and device `PARTUUID`s); keep only the static compiled `tests/data/mt6768.dtb`.
