# MCU 门铃方案：不占用 EL2 的 RK3588 PCIe MSI 固件实现

本文档说明在 RK3588 上由 PMU Cortex-M0 微控制器转发 PCIe MSI 的固件设计、接口、安全边界与实机验证结论。

- 读者：维护者与审阅固件改动的开发者。
- 适用平台：Radxa ROCK 5T（RK3588）、已应用 `its-shim` 补丁并叠加本仓 `doorbell/src/` 文件的 `edk2-rk3588` 源码树、open TF-A（默认子模块）、Windows 11 ARM64（26100.9457）。
- 状态：已完成 Linux（含可选 TF-A 唤醒补丁下的 RTC 与电源键深度挂起唤醒）与 Windows 11 ARM64（含 Hyper-V 与 `VBS=2`、S4 休眠恢复）实机验证。
- 相关文档：仓库总览见 [../README.md](../README.md)；EL2 ITS 垫片见 [../its-shim/README.md](../its-shim/README.md)；GICv2m/MBI 不可行结论见 [../notes/gicv2m-mbi.md](../notes/gicv2m-mbi.md)；Windows HAL 处理 MSI Frame 见 [../notes/win-hal-v2m-analysis.md](../notes/win-hal-v2m-analysis.md)。

## 问题与方案

- 门铃字：门铃块中的 32 位内存字。设备写入非 0 值后，PMU_M0 将其写回 0 并向 GICD 写入对应 INTID。
- 门铃块：固件在 DRAM `0x07FC0000` 预留的 256 KB 内存（`EfiReservedMemoryType`），包含 1 页状态页与 56 个槽位页。
- PMU_M0：RK3588 PMU 子系统内的 Cortex-M0 微控制器（Armv6-M）。
- SiP 调用：经 `SMC` 指令进入 EL3、由芯片平台提供的固件服务。

当 Windows 在 RK3588 上直接使用 GIC-600 ITS 时，ITS 读写 LPI 表不窥探 CPU 缓存（Rockchip 勘误 3588001），系统会停止响应。开发板实测确认 PCIe 写入仅能到达 DRAM 与 SYSTEM_SRAM，无法到达 GICA 或 GICD 的 `SETSPI_NSR`，因此 GICv2m/MBI 直写方案无法实现（见 [../notes/gicv2m-mbi.md](../notes/gicv2m-mbi.md)）。

`ItsShimLib` 通过常驻 EL2 代做缓存维护，但占用 EL2 会导致 Hyper-V、VBS/HVCI、WSL2 与 KVM 无法运行。MCU 门铃方案由 PMU_M0 轮询 DRAM 门铃字并代写 `GICD_SETSPI_NSR`，不占用 EL2，也不占用 A55/A76 核。

### 执行流程

1. BL31 初始化时保持 PMU_M0 复位，保存 SYSMEM 防火墙全部 52 个寄存器的读回值，清除复位保持位。
2. BL31 将参数区为 0 的 PMU_M0 固件复制至 SYSTEM_SRAM 安全区 7（`0xFF0F0000..0xFF0FFFFF`），并设置取指与片上 RAM 重映射窗口。
3. 当 `AcpiMsiDoorbell` 为 `Next boot only` 时，`RK3588Dxe` 在 DXE 早期将其恢复为 `Disabled`，本次启动仍启用本方案。
4. `EndOfDxe` 时，`AcpiPlatformDxe` 依次调用 `VERSION` 校验版本（不低于 1.1）、持久化 `Next boot only` 的改写、分配门铃块并调用 `START`。
5. PMU_M0 轮询 55 个门铃字；读到非 0 值后，依次执行写回 0、`dsb`、读回同一门铃字、向 `GICD_SETSPI_NSR` 写入 INTID。
6. 固件确认状态页签名 `MSDB` 与心跳递增，并逐槽完成自检（写门铃字、确认清零、确认 SPI 挂起）。
7. 自检通过后，固件在 ACPI MADT 中追加 55 个 GIC MSI Frame（类型 `0x0D`，`Flags bit0 = 1`，`SPI Count = 1`），清除 FADT 的 `"MSI Not Supported"`，不发布 IORT 与 GIC ITS。
8. 任一步失败时，固件先调用 `STOP`；仅当 `STOP` 返回 0 时释放门铃块，否则保留 `EfiReservedMemoryType` 并保持 MADT 不变。
9. `AcpiPlatformDxe` 与 `RK3588Dxe` 在 `EndOfDxe` 调用 `SEAL` 锁定 `START`，随后调用 `STATUS` 并将结果写入 `MsiDoorbellStatus`。
10. 只要以 `--msi-doorbell` 编译，ACPI 启动均发布包含 MADT、IORT、ITS 垫片与门铃状态的 FACS Hardware Signature。

先写回 0 再触发 SPI 的顺序使清零之后的写入在下一轮重新触发中断。读出与写回 0 之间的写入合并为一次中断，符合边沿触发 MSI 的语义。

## 架构与门铃块布局

### PMU_M0 选型与地址窗口

open TF-A 不使用 PMU_M0，Linux 将其时钟标为 `CLK_IS_CRITICAL`，PD_PMU1 在挂起（power mode 1）期间保持供电，且 `pmu1_sgrf_soc_con9..12` 的偏移可由 TF-A 宏确定。NPU_M0 所在电源域复位后断电；DDR_M0 被 rkbin 用于 DDR 调频且被 TF-A 设为安全。限制：厂商 Linux AMP 配置同样使用 PMU_M0，两者不能同时启用。

