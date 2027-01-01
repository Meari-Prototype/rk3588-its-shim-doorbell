# 测试与验证工具索引

本文档列出 `test/` 目录下全部验证、探测与基准工具的用途，以及仓库脚本通用的环境变量。硬件相关默认值均对应 Radxa ROCK 5T；在其他 RK3588 开发板上运行时，可通过环境变量或命令行参数覆盖。

## 1. 主机离线校验（`test/host/`）

| 文件 | 用途 |
| --- | --- |
| `decode-test/Base.h` | 提供 EDK2 基础类型替身，用于在宿主机编译 `ItsShimDecode.c`。 |
| `decode-test/harness.c` | 从标准输入读取 AArch64 指令字并输出 `ItsShimDecode()` 译码结果。 |
| `decode-test/run.py` | 生成随机与边界指令字，以 GNU `objdump` 对拍 `ItsShimDecode()`（临时目录自动清理）。 |
| `stack-usage.sh` | 禁用 LTO 后以 `-fstack-usage` 和 `-fcallgraph-info` 计算各 EL2 入口最坏栈用量。 |
| `stack-usage-bin.py` | 反汇编链接后的 `PeilessSec.dll`，独立统计各 EL2 入口最坏栈用量并标记间接调用与缺失符号。 |
| `state-offsets.sh` | 按固件编译器视角输出 `ITS_SHIM_STATE` 各字段偏移与结构体大小，供 `shimstat.py` 对齐。 |
| `tcp-bench.py` | `test/windows/tcp-bench.ps1` 的宿主机对端，执行多流 TCP 发送或接收吞吐测量。 |

## 2. Armbian EL2 垫片验证（`test/armbian/`）

以下工具在运行 Linux（Armbian）的 RK3588 开发板上执行，多数需要 `root` 权限。

| 文件 | 用途 |
| --- | --- |
| `shimstat.py` | 通过 `/dev/mem` 读取 `ItsShimStatus` 与垫片状态页（支持 `--prev`、`--all` 与自定义基址）。 |
| `fvcheck.py` | 校验垫片 stage 2 固件卷页表描述符（要求状态布局 v5 及以上）。 |
| `rotest.py` | 在子进程中对垫片设为只读的地址原样写回，检查 EL1 写入是否被拦截。 |
| `gict-ras.py` | 只读转储 GIC-600 RAS（GICT，`0xFE620000`）错误记录与中断路由。 |
| `varstore.py` | 只读遍历 SPI Flash 中的 UEFI 变量存储区（默认 `/dev/mtd0`、`0x7c0000`）。 |
| `shim-tests.sh` | 汇总执行状态检查、固件卷写保护、`shimhvc.ko` 调用与 CPU 热插拔循环（默认不清空 `dmesg`）。 |
| `wd-test.sh` | 加载 `stallits.ko` 停住 ITS0 并持续迁移中断，验证垫片看门狗复位路径（破坏性）。 |
| `movi-stress.sh` | 在 NVMe 直接读与 ping 负载下高频调整 ITS-MSI 亲和性，压测命令迁移。 |
| `acpi-collect.sh` | 作为 `init=` 运行，采集 ACPI 启动下的 `IORT`、`APIC`、`MCFG`、垫片状态与 PCI MSI 信息；默认不自动重启。 |
| `shimhvc/Makefile`、`shimhvc/shimhvc.c` | 测试内核模块：向 EL2 垫片发出 HVC/SMC 厂商调用与非法 `CPU_ON` 参数，验证返回值后返回 `-ECANCELED`。 |
| `stallits/Makefile`、`stallits/stallits.c` | 测试内核模块：向 ITS0 队列写入未定义命令以验证看门狗（破坏性，仅在垫片运行期间使用）。 |

## 3. Armbian 门铃与 PCIe 硬件探索（`test/armbian/msiprobe/`、`overlay/`）

> 警告：该目录下直接改写 PCIe MSI 寄存器、控制器寄存器或 `PHP_GRF_ITS_TADDR0` 的脚本仅用于实验验证，运行前应确认已接入串口控制台并理解其恢复逻辑。

