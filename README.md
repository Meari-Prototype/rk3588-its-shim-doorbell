# rk3588-its-shim-doorbell：RK3588 上 Windows 的 PCIe MSI 固件方案

[English](README.en.md)

本项目为 RK3588（Radxa ROCK 5T）上的 Windows 11 ARM64 提供两种 PCIe MSI 固件方案：EL2 ITS 垫片（`ItsShimLib`）与 MCU 门铃方案（`PMU_M0`）。

- 读者：使用或审阅本项目固件的开发者与维护者。
- 快速导航：仅需 EL2 ITS 垫片见[编译固件](#编译固件)路径 1 与 [its-shim/README.md](its-shim/README.md)；需 MCU 门铃方案（含 Hyper-V/WSL2/VBS 与可选 Armbian 唤醒）见[编译固件](#编译固件)路径 2 与 [doorbell/README.md](doorbell/README.md)；仅查阅研究结论见 [notes/pcie-gica-reachability.md](notes/pcie-gica-reachability.md)。

> 声明：受限于固件复杂度与硬件资料范围，两种方案虽已在开发板通过验证，仍可能存在未覆盖的边缘问题。维护者仅尽力修复社区反馈的问题。

> 免责声明：本项目是独立的社区项目，与瑞芯微（Rockchip）、Arm、Radxa 没有关联，也尚未经它们认可。RK3588、GIC-600、ROCK 5T 等名称仅用于说明适用的硬件，归各自的权利人所有。

## 概述

- INTx：PCIe 的电平线中断，多个设备共用同一条中断线。
- MSI：设备通过一次内存写入发出的消息中断。MSI-X 是 MSI 的扩展形式，支持更多独立向量。
- ITS：GIC-600 中断控制器的中断转换服务，将设备的 MSI 写入转换为 LPI（INTID 自 8192 起）。
- EL2：Arm 的 hypervisor 异常级；操作系统运行在 EL1（启用 VHE 时宿主 Linux 运行在 EL2）。
- GIC MSI Frame：ACPI MADT 表中描述 GICv2m 式 MSI 接收页的结构（类型 `0x0D`）。

当未修改的固件向 Windows 描述 RK3588 的 GIC-600 ITS 时，ITS 与 Redistributor 读写 LPI 表不窥探 CPU 缓存（Rockchip 勘误 3588001）。Windows 不执行对应的缓存维护，直接使用 ITS 会在启动阶段停止响应。因此，未修改的固件不描述 MSI，PCIe 设备仅能共用 INTx，全部中断由 0 号核处理，且 NVMe 上的休眠恢复会以中断风暴（`0x133`）失败。

开发板实测确认 PCIe 写入仅能到达 DRAM 与 SYSTEM_SRAM，无法到达 GICA 或 GICD 的 `SETSPI_NSR`。因此，让设备直接写入 `SETSPI_NSR` 的 GICv2m/MBI 方案在 RK3588 上无法实现，分析见 [notes/gicv2m-mbi.md](notes/gicv2m-mbi.md) 与 [notes/pcie-gica-reachability.md](notes/pcie-gica-reachability.md)。

本项目提供两种已通过实机验证的方案，两者互斥，同时启用时仅 EL2 ITS 垫片生效：

- EL2 ITS 垫片（`ItsShimLib`）：常驻 EL2，经 stage 2 截获 ITS 与 Redistributor 寄存器访问，替操作系统执行缓存维护。
- MCU 门铃方案（`PMU_M0`）：由片内 PMU 子系统的 Cortex-M0 微控制器轮询 DRAM 中的门铃字，代写 `GICD_SETSPI_NSR` 产生边沿触发 SPI，并发布 ACPI MADT GIC MSI Frame。该方案不占用 EL2。

| 项目 | 内容 |
|---|---|
| 开发板 | Radxa ROCK 5T（RK3588，12 GB 内存） |
| 中断控制器 | GIC-600 r1p6（`GITS_IIDR=0x0201743b`），ITS0（`0xFE640000`）服务 PCIe 段 2、3、4，ITS1（`0xFE660000`）服务段 0、1 |
| UEFI 固件 | 上游 [edk2-porting/edk2-rk3588](https://github.com/edk2-porting/edk2-rk3588) |
| BL31 | EL2 ITS 垫片支持 open TF-A（默认子模块）、TF-A v2.16.0 与 rkbin v1.56；MCU 门铃方案仅支持 open TF-A |
| 操作系统 | Windows 11 IoT 企业版 LTSC 2024 ARM64（26100.9457）；Armbian（厂商内核 `6.1.115-vendor-rk35xx`，设备树）；Debian（Linux 6.12，ACPI） |
| 状态 | 两种方案均已完成 Windows 11 ARM64 与 Armbian 实机验证；补丁尚未提交上游 edk2-rk3588 |

## 两种方案对比

两种方案均不占用 RK3588 的 8 个应用核心（4×A76 与 4×A55）。

- 须使用 Hyper-V、WSL2 或 VBS 时，选用 **MCU 门铃方案**。
- 不启用虚拟化，且希望保留原生 PCIe 中断延迟、大向量容量或闭源 rkbin BL31 时，选用 **EL2 ITS 垫片**。

| 对比项 | EL2 ITS 垫片（`ItsShimLib`） | MCU 门铃方案（`PMU_M0`） |
|---|---|---|
| CPU 与内存性能 | 纯计算与顺序访存无明显变化；因全局 stage 2 页表遍历，1 GiB 按页随机读慢约 11%，影响全系统进程 | 无 stage 2 开销；裸机运行对应用核心、GPU 与内存带宽零额外开销 |
| 存储与网络 I/O | 走硬件 ITS，日常中断零陷入、无附加延迟；但受硬件限制，PCIe 交换芯片或桥后设备在 Windows 下不可见 | 每轮轮询约 131 µs，平均附加约 65 µs 延迟；影响低队列 4K 随机 I/O，大块顺序读写（978～1,047 MB/s）与千兆 TCP（943 Mbit/s）基本无下降 |
| 中断向量容量 | 两个原生 ITS，支持大量 MSI 与 MSI-X 向量 | 全部 PCIe 设备共用 55 个槽位，单槽仅 1 个 SPI（非 MSI-X 设备最多 1 个向量） |
| Hyper-V、VBS、WSL2、KVM | 不支持（EL2 被垫片独占） | 支持（Hyper-V 与 `VBS=2` 下 NVMe 保留 9 个 MSI） |
| Windows 休眠（S4） | 支持（须配合电源与恢复注册表项） | 支持（须配合本仓的 `MAIR_EL2` 与 `ExitBootServicesHookDxe` 补丁） |
| 待机功耗与 BL31 | 无后台轮询；兼容闭源 rkbin（保留 DDR 调频等电源管理）与 open TF-A | PMU_M0 持续读取 DRAM 门铃块，可能妨碍低功耗自刷新；绑定 open TF-A（不含闭源 DDR 调频），编译须安装 `arm-none-eabi-gcc` |
| 厂商 Linux 共存 | 支持 | 不支持厂商 Linux AMP（均占用 PMU_M0）；Armbian 深度挂起唤醒须启用 `--rk3588-suspend-wakeup` |

## 现已支持

句末标"（受限）"的功能存在缺口，缺口列于[已知限制](#已知限制)。

### 公共能力

- 两种方案默认关闭；关闭时，固件行为与未修改固件一致。
- 未使用 `--msi-doorbell` 编译时，BL31 不包含门铃服务，设置菜单不显示门铃选项，固件不发布 FACS。
- 两种方案均提供 `Disabled`、`Enabled`、`Next boot only` 三态开关与易失状态变量。
- 同时启用两种方案时，仅 EL2 ITS 垫片生效；MCU 门铃方案不启动、不预留内存。
- 跨模式切换后，`winresume.efi` 在 `ExitBootServices` 前放弃旧休眠映像（`0xC0000411`）并回退至冷启动，不损坏内存。

### EL2 ITS 垫片（`ItsShimLib`）

- Windows 11 启用垫片后，五个 PCIe 段均经 ITS 使用 MSI 与 MSI-X，NVMe 分配 9 个 MSI。
- 启用垫片后，NVMe 上的 Windows 休眠（S4）可恢复完成（受限）。
- 以设备树启动的 Linux（Armbian 厂商内核）与以 ACPI 启动的 Linux（Debian 6.12，受限）在垫片启用时正常运行。
- `ExitBootServices` 之后，固件卷与垫片内存对 EL1 为只读。
- 垫片发生内部错误，或 ITS 超过 10 秒（诊断模式为 2 秒）不处理命令时，固件复位开发板并在下次启动跳过垫片。
- 兼容 open TF-A、TF-A v2.16.0 与 rkbin v1.56 BL31。
- 脚本 `test/windows/rock5t-mode.ps1` 以一条命令在虚拟化模式与 EL2 ITS 垫片 MSI 模式之间切换，并同步设置休眠相关选项。

### MCU 门铃方案（`PMU_M0`）

- Windows 11 ARM64 不占用 EL2 即可使用 MSI：NVMe 分配 9 个边沿触发（`0b10`）MSI，2 GiB 文件连续复制速率为 978～1,047 MB/s 且哈希一致，千兆 4 流 TCP 吞吐为 943 Mbit/s 且 0 错误。
- Hyper-V 共存运行通过：当 `hypervisorlaunchtype` 为 `Auto` 且 `VBS=2` 时，根分区运行于 `VirtualRoot(1)`，`HalpGic3LpiSupported` 为 0，NVMe 保留 9 个原生 MSI，大文件复制速率为 847～862 MB/s 且 0 错误。
- Windows 11 休眠（S4）恢复运行通过：配合 `MAIR_EL2 = 0x00BB44FF`（index 0 为 Normal WB）与 `ExitBootServicesHookDxe` 识别 `winresume`，8 核裸机 EL2（单阶段）与 8 核 Hyper-V 加 `VBS=2`（默认多阶段）均成功恢复；唤醒后 8 核调度正常，NVMe 保留 9 个 MSI，512 MiB 复制速率为 862.7 MB/s 且 0 错误。
- 固件在 `EndOfDxe` 调用 `SEAL` 锁定启动接口；SYSMEM 安全区 7（`0xFF0F0000..0xFF0FFFFF`）与 PMU1SGRF 均通过硬件 `SError` 隔离验证，PCIe 写入安全区 7 被阻断，热复位后区 7 内容完整。
- Armbian 下门铃转发测试与连续 5 次热复位均通过；经 PSCI `SYSTEM_RESET` 的 `reboot` 停机校验也通过。附加可选开关 `--rk3588-suspend-wakeup`（补丁 `0011`）时，Armbian 6.1 从 `echo mem` 深度挂起经 RTC 与电源键唤醒均通过。唤醒后 8 核、双 HDMI、NVMe、网络、安全区 7 与 PMU_M0 门铃转发均恢复正常。

## 已知限制

- EL2 ITS 垫片与虚拟化互斥：EL2 由垫片占用。当 `hypervisorlaunchtype` 为 `Auto` 时，hypervisor 启动失败；当强制启用 VBS（`DeviceGuard\Mandatory=1`）时，Windows 无法进入桌面并转入 Windows RE。
- EL2 ITS 垫片下的 PCIe 拓扑：Windows 下 ECAM 兼容模式由 `NXPMX6` 替换为 `Single Device`，仅可见每个根口的首条总线，无法访问交换芯片或桥后面的设备。
- EL2 ITS 垫片不覆盖的特性：不模拟 GICv4 虚拟 LPI，不支持大端 EL1/EL0 访问 GIC，且拒绝 SDEI 与 FF-A 副核入口。
- 上游 EDK2 `ArmMmuLib` 的热复位同步异常：在 EL1 加 stage 2 环境下，`ArmReplaceLiveTranslationEntry` 重新开启 MMU 后未刷新指令缓存。该问题会导致 `DEBUG` 构建的 `ArmCpuDxe` 在热复位时偶发同步异常（`ESR 0x02000000`，`EC=0x00`）。本仓 `doorbell/src/edk2-patches/0001-UefiCpuPkg-ArmMmuLib-Invalidate-I-cache-after-re-ena.patch` 补充 `ic iallu; dsb nsh; isb` 后，连续 6 次热复位均通过。在 EL2 垫片下使用 `DEBUG` 构建必须应用该补丁，`RELEASE` 构建强烈建议一并应用。
- MCU 门铃方案的向量容量、延迟与功耗：全部 PCIe 设备共用 55 个槽位，每槽仅 1 个 SPI（非 MSI-X 设备最多获得 1 个向量）。PMU_M0 每秒轮询约 7,600 次（平均附加延迟约 65 µs）。持续读取 DRAM 可能阻止内存进入低功耗。
- MCU 门铃方案仅支持 open TF-A：编译需启用 `--msi-doorbell` 并安装 `arm-none-eabi-gcc`，要求 `SPD=none`，且不能与闭源 rkbin BL31 混用。
- MCU 门铃方案用于 ACPI Linux 未验证：Linux 的 `irq-gic-v2m` 驱动读取槽页 `MSI_IIDR`，尚未上板测试。
- Armbian 在 open TF-A 下的深度挂起唤醒：open TF-A 基线未实现厂商内核 6.1 调用的 `SMC 0x82000003`。因此，须在编译时附加 `--rk3588-suspend-wakeup`。对应补丁 `doorbell/src/arm-trusted-firmware-patches/0011-feat-rk3588-optional-suspend-wakeup.patch` 随目录一并应用，默认 `RK3588_SUSPEND_WAKEUP=0` 不参与编译，不影响其他开发板。
- 跨模式恢复休眠映像：不同模式的 UEFI 内存图与 ACPI 表不同，启动管理器会拒绝旧映像并执行冷启动。因此，切换模式前须关闭休眠与快速启动（`HiberbootEnabled=0`），并在切换后执行完整重启。
- EL2 ITS 垫片下的休眠设置：启用休眠时，须将 `Control\Power\PoFxSystemIrpWaitForReportDevicePowered` 设为 0。该设置可避免 SD 卡槽控制器 `ACPI\RKCPFE2C\0` 在恢复约 2 分钟后蓝屏 `0x9F`。同时，须将 `Control\CrashControl\ResumeCapable` 设为 0，避免 NVMe 存储栈二次转储初始化失败。
- 关闭全部 MSI 方案时的休眠：NVMe 使用 INTx，休眠恢复会以中断风暴 `0x133` 失败，应保持休眠关闭。
- 网卡驱动的默认中断模式：RTL8125 驱动默认使用线中断，须为设备实例设置 `MSISupported=1` 方可使用 MSI。不同固件模式下设备实例不同，静态 IP 等设置须分别配置。RTL8852BE（`rtw89win` `0.0.12.22`）设 `MSISupported=1` 后可分配 1 个 MSI 并在 ITS0 建立映射，但驱动跳过消息中断资源，实际仍使用线中断。
- 安全边界：EL2 ITS 垫片不隔离不受 SMMU 约束的 DMA；MCU 门铃方案依赖安全区 7 与 PMU1SGRF 的硬件隔离，但任何非安全代码仍可调用 `STOP` 或写 `PMU1CRU` 停止 PMU_M0（拒绝服务）。
- 其他平台与 Windows 版本未验证：地址、核数与映射按 RK3588 固定，未在其他 RK3588 开发板或 RK3582、RK3583 上板测试（上游基线补丁仅使用 `rock-5b` 编译检查）；Windows HAL 反汇编与实机测试仅针对 26100.9457。

## 使用与切换

完整说明分别见 [its-shim/README.md](its-shim/README.md) 与 [doorbell/README.md](doorbell/README.md)。

### 编译固件

构建须在 Linux 或 WSL 中执行。上游 `edk2-rk3588` 仓库不包含 `msi-doorbell` 分支；以下两条路径均从上游干净源码树出发。

前置步骤（安装编译依赖）：

1. 在 Ubuntu 或 Debian 上安装 EDK2 基础编译依赖（Arch Linux 对应包名见 `doorbell/src/README.md`）。

   ```bash
   sudo apt install git gcc g++ build-essential gcc-aarch64-linux-gnu acpica-tools python3-pyelftools uuid-dev python-is-python3 device-tree-compiler
   ```

2. 需构建 MCU 门铃方案时，额外安装 Arm 裸机工具链（Arch Linux 为 `arm-none-eabi-gcc`）。

   ```bash
   sudo apt install gcc-arm-none-eabi
   ```

路径 1（仅需 EL2 ITS 垫片）：

1. 克隆含子模块的上游 `edk2-rk3588`。

   ```bash
   git clone https://github.com/edk2-porting/edk2-rk3588.git --recursive
   ```

2. 进入 `edk2-rk3588` 根目录。

   ```bash
   cd edk2-rk3588
   ```

3. 检出补丁系列对应的上游基线提交 `be4d361`。

   ```bash
   git checkout be4d361
   ```

4. 应用 `its-shim/series/prereq/` 下的 2 个前置补丁（`rk3588-mem-atag`：`47b613b`、`c775734`）。

   ```bash
   git am --keep-cr <本仓路径>/its-shim/series/prereq/*.patch
   ```

5. 应用 `its-shim/series/patches-on-upstream/` 下的 5 个垫片补丁（须保留 `--keep-cr` 以维持目标 EDK2 源码的 CRLF 行尾，详见 [its-shim/series/README.md](its-shim/series/README.md)）。

   ```bash
   git am --keep-cr <本仓路径>/its-shim/series/patches-on-upstream/*.patch
   ```

6. 复制热复位 I-cache 刷新补丁到 `edk2-patches/`（`build.sh` 编译前自动应用）。EL2 垫片下使用 `DEBUG` 构建必须应用该补丁，`RELEASE` 构建强烈建议一并应用，原因见[已知限制](#已知限制)中的 `ESR 0x02000000`（`EC=0x00`）。

   ```bash
   cp <本仓路径>/doorbell/src/edk2-patches/0001-UefiCpuPkg-ArmMmuLib-Invalidate-I-cache-after-re-ena.patch edk2-patches/
   ```

7. 使用上游现有配置 `rock-5b` 编译固件。若使用上游尚未合入配置的开发板（如 Radxa ROCK 5T），须另行准备对应的 `configs/<设备>.conf` 后替换 `-d` 参数。

   ```bash
   ./build.sh -d rock-5b -r RELEASE
   ```

路径 2（MCU 门铃方案，可与 EL2 ITS 垫片共存）：

1. 先执行路径 1 的第 1～5 步（克隆、进入 `edk2-rk3588`、检出 `be4d361` 并依次应用前置与垫片补丁）。原因：`doorbell/src/edk2-rockchip/` 叠加了 `ItsShimLib` 引用与互斥逻辑，缺少垫片补丁无法编译。
2. 在 `edk2-rk3588` 根目录执行，将 `doorbell/src/edk2-rockchip/` 内容覆盖到 `edk2-rockchip/` 目录。

   ```bash
   cp -r <本仓路径>/doorbell/src/edk2-rockchip/. edk2-rockchip/
   ```

3. 在 `edk2-rk3588` 根目录执行，将 `doorbell/src/edk2-patches/` 内容覆盖到 `edk2-patches/` 目录。

   ```bash
   cp -r <本仓路径>/doorbell/src/edk2-patches/. edk2-patches/
   ```

4. 在 `edk2-rk3588` 根目录执行，将 `doorbell/src/arm-trusted-firmware-patches/` 内容覆盖到 `arm-trusted-firmware-patches/` 目录。补丁 `0011` 会随目录一并应用，但默认 `RK3588_SUSPEND_WAKEUP=0` 不参与编译，仅传入 `--rk3588-suspend-wakeup` 时启用。

   ```bash
   cp -r <本仓路径>/doorbell/src/arm-trusted-firmware-patches/. arm-trusted-firmware-patches/
   ```

5. 复制 `build.sh` 与 `README.md` 到 `edk2-rk3588` 根目录（勿复制 `doorbell/src/arm-trusted-firmware/`，它是补丁 `0010` 的展开镜像）。

   ```bash
   cp <本仓路径>/doorbell/src/build.sh <本仓路径>/doorbell/src/README.md .
   ```

6. 赋予 `build.sh` 可执行权限（若从 Windows 挂载盘复制，可将新复制的普通源码文件设为 `644`）。

   ```bash
   chmod 755 build.sh
   ```

7. 使用上游现有配置 `rock-5b` 编译固件。若使用上游尚未合入配置的开发板（如 Radxa ROCK 5T），须另行准备 `configs/<设备>.conf` 后替换 `-d` 参数。如需同时启用 Armbian `echo mem` 深度挂起唤醒，保留 `--rk3588-suspend-wakeup`；无需时删去该参数。

   ```bash
   ./build.sh -d rock-5b -r RELEASE --msi-doorbell --rk3588-suspend-wakeup
   ```

结果：生成整片镜像 `RK3588_NOR_FLASH.img` 与 FIT 镜像 `workspace/<设备名>_EFI.itb`；`build.sh` 会自动向 `arm-trusted-firmware/` 与 `edk2/` 子模块应用补丁。若上游提交与覆盖文件存在差异，请按 `patch` 输出人工合并。

> 警告：保留启动项与设置时，仅替换 `0x100000` 起的 FIT 区域（`<设备名>_EFI.itb`）并读回校验。原因：上游说明指出变量区内容不打包进固件映像。但 `RK3588_NOR_FLASH.img` 是以 `NOR_FLASH_IMAGE.fd` 为底的 8 MB 整片镜像，`0x7C0000..0x7FFFFF` 为空白区域。整片刷写会擦空 `0x7C0000` 起的 UEFI 变量区。闪存布局见 `doorbell/src/README.md` 的 Flash layout。

### 在 UEFI 设置菜单中切换

1. 开机进入 `Device Manager` → `Rockchip Platform Configuration` → `ACPI / Device Tree`。
2. 选择 `GIC ITS for MSI (EL2 shim, experimental)` 设置 `ItsShimMode`，或选择 `MSI via MCU doorbells (experimental)` 设置 `AcpiMsiDoorbell`。
3. 选择模式取值（首次启用建议选择 `Next boot only`）：
   - `0`：`Disabled`（默认，关闭）。
   - `1`：`Enabled`（每次启动均启用）。
   - `2`：`Next boot only`（仅下次启动启用）。
4. 按 `F10` 保存，勿按 `F9`。
5. 执行完整重启使设置生效。

结果：MCU 门铃选项仅在 `--msi-doorbell` 构建中显示；当 EL2 ITS 垫片不为 `Disabled` 时，该选项变灰。

### 在 Windows 中切换与查询

以下脚本位于 `test/windows/`，须以管理员身份运行，且依赖同目录的 `uefivar.ps1`。`rock5t-mode.ps1` 仅切换 EL2 ITS 垫片，不修改 `AcpiMsiDoorbell`；若此前启用了 MCU 门铃方案，请先在 UEFI 设置菜单关闭 `AcpiMsiDoorbell`。

1. 进入 `test\windows` 目录。

   ```powershell
   cd test\windows
   ```

2. 按需在以下两种切换方式中二选一（请勿连续执行）：

   - **方式 A（仅开关垫片）**：设置 `ItsShimMode` 与 `hypervisorlaunchtype`，不改休眠与网卡注册表，也不自动重启。完成后须手动执行完整重启。

     ```powershell
     powershell -ExecutionPolicy Bypass -File its-shim-mode.ps1 -Mode on
     ```

   - **方式 B（一键切换垫片、休眠与 RTL8125 MSI）**：在虚拟化模式（`-Mode virt`）与 EL2 ITS 垫片 MSI 模式（`-Mode msi`）之间切换。本脚本依赖 **PowerShell 7（`pwsh`）**，执行后会在 **10 秒后自动重启**（可加 `-NoRestart` 抑制）。

     ```powershell
     pwsh -File rock5t-mode.ps1 -Mode msi
     ```

3. 重启后，无参数运行 `its-shim-mode.ps1`，确认各 PCI 设备的 `irqs=` 与 `msi=`。

   ```powershell
   powershell -ExecutionPolicy Bypass -File its-shim-mode.ps1
   ```

   结果：启用 MSI 时 NVMe 显示 `irqs=9 msi=9`；关闭时显示 `irqs=1 msi=0`。

4. 读取 `ItsShimStatus` 变量（Linux 下运行 `python3 -I test/armbian/shimstat.py`）。

   ```powershell
   powershell -ExecutionPolicy Bypass -File uefivar.ps1 -Name ItsShimStatus -Guid 10f41c33-a468-42cd-85ee-7043213f73a3
   ```

5. 读取 `MsiDoorbellStatus` 变量（80 字节）。

   ```powershell
   powershell -ExecutionPolicy Bypass -File uefivar.ps1 -Name MsiDoorbellStatus -Guid 10f41c33-a468-42cd-85ee-7043213f73a3
   ```

   结果：前 4 字节小端值为 `1` 表示门铃已启用；`2` 表示因 EL2 ITS 垫片运行而未启用。

   > 注意：仅当本次启动的 `AcpiMsiDoorbell` 为 `1` 或 `2` 时，固件才会发布 `MsiDoorbellStatus`；在关闭状态下读取返回变量不存在属正常现象。

### 无法启动时的恢复

1. 当选项为 `Next boot only` 时，重启一次即可回退至关闭状态。
2. 当 EL2 ITS 垫片因强制 VBS 无法进入系统时，在设置菜单中关闭垫片。
3. 当无法进入设置菜单时，按住恢复键上电进入 MaskROM，重新刷写 SPI flash。

## 目录结构

目录定位说明：

- **用户编译必用目录**：`its-shim/series/prereq/`、`its-shim/series/patches-on-upstream/`，以及 `doorbell/src/` 下的 `edk2-rockchip/`、`edk2-patches/`、`arm-trusted-firmware-patches/` 与 `build.sh`。
- **中文注释展开参考目录**：`its-shim/src/`（精确包含 23 个修改/新增文件）与 `doorbell/src/arm-trusted-firmware/`（补丁 `0010` 的展开镜像），用于代码审阅，编译时勿重复覆盖。
- **维护者构建脚本**：`doorbell/scripts/` 与 `its-shim/scripts/`，用于独立编译 PMU_M0、导出补丁、同步固件树及维护补丁系列。
- **验证与移植工具集**：`test/`（脚本索引与使用前提见 [test/README.md](test/README.md)）及 `notes/its/` 下的反汇编复现脚本。

| 路径 | 说明 |
|---|---|
| [doorbell/README.md](doorbell/README.md) | MCU 门铃方案说明：架构、门铃块、SiP 调用、编译开关、安全模型与实测汇总 |
| `doorbell/src/` | MCU 门铃与通用修复补丁镜像（含 TF-A 补丁 `0010`、可选唤醒补丁 `0011`、PMU_M0 固件、`edk2-patches/0001` 的 `ArmMmuLib` 修复、`edk2-patches/0002` 的 `MAIR_EL2` 修复、`OsIdentification.c` 及 `build.sh`） |
| `doorbell/scripts/` | 独立编译 PMU_M0、导出 TF-A 补丁与维护者同步固件树的脚本（支持原生 Linux 及 Windows Git Bash + WSL） |
| [its-shim/README.md](its-shim/README.md) | EL2 ITS 垫片设计文档（中文基准版）；英文版镜像位于 `its-shim/src/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShim-en.md` |
| [its-shim/series/README.md](its-shim/series/README.md) | EL2 ITS 垫片前置补丁（`prereq/`）与 5 个垫片补丁（`patches-on-upstream/`）的说明与基线 |
| `its-shim/src/`、`its-shim/scripts/` | EL2 ITS 垫片 23 个修改/新增文件参考镜像、补丁生成与离线构建检查脚本 |
| [notes/pcie-gica-reachability.md](notes/pcie-gica-reachability.md) | PCIe 主口写入通路实测与 EL2 ITS 垫片性能、兼容性实测记录 |
| [notes/gicv2m-mbi.md](notes/gicv2m-mbi.md) | GICv2m/MBI 直写方案（无法实现）的分析结论 |
| [notes/win-hal-v2m-analysis.md](notes/win-hal-v2m-analysis.md) | Windows 26100.9457 处理 MADT GIC MSI Frame 的反汇编结论 |
| [notes/its/win-hal-its-analysis.md](notes/its/win-hal-its-analysis.md) | Windows 26100.9457 初始化 GIC ITS 与 LPI 的反汇编结论 |
| [test/README.md](test/README.md) | 验证与移植工具集索引，涵盖 `test/armbian/`、`test/windows/`、`test/uefi/` 与 `test/host/` |

## 术语表

| 术语 | 含义 |
|---|---|
| GIC-600 | RK3588 使用的 Arm 中断控制器 |
| GICD、GICR、GICA | GIC 的 Distributor、Redistributor 与消息中断别名页 |
| SPI、LPI、INTID | 共享外设中断、经 ITS 产生的消息中断、GIC 中断号 |
| `GICD_SETSPI_NSR` | GICD 偏移 `0x40` 寄存器，写入 INTID 使对应 SPI 挂起 |
| PMU_M0 | RK3588 PMU 子系统中的 Cortex-M0 微控制器 |
| stage 2 | EL2 对 EL1 与 EL0 访问执行的第二级地址转换 |
| `EndOfDxe` | UEFI DXE 阶段结束事件；第三方驱动与操作系统加载器在此之后运行 |
| BL31 | 运行在 EL3 的安全固件（open TF-A 或 rkbin） |
| FACS | 固件 ACPI 控制结构，其中的 Hardware Signature 供操作系统校验休眠映像 |
| IORT、MADT、FADT、MCFG | ACPI 表：依次描述 ITS/SMMU 映射、中断控制器、平台标志与 PCIe 配置空间 |

## 致谢

感谢 Mario Bălănică（`edk2-rk3588` 维护者）提出 MCU 门铃方案的核心构想：为每个 SPI 在 DRAM 中按 GICv2m frame 布局预留门铃页、在 MADT 逐项声明，并由片上空闲 MCU 轮询转发至 `GICD_SETSPI_NSR`，从而在不占用 EL2 的前提下实现 PCIe MSI。

![Mario 提出 MCU 门铃构想的对话截图](assets/mario-mcu-doorbell-idea.png)
