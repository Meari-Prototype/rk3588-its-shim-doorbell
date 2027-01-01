# RK3588 GIC ITS 的 EL2 垫片（`ItsShimLib`）

本文说明 `ItsShimLib` 的设计依据、实现、验证结果与限制，使未处理 Rockchip 勘误 3588001 的操作系统能够经 RK3588 的 GIC-600 ITS 使用 PCIe MSI 与 MSI-X。

- 读者：维护者、上游审阅者与核查 EL2 ITS 垫片设计的开发者。
- 适用平台：Radxa ROCK 5T（RK3588）。垫片默认关闭，仅在开发板上完成实机测试。
- 相关文档：仓库总览与编译步骤见 [../README.md](../README.md)；补丁系列见 [series/README.md](series/README.md)；Windows HAL ITS 分析见 [../notes/its/win-hal-its-analysis.md](../notes/its/win-hal-its-analysis.md)；PCIe 写入通路实测见 [../notes/pcie-gica-reachability.md](../notes/pcie-gica-reachability.md)。
- 英文版：本仓镜像位于 [`src/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShim-en.md`](src/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShim-en.md)（对应 `edk2-rk3588` 树中的 `edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShim-en.md`），与本文按节号对应。

## 1. 问题

### 1.1 硬件

- RK3588 TRM 第 11.1 节（[RKTRM] 第 1312 页）规定："According to the design of SOC, only support Non-shareable attribute of accesses to the LPI tables"。ITS 与 Redistributor 读写命令队列、设备表、集合表、ITT、LPI 属性表与挂起表时不窥探 CPU 缓存。
- `GITS_CBASER`、`GITS_BASER<n>`、`GICR_PROPBASER` 与 `GICR_PENDBASER` 按原值读回任意属性（含 Inner Shareable Write-Back，UEFI Shell 实测）。架构允许将这些字段固定为只读（[GIC] 12.19.1–12.19.2，第 811、814 页），但 RK3588 未采用。因此，软件无法从硬件得知这一限制。
- `GICR_TYPER.DirectLPI` 为 `0`（实测 `0x21`）。因此，LPI 属性表的修改仅能经 ITS 命令生效。
- Linux 通过 `CONFIG_ROCKCHIP_ERRATUM_3588001`（`its_enable_rk3588001()`，[LINUX]）将各表设为 Non-shareable、Inner Non-cacheable，并在内存交付给 GIC 前清理到一致性点（PoC）：命令（`its_flush_cmd()`）、属性表（`its_setup_lpi_prop_table()`、`lpi_write_config()`）、ITS 各表（`its_setup_baser()`、`its_alloc_table_entry()`）、挂起表（`its_allocate_pending_table()`）与 ITT（`its_create_device()`）。

### 1.2 Windows 的行为

离线反汇编与开发板实测观察到 Windows 11 ARM64（26100）的以下行为：

| 编号 | 行为 |
|---|---|
| W1 | 将 `GITS_CBASER`/`GITS_BASER<n>` 与 `GICR_PROPBASER`/`GICR_PENDBASER` 设为 Inner Shareable、Inner 与 Outer Write-Back。 |
| W2 | 读回上述寄存器。当 InnerCache 不是 Write-Back，或 OuterCache 既不是 0 也不是 Write-Back 时，以蓝屏 `0x5C` 停机。从不检查共享性字段，也没有降级到 Non-cacheable 的回退路径。 |
| W3 | 以可缓存属性分配全部表与命令队列并清零；GIC 与 ITS 代码中不含任何缓存维护指令。 |
| W4 | 写入命令后在高 IRQL 下轮询 `GITS_CREADR`，直至等于 `GITS_CWRITER`。轮询无超时，也不检查 `GITS_CREADR.Stalled`。 |
| W5 | 接管时要求 `GITS_CTLR.Enabled = 0`、所有 `GITS_BASER<n>.Valid = 0`、`GICR_CTLR.EnableLPIs = 0`，并要求 IORT 中的 ITS ID 与 MADT 一致。 |
| W6 | 以单寄存器 32 位或 64 位 `LDR`/`STR` 访问 GIC 寄存器。 |

因此，硬件无法直接透传 Non-cacheable（W2），也无法依赖 Windows 执行缓存维护（W3）。

### 1.3 缺少缓存维护时的结果

当命令队列维护关闭时，Windows 的第一条 ITS 命令（偏移 0 处的 `MAPC`，命令号 `0x09`）会使 ITS0 停顿（`Stalled = 1`）。GIC-600 错误记录 13 报告综合码 `0x010200`。Windows 会一直轮询 `GITS_CREADR`（W4），画面停在固件 logo。

因果验证：将这 32 字节清理到 DRAM 后写 `GITS_CWRITER` 并置位 `Retry`（[GIC] 12.19.5，第 819 页），10 ms 内 `GITS_CREADR` 由 `0`（`Stalled = 1`）变为 `0x20`（`Stalled = 0`）。这表明在清理前 ITS 读到的是过期数据。

### 1.4 采用 EL2 的原因