| 文件 | 用途 |
| --- | --- |
| `msiprobe.c` | 核心探测程序，提供 `gic`、`r32`/`r64`、`w32`/`w64`、`opr`、`cma`、`dram`、`fwd`、`dbstat`、`dbring`、`sram7` 与 `msiwin` 子命令。 |
| `msiwin.c` | `msiprobe msiwin` 实现（由 `msiprobe.c` 包含）：在单进程内完成 MSI 改写、触发命令执行、读回恢复与实验锁校验。 |
| `lab-common.sh` | 硬件探索脚本共用库：读取环境变量配置、获取实验锁、校验 MSI 原值并提供带读回核对的 `restore()`。 |
| `lab-session.sh` | 门铃脚本会话管理库：负责日志打开、信号屏蔽、`msiprobe` 协议核对与 `msiwin` 结果判读。 |
| `run-doorbell-sw.sh` | 无需新固件的门铃链路验证：以 `msiprobe fwd` 在 CPU 侧模拟转发并验证设备写入触发 SPI。 |
| `run-doorbell-mcu.sh` | 检查 `MsiDoorbellStatus`、PMU_M0 心跳、CPU 写槽与设备写门铃字转发（需调试版 `msi-doorbell` 固件）。 |
| `run-reach-sram7.sh` | 检查 `SYSTEM_SRAM` 安全区 7 隔离性；推荐 `--pcie-only` 非破坏模式（`--cpu-read`/`--cpu-write`/`--all` 会触发 SError panic）。 |
| `run-reach.sh` | 让被测无线网卡将 MSI 写向多类寄存器与存储目标，对比前后读回值。 |
| `run-msi-targets.sh` | 对比 CPU 写 `SETSPI_NSR`、设备写 DRAM 与设备写 GICA/GICD 的可达性。 |
| `run-msi-targets2.sh` | 补充测试设备写 4 GiB 以下 DRAM、对端 PCIe BAR 与 GICA（INTID 457）。 |
| `run-msi-t6.sh` | 使用 CMA 缓冲验证设备向 4 GiB 以下 DRAM 写入 MSI。 |
| `run-imsi.sh` | 测试 PCIe 段 2 控制器 DWC 内置 MSI 接收器（iMSI-RX）截获与汇总中断路由。 |
| `run-its-track.sh` | 使用 `GITS_OPR` 的 Trial/Track 观察设备写入是否抵达 ITS0/ITS1。 |
| `run-devid.sh` | 配合 `overlay/msi-seg2-bus50.dts` 验证 PCIe 控制器发送给 ITS 的 DeviceID。 |
| `run-taddr.sh`、`run-taddr2.sh` | 修改 `PHP_GRF_ITS_TADDR0` 验证重定向因果关系（须脱离 SSH 运行）。 |
| `dbiread.py` | 只读转储 PCIe 段 2 控制器 DBI 配置头与端口逻辑区寄存器。 |
| `regdump.py` | 只读转储 ITS0/ITS1 控制帧、段 2 DBI/APB、GICD 与 `PHP_GRF_ITS_TADDR0/1`。 |
| `nvbench.c`、`run-nvbench.sh` | 只读 `O_DIRECT` NVMe 基准测试程序与运行包装脚本（比较 MSI-X 与 INTx）。 |
| `../overlay/msi-seg2-bus50.dts` | 设备树叠加层：将段 2 总线范围移至 `0x50-0x5f` 并同步调整 `msi-map`。 |

## 4. UEFI Shell 探针（`test/uefi/`）

> 警告：以下脚本默认将输出写入 `fs1:`，使用前须确认 `fs1:` 为目标开发板实际的 ESP 盘符。

| 文件 | 用途 |
| --- | --- |
| `iatu.nsh` | 不传参数时只读导出 PCIe 段 1-4 iATU 与垫片签名；传入 `%1` 时会改写 `BootNext` 并立即 `reset`。 |
| `msi.nsh` | 高危探针：仅限 OS 启动前、ITS 关闭且垫片未运行时执行；写完测试值后会清零相关寄存器而不自动恢复 `ORIG` 原值，传入 `%1` 会改写 `BootNext` 并立即 `reset`。 |

