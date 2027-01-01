# RK3588 GICv2m/MBI 方案的实测结论

本文记录 RK3588 上 GICv2m/MBI 与 DWC iMSI-RX 方案不可行的实测依据与同时核实的平台事实，供后续研究参考。

- 读者：维护者、在 RK3588 上评估 MSI 方案的开发者。
- 相关文档：PCIe 写入通路实测见 [pcie-gica-reachability.md](pcie-gica-reachability.md)；Windows HAL 处理 MSI Frame 见 [win-hal-v2m-analysis.md](win-hal-v2m-analysis.md)；Windows HAL 处理 ITS 见 [its/win-hal-its-analysis.md](its/win-hal-its-analysis.md)。
- 可行方案：EL2 ITS 垫片（`ItsShimLib`）见 [`../its-shim/README.md`](../its-shim/README.md)；MCU 门铃方案（`PMU_M0`）见 [`../doorbell/README.md`](../doorbell/README.md)。

> 警告：不要为使用 MSI 而刷写 GICv2m/MBI 方案固件，也不要启用 MADT 的 `GIC MSI Frame` 选项。原因：PCIe 无法写入 GICA，启用后系统盘 NVMe 改用 MSI-X 会丢失全部中断。

## 1. 不可行的原因

| 路径 | 实测结论 | 依据 |
|---|---|---|
| PCIe → GICA（`0xFE610040`，`GICA_SETSPI_NSR`） | 不通；写入被静默丢弃，无 AER 或日志。 | [pcie-gica-reachability.md](pcie-gica-reachability.md) 第 4.1、4.3 节 |
| PCIe → GICD（`0xFE600040` 及其他寄存器） | 不通。 | [pcie-gica-reachability.md](pcie-gica-reachability.md) 第 4.1、4.3 节 |
| 改写 `PHP_GRF_ITS_TADDRn` 指向 GICA 页 | 写入被 ITS 旁路开关截获，仅产生 LPI，不产生 SPI。 | [pcie-gica-reachability.md](pcie-gica-reachability.md) 第 4.5 节 |
| DWC 内置 iMSI-RX | 段 2 未配置：`MSI_CTRL_ADDR`（`0x820`）与使能位写后恒读 `0`，写入落入 DRAM；TRM 无 iMSI 中断线。 | [pcie-gica-reachability.md](pcie-gica-reachability.md) 第 4.4 节 |

RK3588 的 PCIe 主口串接 GIC-600 ITS 旁路开关。未命中 `TADDRn` 的写入经 ITS ACE-Lite 主口进入互连，而该主口仅通往 DRAM 与 `SYSTEM_SRAM`。因此，PCIe 写入无法到达 GICA 别名页，GICv2m/MBI 在硬件层面不可行。

## 2. 已核实的平台与操作系统事实