Windows 无法修改，GIC 一侧也没有可使访问保持一致的开关。位于操作系统与 GIC 之间的层级仅有 EL2。因此，经 stage 2 截获寄存器页，在 EL2 模拟访问、改写属性并执行缓存维护。代价：EL2 被垫片占用，运行期间无法运行 Hyper-V、VBS/HVCI 或 KVM（见第 14 节）。

## 2. 概览

```
TF-A (EL3) -> SEC (EL2, MMU 关): ItsShimInstall() -> ERET 到 EL1
UEFI / OS 加载器 / OS (EL1, stage 2 开)
   |-- 访问被截获 GIC 页  --> EL2 垫片（模拟、改写属性、缓存维护） --> GIC-600
   |-- SMC (PSCI)         --> EL2 垫片（跟踪 CPU_ON/挂起入口）      --> TF-A (EL3)
   |-- HVC / owner 6 SMC  --> EL2 垫片（厂商 hypervisor 调用）
```

| 文件 | 用途 |
|---|---|
| `ItsShimInstall.c` | SEC 安装、EL2 与 stage 2 页表、各核 EL2 初始化、向 DXE 发布的 HOB。 |
| `ItsShimTrap.c` | 陷入处理：MMIO 模拟、缓存维护、PSCI、厂商调用、panic。 |
| `ItsShimDecode.c/.h` | A64 load/store 解码器，用于 `ESR_EL2.ISV = 0` 的陷入。 |
| `AArch64/ItsShimVectors.S` | EL2 向量表、切换到 EL1、PSCI 入口、SMC 转发。 |
| `ItsShimInternal.h` | 内存布局、寄存器取值、日志与 panic 定义。 |
| `Include/Library/ItsShimLib.h` | 平台接口：模式变量、内存位置与 HOB。 |

库外模块：`PlatformLib/Rk3588Mem.c` 预留内存并发布 HOB；`AcpiPlatformDxe` 追加 IORT 与 MADT ITS 条目；`RK3588Dxe` 提供设置项、发布 `ItsShimStatus`、报告上次 panic，并在 ExitBootServices 时调用固件卷保护。

## 3. 安装

启动核在 SEC 的 `ArmPlatformInitialize()` 中调用 `ItsShimInstall()`，早于 DXE 与 OS 加载器启动 hypervisor 的时机：

1. MMU 已开启时直接返回，不写入任何内存。
2. 执行 `TakeOverShimMemory()`：清理并作废垫片内存，将上次状态（签名 `RKITSHIM`）复制到备份区，清空当前区。
3. 上次启动以垫片 panic 结束时，写入 `RKITSKIP` 并保留内存以供报告，直接返回（不检查 `ItsShimMode`）。
4. 读取 `ItsShimMode`；未启用时写入未启用记录（`RKITSOFF`）并返回。
5. 校验前置条件：EL2 进入、启动核序号合法、代码位于固件卷内、DRAM 区段已知、两 ITS 均支持物理 LPI（`GITS_TYPER.Physical`）；记录已实现的 `GITS_BASER<n>`、`DirectLPI` 与 `GICT_ERRIDR.NUM`（[GIC600] Table 4-55）。
6. 执行 `HandOverGic()`：任一 ITS 已使能或任一 Redistributor 已置位 `EnableLPIs` 时拒绝安装；对已关闭的 ITS 清除非零 `GITS_CWRITER` 与残留 `Valid` 位（写 `GITS_CBASER` 仅清零 `GITS_CREADR`，[GIC] 第 815 页）。
7. 建立 stage 2 页表并填充栈图案；诊断模式下清空 GIC-600 错误记录并开启 `GITS_FCTLR` 错误上报（`SIP` 保持 `0`，[GIC600] Table 4-38）。
8. 写状态并清理到 DRAM，调用 `ItsShimInitCpu()`，开启 EL2 MMU，执行 `TLBI ALLE1` 后 ERET 到 EL1。

第 8 步之前失败时不预留该内存；第 4 步起的返回点写入 `RKITSOFF`，由 `ItsShimPublishHob()` 在同次启动复制入 HOB 并清除。

## 4. 内存与保护

垫片使用 `0x08000000` 起 256 KB（OP-TEE `0x08400000` 下方 DRAM 顶部）。位置固定，以保持休眠内存图一致。固件卷之后的空隙不可用，U-Boot SPL 将 FIT 设备树紧接放在固件映像之后。垫片运行或保留 panic 记录时，`Rk3588Mem.c` 将该区标为 Reserved 并拆分原 RAM 区域。

| 偏移 | 大小 | 内容 |
|---|---|---|
| `0x00000` | 16 KB | 状态区（10,816 B，版本 6）：计数器、256 条日志（前 32 条保留）、前 32 次拒绝记录、各 ITS/核数据、panic 记录。 |
| `0x04000` / `0x06000` / `0x07000` | 8 / 4 / 4 KB | stage 2 L1（两表级联）、`0xC0000000`–`0xFFFFFFFF` L2、GIC 2 MB 区域 L3。 |
| `0x08000` / `0x18000` | 64 / 64 KB | EL2 stage 1 页表；每核 4 KB 未映射保护页与 4 KB EL2 栈。 |
| `0x28000` / `0x29000` | 4 / 4 KB | `0x00000000`–`0x3FFFFFFF` L2、垫片 2 MB 区域 L3。 |
| `0x2A000` / `0x2C000` | 8 / 16 KB | 每核 1 KB 异常栈；固件卷各 2 MB 块的 L3（4 张，使用 3 张）。 |
| `0x30000` | 9,472 B | 上一次启动的统计、日志与被拒绝访问记录副本。 |