## 5. Windows 验证与基准（`test/windows/`）

以下 `.ps1` 脚本均保存为带 UTF-8 BOM 的 CRLF；标注“PS 7”的脚本顶部包含 `#Requires -Version 7.0`，须使用 `pwsh` 执行。

| 文件 | 运行要求 | 用途 |
| --- | --- | --- |
| `uefivar.ps1` | 管理员 | 读写 UEFI 变量（自动申请 `SeSystemEnvironmentPrivilege` 并处理缓冲扩容）。 |
| `its-shim-mode.ps1` | 管理员 | 查看或切换 `ItsShimMode` 与 `hypervisorlaunchtype`。 |
| `rock5t-mode.ps1` | PS 7、管理员 | 在 `virt`（INTx + Hyper-V）与 `msi`（垫片 + 休眠）模式间执行两阶段切换。 |
| `s4-probe.ps1` | 管理员 | 休眠恢复取证：比对开机时间、标记进程、转储、WHEA、虚假设备节点与垫片状态。 |
| `msi-status.ps1` | 只读 | 列出 PCI 设备的 MSI 注册表配置、能力与已分配 IRQ（可选导出 CSV）。 |
| `msi-brief.ps1` | 只读 | 精简输出各 PCI 设备中断能力、注册表值与 MSI 数量。 |
| `msi-set.ps1` | 管理员 | 开启/关闭指定 PCI 实例的 MSI 或从备份 JSON 恢复。 |
| `restore-msi-tests.ps1` | 管理员 | 批量复位指定的 NVMe 控制器与网卡 MSI 测试项（删除网卡键前先写备份）。 |
| `acpi-dump.ps1` | 只读 | 导出固件 ACPI 表原始文件（默认 `MCFG,IORT,APIC,FACP,GTDT,DSDT`）。 |
| `acpi-msi-tables.ps1` | 只读 | 解析并输出 `MCFG`、`IORT`、`APIC`（MADT）与 `FACP`（FADT）关键字段。 |
| `drivers.ps1` | 管理员 | 枚举内核模块基址与映像大小，支持 `-Find` 将 `ELR_EL2` 映射至模块偏移。 |
| `boot-timeline.ps1` | 只读 | 分析近期启动事件日志耗时与服务/PnP 错误。 |
| `vbs-test.ps1` | 管理员 | 备份、开启或恢复 DeviceGuard / VBS 测试配置（不写 UEFI 锁）。 |
| `nvme-features.ps1` | PS 7、管理员 | 通过 `IOCTL_STORAGE_QUERY_PROPERTY` 读取 NVMe 特性 `07h`/`08h`/`09h`。 |
| `nvme-iops.ps1` | PS 7 | 多线程无缓冲随机读基准测试（默认在 `%TEMP%` 创建临时文件并自动清理）。 |
| `nvme-readtest.ps1` | PS 7 | 并发无缓冲顺序读吞吐测试（默认在 `%TEMP%` 创建临时文件并自动清理）。 |
| `nvme-irq-state.ps1` | 只读 | 打印存储控制器驱动、中断管理键与与语言无关的每核中断计数。 |
| `nvme-irq-load.ps1` | PS 7 | 顺序读期间采样每核中断/秒与 DPC 排队/秒（默认使用 `%TEMP%` 临时文件）。 |
| `nvme-irq-affinity.ps1` | 管理员 | 将 NVMe 中断亲和策略设为指定核掩码（`0xF0`）或从备份恢复。 |
| `nvme-cpu-breakdown.ps1` | PS 7 | 记录空闲基线后调用 `nvme-iops.ps1`，汇总每核中断/DPC 与高负载进程。 |
| `irq-percpu.ps1` | PS 7 | 调用 `nvme-iops.ps1` 并采样每核中断/秒、DPC % 与 CPU %。 |
| `shim-overhead.ps1` | PS 7 | 对比开启与关闭垫片时的 CPU、TLB、缓存读与核间通信微基准。 |
| `soak.ps1`、`soak-start.ps1` | PS 7、管理员 | 注册并以普通优先级启动持续磁盘只读压测计划任务。 |
| `fw-tcpbench.ps1` | 管理员 | 添加或删除 `tcp-bench.ps1` 所需的临时入站防火墙规则（默认 `-Profile Private`）。 |
| `tcp-bench.ps1` | PS 7 | 原始 TCP 吞吐量测试的开发板服务端，输出每核中断与 DPC 比例。 |
| `net-throughput.sh` | 宿主机 | 通过 `scp` 测量开发板与宿主机间的双向文件传输速率。 |

