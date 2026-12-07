<!-- SPDX-License-Identifier: GPL-2.0-only -->
# MediaTek MT6768 Vendor Kernel Reference Inventory

Hardware register offsets, bitfields, power-domain sequences, and PMIC rail definitions in `NativeMaliPower.h`, `NativeMaliMt6358.h`, and `NativeMaliPwrap.h` were extracted from the device's MediaTek MT6768 Android kernel source archive (`third_party/mtk-android/`, gitignored and never committed).

## Notes on the Source Archive

- **Present**: `base/power/spm/mt6768/` (`pwr_ctrl.h` `PW_MFG_REQ_MASK_B`, `mtk_spm_reg.h`, `mtk_spm_power.c`), `base/power/mt6768/mtk_gpufreq_core.c`, `pmic/mt6358/v1/`, `pmic_wrap/mt6768/pwrap_hal.c`, `clk/mediatek/clk-mt6768*.c`, and `arch/arm64/boot/dts/mediatek/mt6768.dts`.
- **Workarounds for missing platform wrappers**:
  - SPM `PWR_CON`/`PWR_STATUS` offsets and bits come directly from `clk-mt6768-pg.c` (`spm_mtcmos_ctrl_mfg*`).
  - PMIC enable ordering (`VSRAM` before `VGPU`) references sibling platform `base/power/mt6785/mtk_gpufreq_core.c:429-462` (noted in `NativeMaliMt6358.h`).
  - OPP voltages/frequencies reference `base/power/mt6768/mtk_gpufreq_core.h` (hardware-verified at `534 MHz` boot default and `849 MHz` active target in `8ee351c`).
- **Caution**: The Mali DDK inside the vendor archive targets `mt6873` (Valhall), **not** `mt6768` (Bifrost r1), and must not be used as a GPU register reference.

## Content-Pinned File SHA-256 Hashes

Because `third_party/mtk-android/` is not committed, every vendor file cited in M2 source comments is pinned by SHA-256 below so line numbers can be re-verified whenever the archive is re-extracted:

| Vendor Kernel Path | SHA-256 |
| --- | --- |
| `drivers/clk/mediatek/clk-mt6768-pg.c` | `d8fcee5f2aebafcf82395fdd2a573afa8d1d020acb50683881a108dbdabddad6` |
| `drivers/clk/mediatek/clk-mt6768.c` | `45bd68b1d9935cfeddab7707bd00c1a9df20c0318e02457d2f1b33fb2a7097c9` |
| `drivers/regulator/mt6358-regulator.c` | `b1f36fd3e4243d8944db135e647559a7ffda4e005cf18e3fc0e559722c13a6b0` |
| `drivers/misc/mediatek/pmic_wrap/mt6768/pwrap_hal.c` | `29df599d2193e724e394a4a9dffe8ac0b6ffbf78fc92e84352b497e95486b3bc` |
| `drivers/misc/mediatek/pmic_wrap/mt6768/pwrap_hal.h` | `5b9dbce5ffcf78d62432a47a74e4c7934a34d6b392c0d199c06fc7cf88451dea` |
| `drivers/misc/mediatek/include/mt-plat/mt6768/include/mach/upmu_hw.h` | `dd3b3eec9c11a708457c659e5001cde10ce4cf97f7573550a99a0a9f9f31f19c` |
| `drivers/misc/mediatek/base/power/mt6768/mtk_gpufreq_core.h` | `04056f9a04e8da0c24d85ca6537a7efc60da2bfd64c4c49e2121de45f16fa61b` |
| `drivers/misc/mediatek/base/power/mt6785/mtk_gpufreq_core.c` | `03741a39e8c05a30a2145614dbbaeb091cece631f5c76db35efebe764de5de11` |
| `arch/arm64/boot/dts/mediatek/mt6768.dts` | `6096684d30b66b0b7b71c06a9f2bd7244b35172bc0c53820dfcca24bd41c94c0` |

## Minimal Collection Command (Reference)

```sh
git ls-files   'drivers/misc/mediatek/base/power/**'   'drivers/misc/mediatek/pmic/**'   'drivers/misc/mediatek/pmic_wrap/**'   'drivers/misc/mediatek/include/mt-plat/mt6768/**'   'drivers/regulator/**'   'drivers/clk/mediatek/**'   'arch/arm64/boot/dts/mediatek/mt6768*'   | tar -cf /tmp/mtk-src.tar -T -
```