下表为 PMU_M0 的地址重映射配置（依据 RK3588 TRM 第 9.5.2 节表 9-3，重映射在下一次软复位后生效）：

| 窗口 | 控制寄存器 | MCU 地址 | 目标物理地址 | 用途 |
|---|---|---|---|---|
| 取指窗口 | `pmu1_sgrf_soc_con9` = `0xFF0F` | `0x00000000` 起 | `0xFF0F0000` | 安全区 7 中的代码与参数区 |
| 片上 RAM 窗口 | `pmu1_sgrf_soc_con10` = `0xFF0F` | `0x20000000` 起 | `0xFF0F0000` | 栈顶 `0x20010000`（区 7 末尾 1 KB） |
| 可重映射外设窗口（Device） | `pmu1_sgrf_soc_con12` = `0x07FC` | `0xA0000000` 起 | `0x07FC0000` | DRAM 门铃块（无合并、不经缓存） |
| 固定外设窗口 | 无 | `0x40000000`～`0x5FFFFFFF` | `0xF0000000` 起 | `GICD_SETSPI_NSR` 位于 `0x4E600040` |

当使用片外 RAM 窗口 `con11`（Normal 属性）时，写入可能被缓冲或合并，影响清零与触发的顺序。因此，本方案使用 Device 属性的 `con12` 窗口，且不启用 TCM 与缓存。开发板实测确认 `con12` 直通 DRAM，且 `0x4E600040` 的 32 位写入有效。

### 门铃块布局（`0x07FC0000..0x07FFFFFF`）

门铃块位于紧邻 `ITS_SHIM_BASE`（`0x08000000`）之下的 64 KB 对齐 DRAM。非安全 SYSTEM_SRAM（`0xFF001000..0xFF0EFFFF`）用于视频解码器行缓存，无法放置门铃块；DRAM 门铃块可通过 UEFI 内存图保护，且不依赖设备树。

| 页号 | 内容 |
|---|---|
| 第 0 页（状态页） | 签名 `MSDB`、版本（`2`）、心跳（每轮加 1）、已转发次数、拒绝次数、标志（bit0 为 1 表示安全访问 GICD）、首个 INTID、槽数、槽掩码、故障 PC |
| 第 `i+1` 页（槽 `i`） | 4 KB 伪 GICv2m Frame：门铃字在页内 `0x40`（`MSI_SETSPI_NS`），对应 `INTID = 456 + i` |

- 共 56 个槽位（INTID 456～511）；槽 12（INTID 468，连接 HDMI 输入）禁用，实际发布 55 个 Frame。
- PMU_M0 参数区位于镜像偏移 `0x40..0x6F`（由 `msi_doorbell_abi.h` 定义）；镜像大小约 572 字节（上限 4 KB，具体以当前工具链构建输出为准），无 `.data` 与 `.bss` 段。
- 与 ACPI 6.5 第 5.2.12.16 节的差异：槽页不包含 `MSI_IIDR` 等只读寄存器；本方案依赖 `Flags bit0 = 1` 且 Windows 26100.9457 不读取这些寄存器。

## 编译与开关选项

### 构建命令

上游 `edk2-rk3588` 不含 `msi-doorbell` 分支。`doorbell/src/edk2-rockchip/` 叠加了 `ItsShimLib` 引用与互斥逻辑，须先应用 `its-shim` 补丁再覆盖本目录文件。完整准备步骤见 [../README.md](../README.md) 中的路径 2。

1. 在 Linux 或 WSL 中安装 `edk2-rk3588` 基础依赖与 `arm-none-eabi-gcc`（Ubuntu/Debian 为 `gcc-arm-none-eabi`，也可用 `M0_CROSS_COMPILE` 指定其他 Armv6-M 工具链）。
2. 在已按路径 2 准备好的 `edk2-rk3588` 根目录构建仅含 MCU 门铃方案的发布版固件（以下以 `rock-5b` 为例；Radxa ROCK 5T 等尚未合入上游的开发板须另备 `configs/<设备>.conf` 后替换 `-d` 参数）。

   ```bash
   ./build.sh -d rock-5b -r RELEASE --msi-doorbell
   ```

3. 需同时启用 Armbian `echo mem` 深度挂起唤醒时，追加 `--rk3588-suspend-wakeup`。该编译开关默认关闭，可在不加 `--msi-doorbell` 时单独启用；但补丁 `0011` 仍须在 `arm-trusted-firmware-patches/` 中随 `0010` 之后一并应用。

   ```bash
   ./build.sh -d rock-5b -r RELEASE --msi-doorbell --rk3588-suspend-wakeup
   ```

4. 需在运行时观察 TF-A 串口日志时，追加 `--msi-doorbell-runtime-log`（与 `-r DEBUG` 相互独立）。

   ```bash
   ./build.sh -d rock-5b -r DEBUG --msi-doorbell --msi-doorbell-runtime-log
   ```

约束与保护：

