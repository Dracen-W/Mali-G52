<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Mali-G52（面向 MT6768 / UniXNU 的 `NativeMali` 内核驱动）

[English](README.md) | 简体中文

`NativeMali` 是为 MediaTek MT6768（Helio G85，Redmi Note 9 `merlinx`）上的 **Arm Mali-G52 r1 MC2（Bifrost v7，`GPU_ID = 0x74021000`）** 编写的 XNU IOKit 内核驱动。它作为子模块集成在 [UniXNU-merlinx](https://github.com/Dracen-W/UniXNU-merlinx) 中，对外提供无 DRM 依赖的版本化 `IOUserClient` ABI（`NativeMali` ABI v2，13 个方法），供用户态 [MaliMetal](https://github.com/Dracen-W/MaliMetal)（Mesa PanVK + `metal2vulkan`）调用。

## 当前状态（已在 iOS 16.7.16 / `20H392` 真机验证）

- **端到端 iOS 界面渲染**：已在 `merlinx` 真机（`iPhone10,6` / iOS 16.7.16 `20H392`）上驱动 `backboardd`、`SpringBoard`、QuartzCore 合成与多任务卡片。
- **供电、时钟与 GPU DVFS**（`8ee351c`、`cd9ead0`）：完整实现 MT6768 SPM/MTCMOS MFG 电源域上电，通过 MT6358 PMIC Wrapper 将 `MFGPLL` 从启动默认的 `534 MHz`（`VGPU 800 mV` / `VSRAM 900 mV`）升频至 **`849 MHz`（`VGPU 850 mV` / `VSRAM 950 mV`）**，并支持空闲自动门控（`CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS = 50`）。
- **GPU MMU 与内存管理**（`594d548`、`4b916c2`、`9918f7e`、`0a30e49`）：ARMv8 LPAE 48 位一级页表（L3 批量映射优化）、每客户端 4096 槽位 BO 表、零拷贝宿主内存导入（`NativeMaliMethodBoImportHost`，只读页自动回退 `kIODirectionOut`），以及 EL1 物理地址 D-cache 维护（`NativeMaliMethodBoSync`，调用 `clean_dcache64` / `flush_dcache64`）。
- **Job Manager 与提交流水线**（`65da94a`、`5439091`、`5d3a9c5`、`75e4ccb`、`1f89336`、`f4642c6`）：JS0（片元）/ JS1（顶点+Tiler）无锁增量提交、fence 回收与三段式 `waitFenceYielding`（`0–500 us` 10 us 自旋、`500 us–8 ms` 50 us 自旋、`>8 ms` `IOSleep(1)`）。
- **中断驱动完成与显示层 Fence 同步**（`5c802ca`、`cd31fe9`、`a8efb46`）：已翻转 MT6768 `intpol`（`0x0c53a650`）中 GIC `JOB` IRQ（`INTID 308` / SPI 276）极性，跑通事件驱动中断唤醒（`[MALI-IRQ] wakeup active intid=308`）；同时导出全局单调 GPU fence 计数（`native_adreno_fences` / `native_adreno_fences_detail`），使 `NativeLegacyDisplay`（`gpuWrote()`）在 OVL0 拷贝扫描前等待 Mali-G52 渲染完成，彻底消除画面撕裂（`sync=600 tmo=0`、`gpu_waits=436/600`）。
- **配置架构统一**（`cd9ead0`）：全部编译开关统一收敛至 `CONFIG_XNU_DW_*`（参考 `configs/example.config`）。
- **后续重点（Step 4）**：修复 GPU DVFS 触摸提频效率（当前在动画/触摸下仅停留在 `586 MHz` 而未拉升至 `850 MHz`）；审计非一致性总线 GPU→CPU `invalidateForCpu` 覆盖；探索按需分配/可回收 BO 以及多客户端故障恢复压测。

## 分层架构

驱动严格划分为**可在宿主机独立单测的纯 C++ 核心**（根目录 `NativeMali*.{h,cpp}`）与**薄 XNU IOKit 适配层**（`xnu/`），用户态不直接接触任何 MMIO 寄存器或物理地址：

| 模块 | 文件 | 职责 |
| --- | --- | --- |
| 平台与电源 | `NativeMaliBoard.*`、`NativeMaliPower.*`、`NativeMaliPwrap.*`、`NativeMaliMt6358.*`、`NativeMaliBringup.*` | MT6768 MMIO 窗口、SPM/MTCMOS 上电、时钟切换、MFGPLL DVFS（`534 -> 849 MHz`）、MT6358 VGPU/VSRAM 调压 |
| GPU 核心与故障 | `NativeMaliGpu.*`、`NativeMaliGpuCore.*`、`NativeMaliRegs.h`、`NativeMaliFault.*`、`NativeMaliIrq.*` | `GPU_ID`/特性探测、软复位、L2/Shader/Tiler 上电、MMU/Job 故障解码与中断掩码 |
| MMU 与内存 | `NativeMaliMmu.*`、`NativeMaliVm.*`、`NativeMaliMemory.*`、`NativeMaliBoTable.*`、`NativeMaliCache.h` | 每客户端地址空间（AS）、LPAE L0–L3 批量页表、4096 槽位 BO 表、零拷贝导入与非一致性缓存维护 |
| Job Manager | `NativeMaliJob.*`、`NativeMaliJobSlot.*` | JS0/JS1 任务链提交、硬件槽位队列管理、单调 fence 分配与回收 |
| 服务与 ABI | `NativeMaliService.*`、`NativeMaliUserClient.*`、`NativeMaliABI.h`、`NativeMaliAbiValidate.*` | ABI v2 参数校验与分发（13 个方法：`Query` .. `BoSync`） |
| XNU 胶水层 | `xnu/NativeMaliGpuService.cpp`、`xnu/NativeMaliXnuSupport.*`、`xnu/Info.plist` | `IOService`/`IOUserClient` 入口、`IOMemoryDescriptor`、EL1 缓存刷写、`waitFenceYielding` 与空闲门控 |

## 宿主机单元测试

```sh
./tests/run.sh
```

## 技术文档导航

- [docs/DEVICE.md](docs/DEVICE.md)：MT6768 / Mali-G52 r1 MC2 真机实测事实、MMIO 映射、DVFS/PMIC 轨压与非一致性总线说明
- [docs/ARCHITECTURE_AND_BRINGUP.md](docs/ARCHITECTURE_AND_BRINGUP.md)：深度技术手册（上电时序、ABI v2、非一致性缓存模型、无锁 JM 提交、轮询与中断权衡）
- [docs/INTEGRATION.md](docs/INTEGRATION.md)：接入 `UniXNU-merlinx` 的完整步骤（子模块、ADT、`board.toml`、`CONFIG_XNU_DW_*`）
- [docs/KEXT_BUILD.md](docs/KEXT_BUILD.md)：XNU prelink 编译规则
- [docs/MTK_SOURCES.md](docs/MTK_SOURCES.md)：MT6768 寄存器定义来源说明
- [docs/UNVERIFIED.md](docs/UNVERIFIED.md)：当前仍未真机压测的边界路径
- [docs/OPEN_QUESTIONS.md](docs/OPEN_QUESTIONS.md)：当前未解技术问题与已解决结论索引
- [docs/TODO.md](docs/TODO.md)：已完成里程碑（M1–M7）与后续路线图
- [docs/UPSTREAM.md](docs/UPSTREAM.md)：Linux panfrost / Mesa 上游参考基线

## 许可证

`GPL-2.0-only`，详见 [LICENSE](LICENSE) 与 [NOTICE](NOTICE)。
