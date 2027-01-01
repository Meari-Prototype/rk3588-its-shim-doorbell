# rk3588-its-shim-doorbell: PCIe MSI Firmware Solutions for Windows on RK3588

[中文](README.md)

This project provides two PCIe MSI firmware solutions for Windows 11 ARM64 on RK3588 (Radxa ROCK 5T): an EL2 ITS shim (`ItsShimLib`) and an MCU doorbell mechanism (`PMU_M0`).

- Audience: developers and maintainers building, using, or reviewing the firmware patches.
- Quick navigation: for the EL2 ITS shim only, see Path 1 under [Building the Firmware](#building-the-firmware) and [ItsShim-en.md](its-shim/src/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShim-en.md) ([Chinese version](its-shim/README.md)); for the MCU doorbell (with Hyper-V/WSL2/VBS and optional Armbian wake-up), see Path 2 under [Building the Firmware](#building-the-firmware) and [doorbell/README.md](doorbell/README.md) (Chinese); for hardware investigation notes only, see [notes/pcie-gica-reachability.md](notes/pcie-gica-reachability.md) (Chinese).

> **Statement**: Given the complexity of firmware and limited hardware documentation, edge cases may still exist even though both solutions have been verified on hardware. The maintainer can only address community-reported issues on a best-effort basis.

> **Disclaimer**: This is an independent community project. It is not affiliated with, endorsed by, or associated with Rockchip, Arm, or Radxa. Names such as RK3588, GIC-600, and ROCK 5T are used solely to identify the compatible hardware and belong to their respective owners.

## Overview

- INTx: PCIe level-triggered wire interrupts shared across multiple devices.
- MSI: message-signaled interrupts triggered by a memory write. MSI-X extends MSI with more independent vectors.
- ITS: the GIC-600 Interrupt Translation Service, which translates device MSI writes into LPIs (INTID 8192 and above).
- EL2: Arm hypervisor exception level; the OS runs at EL1 (or EL2 on host Linux with VHE enabled).
- GIC MSI Frame: an ACPI MADT structure (type `0x0D`) describing a GICv2m-style MSI doorbell page.

When unmodified firmware exposes the RK3588 GIC-600 ITS to Windows, ITS and Redistributor accesses to LPI tables do not snoop the CPU caches (Rockchip erratum 3588001). Windows does not perform the required cache maintenance, so enabling ITS directly causes a hang during boot. Unmodified firmware therefore omits MSI descriptions, leaving all PCIe devices on shared INTx routed to CPU 0, and hibernation resume from NVMe fails with an interrupt storm (`0x133`).

On-board tests confirm that PCIe master writes reach DRAM and SYSTEM_SRAM, but cannot reach GICA or GICD `SETSPI_NSR`. A direct GICv2m/MBI approach writing `SETSPI_NSR` from PCIe is therefore impossible on RK3588; see [notes/gicv2m-mbi.md](notes/gicv2m-mbi.md) and [notes/pcie-gica-reachability.md](notes/pcie-gica-reachability.md) (Chinese).

This repository provides two hardware-verified solutions. They are mutually exclusive; if both are enabled, only the EL2 ITS shim takes effect:

- EL2 ITS shim (`ItsShimLib`): stays resident at EL2, traps ITS and Redistributor register accesses via stage 2, and performs cache maintenance on behalf of the OS.
- MCU doorbell (`PMU_M0`): uses the on-chip PMU Cortex-M0 microcontroller to poll doorbell words in DRAM, forward writes to `GICD_SETSPI_NSR` as edge-triggered SPIs, and expose ACPI MADT GIC MSI Frames. EL2 remains free.

| Item | Details |
|---|---|
| Board | Radxa ROCK 5T (RK3588, 12 GB RAM) |
| Interrupt controller | GIC-600 r1p6 (`GITS_IIDR=0x0201743b`); ITS0 (`0xFE640000`) serves PCIe segments 2, 3, 4; ITS1 (`0xFE660000`) serves segments 0, 1 |
| UEFI firmware | Upstream [edk2-porting/edk2-rk3588](https://github.com/edk2-porting/edk2-rk3588) |
| BL31 | EL2 ITS shim works with open TF-A (default submodule), TF-A v2.16.0, and rkbin v1.56; MCU doorbell requires open TF-A |
| Operating systems | Windows 11 IoT Enterprise LTSC 2024 ARM64 (26100.9457); Armbian (vendor kernel `6.1.115-vendor-rk35xx`, device tree); Debian (Linux 6.12, ACPI) |
| Status | Both solutions are verified on hardware under Windows 11 ARM64 and Armbian; patches have not yet been submitted upstream |

## Comparison

Neither solution consumes any of the eight RK3588 application cores (4×A76 and 4×A55).

- Choose the **MCU doorbell** if you need Hyper-V, WSL2, or VBS.
- Choose the **EL2 ITS shim** if you do not use virtualization and want native PCIe interrupt latency, high vector capacity, or closed-source rkbin BL31.

| Aspect | EL2 ITS Shim (`ItsShimLib`) | MCU Doorbell (`PMU_M0`) |
|---|---|---|
| CPU and memory overhead | Minimal impact on compute and sequential memory; global stage 2 table walks slow 1 GiB page-stride random reads by ~11% system-wide | Zero stage 2 overhead; no extra CPU, GPU, or memory bandwidth penalty on bare metal |
| Storage and network I/O | Native hardware ITS with zero runtime traps or polling latency; however, devices behind PCIe switches/bridges are hidden on Windows | ~131 µs polling pass (~65 µs average added latency); affects low-QD 4K random I/O, while large sequential I/O (978–1,047 MB/s) and Gigabit TCP (943 Mbit/s) are largely unaffected |
| Interrupt vector capacity | Two native ITS instances supporting large MSI and MSI-X vector counts | 55 shared slots across all PCIe devices, 1 SPI per slot (non-MSI-X devices get at most 1 vector) |
| Hyper-V, VBS, WSL2, KVM | Not supported (EL2 is occupied by the shim) | Supported (NVMe keeps 9 MSIs with Hyper-V and `VBS=2`) |
| Windows hibernation (S4) | Supported (requires power and crash-dump registry tweaks) | Supported (requires the `MAIR_EL2` and `ExitBootServicesHookDxe` patches in this repo) |
| Idle power and BL31 | No background polling; works with closed-source rkbin (retains DDR DVFS) and open TF-A | PMU_M0 continuously reads DRAM doorbell memory, which may inhibit low-power self-refresh; requires open TF-A (no closed-source DDR DVFS) and `arm-none-eabi-gcc` |
| Vendor Linux coexistence | Supported | Incompatible with vendor Linux AMP (both use PMU_M0); Armbian deep suspend wake-up requires `--rk3588-suspend-wakeup` |

## Supported Features

Items marked "(limited)" have caveats listed under [Known Limitations](#known-limitations).

### Common

- Both solutions are disabled by default; when disabled, firmware behavior matches unmodified upstream firmware.
- Without `--msi-doorbell`, BL31 omits the doorbell service, Setup hides the doorbell option, and firmware does not publish FACS.
- Both solutions provide a three-state setting (`Disabled`, `Enabled`, `Next boot only`) and a volatile status variable.
- If both are enabled, only the EL2 ITS shim activates; the MCU doorbell does not start or reserve memory.
- Switching modes causes `winresume.efi` to discard stale hibernation images before `ExitBootServices` (`0xC0000411`) and fall back to a cold boot without corrupting memory.

### EL2 ITS Shim (`ItsShimLib`)

- All five PCIe segments use MSI and MSI-X via ITS on Windows 11, with NVMe receiving 9 MSIs.
- Windows hibernation (S4) on NVMe resumes cleanly when the shim is active (limited).
- Device-tree Linux (Armbian vendor kernel) and ACPI Linux (Debian 6.12, limited) run normally with the shim enabled.
- After `ExitBootServices`, the firmware volume and shim memory are read-only to EL1.
- On an internal shim fault or if an ITS stalls on commands for more than 10 seconds (2 seconds in diagnostic mode), firmware resets the board and skips the shim on the next boot.
- Compatible with open TF-A, TF-A v2.16.0, and rkbin v1.56 BL31.
- `test/windows/rock5t-mode.ps1` switches between virtualization mode and EL2 ITS shim MSI mode in one command, updating hibernation settings together.

### MCU Doorbell (`PMU_M0`)

- Delivers MSI on Windows 11 ARM64 without occupying EL2: NVMe receives 9 edge-triggered (`0b10`) MSIs, sequential 2 GiB copies sustain 978–1,047 MB/s with matching hashes, and 4-stream Gigabit TCP reaches 943 Mbit/s with 0 errors.
- Hyper-V coexistence verified: with `hypervisorlaunchtype=Auto` and `VBS=2`, the root partition boots in `VirtualRoot(1)`, `HalpGic3LpiSupported` is 0, NVMe retains 9 native MSIs, and large copies sustain 847–862 MB/s with 0 errors.
- Windows 11 hibernation (S4) resume verified: with `MAIR_EL2 = 0x00BB44FF` (Normal WB at index 0) and `winresume` detection in `ExitBootServicesHookDxe`, both 8-core bare-metal EL2 (single-phase) and 8-core Hyper-V + `VBS=2` (default multi-phase) resume cleanly; after resume all 8 cores schedule normally, NVMe keeps 9 MSIs, and 512 MiB copies run at 862.7 MB/s with 0 errors.
- Firmware calls `SEAL` at `EndOfDxe` to lock boot interfaces; hardware `SError` isolation is verified for SYSMEM secure region 7 (`0xFF0F0000..0xFF0FFFFF`) and `PMU1SGRF`, PCIe writes to region 7 are blocked, and region 7 stays intact across warm resets.
- Armbian doorbell forwarding and 5 consecutive warm resets pass, as does PSCI `SYSTEM_RESET` shutdown verification. With the optional `--rk3588-suspend-wakeup` flag (patch `0011`), Armbian 6.1 resumes from `echo mem` deep suspend via both RTC and the power button, restoring all 8 cores, dual HDMI, NVMe, networking, secure region 7, and PMU_M0 forwarding.

## Known Limitations

- EL2 ITS shim and virtualization are mutually exclusive: the shim owns EL2. With `hypervisorlaunchtype=Auto`, the hypervisor fails to start; with mandatory VBS (`DeviceGuard\Mandatory=1`), Windows cannot reach the desktop and enters Windows RE.
- PCIe topology under the EL2 ITS shim: Windows ECAM compatibility mode changes from `NXPMX6` to `Single Device`, exposing only the first bus of each root port; devices behind PCIe switches or bridges are not visible.
- Unimplemented EL2 ITS shim features: GICv4 virtual LPIs, big-endian EL1/EL0 GIC accesses, and SDEI / FF-A secondary-core entry points are not supported.
- Upstream EDK2 `ArmMmuLib` warm-reset synchronous exception: under EL1 + stage 2, `ArmReplaceLiveTranslationEntry` does not invalidate the I-cache after re-enabling the MMU, causing intermittent synchronous exceptions (`ESR 0x02000000`, `EC=0x00`) in `DEBUG` `ArmCpuDxe` on warm reset. Patch `doorbell/src/edk2-patches/0001-UefiCpuPkg-ArmMmuLib-Invalidate-I-cache-after-re-ena.patch` adds `ic iallu; dsb nsh; isb` and passes 6/6 warm resets. Apply this patch whenever building `DEBUG` with the EL2 shim (strongly recommended for `RELEASE` as well).
- MCU doorbell capacity, latency, and idle power: 55 slots are shared by all PCIe devices with 1 SPI per slot (non-MSI-X devices get at most 1 vector). PMU_M0 polls at ~7,600 passes/s (~65 µs average added latency), and continuous DRAM reads may prevent low-power DRAM states.
- MCU doorbell requires open TF-A: builds require `--msi-doorbell`, `arm-none-eabi-gcc`, and `SPD=none`, and cannot be combined with closed-source rkbin BL31.
- MCU doorbell on ACPI Linux is untested: Linux's `irq-gic-v2m` driver reads `MSI_IIDR` from each frame page and has not been validated on hardware.
- Armbian deep suspend wake-up on open TF-A: baseline open TF-A lacks `SMC 0x82000003` used by vendor kernel 6.1. Pass `--rk3588-suspend-wakeup` to enable it. Patch `doorbell/src/arm-trusted-firmware-patches/0011-feat-rk3588-optional-suspend-wakeup.patch` is applied with the patchset but defaults to `RK3588_SUSPEND_WAKEUP=0` (compiled out) so other boards are unaffected.
- Hibernation images across modes: UEFI memory maps and ACPI tables differ between modes, so the boot manager discards old images and cold-boots. Disable hibernation and Fast Startup (`HiberbootEnabled=0`) before switching modes, then perform a full reboot.
- Hibernation registry settings for the EL2 ITS shim: set `Control\Power\PoFxSystemIrpWaitForReportDevicePowered` to `0` (prevents BSOD `0x9F` from SD slot controller `ACPI\RKCPFE2C\0` ~2 minutes after resume) and `Control\CrashControl\ResumeCapable` to `0` (prevents NVMe crash-dump stack re-initialization failure).
- Hibernation with all MSI solutions disabled: NVMe falls back to INTx and resume fails with interrupt storm `0x133`; keep hibernation disabled.
- Network driver interrupt defaults: the RTL8125 driver defaults to INTx and requires `MSISupported=1` per device instance (device instances differ across firmware modes, so static IP settings must be configured per mode). On RTL8852BE (`rtw89win` `0.0.12.22`), setting `MSISupported=1` allocates 1 MSI and creates an ITS0 mapping, but the driver skips message interrupt resources and stays on INTx.
- Security boundary: the EL2 ITS shim does not isolate DMA outside SMMU control; the MCU doorbell relies on hardware isolation of secure region 7 and `PMU1SGRF`, while non-secure code can still call `STOP` or write `PMU1CRU` to halt PMU_M0 (denial of service).
- Other platforms and Windows builds are untested: addresses, core counts, and mappings are fixed for RK3588 and have not been tested on other RK3588 boards, RK3582, or RK3583 (upstream baseline patches were compile-checked with `rock-5b` only). Windows HAL analysis and hardware testing cover build 26100.9457 only.

## Usage and Switching

For detailed documentation, see [ItsShim-en.md](its-shim/src/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShim-en.md) ([Chinese](its-shim/README.md)) and [doorbell/README.md](doorbell/README.md) (Chinese).

### Building the Firmware

Build on Linux or WSL. Upstream `edk2-rk3588` does not include an `msi-doorbell` branch; both paths below start from a clean upstream tree.

Prerequisites (install build dependencies):

1. Install base EDK2 build dependencies on Ubuntu or Debian (see `doorbell/src/README.md` for Arch Linux package names).

   ```bash
   sudo apt install git gcc g++ build-essential gcc-aarch64-linux-gnu acpica-tools python3-pyelftools uuid-dev python-is-python3 device-tree-compiler
   ```

2. For the MCU doorbell build, also install the bare-metal Arm toolchain (`arm-none-eabi-gcc` on Arch Linux).

   ```bash
   sudo apt install gcc-arm-none-eabi
   ```

Path 1 (EL2 ITS shim only):

1. Clone upstream `edk2-rk3588` with submodules.

   ```bash
   git clone https://github.com/edk2-porting/edk2-rk3588.git --recursive
   ```

2. Enter the `edk2-rk3588` root directory.

   ```bash
   cd edk2-rk3588
   ```

3. Check out the upstream baseline commit `be4d361`.

   ```bash
   git checkout be4d361
   ```

4. Apply the 2 prerequisite patches from `its-shim/series/prereq/` (`rk3588-mem-atag`: `47b613b`, `c775734`).

   ```bash
   git am --keep-cr <repo-path>/its-shim/series/prereq/*.patch
   ```

5. Apply the 5 shim patches from `its-shim/series/patches-on-upstream/` (keep `--keep-cr` to preserve CRLF in EDK2 source files; see [its-shim/series/README.md](its-shim/series/README.md)).

   ```bash
   git am --keep-cr <repo-path>/its-shim/series/patches-on-upstream/*.patch
   ```

6. Copy the warm-reset I-cache invalidation patch into `edk2-patches/` (applied automatically by `build.sh`). Required for `DEBUG` builds with the EL2 shim and strongly recommended for `RELEASE` (see `ESR 0x02000000` / `EC=0x00` under [Known Limitations](#known-limitations)).

   ```bash
   cp <repo-path>/doorbell/src/edk2-patches/0001-UefiCpuPkg-ArmMmuLib-Invalidate-I-cache-after-re-ena.patch edk2-patches/
   ```

7. Build using an existing upstream board config such as `rock-5b`. For boards not yet upstream (such as Radxa ROCK 5T), provide a corresponding `configs/<device>.conf` and pass it to `-d`.

   ```bash
   ./build.sh -d rock-5b -r RELEASE
   ```

Path 2 (MCU doorbell, coexists with EL2 ITS shim):

1. Complete steps 1–5 of Path 1 first (clone, `cd edk2-rk3588`, check out `be4d361`, and apply both `prereq/` and `patches-on-upstream/`). `doorbell/src/edk2-rockchip/` builds on top of `ItsShimLib` and will not compile without the shim patches.
2. From the `edk2-rk3588` root directory, overlay `doorbell/src/edk2-rockchip/` onto `edk2-rockchip/`.

   ```bash
   cp -r <repo-path>/doorbell/src/edk2-rockchip/. edk2-rockchip/
   ```

3. From the `edk2-rk3588` root directory, overlay `doorbell/src/edk2-patches/` onto `edk2-patches/`.

   ```bash
   cp -r <repo-path>/doorbell/src/edk2-patches/. edk2-patches/
   ```

4. From the `edk2-rk3588` root directory, overlay `doorbell/src/arm-trusted-firmware-patches/` onto `arm-trusted-firmware-patches/`. Patch `0011` is applied with the patchset but defaults to `RK3588_SUSPEND_WAKEUP=0` (compiled out unless `--rk3588-suspend-wakeup` is passed).

   ```bash
   cp -r <repo-path>/doorbell/src/arm-trusted-firmware-patches/. arm-trusted-firmware-patches/
   ```

5. Copy `build.sh` and `README.md` into the `edk2-rk3588` root directory (do not copy `doorbell/src/arm-trusted-firmware/`, which is an expanded reference copy of patch `0010`).

   ```bash
   cp <repo-path>/doorbell/src/build.sh <repo-path>/doorbell/src/README.md .
   ```

6. Mark `build.sh` executable (if copied from a Windows mount, you may also reset regular copied source files to mode `644`).

   ```bash
   chmod 755 build.sh
   ```

7. Build using an existing upstream board config such as `rock-5b` (or your own `configs/<device>.conf`). Keep `--rk3588-suspend-wakeup` to enable Armbian `echo mem` wake-up, or omit it if not needed.

   ```bash
   ./build.sh -d rock-5b -r RELEASE --msi-doorbell --rk3588-suspend-wakeup
   ```

Output: full SPI image `RK3588_NOR_FLASH.img` and FIT image `workspace/<device>_EFI.itb`. `build.sh` automatically applies patches to `arm-trusted-firmware/` and `edk2/`. If upstream commits diverge from overlaid files, merge manually based on `patch` output.

> **Warning**: To preserve UEFI boot entries and settings, flash only the FIT region starting at `0x100000` (`<device>_EFI.itb`) and verify by reading it back. Although upstream notes that variable contents are not packed into the image, `RK3588_NOR_FLASH.img` is an 8 MB full image based on `NOR_FLASH_IMAGE.fd` with blank padding across `0x7C0000..0x7FFFFF`; flashing the full image wipes the UEFI variable store starting at `0x7C0000`. See the Flash layout section in `doorbell/src/README.md`.

### Switching in UEFI Setup

1. At boot, open `Device Manager` → `Rockchip Platform Configuration` → `ACPI / Device Tree`.
2. Select `GIC ITS for MSI (EL2 shim, experimental)` to configure `ItsShimMode`, or `MSI via MCU doorbells (experimental)` to configure `AcpiMsiDoorbell`.
3. Pick a mode value (`Next boot only` is recommended for initial testing):
   - `0`: `Disabled` (default).
   - `1`: `Enabled` (every boot).
   - `2`: `Next boot only` (next boot only).
4. Press `F10` to save (do not press `F9`).
5. Perform a full reboot.

Result: the MCU doorbell option is shown only in `--msi-doorbell` builds, and is grayed out whenever `ItsShimMode` is not `Disabled`.

### Switching and Querying on Windows

The scripts below live in `test/windows/`, require Administrator privileges, and depend on `uefivar.ps1` in the same directory. `rock5t-mode.ps1` switches the EL2 ITS shim only and does not modify `AcpiMsiDoorbell`; if the MCU doorbell was previously enabled, disable `AcpiMsiDoorbell` in UEFI Setup first.

1. Change to `test\windows`.

   ```powershell
   cd test\windows
   ```

2. Pick one of the two switching methods below (do not run both back-to-back):

   - **Method A (toggle shim only)**: sets `ItsShimMode` and `hypervisorlaunchtype` without changing hibernation or NIC registry settings and without rebooting automatically. Perform a full reboot manually afterwards.

     ```powershell
     powershell -ExecutionPolicy Bypass -File its-shim-mode.ps1 -Mode on
     ```

   - **Method B (one-step switch for shim, hibernation, and RTL8125 MSI)**: switches between virtualization mode (`-Mode virt`) and EL2 ITS shim MSI mode (`-Mode msi`). Requires **PowerShell 7 (`pwsh`)** and **reboots automatically after 10 seconds** (pass `-NoRestart` to skip reboot).

     ```powershell
     pwsh -File rock5t-mode.ps1 -Mode msi
     ```

3. After rebooting, run `its-shim-mode.ps1` with no arguments to check `irqs=` and `msi=` for each PCI device.

   ```powershell
   powershell -ExecutionPolicy Bypass -File its-shim-mode.ps1
   ```

   Result: with MSI active, NVMe reports `irqs=9 msi=9`; when disabled, `irqs=1 msi=0`.

4. Read `ItsShimStatus` (on Linux, run `python3 -I test/armbian/shimstat.py`).

   ```powershell
   powershell -ExecutionPolicy Bypass -File uefivar.ps1 -Name ItsShimStatus -Guid 10f41c33-a468-42cd-85ee-7043213f73a3
   ```

5. Read `MsiDoorbellStatus` (80 bytes).

   ```powershell
   powershell -ExecutionPolicy Bypass -File uefivar.ps1 -Name MsiDoorbellStatus -Guid 10f41c33-a468-42cd-85ee-7043213f73a3
   ```

   Result: little-endian first 4 bytes equal `1` when the doorbell is active, or `2` when suppressed because the EL2 ITS shim is running.

   > Note: `MsiDoorbellStatus` is published only when `AcpiMsiDoorbell` is `1` or `2` for the current boot; reading it while disabled returns "not found", which is expected.

### Recovery When the Board Fails to Boot

1. If `Next boot only` was selected, reboot once to fall back to `Disabled`.
2. If mandatory VBS blocks Windows boot under the EL2 ITS shim, disable the shim in UEFI Setup.
3. If UEFI Setup is unreachable, hold the recovery button on power-on to enter MaskROM and re-flash SPI flash.

## Repository Layout

Directory roles:

- **Required for building**: `its-shim/series/prereq/`, `its-shim/series/patches-on-upstream/`, and `doorbell/src/` (`edk2-rockchip/`, `edk2-patches/`, `arm-trusted-firmware-patches/`, `build.sh`).
- **Expanded reference snapshots (Chinese comments)**: `its-shim/src/` (exact 23 added/modified files) and `doorbell/src/arm-trusted-firmware/` (expanded copy of patch `0010`); for code reading only—do not overlay on top of the patches.
- **Maintainer build helpers**: `doorbell/scripts/` and `its-shim/scripts/` for standalone PMU_M0 builds, patch export, tree sync, and patch series checks.
- **Verification and porting toolkit**: `test/` (see [test/README.md](test/README.md), Chinese) and HAL disassembly scripts under `notes/its/`.

| Path | Description |
|---|---|
| [doorbell/README.md](doorbell/README.md) | MCU doorbell design, doorbell block layout, SiP ABI, build flags, security model, and test summary (Chinese) |
| `doorbell/src/` | MCU doorbell and common fix patches/overlays (TF-A `0010`, optional wake-up `0011`, PMU_M0 firmware, `edk2-patches/0001` `ArmMmuLib` fix, `edk2-patches/0002` `MAIR_EL2` fix, `OsIdentification.c`, and `build.sh`) |
| `doorbell/scripts/` | Scripts for standalone PMU_M0 builds, TF-A patch export, and tree sync (supports native Linux and Windows Git Bash + WSL) |
| [ItsShim-en.md](its-shim/src/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShim-en.md) | EL2 ITS shim design document (English; Chinese baseline at [its-shim/README.md](its-shim/README.md)) |
| [its-shim/series/README.md](its-shim/series/README.md) | Prerequisite patches (`prereq/`) and 5 EL2 shim patches (`patches-on-upstream/`) with baseline instructions (Chinese) |
| `its-shim/src/`, `its-shim/scripts/` | 23 modified/added reference files for the EL2 ITS shim, plus series generation and offline verification scripts |
| [notes/pcie-gica-reachability.md](notes/pcie-gica-reachability.md) | PCIe master write reachability experiments and EL2 ITS shim performance/compatibility measurements (Chinese) |
| [notes/gicv2m-mbi.md](notes/gicv2m-mbi.md) | Analysis of why direct GICv2m/MBI writes cannot work on RK3588 (Chinese) |
| [notes/win-hal-v2m-analysis.md](notes/win-hal-v2m-analysis.md) | Disassembly findings on how Windows 26100.9457 handles MADT GIC MSI Frames (Chinese) |
| [notes/its/win-hal-its-analysis.md](notes/its/win-hal-its-analysis.md) | Disassembly findings on how Windows 26100.9457 initializes GIC ITS and LPIs (Chinese) |
| [test/README.md](test/README.md) | Index of verification and porting scripts across `test/armbian/`, `test/windows/`, `test/uefi/`, and `test/host/` (Chinese) |

## Glossary

| Term | Meaning |
|---|---|
| GIC-600 | Arm interrupt controller integrated in RK3588 |
| GICD, GICR, GICA | GIC Distributor, Redistributor, and message-based interrupt alias page |
| SPI, LPI, INTID | Shared Peripheral Interrupt, Locality-specific Peripheral Interrupt (via ITS), and GIC interrupt ID |
| `GICD_SETSPI_NSR` | GICD offset `0x40` register; writing an INTID sets the corresponding SPI pending |
| PMU_M0 | Cortex-M0 microcontroller inside the RK3588 PMU subsystem |
| stage 2 | Second-stage address translation applied by EL2 to EL1/EL0 accesses |
| `EndOfDxe` | UEFI event marking the end of DXE; third-party drivers and OS loaders run after it |
| BL31 | Secure firmware running at EL3 (open TF-A or rkbin) |
| FACS | Firmware ACPI Control Structure; its Hardware Signature validates hibernation images |
| IORT, MADT, FADT, MCFG | ACPI tables describing ITS/SMMU mappings, interrupt controllers, platform flags, and PCIe configuration space |

## Acknowledgements

Thanks to Mario Bălănică (maintainer of `edk2-rk3588`) for suggesting the core idea behind the MCU doorbell approach: reserving DRAM pages laid out as GICv2m frames for each SPI, declaring them individually in MADT, and having a spare on-chip MCU poll the doorbells and forward writes to `GICD_SETSPI_NSR`, enabling PCIe MSI while keeping EL2 free.

![Screenshot of Mario suggesting the MCU doorbell idea](assets/mario-mcu-doorbell-idea.png)