- `--msi-doorbell` 仅支持 open TF-A（与 `--open-tfa false` 互斥）且要求 `SPD=none`；恢复时整组写回 SYSMEM 防火墙，会覆盖 OP-TEE 等安全负载的运行时修改。
- 两种运行时串口配置使用独立的 TF-A 编译目录（`build-msi-doorbell-log0` 与 `build-msi-doorbell-log1`；叠加 `--rk3588-suspend-wakeup` 时追加 `-suspend-wakeup` 后缀），避免目标文件混用。
- 为防止 BL31 含本服务而 EDK2 未执行 `SEAL`，`build.sh` 在编译前删除旧的 `RK3588_NOR_FLASH.img`。
- `build.sh` 拒绝通过环境变量、`--tfa-flags` 或 `MAKEFLAGS`、`GNUMAKEFLAGS`、`MFLAGS` 隐式开启本服务。
- 编译 TF-A 前，`build.sh` 以 `patch -R --dry-run --fuzz=0` 校验补丁 `0010`；编译后按 `bl31.elf` 符号核对服务是否存在。
- 补丁标记文件记录补丁内容的 SHA-256 摘要，避免原地修改补丁后未重新应用。
- `-r DEBUG` 构建额外清零安全区 7 空闲区、写入清零标记（`0xFF0FFBF8..0xFF0FFBFC`），并在 BL31 初始化时输出且核对 52 个 SYSMEM 防火墙寄存器。
- 未使用 `--msi-doorbell` 时，BL31 不包含本服务，设置菜单移出该项，固件不发布 FACS。

> 警告：使用串口 KD 调试 Windows 内核时，不要启用 `--msi-doorbell-runtime-log`。TF-A 运行时日志与 KD 共用 UART2，输出交错可能导致 KD 断开。

### 设置项 `AcpiMsiDoorbell`

位置：`Device Manager` → `Rockchip Platform Configuration` → `ACPI / Device Tree`（`MSI via MCU doorbells (experimental)`，GUID `10f41c33-a468-42cd-85ee-7043213f73a3`）。当 `ItsShimMode` 非 `Disabled` 时，该项变灰。

| 取值 | 选项名 | 含义 |
|---|---|---|
| `0` | Disabled | 关闭（默认） |
| `1` | Enabled | 每次启动均启用 |
| `2` | Next boot only | 仅下次启动启用。`RK3588Dxe` 在早期恢复为 `0`；`AcpiPlatformDxe` 在 `START` 前通过 `ROCKCHIP_NV_STORAGE_SYNC_PROTOCOL` 持久化改动 |

### 状态变量 `MsiDoorbellStatus` 与 FACS

当本次启动的 `AcpiMsiDoorbell` 为 `1` 或 `2` 时，固件发布同名 GUID 易失变量 `MsiDoorbellStatus`（80 字节，结构 `MSI_DOORBELL_STATUS_DATA`）：

| `Status` | 含义 | `Detail` |
|---|---|---|
| `1` | 已在 MADT 中加入 Frame | `0` |
| `2` | 本次启动启用了 EL2 ITS 垫片 | `0` |
| `3` | GICD 不支持 MBIS 或目标 SPI 未实现 | `GICD_TYPER` |
| `4` | 门铃块分配失败 | `EFI_STATUS`（错误置 bit31） |
| `5` | `START` 失败 | 返回值 `-2`～`-6` |
| `6` | PMU_M0 未运行 | `1` 未写入签名；`2` 心跳不增长 |
| `7` | 自检失败 | `步骤 << 16 \| 槽号`（1 未清零；2 未挂起；3 被拒绝） |
| `8` | MADT 更新失败 | `EFI_STATUS` |
| `9` | MADT 已有 GIC MSI Frame 或 GIC ITS | `EFI_STATUS` |
| `10` | BL31 无本服务或版本不符 | `VERSION` 返回值 |
| `11` | `Next boot only` 的改写无法写入存储介质 | `EFI_STATUS` |

下表为 `MsiDoorbellStatus`（`MSI_DOORBELL_STATUS_DATA`）的字段布局；新字段仅在末尾追加，读取方按变量长度判断版本（80 字节含全部字段）：

| 偏移 | 字段 | 含义 |
|---|---|---|
| `0` | `Status` | 见上节 `MsiDoorbellStatus` 状态码表 |
| `4` | `Detail` | 见上节 `MsiDoorbellStatus` 状态码表 |
| `8` | `BlockBase` | 门铃块物理地址（`UINT64`） |
| `16` | `FirstIntid` | 槽 0 对应的 INTID |
| `20` | `FrameCount` | 已加入 MADT 的 Frame 数量 |
| `24` | `McuFlags` | 状态页标志；bit0 为 1 表示 PMU_M0 以安全访问写 GICD |
| `28` | `McuFault` | 状态页记录的故障 PC |
| `32` | `StopResult` | 失败路径上 `STOP` 的返回值（0 或 -6）；非 0 时门铃块保持预留 |
| `36` | `SealResult` | `SEAL` 的返回值，正常为 0 |
| `40` | `TfaResult` | `STATUS` 的返回值，正常为 0；服务版本低于 1.2 时为 1 |
| `44` | `TfaFlags` | `STATUS` 返回的标志位（`x1[15:0]`） |
| `48` | `StopTimeouts` | 停止超时次数 |
| `52` | `IdleTimeouts` | 总线空闲超时次数 |
| `56` | `Sram7Changed` | 本次启动区 7 读回不符的字数（调试版） |
| `60` | `Sram7First` | 本次启动区 7 首个不符字的地址（调试版） |
| `64` | `Sram7PrevFirst` | 上一次启动区 7 首个不符字的地址（调试版） |
| `68` | `Sram7PrevChanged` | 上一次启动区 7 不符的字数（调试版） |
| `72` | `Sram7PrevTest` | 上一次启动读回时测试字 `0xFF0FF040` 的值（调试版） |
| `76` | `Reserved` | 保留字段，固定为 0 |