| 项目 | 已核实结论 |
|---|---|
| `SPI Base` 语义 | 取值为 INTID，而非 SPI 序号。Linux `irq-gic-v2m` 按 `32–1019` 校验，Windows 位图从 INTID `32` 起编号。 |
| GIC-600 GICA 页 | `GICD_TYPER.MBIS = 1`；第 1 页 `0xFE610000` 仅 `0x040` `SETSPI_NSR`、`0x048` `CLRSPI_NSR` 及安全态 `0x050`/`0x058` 有效，`0x008` 为保留偏移。 |
| Flags 位 0 | `SPI Count/Base Select`：置 `1` 时 Windows 直接使用表中的 `SpiBase` 与 `SpiCount`，不映射也不读 `MSI_TYPER`（`0x008`）。Windows 从不读 `MSI_IIDR`（`0xFCC`）；Linux `irq-gic-v2m` 除 Graviton 外总会读取 `0xFCC`。 |
| `GICD_SETSPI_NSR` 无效条件 | 目标 SPI 属安全中断（且 NSACR 不允许）、SPI 不存在或已挂起时写入无效（IHI0069G §12.9.31）。SPI 必须属于 Group1NS 且配置为边沿触发。 |
| 主线 `mbi-ranges = <424 56>` | 存在冲突：RK3588 TRM 表 1-3 中 424–427 为 USB PHY、428 为 PMIC、429–430 为 TSADC/SARADC、431–432 为 TRNG、433–438 为 DDR/NPU 定时器与看门狗、439–453 为 probe 与 CRC，疑为将 SPI 序号误作 INTID [推断]。 |
| TRM Reserved 454–511 | 存在已接线中断：厂商内核将 INTID 468 用于 HDMI 输入、455 用于 `debug-signal`。 |
| DSDT 中断号 | 静态 DSDT `Interrupt()` 最大值为 `365`；`_PRT` 使用 `272–292`（段 0=292、1=287、2=272、3=277、4=282），均低于 `424`。 |
| SPI 非安全分组判定 | 当 `GICD_CTLR.DS = 0` 时，非安全态读 `GICD_IGROUPR14/15` 恒返回 `0`。正确方法是由 CPU 写 `GICA_SETSPI_NSR` 后读 `GICD_ISPENDR14/15`（实测 456、457 属于 Group1NS）。 |
| FADT `MSI_NOT_SUPPORTED` | `HalpInterruptIsMsiSupported` 不读取 FADT，仅依据是否注册了 Type 7（MSI）线；可被 Errata Manager 或 BCD `msi ForceDisable` 覆盖。 |
| `_OSC` 与 IORT | `_OSC` 不控制 MSI；IORT 无指向 MSI Frame 的节点类型，v2m 不依赖 IORT。 |
| 触发方式与上界检查 | Windows 在 `GICD_ICFGR` 中将 MSI 线设为边沿触发，但不检查 `SpiBase + SpiCount` 是否超出 `(ITLinesNumber + 1) * 32`；详见 [win-hal-v2m-analysis.md](win-hal-v2m-analysis.md)。 |

## 3. 上游注释“Windows 不满意”的原因

edk2 上游 `Madt.aslc` 中被注释的 MSI Frame 条目同样设置了 Flags 位 0。因此，失败原因不是 Windows 读取 `MSI_TYPER` 或 `MSI_IIDR`。

当 MADT 声明 Frame 且不含 ITS 时，Windows 判定整机支持 MSI。系统内置的 `stornvme` 与 `rk3588nvme` 的 INF 均包含 `MSISupported = 1`，系统盘会立即改用 MSI-X。由于 PCIe 无法写入 GICA，系统盘中断必然全部丢失；424–453 的接线冲突也可能同时存在 [推断]。

## 4. 相关文档与可行方案

本仓库不收录 GICv2m/MBI 实验补丁，仅保留硬件与操作系统分析结论。

- PCIe 写入通路实测：[pcie-gica-reachability.md](pcie-gica-reachability.md)
- Windows HAL 处理 MSI Frame：[win-hal-v2m-analysis.md](win-hal-v2m-analysis.md)
- EL2 ITS 垫片（`ItsShimLib`）：[`../its-shim/README.md`](../its-shim/README.md)
- MCU 门铃方案（`PMU_M0`）：[`../doorbell/README.md`](../doorbell/README.md)

## 术语表

| 术语 | 含义 |
|---|---|
| GICv2m / MBI | 向 `MSI_SETSPI_NS` 或 `GICD_SETSPI_NSR` 写入 INTID 以产生 SPI 的消息中断机制。 |
| GIC MSI Frame | MADT 中类型为 `0x0D` 的条目，描述 GICv2m 式门铃帧的地址与 SPI 范围。 |
| INTID | GIC 中断号；SPI 位于 32–1019，LPI 从 8192 起。 |
| iMSI-RX | DWC PCIe 控制器内置的 MSI 接收器，截获发往 `MSI_CTRL_ADDR` 的写入。 |
