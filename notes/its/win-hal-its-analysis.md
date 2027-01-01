# Windows ARM64 HAL 的 GIC ITS 与 LPI 行为

本文总结对 Windows 11 ARM64 内核 `ntkrnlmp.exe`（`10.0.26100.9457`，HAL 并入内核）的离线反汇编结论，作为 EL2 垫片的设计依据。

- 读者：维护者、核查 Windows ITS 行为的开发者。
- 复现工具：[win-hal-its-dump.ps1](win-hal-its-dump.ps1)（调用 `cdb.exe -z`）与 [win-hal-its-xref.py](win-hal-its-xref.py)（交叉引用与缓存指令扫描）。复现 `win-hal-its-dump.ps1` 须安装 Windows Debugging Tools（`cdb.exe`），并通过 `-Image` 指定目标 `ntkrnlmp.exe` 路径；复现 `win-hal-its-xref.py` 须安装 Python 包 `capstone` 与 `pefile`。脚本仅读取本地镜像与符号缓存，产物不入库。
- 限制：地址与结论对应 build `26100.9457`，其他版本未核实。
- 相关文档：PCIe 写入通路实测见 [../pcie-gica-reachability.md](../pcie-gica-reachability.md)；GICv2m/MBI 不可行结论见 [../gicv2m-mbi.md](../gicv2m-mbi.md)；Windows HAL 处理 MSI Frame 见 [../win-hal-v2m-analysis.md](../win-hal-v2m-analysis.md)。
- 关联方案：EL2 ITS 垫片（`ItsShimLib`）依据本文结论设计，见 [`../../its-shim/README.md`](../../its-shim/README.md)。

## 1. 结论

1. Windows 将 `GITS_CBASER`、`GITS_BASERn`、`GICR_PROPBASER` 与 `GICR_PENDBASER` 统一写为 Inner Shareable、Inner/Outer Write-Back（RaWa），不读固件属性，也不检查 GIC-600 勘误。
2. 读回仅校验 `InnerCache == 7` 与 `OuterCache ∈ {0, 7}`（GICR 另校验 PA）。不满足时调用 `KeBugCheck2(0x5C, ...)` 蓝屏；从不检查 Shareability，无降级到非缓存的回退路径。
3. 全部表与命令队列均以 `MmCached` 分配，经可缓存映射清零。
4. `HalpGic3*` 与 `HalpIts*` 代码段（`0x1404A7000`–`0x1404B1000`）中 DC/IC/SYS 指令数为 `0`，被调函数也不含缓存清理调用；屏障仅有 MMIO 前的 `dsb sy` 与轮询 `GITS_CREADR` 时的 `dmb ishst`。
5. 写入命令后在高 IRQL 下持锁轮询 `GITS_CREADR` 直至等于 `GITS_CWRITER`，无超时，也不检查 `Stalled`。

## 2. 基址寄存器与读回校验

| 寄存器 | 写入常量 | 字段取值 | 失败蓝屏码 |
|---|---|---|---|
| `GITS_CBASER` | `0xB8E0000000000400` | Valid=1，Inner/Outer WB RaWa，IS，Size=0（4 KB） | `0x5C`（`'Its '`, `0x1002`） |
| `GITS_BASERn`（Type 1/4） | `0xB8E0000000000400`，保留 `Type`/`Entry_Size`/`Page_Size` | 先清 `Page_Size` 请求 4 KB 再读回拼接 PA（兼容 64 KB）；两级表置 Indirect（位 62） | `0x5C`（`'Its '`, `0x1003`） |
| `GICR_PROPBASER` | `0x070000000000078E` | Outer/Inner WB RaWa，IS，IDbits=14（INTID 小于 32768） | `0x5C`（`'Gic3'`, `0x1001`, `0x70`） |
| `GICR_PENDBASER` | `0x0700000000000780` | Outer/Inner WB RaWa，IS，PTZ=0 | `0x5C`（`'Gic3'`, `0x1001`, `0x78`） |

对比：Linux 针对勘误 3588001 写入 `0x88...`（Non-shareable、Normal NC），与 Windows 相反。

仅当 `GICR_CTLR.EnableLPIs == 0` 时写入 GICR；若原为 `1`，读回校验仍然执行，PA 不符同样触发 `0x5C`。ITS 使能顺序为：清 `Enabled`、等 `Quiescent`、写 `CBASER`/`BASERn`、置 `Enabled = 1`。初始化时不写 `GITS_CWRITER`（仅 `HalpItsDeinitialize` 写 `0`）。

## 3. 内存分配与运行期写入方

全部对象经 `ExtEnvAllocatePhysicalMemory(..., CacheType = MmCached)` 分配后立即 `memset` 清零：

| 对象 | 大小 / 对齐 | 运行期写入方 |
|---|---|---|
| 命令队列 | 4 KB / 64 KB | CPU 写 32 B 命令 → `dsb sy` → 写 `GITS_CWRITER` |
| Device 表（一级或 L1） | 见下 | 一级：ITS；两级 L1：CPU 写表项后发 `MAPD` |
| Collection 表 | `(CPU 数 - HCC) × Entry_Size` 取整 | ITS（仅当 CPU 数大于 HCC 时分配） |
| Device 表 L2 页 | 4 KB / 4 KB | ITS（分配时 CPU 清零） |
| ITT（每 DeviceID） | 4 KB / 4 KB | ITS（分配时 CPU 清零） |
| LPI 属性表（共享） | 32 KB / 4 KB | CPU `strb` 后通常发 `INV`（LineState 位 2 置位时跳过） |
| Pending 表（每 CPU） | 4 KB / 64 KB | Redistributor（分配时 CPU 清零） |