`FACS Hardware Signature`（CRC32）覆盖 MADT CRC32、IORT CRC32、ITS 垫片是否被描述与是否驻留、PCIe ECAM 兼容模式、本次发布的 Frame 数、首个 INTID、门铃块地址与槽掩码。未纳入 DSDT、SSDT、MCFG 与 BGRT 等可能随配置变化或逐次变化的表。

## SiP 调用速查

所有调用经 `SMC` 进入 EL3。当 BL31 不包含本服务时，五个调用均返回 `SMC_UNK`（`-1`）；本服务自身不使用 `-1`。

| 调用 | 功能号 | 参数 | 返回 |
|---|---|---|---|
| `RK_SIP_MSI_DOORBELL_VERSION` | `0x82000032` | 无 | 主版本 `bit31:16`、次版本 `bit15:0`；当前为 `0x00010005`（1.5） |
| `RK_SIP_MSI_DOORBELL_START` | `0xC2000030`（SMC64；SMC32 `0x82000030` 仅选槽 0～31） | `x1` 门铃块地址、`x2` 槽 0 INTID、`x3` 槽数、`x4` 槽掩码 | 见下表 |
| `RK_SIP_MSI_DOORBELL_STOP` | `0x82000031` | 无 | `0` 已复位；`-6` 未确认停机或总线空闲，未拉复位 |
| `RK_SIP_MSI_DOORBELL_SEAL` | `0x82000033` | 无 | `0` |
| `RK_SIP_MSI_DOORBELL_STATUS` | `0x82000034`（1.2 起） | 无 | `x0 = 0`，`x1`～`x6` 见下表 |

### `START` 返回值

| 返回值 | 含义 |
|---|---|
| `0` | PMU_M0 已运行 |
| `-2` | 参数被拒绝（地址非 `0x07FC0000`、越过 DRAM 上界、与安全区重叠、INTID 非非安全组 1 SPI、槽数或掩码非法） |
| `-3` | `GICD_TYPER.MBIS` 为 0 |
| `-4` | 重映射初始化或读回不符；区 7 配置与 `secure.c` 不符；SYSMEM 防火墙不符（置 `FW_MISMATCH`）；PMU1SGRF CRC 校验出错 |
| `-5` | 参数合法但已收到 `SEAL`，或与首次成功的 `START` 参数不同（参数校验先于 `SEAL`） |
| `-6` | 启动前的停止未确认停机，或 PMU_M0 未在 10 ms 内报告运行 |

### `STATUS` 返回值与标志位

- `x1[15:0]`：标志位（见下表）。
- `x1[31:16]`：本次启动区 7 不符字数（调试版）。
- `x2[15:0]`：停止超时次数（`0xFFFF` 封顶）。
- `x2[31:16]`：总线空闲超时次数（`0xFFFF` 封顶）。
- `x3[31:0]`：本次启动区 7 首个不符字地址（调试版）。
- `x4[31:0]`：上一次启动区 7 首个不符字地址（调试版，1.4 起）。
- `x5[31:0]`：上一次启动区 7 不符字数（调试版，1.5 起）。
- `x6[31:0]`：上一次启动测试字 `0xFF0FF040` 的值（调试版，1.5 起）。

| 位 | 标志 | 含义 |
|---|---|---|
| `0` | `RUNNING` | 已启动且未被停止 |
| `1` | `SEALED` | 已收到 `SEAL` |
| `2` | `LATCHED` | 首次成功 `START` 的参数已锁存 |
| `3` | `BROKEN` | BL31 初始化时重映射读回不符 |
| `4` | `STOP_UNCONFIRMED` | 上一次停止未拉复位 |
| `5` | `RESUME_FAILED` | 自初始化起某次系统恢复未能重启 PMU_M0 |
| `6` | `SRAM_CHECKED` | 本次启动已读回区 7（调试版） |
| `7` | `SRAM_CHANGED` | 本次启动发现区 7 被改动（调试版） |
| `8` | `CRC_RESET` | BL31 初始化时 `CRU_GLBRST_ST` bit8 为 1（可能为历史粘滞值） |
| `9` | `RST_HOLD` | 清除 `PMU1GRF_SOC_CON7` bit0 与 bit4 后读回仍置位（1.3 起） |
| `10` | `SRAM_PREV_CHECKED` | 初始化时已读回上一次启动的区 7（调试版，1.4 起） |
| `11` | `SRAM_PREV_CHANGED` | 上一次启动的区 7 被改动（调试版，1.4 起） |
| `12` | `SRAM_INSECURE` | 恢复时防火墙或重映射写回后仍不符，或写回后未能保持复位（1.4 起） |
| `13` | `SRAM_PREV_TEST` | 上一次启动读回时测试字 `0xFF0FF040` 非 0（调试版，1.5 起） |
| `14` | `FW_MISMATCH` | `START` 或恢复时 SYSMEM 防火墙与初始化读回不符（1.5 起） |