EL2 代码原地执行于固件卷（`0x200000`–`0x6FFFFF`），运行期间保持预留。SEC 与 DXE 经 HOB（`gRK3588ItsShimHobGuid`，`ITS_SHIM_HOB_DATA`）传递状态。

- 垫片内存：stage 2 设为对 EL1/EL0 只读、不可执行（`S2AP = 01`，`XN = 10`）；读取保留供诊断工具使用。
- 固件卷：按 4 KB 页映射；在 ExitBootServices 时经 `ITS_SHIM_HVC_PROTECT_FIRMWARE`（见第 9 节）改为只读、不可执行。限制：在此之前 UEFI 与 OS 加载器运行于 EL1，固件卷仍可写。
- GIC DMA 与安全内存：EL2 stage 1 不映射 TF-A（前 2 MB）与 OP-TEE（`0x08400000` 起 16 MB）；垫片禁止操作系统将任何 GIC 表置于固件内存（TF-A、OP-TEE、垫片内存与固件卷，见第 6.2 节）。
- 隔离范围：垫片不是安全或隔离边界；不受 SMMU 约束的总线主设备仍可写入任意内存，隔离程度不低于未启用垫片时的默认状态。

## 5. 转换体制

两个转换体制均为 4 KB 粒度恒等映射。

### 5.1 EL2 stage 1

| 寄存器 | 值 | 说明 |
|---|---|---|
| `MAIR_EL2` | `0x44FF0400` | Attr0 Device-nGnRnE，Attr1 Device-nGnRE，Attr2 Normal WB，Attr3 Normal NC。 |
| `TCR_EL2` | `0x80823519` | T0SZ 25（39 位 VA，L1 起），WB，IS，4 KB，PS 40 位。 |
| `SCTLR_EL2` | `0x30C5183D` | M/C/SA/I 及 RES1；A=0，WXN=0，EE=0。 |
| `VTCR_EL2` | `0x80023558` | Stage 2：T0SZ 24（40 位 IPA），SL0 = 1（[ARM] D8.2，第 7884 页），WB，IS，4 KB，PS 40 位。 |
| `VTTBR_EL2` | 垫片基址 + `0x4000` | VMID 0。 |
| `HCR_EL2` | `0x80080003` | VM、SWIO（[ARM] 第 9152 页）、TSC、RW；IMO/FMO/AMO 为 0，中断与 SError 交由 EL1。 |

EL2 stage 1 将 DRAM（不含 TF-A 与 OP-TEE）映射为 Normal WB，将 `0xF0000000`–`0xFFFFFFFF` 映射为 Device-nGnRE 且不可执行。`ACTLR_EL2` 保持 TF-A 交接时的复位值 `0`，禁止非安全 EL1 写 IMP DEF 寄存器（[A76TRM] 13.6；[A55TRM] 3.2.6）；Linux 与 Windows 测试中 `Injected` 均为 `0`。

### 5.2 Stage 2 映射与属性

40 位 IPA 全空间映射为 Normal WB（`MemAttr = 0b1111`）、Inner Shareable、可读写，例外如下：

- 两个 ITS（`0xFE640000`、`0xFE660000`）与 8 个 Redistributor `RD_base`（`0xFE680000 + n * 0x20000`）的首个 4 KB 页：不映射以触发陷入。`GITS_TRANSLATER` 页与 `SGI_base` 页不截获，设备 MSI、SGI 与 PPI 不经过垫片。
- 垫片内存与固件卷：垫片内存始终只读、不可执行；固件卷按 4 KB 页建立，ExitBootServices 后改为只读、不可执行，无需 break-before-make（[ARM] D8.17.2 规则 RWHZWS，第 8048 页）。

Cortex-A55 与 A76 无 `FEAT_S2FWB`。当 stage 2 为 `0b1111` 时，内存类型与可缓存性沿用 stage 1（[ARM] D8.6.5.2，第 7986 页；Table D8-97，第 7985 页）；共享性取较宽者（Table D8-103，第 7989 页），仅增加一致性。本设计不经 stage 2 设 Non-cacheable，避免同页双属性与动态拆块。

### 5.3 处理器勘误与 I-cache 刷新

开发板处理器为 Cortex-A55 r2p0（`0x412FD050`）与 Cortex-A76 r4p0（`0x414FD0B0`）：

| 勘误 | 问题 | 处理 |
|---|---|---|
| A55 1530923 | 切换转换体制时推测 `AT` 缓存错配条目 | 不切换 EL1&0 体制；写完最终 `HCR_EL2`/`SCTLR_EL1` 后、`ERET` 前执行 `TLBI ALLE1`。 |
| A55 2441007、A76 4193800（CVE-2025-10263） | 广播 `TLBI` 后他核存储仍用旧转换 | 改权限在单核 ExitBootServices 时执行，仍补 `TLBI VALE1IS, XZR` 与 `DSB ISH`。 |
| A55 1131793 | 独占循环双非分配存储活锁 | 垫片独占循环中不含其他存储。 |
| A76 1791580、1946160 | LSE 原子指令序问题 | 仅使用 load/store exclusive，不使用 LSE。 |

