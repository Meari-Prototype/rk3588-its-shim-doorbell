# its-shim 补丁系列

本文说明 `ItsShimLib` 的前置补丁与 5 个垫片补丁提交、应用方法及提交上游前的事项。

垫片是 `ItsShimLib` 在 SEC 阶段安装的常驻 EL2 组件，用于使未处理 Rockchip 勘误 3588001 的操作系统经 GIC-600 ITS 使用 PCIe MSI 与 MSI-X。

## 补丁目录

- 前置补丁：[`prereq/`](prereq/)（`rk3588-mem-atag` 的 2 个补丁：`0001`、`0002`）
- 垫片补丁：[`patches-on-upstream/`](patches-on-upstream/)（5 个补丁：`0001`～`0005`）
- 基线：两者均直接基于上游 `edk2-porting/edk2-rk3588` `origin/master`（`be4d361`）
- 作者与提交者：`Meari <275577454+Meari-Prototype@users.noreply.github.com>`（UTC），不含 `Signed-off-by`

> 注意：应用补丁时请使用 `git am --keep-cr`，切勿对补丁文件执行 `dos2unix`。原因：补丁 `0001`～`0004` 保留目标 EDK2 源码的 CRLF 行尾，省略 `--keep-cr` 会将其改为 LF。补丁头 `From <sha>` 仅作系列顺序标记。

1. 克隆含子模块的上游 `edk2-rk3588`。

```bash
git clone https://github.com/edk2-porting/edk2-rk3588.git --recursive
```

2. 进入 `edk2-rk3588` 根目录。

```bash
cd edk2-rk3588
```

3. 检出上游基线提交 `be4d361`。

```bash
git checkout be4d361
```

4. 应用 `prereq/` 下的 2 个前置补丁。

```bash
git am --keep-cr <本仓路径>/its-shim/series/prereq/*.patch
```

5. 应用 `patches-on-upstream/` 下的 5 个垫片补丁。

```bash
git am --keep-cr <本仓路径>/its-shim/series/patches-on-upstream/*.patch
```

6. 复制 `ArmMmuLib` 热复位 I-cache 刷新补丁到 `edk2-patches/` 目录（`build.sh` 编译时通过 `patch -p1` 自动应用）。EL2 垫片下使用 `DEBUG` 构建必须应用该补丁，`RELEASE` 构建强烈建议一并应用，原因见 [`../README.md`](../README.md) 第 5.3 节。

```bash
cp <本仓路径>/doorbell/src/edk2-patches/0001-UefiCpuPkg-ArmMmuLib-Invalidate-I-cache-after-re-ena.patch edk2-patches/
```

7. 编译固件（上游尚未合入 `rock-5t` 配置，可用 `rock-5b` 验证编译；合入 ROCK 5T 配置后改为 `rock-5t`）。

```bash
./build.sh -d rock-5b -r RELEASE
```

如需叠加 MCU 门铃方案（`PMU_M0`），请继续按 [../../README.md](../../README.md) 中的路径 2 操作。

## 提交列表

| # | 标题 | 中文说明 | 主要文件 | 改动 |
|---|---|---|---|---|
| 1 | Silicon/RK3588: Turn off the CFG1 window of single-device PCIe segments | `1-cfg1.txt` | `Rk3588Pcie.h`、`PciHostBridgeInit.c`、`AcpiPlatformDxe.c/.inf` | +108/−17 |
| 2 | Silicon/RK3588: Add ItsShimLib, an EL2 shim for the GIC-600 ITS | `2-lib.txt` | `Library/ItsShimLib/*`（含 `ItsShim-en.md`）、`ItsShimLib.h`、`VarStoreData.h`、`RK3588.dec`、`RK3588Base.dsc.inc` | +6012 |
| 3 | Silicon/RK3588: Describe the GIC ITS in ACPI while the EL2 shim runs | `3-acpi.txt` | `AcpiPlatformDxe.c/.inf` | +476 |
| 4 | Silicon/RK3588: Add the setup option and status of the GIC ITS shim | `4-dxe.txt` | `ConfigTable.c`、`RK3588Dxe.inf`、`.uni`、`.vfr`、`RK3588.dec`、`RK3588Base.dsc.inc` | +222 |
| 5 | Silicon/RK3588: Install the GIC ITS shim from PlatformLib | `5-platform.txt` | `PlatformLib.inf`、`Rk3588.c`、`Rk3588Mem.c` | +45/−2 |

- 同目录 `<n>-<名称>-en.txt` 为英文提交说明（每行不超过 72 列）；补丁仅含英文设计文档 `ItsShim-en.md`，中文基准版见 [`../README.md`](../README.md)。
- 补丁拆分与逐步构建脚本位于 [`../scripts/mkseries.py`](../scripts/mkseries.py) 与 [`../scripts/build-series.sh`](../scripts/build-series.sh)，仅在维护补丁系列时使用。

## 依赖与验证

- 第 1 个提交关闭单设备段的 CFG1 窗口，与垫片无关，可独立合入。
- 第 1～4 个补丁可直接应用至 `origin/master`；无垫片 HOB 时第 3、4 个提交不执行操作，默认行为不变。
- 第 5 个补丁在 `PlatformLib` 中安装垫片并预留内存，依赖 `prereq/` 中的 `rk3588-mem-atag` 补丁（`MAX_DRAM_BANKS` 等符号）。
- 5 个提交在 `rock-5b`（上游基线）与 `rock-5t`（开发板配置）上均逐个编译通过，无新增警告。
- 开发板实测（Radxa ROCK 5T）：Windows 与以 ACPI 启动的 Linux 均经 ITS 使用 MSI（NVMe 9 个），8 核均运行在 EL1；详见 [`../README.md`](../README.md) 第 13 节。
- 未核实：上游基线快照之后的新提交是否与本系列冲突；上游基线未单独在开发板上测试。

## 提交上游前步骤

1. 设置仓库 `user.name` 与 `user.email`，按 DCO 为 5 个提交添加 `Signed-off-by`。

```bash
TZ=UTC git rebase --exec 'git commit --amend --no-edit -s' origin/rk3588-mem-atag
```

2. 确认提交顺序：先合入或同步提交 `rk3588-mem-atag` 与 ROCK 5T 平台补丁。
3. 审定提交说明；修改英文版时同步更新对应的中文版。

## 术语表

| 术语 | 含义 |
|---|---|
| 垫片 HOB | `gRK3588ItsShimHobGuid` 标识的 HOB，由 `PlatformLib` 在启动时发布，供 DXE 读取垫片状态。 |
| 单设备段 | ACPI PCIe ECAM `Single Device` 模式下的 PCIe 段，基址加 `0x8000` 并仅暴露一条总线。 |
| CFG1 窗口 | iATU 出站区域 1，用于发出总线 2 及以上的配置请求。 |
| patch-id | `git patch-id --stable` 按改动计算的标识，忽略行号与空白。 |
