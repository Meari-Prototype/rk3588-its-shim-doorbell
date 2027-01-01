# RK3588 PCIe 主口写入通路实测笔记

本文记录 Radxa ROCK 5T（RK3588）上 PCIe 设备写入的去向、可达与不可达的地址范围，以及 MSI 硬件通路仅能采用 ITS 的原因。

- 读者：维护者、在 RK3588 上实现 PCIe MSI 的开发者。

- 相关文档：GICv2m/MBI 不可行结论见 [gicv2m-mbi.md](gicv2m-mbi.md)；Windows HAL 处理 MSI Frame 见 [win-hal-v2m-analysis.md](win-hal-v2m-analysis.md)；Windows HAL 处理 ITS 见 [its/win-hal-its-analysis.md](its/win-hal-its-analysis.md)。
- 可行方案：EL2 ITS 垫片（`ItsShimLib`）见 [`../its-shim/README.md`](../its-shim/README.md)；MCU 门铃方案（`PMU_M0`）见 [`../doorbell/README.md`](../doorbell/README.md)。

## 1. 结论

1. 每组 PCIe 控制器的 AXI 主口后串接一个带旁路开关的 GIC-600 ITS。当写入地址命中 `PHP_GRF_ITS_TADDRn` 指定的 64 KB 页且页内偏移为 `0x40` 时，ITS 截获写入并产生 LPI。其余写入经 ITS 自身的 ACE-Lite 主口转发。
2. 该 ACE-Lite 主口在互连上仅通往 DRAM 与 `SYSTEM_SRAM`。GICD、GICA、GICR、`pd_bus` 外设、其他控制器 BAR/DBI、本控制器 DBI 与 ITS 控制帧均不可达。这些写入被静默丢弃，无 AER 或内核日志。
3. 改写 `PHP_GRF_ITS_TADDR0` 可将截获页移至任意 64 KB 页（如 GICA 页或 DRAM 页），原转换页随即不可达。截获的写入仅能变为 LPI，无法变为 SPI。
4. 段 2 的 DWC iMSI-RX 未配置（寄存器恒读 `0`，写入无效）；RK3588 TRM 中也不存在 iMSI 中断线。
5. DeviceID 等于总线上的 16 位原始 RID，控制器不替换段号。因此，同一 ITS 下各段总线号不能重叠。
6. `GITS_CBASER`、`GITS_BASERn`、`GICR_PROPBASER` 与 `GICR_PENDBASER` 对 Inner/Outer Shareable 与 Write-Back 均按原值读回，`GITS_FCTLR.DMA` 未实现（读回 `0`），`GICR_TYPER.DirectLPI` 为 `0`。硬件不向操作系统提示勘误 3588001。
7. 因此，RK3588 上的 MSI 硬件通路仅有 ITS。

## 2. 实验环境与方法

| 项目 | 取值 |
|---|---|
| 开发板与系统 | Radxa ROCK 5T（RK3588），Armbian `6.1.115-vendor-rk35xx` |
| GIC | GIC-600 r1p6（`GITS_IIDR = 0x0201743b`），`GICD_CTLR.DS = 0`，`GITS_TYPER = 0x130001ef31`（HCC=0，Devbits=16，ITT 表项 4 B） |
| ITS 分组（`msi-map`） | ITS0（`0xFE640000`，转换页 `0xFE650040`）：段 2、3、4；ITS1（`0xFE660000`，转换页 `0xFE670040`）：段 0、1 |
| SMMU | `mmu600_pcie` 关闭（`SMMU_CR0 = 0`，`GBPA = 0`，直通） |
| 被测设备 | 段 2 RTL8852BE（`0002:21:00.0`，RID `0x2100`，1 个 MSI）；以 `setpci` 改写 MSI 目标地址与数据，由 `iw scan` 触发约 40 次 MSI |
| 观察手段 | CPU 读回（DRAM 先执行 `dc civac`）、中断计数、`GITS_OPR`/`GITS_OPSR` 的 Trial（离线翻译）与 Track（检测写入到达） |

## 3. 硬件通路结构

```
PCIe RC AXI 主口（DeviceID = RID，经 AWUSER 传递）
   │
   ▼
ITS ACE-Lite 从口 ── 旁路开关：axaddr[34:16] == PHP_GRF_ITS_TADDRn ?
   │                  ├─ 是（且页内偏移 0x40）→ GITS_TRANSLATER → LPI → Redistributor
   │                  └─ 否 ──┐
   ▼                          ▼
ITS ACE-Lite 主口（ITS 也经此口读表与命令队列）
   │
   ▼
互连：仅通往 DRAM 与 SYSTEM_SRAM，寄存器空间均不通
```