版本演进：1.1 增加 `SEAL`；1.2 增加 `STATUS` 且未确认停机不拉复位；1.3 清除复位保持位并增加 `RST_HOLD`；1.4 分离上一次启动的区 7 读回、恢复时检查区 7 并识别 M0 `lockup`；1.5 恢复时整组比对与写回 52 个 SYSMEM 防火墙寄存器与重映射，增加 `x5`、`x6`、`SRAM_PREV_TEST` 与 `FW_MISMATCH`。

## 启停、魔数、复位与挂起恢复

### 停止流程

1. 恢复 PMU_M0 时钟：关闭自动降频，切换至 `clk_matrix_pmu1_400m_src`，打开 5 个时钟门控。
2. 写入停止请求，等待状态字变为 `STOPPED` 或 `FAULT`（最长 5 ms）。
3. 清除参数区魔数并执行 `dsb`。
4. 等待状态字，或 `PMU1GRF_SOC_STS` 指示 halt、lockup、sleep 或 deep sleep（最长 5 ms）。
5. 确认停机后，轮询 `PMU1GRF_BIU_STS` bit0 为 1（最长 100 µs）。
6. 仅保持内核复位（不单边复位总线接口，避免运行态重启或恢复后异步桥失步），清除停止请求与状态，返回 0。

当第 4 步或第 5 步超时时，TF-A 不拉复位，置 `STOP_UNCONFIRMED` 并返回 `-6`。该做法可避免在挂起总线传输期间强行复位，防止总线停止响应。代价：单次停止最长耗时约 10 ms。

### 启动流程

1. 执行停止流程确认 PMU_M0 已停机并保持复位。
2. 校验 `BROKEN` 标志、安全区 7 配置与 52 个 SYSMEM 防火墙寄存器。
3. 仅保持内核复位，配置 PMU_M0 时钟。
4. 复制固件与除魔数外的参数，写入并读回 `con9`、`con10`、`con12`。
5. 检查 `PMU1GRF_SOC_STS` bit12 无 CRC 复位请求，最后写入魔数。
6. 清除总线接口复位位，等待 5 µs 后释放内核复位。
7. 等待 PMU_M0 写入 `RUNNING`（最长 10 ms）。

### 魔数、复位保持位与挂起恢复

- 魔数与提前释放：PMU1CRU 可由非安全世界访问。BL31 初始化与每次停止后，参数区魔数均为无效；当非安全代码提前释放复位时，PMU_M0 直接进入 `wfi` 循环，不访问门铃块与 GICD。
- 复位保持位：BL31 初始化与 PSCI `SYSTEM_RESET`（`msi_doorbell_reset`）前均向 `PMU1GRF_SOC_CON7`（`0xFD58A01C`）写入 `0x00110000` 并读回。在 `msi_doorbell_init` 完成前或 MMU 关闭时发生 panic，则仅清除保持位，不取锁、不延时。

| `PMU1GRF_SOC_CON7` 位 | 名称 | 作用 | 本方案处理 |
|---|---|---|---|
| bit0 | `fresetn_pmu_mcu_hold_ena` | 保持 PMU_M0 内核不随全局复位而复位 | 初始化与软复位前清除 |
| bit4 | `hresetn_pmu_mcu_biu_hold_ena` | 保持 PMU_M0 总线接口不随全局复位而复位 | 初始化与软复位前清除 |
| bit10 | `presetn_pmu1_cru_hold_ena` | 保持 PMU1CRU | 不改动 |
| bit12、bit13 | `presetn_pmu1_grf/ioc_hold_ena` | 保持 PMU1GRF 与 PMU1_IOC | 不改动（TF-A 置位） |

- 挂起与恢复：系统挂起（`SYSTEM_SUSPEND`）持锁停止 PMU_M0，避免 DRAM 进入自刷新后继续被访问。
- 恢复时无论挂起前是否在运行，TF-A 均先保持 PMU_M0 复位。
- 恢复时分别比对并在不符时写回 SYSMEM 防火墙（52 字）与 `con9`/`con10` 重映射，同时重新复制参数区为 0 的固件。
- 当挂起前处于运行状态且安全检查通过时，TF-A 重新启动 PMU_M0；否则置 `RESUME_FAILED`。

TF-A 缺省仅在启动与崩溃时输出串口。运行时的启动、复位与挂起日志须启用 `--msi-doorbell-runtime-log`。平时通过 `MsiDoorbellStatus` 与状态页心跳判断运行状态。

### 运行状态检查

`msiprobe.c` 会 `#include "msiwin.c"`。编译时须保持 `msiwin.c` 位于同一目录，且可执行文件须命名为 `msiprobe`（无 `.aarch64` 后缀）。

1. 在 Linux 或 WSL 中进入 `test/armbian/msiprobe/` 目录，交叉编译 `msiprobe`（板端原生编译可改用 `gcc`）。

   ```bash
   aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra -o msiprobe msiprobe.c
   ```

#### 最小检查（适用于 `-r RELEASE` 固件及无对应无线网卡的设备）

1. 在开发板 Linux 下读取 `MsiDoorbellStatus` 变量（前 4 字节为 EFI 变量属性，后 80 字节为状态结构）。

   ```bash
   od -A n -t u4 -w80 -j 4 -N 80 /sys/firmware/efi/efivars/MsiDoorbellStatus-10f41c33-a468-42cd-85ee-7043213f73a3
   ```

   结果：第 1 个字（`Status`）为 `1`，第 3、4 个字拼成的 `BlockBase` 为 `0x07FC0000`。仅当本次启动 `AcpiMsiDoorbell` 为 `1` 或 `2` 时才会发布该变量。