A76 1165522 仅影响 r0p0–r2p0，不涉及 r4p0。当运行于 EL1 与 stage 2 下的 `ArmMmuLib` 拆分块映射时，`ArmReplaceLiveTranslationEntry` 会先关闭 MMU。此时 Cortex-A55 的推测取指可能污染 L1 指令缓存（L1I），导致 `DEBUG` 构建的 `ArmCpuDxe` 在热复位时偶发同步异常（`ESR 0x02000000`，`EC=0x00`）。因此，EDK2 须在重新开启 MMU 后执行 `ic iallu; dsb nsh; isb` 刷新 I-cache。对应补丁为 `../doorbell/src/edk2-patches/0001-UefiCpuPkg-ArmMmuLib-Invalidate-I-cache-after-re-ena.patch`。EL2 垫片下使用 `DEBUG` 构建必须应用该补丁，`RELEASE` 构建强烈建议一并应用。

## 6. 寄存器模拟

### 6.1 陷入与宽度校验

仅当 EL1/EL0 发生被截获页上的 stage 2 转换异常（非 `S1PTW`）且客户机为小端时，垫片模拟该访问；其余一律注入外部中止（见第 10.1 节）。出错 IPA 由 `HPFAR_EL2.FIPA` 与 `FAR_EL2` 页内偏移拼接（[ARM] 第 9423 页）。

当 `ESR_EL2.ISV = 1` 时，直接使用综合信息。当 `ISV = 0` 时，经 `AT S12E1R` 读出指令并由 `ItsShimDecode()` 解码（支持各寻址方式的 `LDR`/`STR` 及其字节/半字/符号变体、`LDP`/`STP`/`LDPSW`/`LDNP`/`STNP`；拒绝 SIMD&FP、独占、原子、非特权与字面量加载）。解码结果会与 `ESR.WnR`、`FAR_EL2` 页及 `FnV = 0` 交叉核对。全部开发板测试中 `Decoded` 均为 `0`。

寄存器宽度按 [GIC600] Table 4-35 与 Table 4-21 校验：仅允许单拍寄存器宽度（64 位寄存器允许 32 位半字访问，[GIC] 12.1.3，第 189 页）。下列偏移不转发给硬件：保留偏移、`GITS_BASER2`–`7`，以及 `DirectLPI = 0` 时的 Direct LPI 寄存器（`GICR_SETLPIR`/`CLRLPIR`/`INVLPIR`/`INVALLR`/`SYNCR`）。对这些偏移的读返回 `0`，写被忽略。当 `GICT_ERR0CTLR.UE = 1` 时注入外部中止（RK3588 上 `UE = 0`）。此类访问计入 `ReservedAccesses` 并记录前 32 条。实测每次启动固定 24 次，均来自操作系统探测 `GITS_BASER2`–`7`（Linux 写 0 后读；Windows 来自 `ntoskrnl.exe`，读两遍）。

不对齐访问不模拟。模拟后按 `ESR.IL` 前移 `ELR_EL2` 并清除 `SPSR_EL2.SS`（[ARM] D2.11.5.1 Table D2-21，第 7509 页）；当 `ISS.AR = 1` 时，在读取之后执行 `DMB SY`。

### 6.2 寄存器处理表

| 寄存器 | 写 | 读 |
|---|---|---|
| `GITS_CBASER`、`GITS_BASER0`–`1` | 当写入会使固件内存生效时拒绝（注入中止并计入 `Refused`）。否则将属性改写为 Inner NC、Outer 同 Inner、Non-shareable（掩码 `0x38E0000000000C00`，值 `0x0800000000000000`），原值存入影子，执行第 7 节维护。 | 返回硬件值，属性字段取自影子以通过 W2；Type、Entry_Size、Page_Size、Indirect 取自硬件。 |
| `GITS_BASER2`–`7` | 忽略（未实现）。 | 返回 `0`。 |
| `GICR_PROPBASER`、`GICR_PENDBASER` | 拒绝指向固件内存的写入，其余将属性改写为 Inner NC、Outer 同 Inner、Non-shareable（掩码 `0x0700000000000F80`，值 `0x80`），原值存入影子并执行第 7 节维护。记录共享的 `PROPBASER` 基址与 IDbits。当 `EnableLPIs = 1` 且指向固件内存时拒绝。 | 返回硬件值，属性字段取自影子以通过 W2。 |
| `GITS_CTLR` | 当 `Enabled` 由 `0` 变为 `1` 且硬件 `GITS_CWRITER` 超出已解析位置时，补做解析与清理。 | 转发。 |
| `GITS_CWRITER` | 解析并清理新命令、清理属性表后转发。越界偏移仍转发，记录位置停在最后合法偏移（[GIC] 12.19.5，第 819 页）。 | 转发。 |
| `GITS_CREADR` | — | 转发。`Stalled` 仅记录一次日志；64 位读与低半 32 位读均更新看门狗（见第 10.3 节）。 |
| `GICR_CTLR` | 置位 `EnableLPIs` 时校验两张表不在固件内存中，转发前清理两张表。 | 转发。 |
| `GICR_INVLPIR`/`INVALLR` | 本芯片不存在；若 `DirectLPI = 1` 则转发前清理属性表。 | — |
| 其他合法寄存器 | 转发。 | 转发。 |