依据：

- GIC-600 TRM 2.3：可选旁路开关按 `target_address` 截获转换页，其余流量经 ITS 的 ACE-Lite 主口转发。
- RK3588 TRM 11.1：`bypass_port 1`、`monolithic 0`、`its_count 2`；ITS 与 PCIe 同在 `pd_php`（35 位地址、128 位数据 DMA 从口），GICD 位于 `pd_bus`（32 位地址、64 位数据寄存器从口）。
- RK3588 TRM PHP_GRF（Part 1 第 829 页）：`PHP_GRF_ITS_TADDR0`（`0x28`，复位值 `0x0fe65`）与 `TADDR1`（`0x2C`，复位值 `0x0fe67`）即 ITS0、ITS1 旁路开关的 `target_address`，软件可改写。

## 4. 实测结果

### 4.1 基础对照

| 写入方 → 目标 | 结果 |
|---|---|
| 设备 → ITS0 转换页（`0xFE650040`） | 正常，中断计数增长 |
| CPU → GICA/GICD `SETSPI_NSR`（INTID 456） | `ISPENDR14` 置位，`CLRSPI` 后清零（456 属于非安全组） |
| 设备 → DRAM（`0xD0B0_0100` 与 `0x1_0DF7_4100`） | 目标双字写入成功 |
| 设备 → GICA / GICD `SETSPI_NSR`（INTID 456、457） | `ISPENDR14` 始终为 `0` |
| 设备 → 段 3 网卡 BAR（`0xF3200008`） | 寄存器值不变 |

### 4.2 Track/Trial 观测

| 操作 | 结果 |
|---|---|
| Trial：ITS0 `(0x2100, 0)` / `(0x2100, 0x1c8)` | 前者通过（LPI 8274，CPU7）；后者失败（未映射事件） |
| Trial：ITS1 `(0x2100, 0)` / `(0x1100, 0)` | 前者失败；后者通过（NVMe，LPI 8224） |
| Track：ITS0 `(0x2100, 0)`（正常扫描） | 到达，硬件送出的 DeviceID 为 `0x2100` |
| Track：ITS0 `(0x2100, 0x1c8)`（设备写 `0xFE650040`） | 到达且无中断，证实 Track 可捕获翻译失败的写入 |
| 双 ITS Track：设备写 ITS1 转换页 `0xFE670040` | 两 ITS 均未收到，旁路开关按组串接且不级联 |
| Track ITS0：设备写 GICA（`TADDR0` 未改） | 未收到 |

### 4.3 各类目标的可达性

同一轮实验由设备写入 `0x00005a5a`，CPU 读回后恢复原值：

| 目标 | 地址 | 结果 |
|---|---|---|
| DRAM（CMA，小于 4 GB） | `0xD090_0100` | 可写（正对照） |
| `SYSTEM_SRAM`（非安全区） | `0xFF0E_F040` | 可写 |
| `GICD_IPRIORITYR`（INTID 456–459） | `0xFE60_05C8` | 不可写 |
| `GICR`（CPU0）`IPRIORITYR4` | `0xFE69_0410` | 不可写 |
| `pd_bus` 外设：UART2 `SCR` | `0xFEB5_001C` | 不可写 |
| 段 3 控制器 DBI | `0xA_40C0_0820` | 不可写 |
| 段 2 控制器自身 DBI | `0xA_4080_0820` | 不可写 |
| ITS0 控制帧（`GITS_OPR` 低半） | `0xFE64_0028` | 不可写 |

全程无新内核日志，根口与设备 AER 状态清零，`CLIENT` 错误状态无变化。

限制：本实验仅测试非安全区 `0xFF0E_F040`；`0xFF000000`、`0xFF0F0000`、`0xFD600000`、`PMU_MEM`（`0xFF100000`）与安全 DRAM 未在本轮测试。

### 4.4 DWC 控制器的 iMSI-RX

- 段 2（DWC 5.60a）DBI 逻辑区可写（`MISC_CONTROL_1` 可读写），但 `MSI_CTRL_ADDR`（`0x820`）与各组使能（`0x828 + 12n`）写后恒读 `0`，置位 `DBI_RO_WR_EN` 后同样读 `0`。
- 当 `MSI_CTRL_ADDR` 指向 CMA 内存时，设备写入 `0x7` 直接落入 DRAM。iMSI 状态位未置位。
- RK3588 TRM 中每个 PCIe 控制器仅有 `err`、`legacy`、`msg_rx`、`pmc` 与 `sys` 五条中断线。TRM 未定义 iMSI 汇总位。

