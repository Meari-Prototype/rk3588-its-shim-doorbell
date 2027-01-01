# Windows ARM64 HAL 处理 MADT GIC MSI Frame 的行为

本文总结对 Windows 11 ARM64 内核 `ntkrnlmp.exe`（`10.0.26100.9457`，HAL 并入内核）的离线反汇编结论，并记录 `VirtualRoot(1)` 模式的实机测试结果。

- 读者：维护者、核查 Windows GIC MSI Frame 行为的开发者。
- 限制：符号与结论对应 build `26100.9457`，其他版本未核实。
- 相关文档：PCIe 写入通路实测见 [pcie-gica-reachability.md](pcie-gica-reachability.md)；GICv2m/MBI 不可行结论见 [gicv2m-mbi.md](gicv2m-mbi.md)；Windows HAL 处理 ITS 见 [its/win-hal-its-analysis.md](its/win-hal-its-analysis.md)。
- 关联方案：MCU 门铃方案（`PMU_M0`）依据本文结论发布 MADT GIC MSI Frame，见 [`../doorbell/README.md`](../doorbell/README.md)。

## PDB 中的类型

```text
_GIC_MSIFRAME_ENTRY: +0 Type(u8) +1 Length(u8) +2 Reserved1(u16) +4 Identifier(u32)
                     +8 PhysicalAddress(u64) +0x10 Flags(u32) +0x14 SpiCount(u16) +0x16 SpiBase(u16)
_INTERRUPT_LINE_TYPE:    ... InterruptLineStandardPin = 2 ... InterruptLineMsi = 7
_INTERRUPT_LINE_SUBTYPE: None = 0, V2m = 1, Lpi = 2
_GIC3_DATA: +0x28 Mode(_HAL_EXTENSION_ENVIRONMENT) +0x30 InputLineCount +0x38 GsiBase +0x50 HalpGic3V2MLines
_HAL_EXTENSION_ENVIRONMENT: Native = 0, VirtualRoot = 1, VirtualMachine = 2, Hypervisor = 3, SK = 4
```

`_GIC_MSIFRAME_ENTRY` 与 ACPI `EFI_ACPI_6_0_GIC_MSI_FRAME_STRUCTURE` 逐字段一致。

## 1. 启用条件：`HalpGic3ValidateIoUnit`

- 当 `GICD_TYPER.LPIS`（bit 17）为 `1` 时，先置 `HalpGic3LpiSupported = 1`。
- 当 `Mode` 为 `Native(0)` 或 `Hypervisor(3)` 且 `HalpGic3ItsRequired == 0`（MADT 无 ITS 或 ITS 注册失败，如缺少 IORT）时，将 `HalpGic3LpiSupported` 清零。
- 当 `HalpGic3LpiSupported != 0` 时，`HalpGic3DescribeLines` 跳过全部 GIC MSI Frame。
- Hyper-V 根分区实测：在无 ITS 与 IORT 的固件下，根分区运行于 `Mode = VirtualRoot(1)`，开发板实测 `HalpGic3LpiSupported = 0`，GIC MSI Frame 仍然生效（NVMe 正常使用 9 个 MSI）。限制：`VirtualRoot(1)` 下该标志置零的具体指令路径未逐指令追查。

## 2. 解析与分配：`HalpGic3DescribeLines`

仅处理 `Type == 0x0D` 且 `Length >= 24` 的 MADT 子表：

- 当 Flags 位 0（`SPI Count/Base Select`）为 `1` 时，直接读取表中的 `SpiBase` 与 `SpiCount`，不映射也不访问 Frame MMIO。
- 当 Flags 位 0 为 `0` 时，映射 4 KB 并读取偏移 `0x008`（`MSI_TYPER`：`base = [25:16]`，`count = [9:0]`），读取后解除映射。
- 全函数不读取 `0xFCC`（`MSI_IIDR`），也不读取 PIDR 或 CIDR（与 Linux `irq-gic-v2m` 不同）。
- `SpiBase` 按 INTID 解释，与有线中断共用从 INTID `32` 起的位图；已分配的 INTID 会从有线中断中扣除。
- 位图按 `InputLineCount = (GICD_TYPER[4:0] + 1) * 32` 分配在栈上，而 Frame 搜索不检查 `SpiBase + SpiCount <= InputLineCount`。因此，固件须自行校验上界。

## 3. 消息生成、触发方式与总开关

- 消息生成（`HalpGic3GenerateMessage`）：当 `LpiSupported == 0` 且线号位于 SPI（32–1019）或 ESPI（4096–5119）内时，MSI 地址为 `PhysicalAddress + 0x40`，MSI 数据为 `line - GsiBase`（RK3588 上 `GsiBase = 0`，即 INTID）。当 `LpiSupported != 0` 时，采用 ITS（`ITS 基址 + 0x10040`）。
- 触发方式（`HalpGic3SetLineState`）：SPI 分支在 Latched 模式下将 `GICD_ICFGR` 对应两位设为边沿触发，不修改 `GICD_IGROUPR`（Group1NS 依赖 TF-A 默认配置）。
- 整机 MSI 开关（`HalpInterruptIsMsiSupported`）：默认取 `HalpMsiLinesRegistered`（注册过 Type 7 线即置 `1`），可被 Errata Manager 规则或 BCD `msi ForceDisable` / `FORCEMSI` 覆盖；不读取 FADT 的 `MSI_NOT_SUPPORTED`。

## 4. 结论

1. 当 Flags 位 0 置 `1` 时，Windows 不访问 GIC MSI Frame 的 MMIO，也不读取 `MSI_IIDR`（`0xFCC`）。
2. `SpiBase` 取值为 INTID；MSI 地址为 `Base + 0x40`，数据为 INTID。
3. 在无 ITS 与 IORT 的条件下，`Native(0)` 与 Hyper-V 根分区 `VirtualRoot(1)` 均实测 `HalpGic3LpiSupported = 0`，Windows 会使用 GIC MSI Frame；声明 ITS 与 IORT 时改用 ITS。
4. 当 MADT 声明 Frame 且不含 ITS 时，Windows 判定整机支持 MSI；INF 包含 `MSISupported = 1` 的驱动（`stornvme`、`rk3588nvme`）会在首次启动时自动改用 MSI-X。
5. 上游 `Madt.aslc` 注释条目已置 Flags 位 0，其失败原因不是读取 `MSI_TYPER` 或 `MSI_IIDR`，见 [gicv2m-mbi.md](gicv2m-mbi.md) 第 3 节。
6. 不修改固件的 Windows 侧回退命令（当前启动项的 `<条目>` 常见取值为 `{current}`）：

```cmd
bcdedit /set {<条目>} msi ForceDisable
```

相关分析见 [its/win-hal-its-analysis.md](its/win-hal-its-analysis.md) 与 [gicv2m-mbi.md](gicv2m-mbi.md)。

## 术语表

| 术语 | 含义 |
|---|---|
| GIC MSI Frame | MADT 中类型为 `0x0D` 的条目，描述 GICv2m 式门铃帧。 |
| INTID | GIC 中断号；SPI 位于 32–1019，ESPI 位于 4096–5119。 |
| `VirtualRoot` | Windows HAL 运行于 Hyper-V 根分区时的环境模式（取值 `1`）。 |
| GSIV | ACPI 的全局系统中断号。 |