每个 ITS 一把锁、所有 Redistributor 共用一把锁，保护影子值与硬件写入。`GITS_BASER<n>` 按操作系统页大小与硬件实际页大小（Windows 为 4 KB，Linux 为 64 KB）各检查一次固件内存重叠；第二次失败时在 ITS 关闭状态下重置为无效。当 `MAPD` 的 ITT 或间接表二级页位于固件内存中时，垫片在转发前 panic（原因 12）。

## 7. 缓存维护

所有维护均按物理地址清理到 PoC，仅限垫片映射的 DRAM，并以 `DSB SY` 结束。当 GIC 会写入某块内存时，使用清理并作废（`DC CIVAC`），避免 CPU 缓存中的干净行掩盖新数据或脏行逐出覆盖 GIC 写入。

| 内存 | 运行期写入方 | 动作 | 时机 | Linux 对应函数 |
|---|---|---|---|---|
| 命令队列 | CPU | `DC CVAC` 新命令 | 写 `GITS_CWRITER` 前；`Enabled` 0→1 补解析时 | `its_flush_cmd()` |
| | | 清理并作废整队列 | 写 `GITS_CBASER` 时 | |
| LPI 属性表 | CPU | 清理整表 | 每次写 `GITS_CWRITER`、置位 `EnableLPIs`、写 `INVLPIR`/`INVALLR` | `lpi_write_config()` |
| | | 清理并作废 | 写 `GICR_PROPBASER` 时 | `its_setup_lpi_prop_table()` |
| 设备表与集合表 | ITS | 清理并作废整表与二级页 | 置 Valid 写 `GITS_BASER<n>` 时 | `its_setup_baser()`、`its_alloc_table_entry()` |
| | | 清理一级项，清理并作废二级页 | 间接表 `MAPD`/`MAPC` | |
| ITT | ITS | 清理并作废 `2^EventIDbits * ITT entry size` | `V = 1` 的 `MAPD` | `its_create_device()` |
| 挂起表 | Redistributor | 清理并作废 | 写 `GICR_PENDBASER`、置位 `EnableLPIs` | `its_allocate_pending_table()` |

实测最长单次陷入耗时：Windows（IDbits 14，清理 24 KB）为 21.6–26.2 µs；Linux（IDbits 15，清理 56 KB）为 212.3–218.2 µs。当 `HCR_EL2.VM = 1` 时，EL1 执行的 `DC IVAC` 会升级为清理并作废（[ARM] D7.5，第 7842 页），操作系统不会丢弃 GIC 所需数据。

## 8. PSCI 与副核

当核由 `CPU_ON` 启动或从掉电挂起唤醒时，TF-A 在最高非安全异常级（EL2）进入入口（[PSCI] 6.4.1，第 83 页）。垫片置 `HCR_EL2.TSC = 1` 截获 SMC（不受 `SCR_EL3.SMD` 影响，[ARM] 第 2714 页）：

| 调用 | 处理 |
|---|---|
| `CPU_ON`（32/64） | 校验入口 4 字节对齐且位于 OS 可用 DRAM（否则返回 `INVALID_ADDRESS`）；校验 MPIDR 属于已知核（否则返回 `INVALID_PARAMETERS`）；占用目标核槽位（重入返回 `ON_PENDING`）。经 `AFFINITY_INFO` 确认目标核为 OFF 后，保存入口、context ID 与 `SCTLR_EL1.EE`，执行 `DSB ISH`，以垫片入口替换原入口并转发。目标核先设 `VBAR_EL2`/`TPIDR_EL2`，开启 EL2 MMU，运行 `ItsShimInitCpu()`，释放槽位，执行 `TLBI ALLE1` 后 ERET 至 EL1h（DAIF 屏蔽、MMU 与缓存关闭、`X0` 为 context ID，[PSCI] 6.4.3）。 |
| `CPU_SUSPEND`、`CPU_DEFAULT_SUSPEND`、`SYSTEM_SUSPEND`（32/64） | 入口保存、槽位校验与 ERET 处理与 `CPU_ON` 一致，使用独立恢复槽位，不校验入口（待机态传入 `0`）。当从掉电状态唤醒而无入口时，触发 panic（原因 13）。 |
| owning entity 6 快速调用 | 按第 9 节 HVC 规则处理。 |
| SDEI（`0xC4000020`–`0xC400003F`）、`FFA_SECONDARY_EP_REGISTER`（`0xC4000087`） | 返回 `NOT_SUPPORTED`，防止在 EL2 注册入口绕过垫片（RK3588 TF-A 未编入这两项服务）。 |
| 其他调用 | 按原样转发至 EL3。 |