结论：段 2 未配置 iMSI-RX。限制：段 0 无设备，访问其 DBI 会使整机停止响应，未测试。

### 4.5 改写 `TADDR0` 的因果实验

两轮对照实验（负窗口前后均插入正对照），每个窗口约 1 秒：

| `TADDR0` | 设备写入地址 | 中断计数 | Track（ITS0） | 说明 |
|---|---|---|---|---|
| `0xfe65`（默认） | GICA `0xFE610040` | `+0` | 未到达 | — |
| `0xfe61` | GICA `0xFE610040` | 6 窗口 `+35`～`+48` | 到达 | 被截获为 LPI，而非 SPI |
| `0xfe61` | 原转换页 `0xFE650040` | `+0` | 未到达 | 移走后原转换页不可达 |
| `0xfe61` | `0xFE610044` / `0xFE610000` / `0xFE618040` | `+0` | 未到达 | 页内仅接受偏移 `0x40` |
| `0xfe65`（默认） | DRAM `0xD0B00040` | `+0` | 未到达 | DRAM 被写入 |
| `0x0d0b0` | DRAM `0xD0B00040` | `+37` | 到达 | DRAM 不变，截获优先于内存路由 |
| `0xfe61` | CPU 写 GICA `SETSPI_NSR` | — | — | `ISPENDR14` 正常置位与清零，旁路开关仅影响 PCIe |

### 4.6 DeviceID 的来源

默认段 2 的 `bus-range` 为 `0x20`–`0x2f`，RID 高 4 位恰与段号相同。使用 overlay 将 `pcie@fe170000` 设为 `bus-range = 0x50–0x5f` 与 `msi-map = 0x5000 → ITS0 0x5000`。变更后，设备枚举为 `0002:51:00.0`：

- Trial 与 Track：`(0x5100, 0)` 通过并命中，`(0x2100, 0)` 均失败或未命中。

结论：DeviceID 为总线上的 16 位原始 RID，控制器不替换段号。因此，同一 ITS 下各段须使用互不重叠的总线号。Windows 下的 `SINGLE_DEV` 与 IORT 设备 1 映射见 [`../its-shim/README.md`](../its-shim/README.md) 第 12 节。

### 4.7 表属性字段读回与 `GITS_FCTLR`

在 UEFI Shell（`GITS_CTLR = 0x80000000`、`GICR_CTLR = 0`）中实测：

| 寄存器 | 测试项 | 读回与含义 |
|---|---|---|
| `GITS_CBASER`（ITS0/ITS1） | WB + IS、WB + OS、NC + IS、Device-nGnRnE + IS、Inner/Outer WB + IS | 全部按原值读回 |
| `GITS_BASER0`（Type=1，8 B）/ `BASER1`（Type=4，2 B） | WB + IS、NC + IS、WB + OS | 按原值读回（只读字段保持） |
| `GICR_PROPBASER` / `PENDBASER`（CPU0） | WB + IS、NC + IS、WB + OS、Outer/Inner WB + IS（IDbits=15） | 按原值读回 |
| `GITS_FCTLR`（ITS0） | 写 `DMA`（bit 11） | 读回 `0`（未实现，ITS 仅经 ACE-Lite 主口访问内存） |
| `GITS_FCTLR`（ITS0） | `DCC`（31）、`AEE`/`CEE`/`UEE`（8/3/2） | 按原值读回 |
| `GICR_TYPER`（CPU0） | `0x21` | `PLPIS=1`、`DPGS=1`、`DirectLPI=0`（无 Direct LPI 寄存器） |

进入 Shell 时的初值如下：

- `GITS_CBASER` 为 `0`；`GITS_BASER0` 为 `0x0107000000000000`，`GITS_BASER1` 为 `0x0401000000000000`。
- `GICR_PROPBASER` 与 `GICR_PENDBASER` 保留上次 Linux 写入的值（`0x1_002A_008F`、`0x1_002B_0080`，`EnableLPIs = 0`）。

因此，启动代码不能假设这两个 Redistributor 寄存器处于复位值。