2. 在 `test/armbian/msiprobe/` 目录以 root 检查状态页签名与心跳速率。

   ```bash
   sudo ./msiprobe dbstat
   ```

   结果：退出码为 `0`，签名显示 `MSDB`，心跳速率约 7,600 轮/秒。

#### 端到端硬件转发检查（仅适用于 `-r DEBUG --msi-doorbell` 固件）

> 注意：`run-doorbell-mcu.sh` 会校验 `TfaFlags` 中的 `SRAM_CHECKED` 位（仅 `-r DEBUG --msi-doorbell` 构建设置），不能用于 `-r RELEASE` 固件。运行前须安装 `iw`，并准备一张不受 NetworkManager 管理且已 `ip link set ... up` 的无线网卡（默认 `wlP2p33s0` / `0002:21:00.0`，可通过环境变量 `MSIPROBE_BDF` 与 `MSIPROBE_IF` 覆盖）。

1. 在开发板 Linux 的 `test/armbian/msiprobe/` 目录以 root 运行端到端转发测试。

   ```bash
   sudo bash run-doorbell-mcu.sh 0
   ```

   结果：输出 `RESULT PASS`，心跳速率约 7,600 轮/秒，`refused=0`。

#### Windows 侧检查

1. 在开发板 Windows 中以管理员身份进入 `test\windows`，读取 `MsiDoorbellStatus`（GUID `10f41c33-a468-42cd-85ee-7043213f73a3`）。

   ```powershell
   powershell -ExecutionPolicy Bypass -File uefivar.ps1 -Name MsiDoorbellStatus -Guid 10f41c33-a468-42cd-85ee-7043213f73a3
   ```

   结果：长度为 80 字节，前 4 字节小端值为 `1`（已启用）或 `2`（因 EL2 ITS 垫片运行而未启用）。仅当本次启动 `AcpiMsiDoorbell` 为 `1` 或 `2` 时才会发布该变量。

2. 在同目录确认各 PCI 设备分配的 MSI 向量数。

   ```powershell
   powershell -ExecutionPolicy Bypass -File its-shim-mode.ps1
   ```

   结果：启用门铃时 NVMe 显示 `irqs=9 msi=9`。

## 安全模型与硬件边界

### 已验证的安全前提

- SYSMEM 安全区 7（`0xFF0F0000..0xFF0FFFFF`）：非安全 CPU 读取 `0xFF0FF040` 触发 `SError`（`0xbe000011`）；PCIe 写入非安全 SRAM `0xFF0EF040` 生效（正对照），而 PCIe 写入 `0xFF0FF040` 后 BL31 安全侧读回 0 字改动。
- PMU1SGRF：非安全 CPU 访问 `con11`（`0xFD58202C`）立即触发 `SError`（`0xbe000011`）。
- 安全视图复核：实测 `McuFlags = 0x1`，即 PMU_M0 以安全访问写 GICD（`GICD_CTLR.ARE_NS` 可见）。因此，PMU_M0 在每次触发前实时校验目标 INTID 仍属于非安全组 1，否则丢弃并计入拒绝次数。
- 调用时机隔离：edk2 与启用 VHE 的 Linux 均运行在 EL2，按异常级无法区分固件与操作系统。因此，本方案在 `EndOfDxe`（第三方 option ROM、驱动与操作系统加载器运行之前）发出 `SEAL`，禁止此后任何合法 `START`。

### 未覆盖的边界

- 拒绝服务：任何非安全代码（含 Hyper-V 转发的调用）均可发出 `STOP` 或写 `PMU1CRU` 停止 PMU_M0，导致 MSI 停止送达且在复位前无法重启。
- 复位保持位与直接复位：`PMU1GRF_SOC_CON7` 按非安全可写处理；非安全代码若在清除后重新置位，或直接写 `CRU_GLB_SRST_FST_VALUE` 触发不经 PSCI 的复位，可绕过复位前停机与清保持位。
- 调试口与缓存配置口：TRM 未记载 PMU_M0 调试口（JTAG/SWD）与缓存配置口的安全控制位，本方案不修改其默认配置。
- DMA 权限与检查范围：Windows 下 PCIe 的 MMU-600 未启用，本方案不改变 DMA 直通权限；恢复检查覆盖 SYSMEM 防火墙 52 个寄存器与 `con9`/`con10`，不覆盖 `con0`（`pmu_mcu_hprot`）与 DDR 防火墙。

## 已知限制

- 向量数量：55 个槽位由全部 PCIe 设备共用，每个槽位仅含 1 个 SPI；非 MSI-X 设备仅能获得 1 个向量。
- 轮询延迟与功耗：PMU_M0 轮询速率约 7,600 轮/秒（平均附加延迟约 65 µs），持续读取 DRAM 可能阻止 DRAM 进入低功耗。
- Armbian 深度挂起唤醒依赖可选补丁：open TF-A 基线未实现厂商内核 6.1 调用的 `SMC 0x82000003`。启用 `echo mem` 唤醒须附加 `--rk3588-suspend-wakeup`（补丁 `0011`，默认关闭，不影响其他开发板）。
- 互斥关系：与 EL2 ITS 垫片同时启用时仅垫片生效；与占用 PMU_M0 的厂商 Linux AMP 互斥。
- Windows 休眠前置条件：真 S4 恢复须配合 `MAIR_EL2 = 0x00BB44FF` 与 `ExitBootServicesHookDxe` 识别 `winresume`；`Next boot only` 启动中勿执行休眠；跨模式切换须先关闭休眠与快速启动并执行完整重启。
- ACPI Linux 未验证：Linux `irq-gic-v2m` 读取槽页 `MSI_IIDR`，尚未上板测试。
- `CRC_RESET` 语义未确认：TF-A 不清除 `CRU_GLBRST_ST` bit8，该标志可能保留更早的复位原因。