TF-A v2.13.0–v2.15.0（`v2.16.0` 与 `lts-v2.14.15` 已修复）中，`psci_cpu_on()` 会先写入目标核的 `warmboot_ep_info`，再检查核是否关闭。向断电空闲的在线核发出 `CPU_ON` 时，TF-A 虽返回 `ALREADY_ON`，但该核唤醒后会进入垫片的 `CPU_ON` 入口。因此，垫片必须在持有槽位期间经 `AFFINITY_INFO` 确认目标核为 OFF（[PSCI] 5.1.5，第 34 页）。若无等待 `CPU_ON` 却进入该入口，垫片触发 panic（原因 14）。RK3588 TF-A 平台不含 `validate_ns_entrypoint`，因此入口校验仅能在垫片内完成。

代价：每次 `CPU_ON` 增加一次 SMC 查询。

被截获的 SMC 属于陷入异常，垫片跳过该指令并清除 `SPSR_EL2.SS`。高频的空闲 `CPU_SUSPEND` 陷入不计时、不回写统计。

## 9. Hypervisor 调用

垫片提供 SMCCC owning entity 6 快速调用（[SMCCC] 6.1，第 27 页），经 `HVC` 或 `SMC` 发出均可：

| 功能号 | 返回值 |
|---|---|
| `0x8600FF00` / `0x8600FF01` / `0x8600FF03` | Call Count `3`；UID `0xDF650F8A 0x2F48677F 0xADD42592 0xEB37B901`；Revision `6, 0` |
| `0xC6000000` 状态（SMC64） | `X0` 签名，`X1` 状态地址，`X2` 版本，`X3` 大小 |
| `0x86000001` 保护固件 | `0`；将固件卷设为只读、不可执行（幂等）。`RK3588Dxe` 在 ExitBootServices 时经 `SMC` 调用。 |
| `0x86000F00` 测试 panic / 其他 | 仅诊断模式有效 / 返回 `NOT_SUPPORTED`（`-1`） |

## 10. 故障、panic 与诊断

### 10.1 操作系统收到的异常

以下情形向 EL1 注入同步外部中止（`DFSC = 0x10`）或 Unknown reason 异常，按架构处理 `PAN`/`SSBS` 并计入日志：不模拟的访问；写入垫片内存；ExitBootServices 后写入固件卷；将 GIC 基址表指向固件内存；`UE = 1` 时的表外寄存器访问；其他意外 EL1/EL0 陷入。

### 10.2 Panic、复位与跳过

| 原因码 | 说明 |
|---|---|
| 1–4 / 5–8 | EL2 同步/IRQ/FIQ/SError 异常 / 低 EL 不应进入 EL2 的 SError、AArch32 异步、IRQ、FIQ |
| 9 / 10 | 测试调用（诊断模式） / 副核序号与 `MPIDR_EL1` 不符 |
| 11 | ITS 有待处理命令但超过 `ITS_SHIM_STUCK_PANIC_SECONDS`（10 s，诊断模式 2 s）未前进 |
| 12 | ITT 或间接表二级页位于固件内存 |
| 13 / 14 | 掉电挂起唤醒无入口 / 无进行中的 `CPU_ON` 却从 `CPU_ON` 入口唤醒 |

首个发生 panic 的核以 CAS 记录原因、`ESR`、`ELR`、`FAR` 与 `MPIDR`（异常时先切至每核 1 KB 异常栈），清理到 DRAM 后调用 PSCI `SYSTEM_RESET`。下一次启动在读取 `ItsShimMode` 前识别热复位记录，写入 `RKITSKIP` 并跳过垫片；`RK3588Dxe` 经串口与易失变量 `ItsShimLastPanic` 报告；再下一次启动恢复安装。

- 限制：panic 后跳过机制依赖 `SYSTEM_RESET` 与 TPL DDR 重新初始化后 DRAM 内容保留（rkbin v1.56 TPL 实测成立，其他 TPL 未验证）。
- 不实施硬件看门狗作为最后的处理：Windows 无常驻喂狗驱动；未触发 panic 的 EL2 死循环或与 ITS 无关的操作系统停止响应，需经断电重启、设置菜单或按住恢复键进入 MaskROM 恢复。

### 10.3 看门狗与诊断

64 位读或低半 32 位读 `GITS_CREADR` 时更新看门狗。当存在待处理命令且 2 s 无前进时，记录停顿命令一次；当 ITS 仍使能且 10 s 无前进时，触发 panic（原因 11）。该机制覆盖 Windows 无超时轮询（W4）与 Linux 1 s 超时后累计停顿的情况。

诊断模式（`ItsShimMode` 位 3）另行开启三项功能：采集 GIC-600 RAS 错误记录；对每个 ITS 首个映射执行 `GITS_OPR` Trial/Track 自检（[GIC600] 3.10.1，第 65 页）；2 s 看门狗即记录 GICT 错误与 `DC IVAC` 后的命令字并 panic。限制：EL2 上 `DC IVAC` 读到的是 DRAM 副本还是清理后的脏行未确认。

状态区位于垫片基址，上一次启动的副本位于 `+0x30000`。

## 11. 配置与状态

UEFI 变量 `ItsShimMode`（`UINT8`，`gRK3588DxeFormSetGuid`）配置垫片：位 1:0 为 `0` 关闭（默认）、`1` 开启、`2` 仅下次启动（DXE 早期改回 `0`）；位 3 为诊断位（设置菜单另提供 `0x09` 与 `0x0A`）。非法取值按关闭处理并被 DXE 复位为 `0`。切换模式需完整重启。