PCIe DBI 基址按 `0xA4_0000_0000 + 段号 × 4 MB` 分布；段 0–4 依次为 PCIE30X4、PCIE30X2、PCIE20L0（Wi-Fi）、PCIE20L1（RTL8125 #2）与 PCIE20L2（RTL8125 #1）。

### 4.8 Linux 下 NVMe 的 MSI-X 与 INTx 对照

使用金士顿 NV2 500 GB（无缓存，Gen3 x2），以 `O_DIRECT` 只读测试每项 10 秒：

| 测试项 | MSI-X（9 向量） | INTx（`pci=nomsi`） |
|---|---|---|
| 4K 随机读，1 线程，200 GB | 7,402 IOPS（135 µs） | 6,107 IOPS（164 µs） |
| 4K 随机读，1 线程，1 GB | 7,287 IOPS（137 µs） | 6,019 IOPS（166 µs） |
| 4K 随机读，8 线程，200 GB | 23,692 IOPS | 23,618 IOPS |
| 4K 随机读，32 线程，200 GB | 31,970 IOPS | 32,086 IOPS |
| 4K 随机读，32 线程，1 GB | 83,042 IOPS（8 核各 7%–16%） | 86,886 IOPS（全落 CPU0，65%） |
| 1 MB 顺序读，4 线程 | 1,508 MiB/s | 1,526 MiB/s |

单位换算：1 MiB/s = 1,048,576 B/s ≈ 1.049 MB/s（与仓库首页的十进制 MB/s 口径对应）。吞吐量受盘限制无差异。INTx 单线程延迟高约 29 µs（约 21%），完成中断全部集中在小核 CPU0 上。Windows 下记录的两种 NVMe `0x133` 蓝屏也均属 INTx 特有失败方式。

- 复现工具：`test/armbian/msiprobe/nvbench.c` 与 `run-nvbench.sh`。

## 5. MSI 硬件通路仅有 ITS 的原因

- GICv2m/MBI 不可行：PCIe 无法写入 GICD 或 GICA；改写 `TADDRn` 仅能产生 LPI，无法产生 SPI（见 [gicv2m-mbi.md](gicv2m-mbi.md)）。
- DWC iMSI-RX 不可行：段 2 未配置，TRM 无 iMSI 中断线，Windows 也无对应驱动模型。
- EL3 转发无事件源：LPI 恒为非安全 Group 1，iMSI 不存在，安全世界无法截获 MSI 事件。
- ITS 无硬件一致性开关：勘误 3588001 要求 Non-shareable，但 `GITS_FCTLR.DMA` 未实现，且寄存器按原值读回 Inner Shareable。
- 因此，在不修改 Windows 内核的前提下，使用 PCIe MSI 须采用 EL2 ITS 垫片（`ItsShimLib`）或 MCU 门铃方案（`PMU_M0`）。两种方案分别见 [`../its-shim/README.md`](../its-shim/README.md) 与 [`../doorbell/README.md`](../doorbell/README.md)。

## 6. 局限与复现

- 写入范围：仅从段 2 发起 32 位 MSI 写，未测突发写、64 位写与设备读。
- 丢弃层级：芯片未暴露互连译码日志；`GICT_ERR<n>CTLR` 复位值为 `0`，仅记录不上报。
- 属性观测：仅测试寄存器读回，未用总线分析仪观测实际事务属性；Redistributor 仅测试 CPU0。
- 复现脚本：位于 `test/armbian/msiprobe/`、`test/armbian/overlay/msi-seg2-bus50.dts` 与 `test/uefi/msi.nsh`。

> 警告：经 `/dev/mem` 访问外设前，先确认其时钟与电源已开启。访问无设备的段 0（`pcie@fe150000`）DBI 会使整机停止响应，需断电恢复。

> 警告：执行 DRAM 写实验前，先确认已取得小于 4 GB 的目标页，再启用设备写入，避免写入未预留地址。

## 术语表

| 术语 | 含义 |
|---|---|
| 旁路开关 | GIC-600 ITS 的可选部件：命中 `TADDRn` 的写入进入 ITS，其余经 ACE-Lite 主口转发。 |
| `TADDRn` | `PHP_GRF_ITS_TADDR0/1`，指定 ITS 旁路开关截获的 64 KB 页地址。 |
| RID | PCIe 请求者 ID：`bus << 8 \| dev << 3 \| func`。 |
| Track / Trial | `GITS_OPR` 的测试操作：Trial 离线翻译映射；Track 检测写入是否到达 ITS。 |
| GICA | GICD 第 1 页（`0xFE610000`），message-based SPI 的别名页。 |