## 6. 通用环境变量一览

| 变量名 | 默认值 | 适用脚本 | 说明 |
| --- | --- | --- | --- |
| `ITS_SHIM_TREE` | `$HOME/edk2-rk3588`（`build-series.sh`/`check3.sh` 必填） | `its-shim/scripts/*`、`test/host/{stack-usage,state-offsets}.sh` | 源 `edk2-rk3588` 固件树路径。 |
| `ITS_SHIM_UP_TREE` | 必填 | `its-shim/scripts/build-series.sh` | 上游基线 `edk2-rk3588` 工作树路径。 |
| `ITS_SHIM_BASE` | `origin/rk3588-mem-atag`（`mkseries.py` 必填） | `build-series.sh`、`mkseries.py` | 补丁系列基线提交或分支。 |
| `ITS_SHIM_LOCAL_BASE` / `ITS_SHIM_UP_BASE` | 继承 `ITS_SHIM_BASE` | `build-series.sh` | 分别覆盖源树与上游树的基线提交。 |
| `ITS_SHIM_DEVICES` | `rock-5t:ROCK5T,rock-5b:ROCK5B` | `build-series.sh` | 本地与上游构建板型及目录名映射。 |
| `ITS_SHIM_BOARD_DIR` / `ITS_SHIM_BUILD_CFG` | `ROCK5T` / `RELEASE_GCC` | `build-series.sh`、`check3.sh` | Build 输出子目录与编译配置名。 |
| `ITS_SHIM_BUILD_DIR` | 自动拼接 | `check3.sh` | 直接指定完整 Build 输出目录。 |
| `ITS_SHIM_VECTORS` / `ITS_SHIM_TC_PREFIX` | 树内路径 / `aarch64-linux-gnu-` | `check3.sh` | 覆盖 `ItsShimVectors.S` 路径与交叉工具链前缀。 |
| `ITS_SHIM_AUTHOR_NAME` / `ITS_SHIM_AUTHOR_EMAIL` | 读取 `git config` | `build-series.sh`、`mkseries.py` | 覆盖补丁提交者与作者身份。 |
| `DOORBELL_TREE` | `$HOME/edk2-rk3588` | `doorbell/scripts/{mkpatch-tfa,sync-tree}.sh` | 目标 `edk2-rk3588` 固件树路径。 |
| `DOORBELL_BRANCH` / `DOORBELL_BASE_COMMIT` | 空（不限制） | `doorbell/scripts/sync-tree.sh` | 校验目标分支与基线提交文件权限。 |
| `DOORBELL_AUTHOR_NAME` / `DOORBELL_AUTHOR_EMAIL` | 读取 `git config` | `doorbell/scripts/mkpatch-tfa.sh` | 覆盖 TF-A 补丁 `0010` 提交作者。 |
| `MKFIT_PART_SIZE` / `MKFIT_CONF_NODE` | `0x100000` / `/configurations/conf` | `its-shim/scripts/mkfit-swap-edk2.py` | 覆盖切块 FIT 分区大小与配置节点路径。 |
| `MSIPROBE_DIR`（兼容 `MSI_PROBE_DIR`） | 脚本所在目录 | `test/armbian/*` | `msiprobe`、`nvbench`、`shimstat.py` 等工具所在目录。 |
| `MSIPROBE_BDF` / `MSIPROBE_DEVID_BDF` | `0002:21:00.0` / `0002:51:00.0` | `lab-common.sh`、`run-devid.sh` | 被测 PCIe 无线网卡 BDF。 |
| `MSIPROBE_IF` / `MSIPROBE_IRQ_PAT` | `wlP2p33s0` / `rtw89` | `lab-common.sh`、`run-devid.sh` | 被测无线接口名与 `/proc/interrupts` 匹配词。 |
| `MSIPROBE_NIC_IF` / `MSIPROBE_NIC_BAR` | `enP4p65s0` / `0xF4200000` | `run-taddr.sh`、`run-taddr2.sh` | 承载 SSH 的有线网口名与 MMIO BAR 地址。 |
| `MSIPROBE_NVME_DEV` | `/dev/nvme0n1` | `movi-stress.sh`、`run-nvbench.sh` | 被测 NVMe 块设备路径。 |
| `MSIPROBE_SEG2_DBI` / `MSIPROBE_SEG2_APB` | `0xA40800000` / `0xFE170000` | `run-imsi.sh` | 段 2 PCIe 控制器 DBI 与 APB 基址。 |
| `MSIPROBE_PEER_MAR0` | `0xF3200008` | `run-msi-targets2.sh` | 对端 PCIe 设备 BAR 组播过滤寄存器地址。 |
| `MSIPROBE_DEVID` / `MSIPROBE_NVME_DEVID` | `0x2100` / `0x1100` | `run-its-track.sh` | Trial/Track 探测使用的 DeviceID。 |
| `MSIPROBE_LOW_MAX_MIB` / `MSIPROBE_LOW_RESERVE_MIB` | 无上限 / `512` | `msiprobe`（`dram low`、`fwd`） | 4 GiB 以下页扫描总量上限与 `MemAvailable` 安全余量。 |
| `SRAM7_CONFIRM_OPEN_TFA` | 空 | `run-reach-sram7.sh` | 设为 `OPEN-TFA` 时等效 `--confirm-open-tfa`。 |
| `ACPI_COLLECT_NIC_MOD` / `ACPI_COLLECT_AUTO_REBOOT` | `r8169` / `0` | `acpi-collect.sh` | 覆盖加载的网卡模块与是否开启 8 分钟自动重启。 |
| `MOVI_SKIP_STEP` / `MOVI_DMESG_IGNORE` | `100000` / `EDAC\|firmware` | `movi-stress.sh` | 调整读取偏移步长与 `dmesg` 忽略正则。 |
| `SHIM_TESTS_CLEAR_DMESG` | `0` | `shim-tests.sh` | 设为 `1` 时才清空整机 `dmesg`。 |
| `WD_TEST_PCI_GLOB` | `000[234]:*` | `wd-test.sh` | 选择参与迁移动作的 ITS0 PCIe 设备 glob。 |
| `VARSTORE_DEV` / `VARSTORE_OFFSET` | `/dev/mtd0` / `0x7c0000` | `varstore.py` | 覆盖变量区存储设备与偏移。 |
| `BOARD_WIN_HOST` | 必填（或传第 3 参数） | `test/windows/net-throughput.sh` | Windows 开发板 SSH 目标。 |

## 术语表

- **EL2 垫片（`ItsShimLib`）**：常驻 EL2 的轻量化管理程序，拦截 GIC ITS/GICR 寄存器访问并补齐 RK3588 所需的缓存维护。
- **PMU_M0 门铃（`doorbell`）**：使用 RK3588 内置 PMU Cortex-M0 轮询 DRAM 门铃字并写入 `GICD_SETSPI_NSR` 的 PCIe MSI 转发机制。
- **ESP**：EFI 系统分区，存放 UEFI Shell 探针或启动文件。
- **BDF**：PCIe 总线:设备.功能编号（格式 `dddd:bb:dd.f`）。
- **GICT**：GIC-600 的 RAS 错误记录寄存器页（`0xFE620000`）。