设置项帮助文本列出四项后果：开启期间无法使用 hypervisor（Hyper-V、VBS/HVCI、WSL2）；休眠映像不能跨模式恢复；Single Device ECAM 下不可见交换芯片后的总线；一次 panic 会使下一次启动跳过垫片。

### 11.1 `ItsShimStatus`

`RK3588Dxe` 每次启动发布 24 字节易失变量 `ItsShimStatus`（版本、状态、SEC 读取的模式值、详情）：

| 状态 | 含义 |
|---|---|
| 0 / 1 / 2 | 未运行 `ItsShimInstall()` / 运行中 / 关闭（`ItsShimMode` 为 `0` 或不存在） |
| 3 / 4 | 跳过（上次 panic，见 `ItsShimLastPanic`） / `ItsShimMode` 非法（已改回 `0`） |
| 5–12 | 5 MMU 已开；6 非 EL2；7 MPIDR 非法；8 代码不在 FV；9 ATAG 不可用；10 GIC 非预期；11 页表越界；12 ITS/LPI 已使能（详情附寄存器或地址） |

状态 1–4 已在开发板上实测触发。

## 12. ACPI

仅当 HOB 表明垫片运行、当前处于 EL1 且状态签名有效时，修改以下 ACPI 表：

- IORT（rev 0）：两个 ITS group（ID `0` 为 ITS0，ID `1` 为 ITS1）；每段一个 Root Complex 节点（段 0–1 映射 ITS1，段 2–4 映射 ITS0）。ITS 看到的 DeviceID 为不含段号的原始 RID，因此同一 ITS 下各段总线号不能重叠。发布前检查 `GITS_TYPER.Devbits`。CCA 为 `0`（与 DSDT `_CCA = 0` 一致），不支持 ATS，ID 映射的 `NumIds` 为总数减一（[IORT] Table 4–7、17）。Windows 11 与 Linux 6.12 均能解析 rev 0。
- MADT：追加两个类型为 `0xF`、长度为 20 字节的 GIC ITS 结构（[ACPI] 5.2.12.18，Table 5.42）。
- FADT：清除 `IAPC_BOOT_ARCH` 位 3（MSI Not Supported，[ACPI] 5.2.9.3，Table 5.11）。
- MCFG 设备 1 映射：在 Single Device ECAM 下基址加 `0x8000` 的段中，配置写以设备 1 发出，MSI 的 DeviceID 为 `(bus << 8) | 0x08`。ExitBootServices 时同步将 IORT 映射为 `bus << 8`（8 个 ID）→ `(bus << 8) | 8`。

当任一表安装失败时，垫片仍保持运行，但不向操作系统报告 ITS，设备使用 INTx。

同驱动另一项独立修改：对加 `0x8000` 偏移的单设备段，在 ExitBootServices 时关闭 iATU 出站区域 1（CFG1）。否则操作系统编号的设备 31 会落入 CFG1 并引发幽灵设备（RTL8125 会应答 Type 1 配置请求）；iATU 宏与 host bridge 共用 `Rk3588Pcie.h`。

## 13. 实证摘要

### 13.1 宿主机检查

| 检查项 | 结果 |
|---|---|
| 解码器对照 `objdump`（binutils 2.42） | 253,244 条编码 0 处不符；146 条 `objdump` 中止项均为 SIMD&FP（解码器拒绝）；5 处变异全部检出。 |
| 栈用量（含异常帧） | 最坏路径 1,040 B（编译器）/ 1,104 B（二进制），栈 4 KB；panic 路径 464 B，异常栈 1 KB。 |
| 状态区布局 | 编译偏移与读取工具一致。 |
| EL2 可达代码 | 35 个函数全部在本库内，无 FP/SIMD 指令，无间接跳转。 |

### 13.2 开发板实测

测试平台为 Radxa ROCK 5T（16 GB），使用 open TF-A（v2.15.0 快照与 v2.16.0）与 rkbin v1.56 BL31：

| 测试项 | 结果 |
|---|---|
| 垫片关闭（Linux 与 Windows） | 与未修改固件一致；Linux 在 EL2 启用 KVM，Windows NVMe 使用 INTx。 |
| Linux 设备树（Armbian）开启（模式 `0x01`/`0x09`，后者附带诊断） | 8 核处于 EL1；NVMe 使用 9 个 ITS MSI；EL2 栈最大 896–912 B，保护页完好。 |
| Linux ACPI（Debian 6.12，无 3588001 处理）开启 | 全核处于 EL1；IORT/MADT/FADT 合法；NVMe 使用 9 个 MSI-X（2 GiB 直读 871 MB/s），两块 RTL8125 各 1 个 MSI（双向 256 MiB 哈希一致）；热插拔 70 次无异常。 |
| Windows 11（26100.9457）开启 | 8 核，NVMe 使用 9 个 MSI，无 WHEA 错误，随机读 18,716 IOPS，重扫无幽灵设备。两块 RTL8125 与 RTL8852BE 设 `MSISupported = 1` 后分别分配 32、32、1 个 MSI，双向 256 MiB 哈希一致。但 RTL8852BE 驱动 `rtw89win` `0.0.12.22` 跳过消息中断资源，实际仍使用线中断。 |
| 厂商调用与保护 | HVC 与 SMC 均正常；ExitBootServices 后固件卷 1,280 页全部只读；EL1 写入固件卷与垫片内存均触发 SIGBUS 且内容不变。 |
| PSCI 与 TF-A `CPU_ON` 竞态 | 热插拔 30 轮 210 次通过；未知 MPIDR 返回 `-2`，5 类非法入口返回 `-9`。在 v2.15.0 快照下，启用检查返回 `-4` 且不复位，关闭检查触发 panic 14；在 v2.16.0 下，关闭检查也返回 `-4` 并唤醒 6,437 次无 panic。rkbin v1.56 下检查与 Windows 启动同样通过。 |
| 看门狗、panic 跳过与 `ItsShimStatus` | 人为使 ITS0 停顿约 10 s 后触发 panic 11 并复位跳过；模式 `0x0A`（仅下次启动并附带诊断）下测试 panic 保留 `ItsShimLastPanic`（原因 9）并跳过；`ItsShimStatus` 状态 1–4 均实测命中。 |
| MSI 压力 | 4,800 次亲和变更、8,396–8,398 条 ITS 命令、4 × 3.9 GB 直读、20,000 包无丢包、无停顿、无新 GIC 错误。 |