## 实机验证结论

### 硬件行为实证

| 检查项 | 实测结论 | 依据 |
|---|---|---|
| `con12`（`0xA0000000`）访问 DRAM | 直通可用，无需切换至 `con11` | 55 槽自检、Linux 与 Windows 持续转发通过 |
| 固定窗口写 `GICD_SETSPI_NSR` | 单拍 32 位写入有效 | 55 槽自检与 PCIe 转发均使目标 SPI 挂起 |
| `pmu_mcu_hprot` 安全属性 | 安全访问（`McuFlags = 0x1`） | 每次转发前校验非安全组 1 |
| 轮询速率 | 7,567～7,619 轮/秒（约 131 µs/轮） | Linux `dbstat` 与 Windows KD 连续读数 |
| 安全区 7（`0xFF0F0000..0xFF0FFFFF`） | 硬件双向隔离 | 非安全 CPU 读触发 `SError 0xbe000011`；PCIe 写后 BL31 读回 0 字改动 |
| 热复位后区 7 完整性 | 完整（bootrom、DDR、SPL 不改写） | 连续 5 次热复位均报告 `SRAM region 7 intact at previous boot` |
| PMU1SGRF `con9`～`con12` 权限 | 仅安全世界可访问 | 非安全 CPU 访问 `con11`（`0xFD58202C`）触发 `SError 0xbe000011` |
| 运行时改写 `con9`～`con12` | 不触发 CRC 复位 | 全程无 `CRC_RESET`、`RST_HOLD`、`BROKEN` |
| `PMU1GRF_BIU_STS` bit0 在 `wfi` 读值 | 读为 1 | 启动、复位与挂起路径 `IdleTimeouts` 均为 0 |
| Armbian `reboot` 路径 | 经过 PSCI `SYSTEM_RESET` | 运行时串口输出 `PSCI Power Domain Map` 与 `SRAM region 7 intact at reset` |
| Windows 配置的 SPI 触发方式 | 边沿触发（`0b10`） | `GICD_ICFGR28..29` 中 INTID 456～464 均为 `0b10` |
| Windows 是否关闭 PMU_M0 | 否 | 状态页心跳持续以约 7,600 轮/秒递增 |
| Hyper-V 根分区 HAL 模式与 MSI | `VirtualRoot(1)`，`HalpGic3LpiSupported = 0` | 无 ITS/IORT 时，NVMe 保留 9 个原生 MSI |

### 测试结果汇总

| 测试项 | 条件 | 结果 |
|---|---|---|
| 刷写前基线与软件链路 | `msiprobe gic`、`run-doorbell-sw.sh 456` | 通过（仅 INTID 455、468 使能；软件链路 `rings=2 pending=2`） |
| `Next boot only` 与 `Enabled` 热复位 | DEBUG 无运行时日志，连续 5 次 | 5/5 通过；`tfa_flags=0x447`、`FACS=0x681B27BC`、响应 0～156 µs |
| 安全区 7 与 PMU1SGRF `con11` | 非安全 CPU 与 PCIe 访问加 BL31 读回 | 通过（CPU 访问均 `SError 0xbe000011`；正对照可写；区 7 0 字改动） |
| 运行时串口与复位路径 | `--msi-doorbell-runtime-log` | 通过（输出 `started`、`sealed` 与 `intact at START/reset/suspend`，无超时） |
| Armbian 深度挂起（`echo mem`） | open TF-A 加 `--rk3588-suspend-wakeup`（补丁 `0011`）与厂商内核 6.1 | 通过（同一运行周期内完成 RTC 与电源键两次唤醒；8 核、双 HDMI、NVMe、网络与 PMU_M0 自动恢复，安全区 7 完整，唤醒后 `run-doorbell-mcu.sh 0` 转发通过） |
| Windows 11 裸机启动 | 26100.9457，`hypervisorlaunchtype=Off` | 通过（NVMe 9 个边沿 MSI，`GICD_ISENABLER14=0x0001ff00`，94,907 次转发 0 拒绝） |
| Windows 11 NVMe 吞吐 | 2 GiB 文件连续复制 3 次 | 通过（978～1,047 MB/s，SHA-256 一致，0 错误） |
| Windows 11 千兆网络 | 4 流 TCP 收发（RTL8125 默认 INTx） | 通过（收发均 943 Mbit/s，0 错误） |
| Windows 11 加 Hyper-V | `hypervisorlaunchtype=Auto`（含 `VBS=2`） | 通过（`HypervisorPresent=True`，NVMe 9 个 MSI，90,651 次转发 0 拒绝，1 GiB 复制 847.4 MB/s 0 错误） |
| Windows 11 S4 跨模式切换 | 关闭→启用、启用→关闭 | 通过（`winresume.efi` 以 `0x40600007` / `0xC0000411` 安全放弃并冷启动，0 蓝屏） |
| Windows 11 S4 真恢复 | 配合 `MAIR_EL2 = 0x00BB44FF` 与 `ExitBootServicesHookDxe` | 通过（8 核裸机 EL2 单阶段与 8 核 Hyper-V 加 `VBS=2` 多阶段均恢复；NVMe 9 MSI，512 MiB 复制 862.7 MB/s 0 错误） |
| 无 `--msi-doorbell` 基线对照 | 常规构建 | 通过（BL31 无门铃符号，无 `MsiDoorbellStatus`，`FADT.FirmwareCtrl=0`，`IA-PC boot arch=0x8`） |
| 与 EL2 ITS 垫片共存 | `AcpiMsiDoorbell=1` 与 `ItsShimMode=1` | 通过（仅垫片生效，门铃 `Status=2`、`TfaFlags=0x2`，未预留 `0x07FC0000`） |