级数判定：当 `(1 << (Devbits + 1)) < 0xFF000 / Entry_Size` 时使用一级表，否则使用两级表。RK3588 实测 `GITS_TYPER = 0x130001ef31`（`HCC = 0`、`Devbits` 字段 `15`、`Entry_Size = 8`），`65536 × 8 = 512 KB < 0xFF000`。因此，Windows 使用一级 Device 表并写 `BASER1`（Collection 表）。

## 4. 命令队列与格式

`HalpItsExecuteCommand` 在 HIGH_LEVEL 自旋锁内串行执行：读 `CREADR`（丢弃）、读 `CWRITER`、写 32 B 命令、更新 `CWRITER`（4 KB 回绕，保留 `Retry` 等位）、一直轮询 `CREADR`。队列中最多一条待处理命令。

| 命令 | 操作码 | 字段与时机 |
|---|---|---|
| `MAPD` | `0x08` | `DeviceID << 32`，事件数 `log2 - 1`，`V << 63 \| ITT_PA[50:8]` |
| `MAPC` | `0x09` | `V << 63 \| RDbase << 16 \| ICID`（ICID 为 CPU 下标） |
| `MAPTI` | `0x0A` | `DeviceID << 32`，`pINTID << 32 \| EventID`，`ICID` |
| `MOVI` + `SYNC` | `0x01`, `0x05` | 迁核时唯一发送 `SYNC` 的路径 |
| `INV` / `INVALL` | `0x0C` / `0x0D` | 改属性字节后发 `INV`；关机或休眠前发 `INVALL` |
| `INT` / `DISCARD` | `0x03` / `0x0F` | 软件触发与解绑 |

## 5. IORT、DeviceID 与接管前提

- IORT 必需：当缺少 IORT 时，`HalpItsDiscover` 直接返回，ITS 不注册。
- DeviceID 查找：`RID = bus << 8 | dev << 3 | func`。按段号匹配 Type 2（PCI Root Complex）节点，经 ID mapping（直连 Type 0 ITS Group 或经一级 SMMU Type 3/4）取得 `(DeviceID, ITS Identifier)`；该 ITS ID 必须与 MADT 中的 `GIC ITS ID` 一致。Flags（Single mapping）被忽略，不支持 Named Component（Type 1）。
- 接管前提（`HalpItsValidateIts`）：运行模式须为 `Native(0)` 或 `Hypervisor(3)`；`GITS_CTLR.Enabled == 0` 且所有 `GITS_BASERn.Valid == 0`；Type 1 BASER 恰为 1 个，Type 4 BASER 不超过 1 个；GICR 侧须 `EnableLPIs == 0`。
- 勘误与开关：唯一特判是 `GITS_IIDR == 0x00001070`（QDF2400，固定 ITT 16 B）；不读 `GICD_IIDR`，无 GIC-600 或 3588001 处理。`HalpGic3BootWithoutIts` 在本镜像中无写入点，恒为 `0`。
- LPI 判定：当 `HalpGic3LpiSupported` 为 `1` 时，跳过所有 MSI Frame；见 [win-hal-v2m-analysis.md](../win-hal-v2m-analysis.md)。

## 6. MSI 消息与 MMIO 访问范围

- MSI 消息：地址为 `ItsUnitBase + 0x10040`（`GITS_TRANSLATER`）；数据为 `EventID`（按 DeviceID 从 0 顺序分配，不是 LPI INTID）。
- ITS：仅永久映射控制帧首个 4 KB（`MmNonCached`），访问 `CTLR`/`IIDR`/`TYPER`/`CBASER`/`CWRITER`/`CREADR`/`BASER0..7`；崩溃转储范围 `HalpItsReadableRanges` 也在该 4 KB 内。CPU 不映射转换帧。
- GICR：v3 步长 `0x20000`。`RD_base` 页访问 `CTLR`/`TYPER`/`PROPBASER`/`PENDBASER`（无 ITS 时才使用 `SETLPIR`/`INVLPIR`/`INVALLR`）；`SGI_base` 页访问 `IGROUPR0`/`ISENABLER0`/`ICENABLER0`/`ISPENDR0`/`IPRIORITYR`/`ICFGR0..1`。
- 指令形态：全部为单寄存器 32 位或 64 位 `ldr`/`str`，无 `ldp`/`stp`。

## 7. 对 EL2 垫片的要求

仅在硬件上改为 Non-cacheable/NS 会触发 Windows `0x5C` 蓝屏。因此，EL2 垫片必须同时满足：

1. 截获每个 ITS 控制帧与每个 CPU `RD_base` 的首个 4 KB，写入硬件前改为 Non-shareable 与 Normal NC，读回时返回影子属性。
2. 在内存交付给 GIC 使用前，执行缓存维护（`DC CVAC`/`DC CIVAC` 到 PoC）。
3. 保证交接时 `GITS_CTLR.Enabled = 0`、`BASERn.Valid = 0`、`GITS_CWRITER = 0`、`EnableLPIs = 0`，并在 ACPI 中同步提供 MADT ITS 条目与 IORT。

完整设计与实测结果见 [`../../its-shim/README.md`](../../its-shim/README.md)。

## 术语表

| 术语 | 含义 |
|---|---|
| HAL | Windows 硬件抽象层；ARM64 下并入 `ntkrnlmp.exe`。 |
| PoC | 一致性点，所有观察者在此看到同一份内存数据。 |
| ITT | 中断转换表，将 EventID 映射为 LPI 与 Collection。 |
| HIGH_LEVEL | Windows 最高 IRQL，此级别下屏蔽全部中断。 |