`GICD_TYPER2` 不经过垫片截获，操作系统探测时仍会在 GICT 记录 0 留下一条 `SYN_ACE_BAD`；`GITS_BASER2`–`7` 已由垫片应答，不再产生记录。

### 13.3 消融测试

通过测试开关逐项关闭功能并启动 Windows：

| 关闭项 | 结果 |
|---|---|
| 命令队列维护 / 全部维护与属性改写 | 第一条命令使 ITS 停顿，停在固件 logo（见第 1.3 节）。 |
| 属性表维护 | NVMe 首个 MSI 未被转换，Windows 重启。 |
| SMC 截获（不跟踪 PSCI） | 副核绕开垫片在 EL2 失败，仅单核运行，8 分钟进入桌面。 |
| 属性改写 / ITT / 设备与集合表 / 挂起表维护 | 单次启动正常；仍予以保留，以符合 TRM Non-shareable 要求并防范缓存换出覆盖 GIC 写入。 |

## 14. 已知限制

- 其他开发板支持：仅在 Radxa ROCK 5T 上验证，未在其他 RK3588 板或裁剪核与控制器的 RK3582、RK3583 上测试。
- Linux ACPI 压力测试：仅完成启动与基本负载测试；设备树测试仅证明自行处理 3588001 的内核不与垫片冲突。
- 隔离边界：非 GIC 总线主设备仍可写入垫片内存；ExitBootServices 前 EL1 固件代码可写入固件卷。
- panic 后跳过前提：依赖 DRAM 在热复位后保留内容；不实施硬件看门狗作为最后的处理。
- 虚拟化与休眠：垫片运行期间无法使用 Hyper-V、VBS/HVCI、WSL2 与 KVM；休眠映像不能跨模式恢复。
- `SYSTEM_SUSPEND` 唤醒：未启用可选 TF-A 唤醒补丁 `0011`（`--rk3588-suspend-wakeup`）时，RTC 闹钟无法唤醒深度挂起（`echo mem`）；启用 EL2 ITS 垫片并叠加补丁 `0011` 的唤醒尚未实测（MCU 门铃方案下已通过 RTC 与电源键唤醒，见 [../doorbell/README.md](../doorbell/README.md)）。
- GICv4、大端与特定 SMC：不模拟 GICv4；大端 EL1/EL0 访问注入中止；拒绝 SDEI 与 FF-A 副核入口。
- 安装后至 DXE 早期停止响应：“仅下次启动”尚未复位，需经设置菜单、panic 跳过或恢复键进入 MaskROM 恢复。

## 术语表

| 术语 | 含义 |
|---|---|
| EL2 ITS 垫片 | 安装在 EL2 的常驻组件，经 stage 2 截获 GIC 寄存器并维护缓存 |
| ITS | GIC-600 中断转换服务，将 MSI 写入转换为 LPI |
| LPI | INTID 从 8192 起的消息中断，属性与挂起状态存于内存 |
| ITT | 中断转换表，将 EventID 映射为 LPI 与 Collection |
| PoC | 一致性点，所有观察者在此看到同一内存数据 |
| IORT、MADT、MCFG、FADT | 描述中断重映射、GIC 结构、PCIe ECAM 与平台标志的 ACPI 表 |

## 参考文献

- [GIC] Arm IHI 0069G；[GIC600] Arm 100336 r1p6；[ARM] Arm DDI 0487 N.a；[ACPI] ACPI 6.5；[RKTRM] RK3588 TRM Part 1。
- [PSCI] Arm DEN 0022F.b（1.3）；[SMCCC] Arm DEN 0028 1.5 F；[IORT] Arm DEN 0049E.f。
- [A76] SDEN-885749 v34.0；[A55] SDEN-859338 v16.0；[A76TRM] 100798 r4p1；[A55TRM] 100442 r2p0。
- [LINUX] Linux 7.4-rc1，`drivers/irqchip/irq-gic-v3-its.c`；[TFA] TF-A v2.15.0 快照；[TFA216] TF-A v2.16.0。