限制：上游 EDK2 `ArmMmuLib` 在 EL1 加 stage 2 下重新开启 MMU 后未刷新指令缓存；补充 `ic iallu; dsb nsh; isb` 后，连续 6 次热复位全部通过。

## 代码与脚本索引

- `doorbell/src/`：对应 `edk2-rk3588` 改动文件的镜像：
  - `arm-trusted-firmware/plat/rockchip/rk3588/drivers/msi_doorbell/`：TF-A 服务、ABI 头文件 `msi_doorbell_abi.h`、PMU_M0 固件 `m0/` 与嵌入汇编 `m0_fw.S`。
  - `arm-trusted-firmware/plat/rockchip/rk3588/platform.mk`、`plat_sip_calls.c`、`drivers/pmu/pmu.c`、`plat/rockchip/common/bl31_plat_setup.c`、`include/rockchip_sip_svc.h`：编译开关、SiP 分发、生命周期调用与运行时串口。
  - `arm-trusted-firmware-patches/0010-feat-rk3588-add-MSI-doorbells-forwarded-by-the-PMU-C.patch`：上述 TF-A 改动导出的补丁 `0010`。
  - `arm-trusted-firmware-patches/0011-feat-rk3588-optional-suspend-wakeup.patch`：可选 open TF-A 深度挂起与唤醒补丁（由 `--rk3588-suspend-wakeup` 控制，默认关闭）。
  - `edk2-patches/0001-UefiCpuPkg-ArmMmuLib-Invalidate-I-cache-after-re-ena.patch`：在 `ArmReplaceLiveTranslationEntry` 重新开启 MMU 后补充 `ic iallu; dsb nsh; isb`，修复 EL1 加 stage 2 下的热复位同步异常。
  - `edk2-patches/0002-MdePkg-AArch64Mmu-Place-WB-at-MAIR-index-0.patch`：将 `MAIR_EL2` index 0 设为 Normal WB（`0x00BB44FF`），适配 Windows S4 恢复过渡页表。
  - `edk2-rockchip/Silicon/Rockchip/`：`NvStorageSync` 协议（`RkFvbDxe`）、`ExitBootServicesHookDxe/OsIdentification.c`（识别 `winresume`）、`MsiDoorbell.h`、`VarStoreData.h`、`RK3588.dec`、`RK3588Base.dsc.inc`、`RK3588Dxe` 与 `AcpiPlatformDxe`。
  - `build.sh` 与 `README.md`：`edk2-rk3588` 构建脚本与上游说明镜像（由 `sync-tree.sh` 同步至固件树）。
- `doorbell/scripts/`：`build-m0.sh`（单独编译 PMU_M0 固件至 `out/doorbell-m0`）、`mkpatch-tfa.sh`（导出补丁 `0010`）、`sync-tree.sh`（同步改动至固件树，支持 `DOORBELL_TREE`、`DOORBELL_BRANCH` 等环境变量）、`tfa-0010-msg.txt`。该目录脚本支持原生 Linux 及 Windows Git Bash + WSL。
- `test/armbian/msiprobe/`：`msiprobe.c`、`msiwin.c`、`run-doorbell-sw.sh`、`run-doorbell-mcu.sh`、`run-reach-sram7.sh`。
- `test/windows/`：`its-shim-mode.ps1`、`uefivar.ps1`、`acpi-msi-tables.ps1`、`nvme-iops.ps1`、`tcp-bench.ps1`。

## 术语表

| 术语 | 含义 |
|---|---|
| 门铃字、槽位 | 门铃块中一页（4 KB）内偏移 `0x40` 的 32 位字，对应一个 INTID |
| PMU_M0 | RK3588 PMU 子系统中的 Cortex-M0 微控制器 |
| 安全区 7 | SYSMEM 防火墙（`0xFE038000`）保护的 SRAM 顶段 64 KB（`0xFF0F0000..0xFF0FFFFF`） |
| `SEAL`、锁存 | `EndOfDxe` 发出 `SEAL` 后拒绝新 `START`；锁存指 TF-A 记住首次成功 `START` 的参数 |
| 魔数 | PMU_M0 参数区首字；无效或被清除时，PMU_M0 直接停在 `wfi` 循环 |
| `GICD_SETSPI_NSR` | GICD 偏移 `0x40` 寄存器，写入 INTID 使对应 SPI 挂起 |
| `VirtualRoot(1)` | Windows HAL 在 Hyper-V 根分区下使用的运行环境模式 |
| FACS Hardware Signature | FACS 中的签名，供操作系统校验休眠映像与当前固件配置是否一致 |
