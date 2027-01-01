#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent

function _help(){
    echo
    echo "Build EDK2 for Rockchip RK3588 platforms."
    echo
    echo "Usage: build.sh [options]"
    echo
    echo "Options:"
    echo "  -d, --device DEV            Build for DEV, or 'all'."
    echo "  -r, --release MODE          Release mode for building, default is 'DEBUG', 'RELEASE' alternatively (case-insensitive)."
    echo "  -t, --toolchain TOOLCHAIN   Set toolchain, default is 'GCC'."
    echo "  --open-tfa ENABLE           Use open-source TF-A submodule. Default: ${OPEN_TFA}"
    echo "  --tfa-flags \"FLAGS\"         Flags appended to open TF-A build process."
    echo "  --msi-doorbell              Build the experimental MSI doorbells forwarded by the PMU"
    echo "                              Cortex-M0 (open TF-A only, needs arm-none-eabi-gcc). Default: off"
    echo "  --msi-doorbell-runtime-log  Keep the TF-A console at runtime for the MSI doorbell logs. It shares"
    echo "                              the UART with EDK2 and the OS. Needs --msi-doorbell. Default: off"
    echo "  --rk3588-suspend-wakeup     Enable optional open TF-A suspend/wakeup support (patch 0011 is always applied"
    echo "                              with the patchset but compiles out when RK3588_SUSPEND_WAKEUP=0; e.g. ROCK 5T"
    echo "                              PWRON/RTC GPIO0 wakeup). Default: off"
    echo "  --edk2-flags \"FLAGS\"        Flags appended to the EDK2 build process."
    echo "  --skip-patchsets            Skip applying upstream submodule patchsets during development."
    echo "  -C, --clean                 Clean workspace and output."
    echo "  -D, --distclean             Clean up all files that are not in repo."
    echo "  -h, --help                  Show this help."
    echo
    exit "${1}"
}

function _error() { echo "${@}" >&2; exit 1; }

#
# --msi-doorbell：TF-A 源码树必须完整含有当前的 MSI 门铃补丁 0010。不含本服务
# 的树会忽略 RK3588_MSI_DOORBELL=1，编出不含本服务的 BL31；含旧版补丁的树编
# 出与 edk2 不配套的 BL31。例如带 --skip-patchsets 时，树中可能没有应用过补
# 丁，或者是更新补丁之前应用的。因此反向试应用补丁 0010（不改动文件），能完整
# 反向应用才说明当前版本已完整应用。patch 缺省允许 2 行上下文不符（fuzz），
# 旧版补丁与当前版本仅差上下文时也能反向应用，因此以 --fuzz=0 要求上下文完全
# 相符。
#
function _check_tfa_msi_doorbell() {
    local tfa="${ROOTDIR}/arm-trusted-firmware"
    local patch_file

    patch_file=$(ls "${ROOTDIR}"/arm-trusted-firmware-patches/0010-*.patch 2>/dev/null | head -n 1)
    [ -n "${patch_file}" ] || _error "--msi-doorbell: arm-trusted-firmware-patches/0010-*.patch not found"
    if ! patch -R --dry-run --fuzz=0 -f -s -p1 -d "${tfa}" < "${patch_file}" > /dev/null 2>&1; then
        _error "--msi-doorbell: ${tfa} does not have the current $(basename "${patch_file}") (MSI doorbell service) fully applied"
    fi
}

function _check_tfa_suspend_wakeup() {
    local tfa="${ROOTDIR}/arm-trusted-firmware"
    local patch_file

    patch_file=$(ls "${ROOTDIR}"/arm-trusted-firmware-patches/0011-*.patch 2>/dev/null | head -n 1)
    [ -n "${patch_file}" ] || _error "--rk3588-suspend-wakeup: arm-trusted-firmware-patches/0011-*.patch not found"
    if ! patch -R --dry-run --fuzz=0 -f -s -p1 -d "${tfa}" < "${patch_file}" > /dev/null 2>&1; then
        _error "--rk3588-suspend-wakeup: ${tfa} does not have the current $(basename "${patch_file}") (RK3588 suspend/wakeup) fully applied"
    fi
}

