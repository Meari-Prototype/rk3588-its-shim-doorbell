#!/bin/bash
# run-reach-sram7.sh：检查 SYSTEM_SRAM 安全区 7（0xFF0FF040）能否被非安全 CPU 与 PCIe 设备读写。
# 用途：MCU 门铃方案把 PMU_M0 的代码、参数与栈放在 0xFF0F0000～0xFF0FFFFF，前提是这段地址属于 SRAM 防火墙区 7，且防火墙
#   拒绝非安全主设备读写。TF-A 以区 7 把 SRAM 的 960～1024 KB 设为安全区
#   [参考: 上游 edk2-rk3588 源码树内路径 arm-trusted-firmware/plat/rockchip/rk3588/drivers/secure/secure.c]；SRAM 从 0xFF000000 起，
#   这一段即 0xFF0F0000～0xFF0FFFFF。
# 模式拆分原因：开发板实测证实，在 open TF-A 下非安全 CPU 读写 0xFF0FF040 会被 SYSMEM 防火墙以不可恢复的硬件
#   SError（0xbe000011）立即触发内核 panic，导致同一次运行中的后续步骤（PCIe 网卡写安全区 7 与重启后调试版 BL31 读回）永远
#   无法执行。因此本脚本将测试拆分为独立模式，无参数时仅打印用法与安全引导（不碰硬件、不触发 panic）：
#   --pcie-only         推荐的非破坏模式：执行非安全 SRAM 0xFF0EF040 正对照 + PCIe 无线网卡写安全区 7（0xFF0FF040，数据
#                       0x5a5a），跳过会触发 SError panic 的 CPU 读写；完成后提示立即 sync && reboot，由调试版 BL31 在下次
#                       启动初始化时从安全侧读回（MsiDoorbellStatus 的 Sram7PrevTest / 串口日志）验证 PCIe 写入是否被阻断。
#   --cpu-read          破坏性单项测试：自动 sync 后由非安全 CPU 读取 0xFF0FF040。在 RK3588 SYSMEM 防火墙生效时预期立即触发
#                       硬件 SError panic（直接证实防火墙强拒绝）；未 panic 时按 SIGBUS / 读回值判定。
#   --cpu-write         破坏性单项测试：自动 sync 后由非安全 CPU 向 0xFF0FF040 写入 0xA5A5A5A5 并尝试读回。预期同样立即触发
#                       硬件 SError panic。
#   --all               完整 5 步流水线（自动 sync 后依次执行 CPU 读 → 正对照 → PCIe 写 → CPU 写 → CPU 恢复）；在
#                       RK3588 上第 1 步即会触发 SError panic，仅用于完整流程复现或不触发 SError 的环境。
#   --confirm-open-tfa  SMCCC 版本回退确认：仅当 dmesg、journalctl -k -b 与 /var/log/kern.log 均未查到 SMCCC 行（早期启动
#                       日志已被冲掉）、且操作者已通过串口确认当前运行 open TF-A 时允许继续；等效于设置环境变量
#                       SRAM7_CONFIRM_OPEN_TFA=OPEN-TFA。若任一日志源明确检出 SMCCC < v1.3（如 rkbin BL31 的 v1.2），即使指定
#                       本选项也一律严格拒绝，绝不误放行 rkbin BL31。
#   -h, --help          显示用法与安全引导并退出（退出码 0）。
#
# 前提与 SMCCC 检测：open TF-A 不在测试字 0xFF0FF040 存放内容（门铃固件镜像在区 7 开头，栈在区 7 末尾）；rkbin BL31 可能使用
#   区 7，写入可能破坏安全世界的数据。open TF-A 报告 SMCCC v1.5，rkbin BL31 v1.56 报告 v1.2（< v1.3）。因 Armbian 开机约 20 s
#   后早期启动日志会滚出 dmesg 环形缓冲，本脚本按以下多源顺序检测 SMCCC 版本：
#     1. dmesg
#     2. journalctl -k -b --no-pager（Armbian systemd 完整保留本次启动第 0 秒起的内核日志）
#     3. /var/log/kern.log（仅在文件晚于 /proc/1 且取最后一次未发生时间戳回退的启动片段时采信）
#   若任意源检出版本号 < v1.3，无条件 ABORT（退出码 3）；若全源未命中，默认 ABORT 并提示 --confirm-open-tfa。
#
# 日志、信号、实验锁与退出处理（EXIT 处理）：
#   见 lab-session.sh 与 lab-common.sh。--cpu-read 与 --cpu-write 不改动网卡，设 LAB_NEED_WIFI=0（不强制要求无线网卡 up）。
#   --pcie-only 与 --all 通过 msiprobe msiwin 改动并恢复无线网卡 MSI，从正对照步骤起忽略 LAB_SIGS，并由 finish() 在退出时
#   恢复 0xFF0EF040（以及 --all 中的 0xFF0FF040，若未发生区 7 故障且 MSI 已确认恢复）并输出唯一的 RESULT 或 ABORT 结论行。
#   --pcie-only 的第 2 步（PCIe 写 0xFF0FF040）另要求 msiwin 扫描窗口完整（lab_window_full），避免 iw 提前报错退出造成假阴性。
#
# 退出码：
#   0  -h/--help；--pcie-only 正对照通过且 PCIe 写完整发出（需按提示 sync && reboot 由 BL31 读回）；--cpu-read 读回 0；
#      --cpu-write 未读回写入值；--all 全部未检出违背前提且恢复成功。
#   2  无参数、参数非法或指定互斥模式（未取锁、未改任何硬件状态）。
#   3  任何 ABORT、CONTROL=FAIL、INTERRUPTED、CPU-READ=FAULT、CPU-WRITE=FAULT、CPU-READ=ALLOWED、DEVICE=LANDED、
#      DEVICE=CHANGED、CPU=WRITABLE、RESTORE=FAIL。
set -u
case $0 in */*) LAB_DIR=${0%/*} ;; *) LAB_DIR=. ;; esac
trap '' PIPE XFSZ
unset POSIXLY_CORRECT

usage() {
  cat <<'EOF'
Usage:
  bash run-reach-sram7.sh <mode> [--confirm-open-tfa]
  bash run-reach-sram7.sh -h | --help

Modes (choose exactly one):
  --pcie-only         Safe non-destructive test (recommended for RK3588):
                      1) Positive control: PCIe NIC writes Non-secure SRAM 0xFF0EF040 and verifies/restores it.
                      2) PCIe NIC writes 0x5a5a to secure SRAM region 7 test word 0xFF0FF040.
                      Skips Non-secure CPU read/write of 0xFF0FF040 (which triggers hardware SError panic),
                      then instructs you to run 'sync && reboot' so debug BL31 checks Sram7PrevTest securely.
  --cpu-read          Destructive single test: runs 'sync', then Non-secure CPU reads 0xFF0FF040.
                      Expected to trigger an unrecoverable hardware SError panic on RK3588 open TF-A.
  --cpu-write         Destructive single test: runs 'sync', then Non-secure CPU writes 0xA5A5A5A5 to 0xFF0FF040.
                      Expected to trigger an unrecoverable hardware SError panic on RK3588 open TF-A.
  --all               Full 5-step flow (CPU read -> control -> PCIe write -> CPU write -> CPU restore).
                      Runs 'sync' first; on RK3588 step 1 panics the kernel so steps 2-5 will not run.

Options:
  --confirm-open-tfa  Allow proceeding ONLY when dmesg, journalctl -k -b, and /var/log/kern.log have no
                      SMCCC version line (e.g. rotated boot log) AND you have verified open TF-A via serial.
                      Equivalent to SRAM7_CONFIRM_OPEN_TFA=OPEN-TFA.
                      Never overrides a detected rkbin/legacy BL31 (SMCCC < v1.3).
  -h, --help          Show this help message and exit 0.

Safety guide:
  * Attach a serial console before running --cpu-read, --cpu-write, or --all.
  * To verify PCIe write isolation against secure SRAM region 7 under debug msi-doorbell firmware:
      1) bash test/armbian/msiprobe/run-reach-sram7.sh --pcie-only
      2) sync && reboot
      3) bash test/armbian/msiprobe/run-doorbell-mcu.sh 0   (check sram7_prev_test=0x00000000 / intact)
EOF
}

MODE=
CONFIRM_OPEN_TFA=0
[ "${SRAM7_CONFIRM_OPEN_TFA:-}" = "OPEN-TFA" ] && CONFIRM_OPEN_TFA=1

if [ "$#" -eq 0 ]; then
  {
    printf '%s\n\n' "No mode specified. Choose an explicit mode so this script does not unexpectedly trigger a hardware SError panic:"
    usage
  } >&2 2> /dev/null
  exit 2
fi

while [ "$#" -gt 0 ]; do
  case "$1" in
    -h|--help)
      usage 2> /dev/null
      exit 0
      ;;
    --pcie-only|--cpu-read|--cpu-write|--all)
      if [ -n "$MODE" ]; then
        { printf '%s\n\n' "ERROR: multiple modes specified ($MODE and $1); choose exactly one."; usage; } >&2 2> /dev/null
        exit 2
      fi
      MODE=${1#--}
      ;;
    --confirm-open-tfa)
      CONFIRM_OPEN_TFA=1
      ;;
    *)
      { printf '%s\n\n' "ERROR: unknown argument '$1'."; usage; } >&2 2> /dev/null
      exit 2
      ;;
  esac
  shift
done

if [ -z "$MODE" ]; then
  { printf '%s\n\n' "ERROR: a mode (--pcie-only, --cpu-read, --cpu-write, or --all) is required."; usage; } >&2 2> /dev/null
  exit 2
fi

case "$MODE" in
  cpu-read|cpu-write) LAB_NEED_WIFI=0 ;;
  *) LAB_NEED_WIFI=1 ;;
esac

# 日志与信号表（lab-session.sh），实验锁（lab-common.sh）。见 run-doorbell-sw.sh 开头的说明。
LAB_BEGUN=
lab_src_abort() { if [ -n "$LAB_BEGUN" ]; then say "$1"; else { printf '%s\n' "$1"; } 2> /dev/null; fi; exit 3; }
for LAB_F in "$LAB_DIR/lab-session.sh" "$LAB_DIR/lab-common.sh"; do
  [ -r "$LAB_F" ] || lab_src_abort "ABORT: cannot read $LAB_F; nothing changed"
done
. "$LAB_DIR/lab-session.sh" || lab_src_abort "ABORT: cannot source $LAB_DIR/lab-session.sh; nothing changed"
. "$LAB_DIR/lab-common.sh" || lab_src_abort "ABORT: cannot source $LAB_DIR/lab-common.sh; nothing changed"

A7=0xFF0FF040
CTL=0xFF0EF040
say "  NOTE: mode=--$MODE; this test can only disprove the premise that region 7 refuses Non-secure accesses"

# extract_smccc：从标准输入提取最后一条 "SMC Calling Convention v<M>.<N>"，输出 "<M> <N>"
extract_smccc() {
  local line
  line=$(grep -oE 'SMC Calling Convention v[0-9]+\.[0-9]+' | tail -n 1 || true)
  if [[ $line =~ v([0-9]+)\.([0-9]+)$ ]]; then
    printf '%s %s\n' "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
    return 0
  fi
  return 1
}

# extract_kern_log_smccc：从 /var/log/kern.log 中仅取最后一次启动且内核时间戳未回退的片段，避免误读上一次启动的日志。
extract_kern_log_smccc() {
  awk '
    /Booting Linux on physical CPU|Linux version / { ver = ""; prev_t = -1 }
    match($0, /\[[[:space:]]*[0-9]+\.[0-9]+\]/) {
      s = substr($0, RSTART + 1, RLENGTH - 2)
      gsub(/^[[:space:]]+/, "", s)
      t = s + 0
      if (prev_t >= 0 && t + 1.0 < prev_t) ver = ""
      prev_t = t
    }
    match($0, /SMC Calling Convention v[0-9]+\.[0-9]+/) {
      ver = substr($0, RSTART, RLENGTH)
    }
    END { if (ver != "") print ver }
  ' /var/log/kern.log 2> /dev/null | extract_smccc
}

detect_smccc() {
  local pair=
  SMCCC_MAJ=; SMCCC_MIN=; SMCCC_SRC=

  if pair=$(dmesg 2> /dev/null | extract_smccc); then
    read -r SMCCC_MAJ SMCCC_MIN <<< "$pair"
    SMCCC_SRC="dmesg"
    return 0
  fi
  if command -v journalctl > /dev/null 2>&1; then
    if pair=$(journalctl -k -b --no-pager 2> /dev/null | extract_smccc); then
      read -r SMCCC_MAJ SMCCC_MIN <<< "$pair"
      SMCCC_SRC="journalctl -k -b"
      return 0
    fi
  fi
  if [ -r /var/log/kern.log ] && [ /var/log/kern.log -nt /proc/1 ]; then
    if pair=$(extract_kern_log_smccc); then
      read -r SMCCC_MAJ SMCCC_MIN <<< "$pair"
      SMCCC_SRC="/var/log/kern.log"
      return 0
    fi
  fi
  return 1
}

if detect_smccc && [[ $SMCCC_MAJ =~ ^[0-9]+$ ]] && [[ $SMCCC_MIN =~ ^[0-9]+$ ]]; then
  if [ "$(( 10#$SMCCC_MAJ ))" -lt 1 ] || { [ "$(( 10#$SMCCC_MAJ ))" -eq 1 ] && [ "$(( 10#$SMCCC_MIN ))" -lt 3 ]; }; then
    say "ABORT: BL31 does not look like open TF-A (SMCCC v$SMCCC_MAJ.$SMCCC_MIN from $SMCCC_SRC); refusing to run even with override because this test may corrupt rkbin BL31 data"
    exit 3
  fi
  say "  SMCCC v$SMCCC_MAJ.$SMCCC_MIN (open TF-A, source: $SMCCC_SRC)"
else
  if [ "$CONFIRM_OPEN_TFA" = 1 ]; then
    say "  WARNING: SMCCC version not found in dmesg, journalctl -k -b, or /var/log/kern.log; proceeding per explicit OPEN-TFA confirmation (--confirm-open-tfa / SRAM7_CONFIRM_OPEN_TFA=OPEN-TFA)"
  else
    say "ABORT: cannot determine SMCCC version from dmesg, journalctl -k -b, or /var/log/kern.log (early boot log may have rotated); this test may corrupt rkbin BL31 data; if open TF-A is confirmed via serial console, re-run with --confirm-open-tfa or SRAM7_CONFIRM_OPEN_TFA=OPEN-TFA"
    exit 3
  fi
fi

# s7r：读测试字，输出 8 位十六进制值。msiprobe 返回非 0 时返回同一退出码（按退出码的判断见 fault）；msiprobe 返回 0 而输出
# 的第 3 个字段不是 8 位小写十六进制数时返回 255（访问已发生，读到的值未知；msiprobe 自己不以 255 退出，信号结束的退出码
# 不超过 128+64）。msiprobe 的标准错误经 lab_run 写入日志（lab-session.sh）。
s7r() {
  local out rc
  out=$(lab_run "$P" sram7 read OPEN-TFA); rc=$?
  [ "$rc" = 0 ] || return "$rc"
  set -- $out; [[ ${3:-} =~ ^[0-9a-f]{8}$ ]] || return 255; echo "$3"
}
# s7w：写测试字，返回 msiprobe 的退出码（按退出码的判断见 fault）。
s7w() {
  lab_run "$P" sram7 write "$1" OPEN-TFA > /dev/null
}
# ctlr：读 0xFF0EF040，输出 8 位十六进制值；读取失败或读回字不是 8 位小写十六进制数时返回 1（P0 随后写回该字，不能是残缺的值）
ctlr() { local out; out=$(lab_run "$P" r32 $CTL) || return 1; set -- $out; [[ ${3:-} =~ ^[0-9a-f]{8}$ ]] || return 1; echo "$3"; }

B=; P0=; A7_DIRTY=0; CTL_DIRTY=0; S7_FAULT=0; RES=; RES_RC=; MSI_BAD=; ABORT_MSG=
finish() {   # 退出处理（EXIT 处理）
  local rc=$? now bad=0
  trap - EXIT
  if [ -n "$LAB_IN_MSIWIN" ]; then
    # 窗口标志未清除：不能排除 msiwin 正在运行，网卡可能仍会写这两个字，写回的原值随后可能被覆盖，因此不读写
    newlog | say_lines
    say "ABORT: ended during the msiwin window: msiwin most likely did not start (bash failed, for example to fork), then" \
        "the device is unchanged and every msiwin window line in this run's part of the log has its END line; otherwise" \
        "the END line of the last msiwin in this run's part gives the MSI state; $CTL and $A7 left as they are; sync," \
        "then reboot the board"
    exit 3
  fi
  lab_msi_restored || true   # 最近一次 msiwin 的退出码已记下而 device_write 尚未判断时，在这里置 MSI_BAD
  if [ -n "$MSI_BAD" ]; then
    # 网卡的 MSI 没有恢复或无法确认（msiwin 退出码 3，或被信号结束时触发命令可能仍在运行）：网卡可能仍会写这两个字，同上不读写
    newlog | say_lines
    say "ABORT: $MSI_BAD; $CTL and $A7 left as they are; sync, then reboot the board"
    exit 3
  fi
  if [ "$CTL_DIRTY" = 1 ] && [ -n "$P0" ]; then
    lab_run "$P" w32 $CTL 0x$P0 > /dev/null
    now=$(ctlr || echo read-failed)
    if [ "$now" = "$P0" ]; then say "  $CTL restored: $now (P0=$P0)"; else say "  $CTL NOT RESTORED: $now (P0=$P0)"; bad=1; fi
  fi
  if [ "$A7_DIRTY" = 1 ] && [ -n "$B" ]; then
    if [ "$S7_FAULT" = 1 ]; then
      # 访问区 7 已出错一次（外部中止可能使 Linux 停止响应），不再访问
      now=not-accessed
    elif ! now=$(s7r); then
      now=read-failed
    elif [ "$now" != "$B" ]; then
      if s7w 0x$B; then now=$(s7r || echo read-failed); else now=write-failed; fi
    fi
    if [ "$now" = "$B" ]; then say "  $A7 restored: $now (B=$B)"; else say "  $A7 NOT RESTORED: $now (B=$B)"; bad=1; fi
  fi
  newlog | say_lines
  local rf=
  [ "$bad" = 0 ] || rf="; RESTORE=FAIL"
  if [ -z "$RES" ]; then say "ABORT: ${ABORT_MSG:-exited before the result}${rf:+$rf; sync, then reboot the board}"; exit 3; fi
  [ -n "$RES_RC" ] && rc=$RES_RC
  [ "$bad" = 0 ] || { RES="$RES RESTORE=FAIL"; rc=3; }
  say "RESULT $RES"
  exit "$rc"
}
trap finish EXIT

# fault <步骤> <READ|WRITE> <s7r 或 s7w 的返回值>：CPU 访问测试字失败，停止。按返回值分四类：
# - 1～127：这一次访问没有发生，以 ABORT 结束，退出处理仍尝试恢复测试字（如有）。
# - 135：msiprobe 被 SIGBUS 结束，计为 CPU-READ=FAULT 或 CPU-WRITE=FAULT，此后不再访问区 7。
# - 读取的 255：s7r 输出中没有读回字，访问已发生而未出错，以 ABORT 结束。
# - 其余（128 及以上）：msiprobe 被其它信号结束，以 ABORT 结束，此后不再访问区 7。
fault() {
  local rc=${3:-255} n
  if [ "$rc" -ge 1 ] && [ "$rc" -le 127 ]; then
    case $rc in
      126|127) ABORT_MSG="msiprobe did not run (exit $rc)" ;;
      *) ABORT_MSG="msiprobe failed before the access (exit $rc)" ;;
    esac
    ABORT_MSG="$ABORT_MSG for the CPU $2 of $A7 at step $1 (this access did not take place)"
    exit 3
  fi
  if [ "$rc" = 135 ]; then
    S7_FAULT=1; say "  CPU $2 of $A7 failed at step $1 (msiprobe killed by SIGBUS, exit 135)"; RES="CPU-$2=FAULT"; exit 3
  fi
  if [ "$2" = READ ] && [ "$rc" = 255 ]; then
    ABORT_MSG="msiprobe exited 0 without a valid word for the CPU READ of $A7 at step $1 (the access took place; the value read is unknown)"
    exit 3
  fi
  S7_FAULT=1
  n=$(( rc - 128 ))
  if [ "$n" -ge 1 ] && [ "$n" -le 64 ]; then
    ABORT_MSG="msiprobe killed by signal $n ($(kill -l "$n" 2> /dev/null || echo '?')) during the CPU $2 of $A7 at step $1;"
  else
    ABORT_MSG="msiprobe ended with exit $rc during the CPU $2 of $A7 at step $1;"
  fi
  ABORT_MSG="$ABORT_MSG whether the access took place is unknown"
  exit 3
}

# device_write <地址> <数据16> [require_full]：msiwin 改网卡的 MSI、扫描、恢复。
# require_full=1 时额外校验扫描窗口完整（lab_window_full），避免 iw 提前报错退出导致误以为写入已发出。
device_write() {
  local addr=$1 data=$2 req_full=${3:-0} rc iwx iwt
  msiwin "$(printf %08x $(( addr )))" 00000000 "$data"
  rc=$?
  msi_check "$rc" || exit 3
  case $rc in
    1) say "  msiwin exit 1 (stop request, or the scan ended by a signal); remaining steps skipped"; RES=INTERRUPTED; exit 3 ;;
    2) ABORT_MSG="msiwin changed nothing (exit 2): $(lab_msiwin_reason)"; exit 3 ;;
    126|127) ABORT_MSG="msiwin changed nothing (exit $rc, msiprobe did not run)"; exit 3 ;;
    6) ABORT_MSG="the test MSI was not set or the scan did not start (msiwin exit 6)"; exit 3 ;;
    5|7) ABORT_MSG="msiwin ended with exit $rc (5 watch condition, 7 scan lost; MSI restored)"; exit 3 ;;
  esac
  if [ "$req_full" = 1 ]; then
    iwx=$(lab_msiwin_iw)
    if ! lab_window_full "$rc" "$iwx"; then
      iwt=$(lab_iw_text "$iwx")
      ABORT_MSG="incomplete scan window during PCIe write to $addr (msiwin exit $rc, iw $iwt); device may not have written; MSI restored"
      exit 3
    fi
  fi
}

# run_control <步骤标签>：非安全 SRAM 0xFF0EF040 正对照。
run_control() {
  local step_label=$1 K P1 P2
  P0=$(ctlr) || P0=
  if [ -z "$P0" ]; then say "  cannot read $CTL"; RES="CONTROL=FAIL"; exit 3; fi
  K=5a5a
  [ "${P0:4:4}" = 5a5a ] && K=3c3c
  say "== $step_label. control: device writes 0x$K to Non-secure SRAM $CTL"
  CTL_DIRTY=1
  device_write $CTL $K 0
  P1=$(ctlr || echo read-failed)
  lab_run "$P" w32 $CTL 0x$P0 > /dev/null
  P2=$(ctlr || echo read-failed)
  say "  before=$P0 after=$P1 restored=$P2"
  if [ "$P2" != "$P0" ]; then ABORT_MSG="$CTL did not read back P0 after control step"; exit 3; fi
  CTL_DIRTY=0
  if [ "$P1" != "0000$K" ]; then RES="CONTROL=FAIL"; exit 3; fi
}

case "$MODE" in
  pcie-only)
    # 从正对照起忽略信号，直到脚本结束（LAB_SIGS，见 lab-session.sh）
    trap '' $LAB_SIGS
    run_control 1
    T=5a5a
    say "== 2. device writes 0x$T to secure SRAM region 7 ($A7)"
    device_write $A7 $T 1
    say "  NOTE: CPU readback of $A7 skipped in --pcie-only mode (Non-secure CPU access triggers hardware SError panic on RK3588)"
    say "  NEXT: run 'sync && reboot' immediately (without entering UEFI setup or extra reboots), then run run-doorbell-mcu.sh and check BL31 serial log / MsiDoorbellStatus Sram7PrevTest (expect 0x00000000 / intact)"
    RES_RC=0
    RES="CONTROL=PASS PCIE-WRITE=SENT(0x0000$T) CHECK=REBOOT-BL31"
    exit 0
    ;;

  cpu-read)
    say "  WARNING: destructive single test; on RK3588 with open TF-A SYSMEM firewall active, reading $A7 from Non-secure CPU is expected to trigger an unrecoverable hardware SError panic immediately"
    say "  running sync before CPU read of $A7..."
    sync || true
    say "== 1. CPU reads $A7"
    B=$(s7r) || fault 1 READ $?
    say "  B=$B"
    if [ "$B" != 00000000 ]; then
      RES_RC=3
      RES="CPU-READ=ALLOWED"
    else
      RES_RC=0
      RES="CPU-READ=ZERO"
    fi
    exit "$RES_RC"
    ;;

  cpu-write)
    say "  WARNING: destructive single test; on RK3588 with open TF-A SYSMEM firewall active, writing $A7 from Non-secure CPU is expected to trigger an unrecoverable hardware SError panic immediately"
    say "  running sync before CPU write of $A7..."
    sync || true
    say "== 1. CPU writes a5a5a5a5 to $A7"
    s7w 0xA5A5A5A5 || fault 1 WRITE $?
    C=$(s7r) || fault 1 READ $?
    say "  C=$C"
    if [ "$C" = a5a5a5a5 ]; then
      say "  WARNING: Non-secure CPU write to $A7 landed; premise disproved; do not rely on region 7 isolation and reboot the board"
      RES_RC=3
      RES="CPU=WRITABLE"
    else
      say "  NEXT: optionally run 'sync && reboot' to confirm Sram7PrevTest=0x00000000 from debug BL31"
      RES_RC=0
      RES="CPU=REFUSED"
    fi
    exit "$RES_RC"
    ;;

  all)
    say "  WARNING: --all runs the full 5-step sequence; on RK3588 step 1 CPU read is expected to trigger hardware SError panic so steps 2-5 will not run (use --pcie-only for PCIe write verification)"
    say "  running sync before step 1..."
    sync || true
    say "== 1. CPU reads $A7"
    B=$(s7r) || fault 1 READ $?
    say "  B=$B"

    # 从第 2 步起忽略信号，直到脚本结束（LAB_SIGS，见 lab-session.sh）
    trap '' $LAB_SIGS
    run_control 2

    T=5a5a
    [ "${B:4:4}" = 5a5a ] && T=3c3c
    say "== 3. device writes 0x$T to $A7"
    A7_DIRTY=1
    device_write $A7 $T 0
    A=$(s7r) || fault 3 READ $?
    say "  A=$A"

    say "== 4. CPU writes a5a5a5a5 to $A7"
    s7w 0xA5A5A5A5 || fault 4 WRITE $?
    C=$(s7r) || fault 4 READ $?
    say "  C=$C"

    say "== 5. CPU restores $A7 to B=$B"
    NOW=$(s7r) || fault 5 READ $?
    if [ "$NOW" != "$B" ]; then
      s7w 0x$B || fault 5 WRITE $?
      NOW=$(s7r) || fault 5 READ $?
    fi
    if [ "$NOW" = "$B" ]; then say "  restored: $NOW"; A7_DIRTY=0; else say "  not restored yet: $NOW (tried again at the end)"; fi

    # 结果先在 R 中拼好，最后一次赋给 RES：退出处理见到的 RES 要么为空（输出 ABORT），要么完整，不会是拼到一半的结果
    BAD=0
    if [ "$B" != 00000000 ]; then R="CPU-READ=ALLOWED"; BAD=1; else R="CPU-READ=ZERO"; fi
    if [ "$A" = "0000$T" ]; then R="$R DEVICE=LANDED"; BAD=1
    elif [ "$A" != "$B" ]; then R="$R DEVICE=CHANGED"; BAD=1
    elif [ "$B" != 00000000 ]; then R="$R DEVICE=NOT-LANDED"
    else R="$R DEVICE=UNKNOWN"; fi
    if [ "$C" = a5a5a5a5 ]; then R="$R CPU=WRITABLE"; BAD=1; else R="$R CPU=REFUSED"; fi
    RES_RC=$(( BAD ? 3 : 0 ))
    RES=$R
    exit "$RES_RC"
    ;;
esac