function apply_patchset() {
    ${SKIP_PATCHSETS} && return 0

    local patches_dir="$1"
    local target_dir="$2"

    [ ! -d "${patches_dir}" ] && return 0

    if [ ! -d "${target_dir}" ]; then
        echo "Patchset target directory does not exist: ${target_dir}"
        return 1
    fi

    echo "Checking patchset ${patches_dir} for ${target_dir}"

    local patchset_name=$(basename "${patches_dir}")
    local patchset_marker="${target_dir}/.patchset_${patchset_name}"
    # 补丁文件名与内容的摘要，记在标记文件中：原地改写补丁文件不改变目录的修改时间
    local patchset_hash=$(cd "${patches_dir}" && sha256sum -- *.patch 2>/dev/null | sha256sum | cut -d ' ' -f 1)

    # 上游 edk2-rk3588 及旧版构建脚本均以 touch 写入空的标记文件，仅比较修改时间。空标记与摘要不符，会使子模块被
    # reset --hard 与 clean -xfd，丢弃其中未提交的改动；这与 --msi-doorbell 无关。因此，标记为空、且补丁目录不比标记新时，
    # 按仅比较修改时间的判断视为已应用，仅补写摘要。限制：空标记写下之后原地改写过的补丁文件，此时不会重新应用。
    if [ -f "${patchset_marker}" ] && [ ! -s "${patchset_marker}" ] && [ ! "${patches_dir}" -nt "${patchset_marker}" ]; then
        echo "${patchset_hash}" > "${patchset_marker}"
    fi

    if [ ! -f "${patchset_marker}" ] || [ "${patches_dir}" -nt "${patchset_marker}" ] ||
       [ "$(cat "${patchset_marker}")" != "${patchset_hash}" ]; then
        echo "Patchset needs to be (re)applied"
        if ! git -C "${target_dir}" reset --hard || ! git -C "${target_dir}" clean -xfd; then
            echo "Failed to reset git repository - aborting"
            return 1
        fi
    else
        echo "Patchset already applied - skipping"
        return 0
    fi

    local patch_file
    local patch_count=0

    for patch_file in "${patches_dir}"/*.patch; do
        [ -f "${patch_file}" ] || continue

        local patch_name=$(basename "${patch_file}")
        echo "Patch ${patch_count}: ${patch_name}"

        if patch -p1 -d "${target_dir}" < "${patch_file}"; then
            echo "  Successfully applied"
            ((patch_count++))
        else
            echo "  Failed to apply - aborting"
            return 1
        fi
    done

    echo "${patchset_hash}" > "${patchset_marker}"

    echo "Patchset summary: ${patch_count} applied"
    return 0
}

function _build_idblock() {
    echo " => Building idblock.bin"
    pushd ${WORKSPACE}

    FLASHFILES="FlashHead.bin FlashData.bin FlashBoot.bin"
    rm -f rk35*_spl_loader_*.bin idblock.bin rk35*_ddr_*.bin rk35*_usbplug*.bin UsbHead.bin ${FLASHFILES}

    DDRBIN_RKBIN=$(grep '^FlashData' ${ROOTDIR}/misc/rkbin/RKBOOT/${MINIALL_INI} | cut -d = -f 2-)
    SPL_RKBIN=$(grep '^FlashBoot' ${ROOTDIR}/misc/rkbin/RKBOOT/${MINIALL_INI} | cut -d = -f 2-)

    DDRBIN="${ROOTDIR}/misc/rkbin/${DDRBIN_RKBIN}"

    #
    # SPL v1.13 has broken SD card support!
    # Use v1.12 instead.
    #
    # SPL="${ROOTDIR}/misc/rkbin/${SPL_RKBIN}"
    SPL="${ROOTDIR}/misc/rk3588_spl_v1.12.bin"

    # Create idblock.bin
    ${ROOTDIR}/misc/tools/${MACHINE_TYPE}/mkimage -n rk3588 -T rksd -d ${DDRBIN}:${SPL} idblock.bin

    popd
    echo " => idblock.bin build done"
}

#
# 核对编出的 BL31 是否含门铃服务，与是否带 --msi-doorbell 一致；不一致时报错退出。按符号判断：rk3588_m0_doorbell_bin（MCU
# 镜像，m0_fw.S）与 msi_db_lock（msi_doorbell.c 的锁），两者仅在 RK3588_MSI_DOORBELL=1 时编入，发行版与调试版都保留（发行版中
# msi_doorbell_sip_handler 等函数被内联，没有符号）。本文件后部对 --tfa-flags 与环境变量的检查只针对已知的输入渠道，make 还有
# 其它输入（例如环境变量 MAKEFILES 指定的 makefile），这一步按产物核对。只核对是否含本服务，不核对运行时串口的开关
# （RK3588_MSI_DOORBELL_RUNTIME_LOG）。只读 bl31.elf，不改变产物。
#
function _check_tfa_msi_doorbell_symbols() {
    local elf="${ROOTDIR}/arm-trusted-firmware/${TFA_BUILD_BASE}/${TFA_PLAT}/${RELEASE_TYPE,,}/bl31/bl31.elf"
    local nm="${CROSS_COMPILE:-}nm"
    local syms

    [ -f "${elf}" ] || _error "BL31 not found at ${elf}"
    syms=$("${nm}" "${elf}") || _error "${nm} failed on ${elf}"
    if grep -qE ' (rk3588_m0_doorbell_bin|msi_db_lock)$' <<< "${syms}"; then
        if ! ${MSI_DOORBELL}; then
            _error "${elf} contains the MSI doorbell service (rk3588_m0_doorbell_bin or msi_db_lock) but --msi-doorbell was not given; check MAKEFILES and other make inputs"
        fi
    elif ${MSI_DOORBELL}; then
        _error "${elf} lacks the MSI doorbell service (no rk3588_m0_doorbell_bin or msi_db_lock) although --msi-doorbell was given; check MAKEFILES and other make inputs"
    fi
}

function _check_tfa_suspend_wakeup_symbols() {
    local elf="${ROOTDIR}/arm-trusted-firmware/${TFA_BUILD_BASE}/${TFA_PLAT}/${RELEASE_TYPE,,}/bl31/bl31.elf"
    local nm="${CROSS_COMPILE:-}nm"
    local syms

    [ -f "${elf}" ] || _error "BL31 not found at ${elf}"
    syms=$("${nm}" "${elf}") || _error "${nm} failed on ${elf}"
    if grep -qE ' (rk3588_suspend_wakeup_cfg|rk3588_suspend_wakeup_lock)$' <<< "${syms}"; then
        if ! ${RK3588_SUSPEND_WAKEUP}; then
            _error "${elf} contains RK3588 suspend/wakeup support (rk3588_suspend_wakeup_cfg/lock) but --rk3588-suspend-wakeup was not given; check MAKEFILES and other make inputs"
        fi
    elif ${RK3588_SUSPEND_WAKEUP}; then
        _error "${elf} lacks RK3588 suspend/wakeup support (no rk3588_suspend_wakeup_cfg/lock) although --rk3588-suspend-wakeup was given; check MAKEFILES and other make inputs"
    fi
}

function _build_fit() {
    echo " => Building FIT"
    pushd ${WORKSPACE}

    BL31_RKBIN=$(grep '^PATH=.*_bl31_' ${ROOTDIR}/misc/rkbin/RKTRUST/${TRUST_INI} | cut -d = -f 2-)
    BL32_RKBIN=$(grep '^PATH=.*_bl32_' ${ROOTDIR}/misc/rkbin/RKTRUST/${TRUST_INI} | cut -d = -f 2-)

    BL31="${ROOTDIR}/misc/rkbin/${BL31_RKBIN}"
    BL32="${ROOTDIR}/misc/rkbin/${BL32_RKBIN}"

    if ${OPEN_TFA}; then
        BL31="${ROOTDIR}/arm-trusted-firmware/${TFA_BUILD_BASE}/${TFA_PLAT}/${RELEASE_TYPE,,}/bl31/bl31.elf"
    fi

    rm -f bl31_0x*.bin ${WORKSPACE}/BL33_AP_UEFI.Fv ${SOC_L}_${DEVICE}_EFI.its

    ${ROOTDIR}/misc/extractbl31.py ${BL31}

    #
    # Emit one FIT image node per BL31 PT_LOAD segment.
    #
    # Which segments exist is up to the linker, and it moves with the TF-A
    # version: through v2.12 rk3588 produced a single writable segment plus
    # PMUSRAM, while v2.15 turns on the platform linker script and splits the
    # main one into separate read-only and read-write segments. A fixed list in
    # the .its silently drops any segment nobody thought to add -- BL31 is then
    # loaded with that part of itself missing and dies before it can report why.
    #
    # extractbl31.py names each file after its load address, zero padded to
    # eight hex digits, so sorting the names sorts them by address. The lowest
    # is where BL31 is entered and becomes the FIT's "firmware"; the rest have
    # to be listed as loadables or they are not loaded at all.
    #
    ATF_NODES="$(mktemp)"
    ATF_LOADABLES=""
    ATF_INDEX=0

    for ATF_SEG in $(ls bl31_0x*.bin 2>/dev/null | sort); do
        ATF_ADDR="${ATF_SEG#bl31_}"
        ATF_ADDR="${ATF_ADDR%.bin}"
        ATF_INDEX=$((ATF_INDEX + 1))

        cat >> "${ATF_NODES}" <<EOF
		atf-${ATF_INDEX} {
			description = "ARM Trusted Firmware";
			data = /incbin/("./${ATF_SEG}");
			type = "firmware";
			arch = "arm64";
			os = "arm-trusted-firmware";
			compression = "none";
			load = <${ATF_ADDR}>;
			hash {
				algo = "sha256";
			};
		};
EOF

        if [ ${ATF_INDEX} -gt 1 ]; then
            ATF_LOADABLES="${ATF_LOADABLES}\"atf-${ATF_INDEX}\", "
        fi
    done

    if [ ${ATF_INDEX} -eq 0 ]; then
        rm -f "${ATF_NODES}"
        _error "No BL31 segments extracted from ${BL31}"
    fi

    cp ${BL32} ${WORKSPACE}/bl32.bin
    cp ${ROOTDIR}/misc/${SOC_L}_spl.dtb ${WORKSPACE}/${DEVICE}.dtb
    cp ${WORKSPACE}/Build/${PLATFORM_NAME}/${RELEASE_TYPE}_${TOOLCHAIN}/FV/BL33_AP_UEFI.Fv ${WORKSPACE}/
    sed -e "s,@DEVICE@,${DEVICE},g" \
        -e "s|@ATF_LOADABLES@|${ATF_LOADABLES}|" \
        -e "/@ATF_IMAGES@/r ${ATF_NODES}" \
        -e "/@ATF_IMAGES@/d" \
        ${ROOTDIR}/misc/uefi_${SOC_L}.its > ${SOC_L}_${DEVICE}_EFI.its
    rm -f "${ATF_NODES}"
    ${ROOTDIR}/misc/tools/${MACHINE_TYPE}/mkimage -f ${SOC_L}_${DEVICE}_EFI.its -E ${DEVICE}_EFI.itb

    popd
    echo " => FIT build done"
}

function _pack_image() {
    _build_idblock
    _build_fit

    echo " => Building 8MB NOR FLASH IMAGE"
    cp ${WORKSPACE}/Build/${PLATFORM_NAME}/${RELEASE_TYPE}_${TOOLCHAIN}/FV/NOR_FLASH_IMAGE.fd ${WORKSPACE}/RK3588_NOR_FLASH.img

    # GPT at 0x0, size:0x4400
    dd if=${ROOTDIR}/misc/rk3588_spi_nor_gpt.img of=${WORKSPACE}/RK3588_NOR_FLASH.img
    # idblock at 0x8000
    dd if=${WORKSPACE}/idblock.bin of=${WORKSPACE}/RK3588_NOR_FLASH.img bs=1K seek=32
    # FIT Image at 0x100000
    dd if=${WORKSPACE}/${DEVICE}_EFI.itb of=${WORKSPACE}/RK3588_NOR_FLASH.img bs=1K seek=1024
    cp ${WORKSPACE}/RK3588_NOR_FLASH.img ${ROOTDIR}/
}

function _build(){
    local DEVICE="${1}"; shift

    #
    # Grab platform parameters
    #
    if [ -f "configs/${DEVICE}.conf" ]
    then source "configs/${DEVICE}.conf"
    else _error "Device configuration not found"
    fi
    if [ -f "configs/${SOC}.conf" ]
    then source "configs/${SOC}.conf"
    else _error "SoC configuration not found"
    fi
    typeset -l SOC_L="$SOC"

    # 删除上一次编译留下的固件映像：_pack_image 在 ${WORKSPACE} 中生成 RK3588_NOR_FLASH.img，再复制到 ${ROOTDIR}。只删这两个
    # 确切的文件名，不用通配符，${ROOTDIR} 中名字相近的其它文件（例如手工保存的 RK3588_backup_NOR_FLASH.img）不受影响。上游
    # 此处为 rm -f "${OUTDIR}/RK35*_NOR_FLASH.img"：通配符在引号内不展开，OUTDIR（调用时的当前目录）也不一定是 ROOTDIR，实际
    # 什么都不删；本次编译中途失败（例如下面的 BL31 符号核对不符）时，旧映像仍在，可能被误刷。
    rm -f "${ROOTDIR}/RK3588_NOR_FLASH.img" "${WORKSPACE}/RK3588_NOR_FLASH.img"

    #
    # Build TF-A
    #
    if ${OPEN_TFA}; then
        apply_patchset "${ROOTDIR}/arm-trusted-firmware-patches" "${ROOTDIR}/arm-trusted-firmware" || exit 1
        ${MSI_DOORBELL} && _check_tfa_msi_doorbell
        ${RK3588_SUSPEND_WAKEUP} && _check_tfa_suspend_wakeup

        pushd arm-trusted-firmware

        if [ ${RELEASE_TYPE} == "DEBUG" ]; then
            DEBUG=1
        else
            DEBUG=0
        fi

        make PLAT=${TFA_PLAT} DEBUG=${DEBUG} ${TFA_OPT_FLAGS} all ${TFA_FLAGS}

        popd
        _check_tfa_msi_doorbell_symbols
        _check_tfa_suspend_wakeup_symbols
    fi

    #
    # Build EDK2
    #
    apply_patchset "${ROOTDIR}/edk2-patches" "${ROOTDIR}/edk2" || exit 1
    apply_patchset "${ROOTDIR}/devicetree/mainline/patches" "${ROOTDIR}/devicetree/mainline/upstream" || exit 1

    [ -d "${WORKSPACE}/Conf" ] || mkdir -p "${WORKSPACE}/Conf"

    export GCC_AARCH64_PREFIX="${CROSS_COMPILE}"
    export CLANG38_AARCH64_PREFIX="${CROSS_COMPILE}"
    PACKAGES_PATH="${ROOTDIR}"
    PACKAGES_PATH+=":${ROOTDIR}/devicetree"
    PACKAGES_PATH+=":${ROOTDIR}/edk2"
    PACKAGES_PATH+=":${ROOTDIR}/edk2-non-osi"
    PACKAGES_PATH+=":${ROOTDIR}/edk2-platforms"
    PACKAGES_PATH+=":${ROOTDIR}/edk2-rockchip"
    PACKAGES_PATH+=":${ROOTDIR}/edk2-rockchip-non-osi"
    export PACKAGES_PATH

    make -C "${ROOTDIR}/edk2/BaseTools"
    source "${ROOTDIR}/edk2/edksetup.sh" --reconfig

    build \
        -s \
        -n 0 \
        -a AARCH64 \
        -t "${TOOLCHAIN}" \
        -p "${ROOTDIR}/${DSC_FILE}" \
        -b "${RELEASE_TYPE}" \
        -D FIRMWARE_VER="${GIT_COMMIT}" \
        ${EDK2_MSI_DOORBELL_FLAGS} \
        -D NETWORK_ALLOW_HTTP_CONNECTIONS=TRUE \
        -D NETWORK_ISCSI_ENABLE=TRUE \
        -D INCLUDE_TFTP_COMMAND=TRUE \
        --pcd gRockchipTokenSpaceGuid.PcdFitImageFlashAddress=0x100000 \
        ${EDK2_FLAGS}

    #
    # Compile final image
    #
    _pack_image

    echo "Build done: RK3588_NOR_FLASH.img"
}

function _clean() { rm --one-file-system --recursive --force "${OUTDIR}"/workspace "${OUTDIR}"/RK3588_*.img; }
function _distclean() { if [ -d .git ]; then git clean -xdf; else _clean; fi; }

#
# Default variables
#
typeset -l DEVICE
typeset -u RELEASE_TYPE
DEVICE=""
RELEASE_TYPE=DEBUG
TOOLCHAIN=GCC
OPEN_TFA=true
TFA_FLAGS=""
EDK2_FLAGS=""
MSI_DOORBELL=false
MSI_DOORBELL_RUNTIME_LOG=false
RK3588_SUSPEND_WAKEUP=false
SKIP_PATCHSETS=false
CLEAN=false
DISTCLEAN=false
OUTDIR="${PWD}"

#
# Get options
#
OPTS=$(getopt -o "d:r:t:CDh" -l "device:,release:,toolchain:,open-tfa:,tfa-flags:,edk2-flags:,msi-doorbell,msi-doorbell-runtime-log,rk3588-suspend-wakeup,skip-patchsets,clean,distclean,help" -n build.sh -- "${@}") || _help $?
eval set -- "${OPTS}"
while true; do
    case "${1}" in
        -d|--device) DEVICE="${2}"; shift 2 ;;
        -r|--release) RELEASE_TYPE="${2}"; shift 2 ;;
        -t|--toolchain) TOOLCHAIN="${2}"; shift 2 ;;
        --open-tfa) OPEN_TFA="${2}"; shift 2 ;;
        --tfa-flags) TFA_FLAGS="${2}"; shift 2 ;;
        --edk2-flags) EDK2_FLAGS="${2}"; shift 2 ;;
        --msi-doorbell) MSI_DOORBELL=true; shift ;;
        --msi-doorbell-runtime-log) MSI_DOORBELL_RUNTIME_LOG=true; shift ;;
        --rk3588-suspend-wakeup) RK3588_SUSPEND_WAKEUP=true; shift ;;
        --skip-patchsets) SKIP_PATCHSETS=true; shift ;;
        -C|--clean) CLEAN=true; shift ;;
        -D|--distclean) DISTCLEAN=true; shift ;;
        -h|--help) _help 0; shift ;;
        --) shift; break ;;
        *) break ;;
    esac
done
if [[ -n "${@}" ]]; then
    echo "Invalid additional arguments '${@}'"
    _help 1
fi

if "${DISTCLEAN}"; then _distclean; exit "$?"; fi
if "${CLEAN}"; then _clean; exit "$?"; fi

[ -z "${DEVICE}" ] && _help 1
[ -f "configs/${DEVICE}.conf" ] || [ "${DEVICE}" == "all" ] || _error "Device configuration not found"

#
# 由 PMU Cortex-M0 转发的 MSI 门铃：TF-A 服务与 edk2 设置项一起开关。
# --msi-doorbell-runtime-log 另使 TF-A 在运行时保留串口，仅与 --msi-doorbell 同用。
#
TFA_BUILD_BASE=build
TFA_OPT_FLAGS=""
EDK2_MSI_DOORBELL_FLAGS=""
if ${MSI_DOORBELL_RUNTIME_LOG} && ! ${MSI_DOORBELL}; then
    _error "--msi-doorbell-runtime-log needs --msi-doorbell"
fi
# TF-A 的 RK3588_MSI_DOORBELL 与 RK3588_MSI_DOORBELL_RUNTIME_LOG 仅由上述两个选项决定。
# - --tfa-flags 在 make 命令行上位于本脚本的参数之后，同名的赋值覆盖本脚本的取值。不带 --msi-doorbell 时，BL31 可能含本服务而
#   edk2 不发出 SEAL，此后启动的任何代码都能经 START 启动 MCU；带 --msi-doorbell 时，运行时串口可能与选项不符。赋值不止
#   VAR=值 一种写法（:=、?=、+=、!=，以及 --eval=... 等），因此 --tfa-flags 中含子串 RK3588_MSI_DOORBELL 的参数一律
#   拒绝。
# - GNU make 也从环境变量 MAKEFLAGS 与 GNUMAKEFLAGS 读取选项与变量赋值，等同于命令行参数，因此这两个环境变量含该子串时同样
#   拒绝。make 不解析环境变量 MFLAGS，一并检查只为保险。
# - 以上检查各针对一种输入渠道；编完 TF-A 之后，_check_tfa_msi_doorbell_symbols 另按 bl31.elf 的符号核对（不论经哪条渠道）。
#   符号核对只核对 BL31 是否含本服务，不核对运行时串口的开关。
# - platform.mk 以 ?= 取环境变量。带 --msi-doorbell 时，本脚本在 make 命令行上给出两个变量的取值，覆盖环境变量；不带时，make
#   命令与基线相同，因此拒绝环境变量 RK3588_MSI_DOORBELL=1。环境变量 RK3588_MSI_DOORBELL_RUNTIME_LOG=1 由 platform.mk 拒绝。
function _reject_tfa_var() {
    local var_name="$1"
    local cli_hint="$2"
    local enabled="$3"
    local env_name

    [[ "${TFA_FLAGS}" != *"${var_name}"* ]] ||
        _error "--tfa-flags must not mention ${var_name} (found in '${TFA_FLAGS}'); use ${cli_hint}"
    for env_name in MAKEFLAGS GNUMAKEFLAGS MFLAGS; do
        [[ "${!env_name:-}" != *"${var_name}"* ]] ||
            _error "the environment variable ${env_name} must not mention ${var_name} (it is '${!env_name}'); use ${cli_hint}"
    done
    if ! ${enabled} && [ "${!var_name:-}" = 1 ]; then
        _error "${var_name}=1 in the environment needs ${cli_hint}"
    fi
}

if ${OPEN_TFA}; then
    _reject_tfa_var RK3588_MSI_DOORBELL "--msi-doorbell and --msi-doorbell-runtime-log" "${MSI_DOORBELL}"
    _reject_tfa_var RK3588_SUSPEND_WAKEUP "--rk3588-suspend-wakeup" "${RK3588_SUSPEND_WAKEUP}"
fi
# 仅编译参数改变时，TF-A 不重新编译已有的目标文件。因此每种配置使用单独的编译目录，目录名含运行时串口的开关（log0、log1）
# 与可选唤醒开关（suspend-wakeup）。
if ${MSI_DOORBELL}; then
    ${OPEN_TFA} || _error "--msi-doorbell needs the open-source TF-A (--open-tfa true)"
    if ${MSI_DOORBELL_RUNTIME_LOG}; then TFA_RUNTIME_LOG=1; else TFA_RUNTIME_LOG=0; fi
    TFA_BUILD_BASE=build-msi-doorbell-log${TFA_RUNTIME_LOG}
    TFA_OPT_FLAGS="RK3588_MSI_DOORBELL=1 RK3588_MSI_DOORBELL_RUNTIME_LOG=${TFA_RUNTIME_LOG}"
    EDK2_MSI_DOORBELL_FLAGS="-D RK3588_MSI_DOORBELL=TRUE"
fi
if ${RK3588_SUSPEND_WAKEUP}; then
    ${OPEN_TFA} || _error "--rk3588-suspend-wakeup needs the open-source TF-A (--open-tfa true)"
    if ${MSI_DOORBELL}; then
        TFA_BUILD_BASE="${TFA_BUILD_BASE}-suspend-wakeup"
    else
        TFA_BUILD_BASE=build-suspend-wakeup
    fi
    TFA_OPT_FLAGS="${TFA_OPT_FLAGS:+${TFA_OPT_FLAGS} }RK3588_SUSPEND_WAKEUP=1"
fi
if ${MSI_DOORBELL} || ${RK3588_SUSPEND_WAKEUP}; then
    TFA_OPT_FLAGS="BUILD_BASE=${TFA_BUILD_BASE} ${TFA_OPT_FLAGS}"
fi

#
# Get machine architecture
#
MACHINE_TYPE=$(uname -m)

# Fix-up possible differences in reported arch
if [ ${MACHINE_TYPE} == 'arm64' ]; then
    MACHINE_TYPE='aarch64'
elif [ ${MACHINE_TYPE} == 'amd64' ]; then
    MACHINE_TYPE='x86_64'
fi

if [ ${MACHINE_TYPE} != 'aarch64' ]; then
    export CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}"
fi

GIT_COMMIT="$(git describe --tags --always)" || GIT_COMMIT="unknown"

export WORKSPACE="${OUTDIR}/workspace"
[ -d "${WORKSPACE}" ] || mkdir "${WORKSPACE}"

ROOTDIR="$(realpath "$(dirname "$0")")"
cd "${ROOTDIR}" || exit 1

# Exit on first error
set -e

if [ "${DEVICE}" == "all" ]
then
    for i in configs/*.conf; do
        DEV="$(basename "$i" .conf)"
        if [ "${DEV}" != "RK3588" ]
        then
            echo "Building ${DEV}"
            _build "${DEV}"
        fi
    done
else
    _build "${DEVICE}"
fi
