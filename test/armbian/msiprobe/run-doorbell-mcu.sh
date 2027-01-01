#!/bin/bash
# run-doorbell-mcu.sh：检查 PMU Cortex-M0（MCU）的门铃转发（Armbian，root 运行）。
# 前提：开发板运行以 build.sh -r DEBUG --msi-doorbell 编译的 msi-doorbell 固件（调试版 TF-A 才读回 SRAM 区 7），设置菜单中
# "MSI via MCU doorbells" 为 Enabled 或 Next boot only，"GIC ITS for MSI" 为 Disabled，Config Table Mode 含 ACPI（缺省的
# ACPI+Device Tree 即可）。固件在 EndOfDxe 启动 MCU，与之后启动的操作系统无关，因此以设备树启动的 Armbian 下也能检查。
# 门铃块：固件在 0x07FC0000 预留的 256 KB，第 0 页是 MCU 写的状态，槽 i 是第 i+1 页，门铃字在页内 0x40，
# 对应 INTID 456+i（468 除外）。
# 依次检查，任一步不通过即以退出码 3 结束；前三步不通过时不改网卡的 MSI：
#   1. 易失变量 MsiDoorbellStatus（80 字节，Include/MsiDoorbell.h）：Status 为 1（固件已在 MADT 中加入 GIC MSI Frame）、
#      门铃块地址为 0x07FC0000、首个 INTID 为 456、Frame 数为 55、StopResult 与 SealResult 为 0；TF-A 状态（固件在 SEAL
#      之后经 STATUS 查询）：查询成功，标志含 RUNNING、SEALED、LATCHED 与 SRAM_CHECKED，不含 BROKEN、STOP_UNCONFIRMED、
#      RESUME_FAILED、SRAM_CHANGED、RST_HOLD、SRAM_INSECURE 与 FW_MISMATCH，停止超时、总线空闲超时与本次启动中区 7 不符的
#      字数都为 0。
#      任何字段缺失（显示 n/a，例如旧固件的 40、64 或 72 字节变量）也视为不通过。Status 不为 1 时门铃块没有被预留（或已
#      释放），这段内存归 Linux 使用，网卡写进去会破坏数据。
#      以下两项单独报告（CHECK 行），不影响判定：
#      - CRC_RESET：TF-A 不清除 CRU_GLB_RST_ST bit8，该位可能保留更早的某次复位的原因，须按串口日志人工确认。
#      - 上一次启动的区 7 读回（SRAM_PREV_CHECKED、SRAM_PREV_CHANGED、SRAM_PREV_TEST，不符的字数、首个不符的地址与
#        测试字 0xFF0FF040 的值）：bootrom、DDR 初始化或 SPL 写区 7 时同样报告为改动，须按文档的鉴别方法人工判断。
#        测试字单独报告：启动阶段在更低的地址写区 7 时，首个不符的地址不是测试字，仅凭该地址会遗漏本测试的写入。
#   2. 状态页：签名 MSDB、心跳每秒增加（msiprobe dbstat 退出码 0）。
#   3. CPU 写第一个与最后一个槽的门铃字：MCU 把门铃字写回 0，对应 SPI 挂起（Linux 不使用这些 SPI，挂起不会送出）。
#      msiprobe dbring 先确认该 SPI 没有使能、门铃块由固件预留、心跳在增长，否则不写门铃字。
#   4. 段 2 无线网卡写一个槽的门铃字：msiprobe msiwin 把网卡的 MSI 改为该门铃字、扫描、恢复并读回；forwarded 计数增加，且
#      对应 SPI 的 GICD_ISPENDR 位为 1。msiwin 之前先读 GICD_ISENABLER，该 SPI 已使能或读不到时 ABORT。随后撤掉该 SPI 的
#      挂起，再读 GICD_ISPENDR 确认该位为 0，读不到或仍为 1 时 ABORT。随后读 forwarded，读不到时 ABORT。这几种 ABORT 不改
#      网卡的 MSI，行末为 "device MSI not changed"。恢复之后无法读取 forwarded 时没有有效的观察，
#      读到 forwarded 而无法读取 GICD_ISPENDR 时观察不完整，两者都 ABORT。forwarded 减小时 ABORT：前后两次读数不可比较。
#      仅在窗口完整时判 PASS 或 FAIL（完整的窗口见 lab-session.sh 的 lab_window_full）。不完整：msiwin 以退出码 1 结束，或以
#      退出码 0 结束而 iw 以非 0 自行结束或没有取到 iw 的结局。窗口不完整时，网卡可能没有写门铃字。forwarded 与挂起位的变化
#      不能归于网卡，结论为 ABORT。结论行分三类：iw 没有启动；msiwin 以退出码 1 结束而 iw 以 0 结束；其余不完整的窗口
#      （各结论行的含义见下文分支及 doorbell/README.md 的"运行状态检查"一节）。
#      读到 forwarded 与 GICD_ISPENDR 之后、撤挂起之前，脚本再读一次测试 SPI 的 GICD_ISENABLER。窗口完整时，该位为 1 或
#      读不到也以 ABORT 结束，不判 PASS 或 FAIL。
#      其余情形：forwarded 增加且位为 1 时 RESULT PASS；forwarded 不变时为 "RESULT FAIL: the device write was not
#      forwarded ..."；forwarded 增加而位不为 1 时为 "RESULT FAIL: forwarded but the pending bit was not set ..."。
#      RESULT FAIL 行附 msiwin 的退出码与 iw 的结局。
# 日志、信号与 msiwin：见 lab-session.sh。从第 4 步起忽略 LAB_SIGS。结论以日志中本次运行的最后一行为准：脚本的 RESULT 或
# ABORT；msiwin 没有报告网卡的 MSI 为原值时，最后一行为 "ABORT: MSI NOT RESTORED ..." 或 "ABORT: MSI state unknown ..."；
# msiwin 改动之前中止（退出码 2）时，结论行附 msiwin 的 ABORT 原因。最后一行是 msiwin 的行（以 "msiwin: " 开头）时，脚本在
# msiwin 窗口中被结束（本脚本不设 EXIT trap，没有退出处理；bash 被 SIGKILL 或 bash 不捕获的 PROF、IO 等信号结束），MSI 状态
# 看该行，实验结果未知。最后一行既不是结论行也不是 msiwin 的行时，bash 在窗口之外被结束，或因致命错误退出（例如启动 msiwin
# 时 fork 失败，此时 msiwin 没有启动，网卡没有被改动，最后一行是 "== device writes ..."），没有结论行。
# msiwin 运行之后，每个结论行（RESULT PASS、RESULT FAIL 与 ABORT）之前都撤掉测试 SPI 的挂起。
# 前提同 lab-common.sh（无线网卡不受 NetworkManager 管理）。
# 用法：bash run-doorbell-mcu.sh [网卡用的槽，0～55，不能是 12，默认 0]
set -u
# 日志与信号表（lab-session.sh），实验锁（lab-common.sh）。当 PATH 为空时，dirname 等外部命令无法运行，而缺省的 PATH 在
# source lab-session.sh 时才设置（见其中 LAB_SIGS 之前的说明）。因此，所在目录由 $0 按字符串取得，不调用 dirname。
# 环境中有 POSIXLY_CORRECT 时，bash 以 POSIX 模式运行。"." 找不到文件、exec 打开日志或锁失败，都使 bash 以 1 退出，没有
# ABORT 行（WSL 实测）。因此开头 unset POSIXLY_CORRECT：bash 随之退出 POSIX 模式，子进程的环境中也没有该变量（WSL 实测）。
# 经符号链接或 PATH 查找运行本脚本时，$0 所指的目录中可能没有这两个文件。因此 source 之前先检查两个文件都可读，不可读时
# 输出 ABORT 并以 3 退出，输出中没有 bash 的错误信息。"." 仍返回非 0 时（例如语法错误）同样输出 ABORT。
# 这些 ABORT 经 lab_src_abort 输出。lab_begin 写出头行之前（LAB_BEGUN 为空），仅写标准输出。lab-common.sh 在取锁、写头行
# 之后才出错时，经 say 同时写日志与标准输出，日志的这一段也以结论行结束。两个文件都以函数定义结尾，成功时返回 0。
# 写 ABORT 之前先忽略 PIPE 与 XFSZ，原因同 lab-session.sh 中 LAB_SIGS 之后的说明：否则标准输出的读端已退出时，写入使
# bash 被 SIGPIPE 结束，没有退出码 3。
case $0 in */*) LAB_DIR=${0%/*} ;; *) LAB_DIR=. ;; esac
trap '' PIPE XFSZ
unset POSIXLY_CORRECT
LAB_BEGUN=
lab_src_abort() { if [ -n "$LAB_BEGUN" ]; then say "$1"; else { printf '%s\n' "$1"; } 2> /dev/null; fi; exit 3; }
for LAB_F in "$LAB_DIR/lab-session.sh" "$LAB_DIR/lab-common.sh"; do
  [ -r "$LAB_F" ] || lab_src_abort "ABORT: cannot read $LAB_F; nothing changed"
done
. "$LAB_DIR/lab-session.sh" || lab_src_abort "ABORT: cannot source $LAB_DIR/lab-session.sh; nothing changed"
. "$LAB_DIR/lab-common.sh" || lab_src_abort "ABORT: cannot source $LAB_DIR/lab-common.sh; nothing changed"
SLOT=${1:-0}
if ! [[ $SLOT =~ ^[0-9]{1,2}$ ]]; then say "ABORT: slot $SLOT"; exit 3; fi
SLOT=$(( 10#$SLOT ))
INTID=$(( 456 + SLOT ))
if [ "$SLOT" -gt 55 ] || [ "$INTID" -eq 468 ]; then say "ABORT: slot $SLOT"; exit 3; fi
V=/sys/firmware/efi/efivars/MsiDoorbellStatus-10f41c33-a468-42cd-85ee-7043213f73a3

say "== MsiDoorbellStatus"
if [ ! -r "$V" ]; then
  say "  absent (doorbells not enabled for this boot, or not a --msi-doorbell firmware)"
  say "ABORT: no doorbell block"; exit 3
fi
# 前 4 字节是变量属性；其后为 MSI_DOORBELL_STATUS_DATA 的 20 个字：Status、Detail、BlockBase（低、高）、FirstIntid、
# FrameCount、McuFlags、McuFault、StopResult、SealResult、TfaResult、TfaFlags、StopTimeouts、IdleTimeouts、
# Sram7Changed、Sram7First、Sram7PrevFirst、Sram7PrevChanged、Sram7PrevTest、Reserved。od 缺省每行输出 16 字节，-w80 使
# 20 个字输出在同一行，read 一次读完；变量较短时后面的字为空。
read -r ST DETAIL BLO BHI FIRST FRAMES FLAGS FAULT STOPR SEALR TFAR TFAF STOPT IDLET S7C S7F S7P S7PC S7PT RSVD \
  < <(od -A n -t u4 -w80 -j 4 -N 80 "$V")
na() { echo "${1:-n/a}"; }
s32() { [ -z "$1" ] && { echo n/a; return; }; echo $(( $1 >= 2147483648 ? $1 - 4294967296 : $1 )); }
hex() { [ -z "$1" ] && { echo n/a; return; }; printf "%#x" "$1"; }
hex8() { [ -z "$1" ] && { echo n/a; return; }; printf "0x%08x" "$1"; }   # 测试字：8 位十六进制，与 run-reach-sram7.sh 一致
BLOCK=$(( ${BLO:-0} + ${BHI:-0} * 4294967296 ))
sayf "  status=%s detail=%s block=%#x first_intid=%s frames=%s mcu_flags=%s mcu_fault=%s stop=%s seal=%s" \
  "$(na "${ST:-}")" "$(hex "${DETAIL:-}")" "$BLOCK" "$(na "${FIRST:-}")" "$(na "${FRAMES:-}")" \
  "$(hex "${FLAGS:-}")" "$(hex "${FAULT:-}")" "$(s32 "${STOPR:-}")" "$(s32 "${SEALR:-}")"
sayf "  tfa_status=%s tfa_flags=%s stop_timeouts=%s idle_timeouts=%s sram7_changed=%s sram7_first=%s" \
  "$(s32 "${TFAR:-}")" "$(hex "${TFAF:-}")" "$(na "${STOPT:-}")" "$(na "${IDLET:-}")" "$(na "${S7C:-}")" "$(hex "${S7F:-}")"
sayf "  sram7_prev_changed=%s sram7_prev_first=%s sram7_prev_test=%s" \
  "$(na "${S7PC:-}")" "$(hex "${S7P:-}")" "$(hex8 "${S7PT:-}")"
# Status 不为 1 时，门铃块可能没有预留，也可能因 STOP 失败而保留；无论哪种情形，MCU 都没有按本次启动的决定转发门铃字。
if [ "${ST:-}" != 1 ] || [ "$BLOCK" -ne $(( 0x07FC0000 )) ]; then
  say "ABORT: doorbells not running (status $(na "${ST:-}"))"; exit 3
fi
FAIL=
[ "${FIRST:-}" = 456 ] || FAIL="$FAIL first_intid"
[ "${FRAMES:-}" = 55 ] || FAIL="$FAIL frames"
[ "${STOPR:-}" = 0 ] || FAIL="$FAIL stop"
[ "${SEALR:-}" = 0 ] || FAIL="$FAIL seal"
[ "${TFAR:-}" = 0 ] || FAIL="$FAIL tfa_status"
# TfaFlags：bit0 RUNNING、bit1 SEALED、bit2 LATCHED、bit3 BROKEN、bit4 STOP_UNCONFIRMED、bit5 RESUME_FAILED、
# bit6 SRAM_CHECKED（调试版 TF-A）、bit7 SRAM_CHANGED、bit8 CRC_RESET（CRU_GLB_RST_ST bit8：某次全局复位由 PMU1SGRF
# CRC 校验触发）、bit9 RST_HOLD（PMU1GRF_SOC_CON7 中 MCU 的复位保持位清除后读回仍置位；服务 1.3 起）、
# bit10 SRAM_PREV_CHECKED 与 bit11 SRAM_PREV_CHANGED（上一次启动留下的区 7 的读回）、bit12 SRAM_INSECURE（某次系统恢复时
# SYSMEM 防火墙或 MCU 重映射与 BL31 初始化时不符，且写回后仍不符，或写回后相符但没能保持 MCU 复位；两项都相符时，没能保持
# 复位不置该位），这三项服务 1.4 起；bit13 SRAM_PREV_TEST（上一次启动的读回中测试字不为 0）、bit14 FW_MISMATCH（某次 START
# 或系统恢复时 SYSMEM 防火墙与 BL31 初始化时不符），服务 1.5 起
if [ -n "${TFAF:-}" ]; then
  [ $(( TFAF & 0x47 )) -eq $(( 0x47 )) ] || FAIL="$FAIL tfa_flags(need RUNNING|SEALED|LATCHED|SRAM_CHECKED)"
  [ $(( TFAF & 0x52b8 )) -eq 0 ] || FAIL="$FAIL tfa_flags(BROKEN|STOP_UNCONFIRMED|RESUME_FAILED|SRAM_CHANGED|RST_HOLD|SRAM_INSECURE|FW_MISMATCH)"
else
  FAIL="$FAIL tfa_flags"
fi
[ "${STOPT:-}" = 0 ] || FAIL="$FAIL stop_timeouts"
[ "${IDLET:-}" = 0 ] || FAIL="$FAIL idle_timeouts"
[ "${S7C:-}" = 0 ] || FAIL="$FAIL sram7_changed"
[ -n "${S7F:-}" ] || FAIL="$FAIL sram7_first"
[ -n "${S7P:-}" ] || FAIL="$FAIL sram7_prev_first"
[ -n "${S7PC:-}" ] || FAIL="$FAIL sram7_prev_changed"
[ -n "${S7PT:-}" ] || FAIL="$FAIL sram7_prev_test"
# 单独报告、不影响判定的两项（CHECK 行）：在这里输出一次；运行到第 4 步的判定（forwarded 与 GICD_ISPENDR 都读到之后）时，在
# 结论行之前再输出一次。其余的 ABORT（含第 4 步无法读取 forwarded 或 GICD_ISPENDR 时的 ABORT）仅有这里的一次。以下情形
# 一次也不输出：槽参数不合法（读变量之前已 ABORT）；变量不存在、Status 不为 1 或门铃块地址不对（上面已 ABORT）；TfaFlags 缺失
# （变量短于 48 字节，随后以含 tfa_flags 的 ABORT 结束）。
CHECKS=()
if [ -n "${TFAF:-}" ]; then
  if [ $(( TFAF & 0x100 )) -ne 0 ]; then
    CHECKS+=("CHECK crc_reset=1: CRU_GLB_RST_ST bit8 was set at BL31 initialisation; TF-A does not clear it, so it may be left from an earlier reset; confirm by hand from the serial log")
  fi
  if [ $(( TFAF & 0x800 )) -ne 0 ]; then
    if [ $(( TFAF & 0x2000 )) -ne 0 ]; then T7=CHANGED; else T7=zero; fi
    CHECKS+=("CHECK sram7_previous_boot=CHANGED words=$(na "${S7PC:-}") first=$(hex "${S7P:-}") test_word=$T7($(hex8 "${S7PT:-}")): region 7 differed at BL31 initialisation; compare the test word and the word count with a boot without this test before blaming the boot stages")
  elif [ $(( TFAF & 0x400 )) -ne 0 ]; then
    CHECKS+=("CHECK sram7_previous_boot=intact")
  else
    CHECKS+=("CHECK sram7_previous_boot=not-checked (no clear mark or no image of a previous debug boot)")
  fi
fi
for c in "${CHECKS[@]}"; do say "  $c"; done
if [ -n "$FAIL" ]; then say "ABORT: MsiDoorbellStatus:$FAIL"; exit 3; fi

say "== status page"
$P dbstat 2>&1 | sed 's/^/  /' | say_lines
if [ "${PIPESTATUS[0]}" != 0 ]; then say "ABORT: MCU not running"; exit 3; fi

say "== CPU writes the doorbells of slots 0 and 55"
for s in 0 55; do
  $P dbring $s 2>&1 | sed 's/^/  /' | say_lines
  if [ "${PIPESTATUS[0]}" != 0 ]; then say "ABORT: dbring $s failed or refused"; exit 3; fi
done

# is_word：msiprobe r32 的输出是 8 位十六进制数。读失败时 r32 输出为空，bash 把 0x 误作 0，判据可能被误放行，因此先检查。
is_word() { [[ ${1:-} =~ ^[0-9a-f]{8}$ ]]; }
ISPENDR=$(( 0xFE600200 + 4 * (INTID / 32) ))
ISENABLER=$(( 0xFE600100 + 4 * (INTID / 32) ))
# spi_bit <GICD_ISPENDR 或 GICD_ISENABLER 的读值>：测试 SPI 在该寄存器中的位；读值不是 8 位十六进制数时为 n/a
spi_bit() { if is_word "$1"; then echo $(( (0x$1 >> (INTID % 32)) & 1 )); else echo n/a; fi; }
# spi_clear：撤掉测试 SPI 的挂起。电平触发时，SETSPI 置的挂起须以 GICD_CLRSPI_NSR 撤掉，锁存的挂起位以 GICD_ICPENDR 清除
# （同 msiprobe.c 的 spi_clear）。Linux 未接管的 SPI 是否为电平触发未确认，依据见 msiprobe.c 的 spi_clear。msiprobe 的放行表
# 仅放行保留 SPI 的这两种写入。
spi_clear() {
  lab_run "$P" w32 0xFE600048 $INTID > /dev/null                                       # GICD_CLRSPI_NSR
  lab_run "$P" w32 $(( 0xFE600280 + 4 * (INTID / 32) )) $(( 1 << (INTID % 32) )) > /dev/null   # GICD_ICPENDR
}
# end4 <结论行>：msiwin 运行之后、读到 forwarded 与 GICD_ISPENDR 之前的 ABORT。先撤掉测试 SPI 的挂起并输出 ISPENDR14、15，
# 再输出结论行，以 3 退出。读到两者之后，下文先撤挂起，再按读值判定。
end4() { spi_clear; lab_run "$P" gic | grep -E "^ISPENDR1[45]" | sed 's/^/  after clear: /' | say_lines; say "$*"; exit 3; }

# 测试之前的检查与撤挂起：
# - 使能位：测试 SPI 已使能时，Linux 或其他使用者在使用它。网卡测试的转发会向使用者送出中断，撤挂起可能使它丢失中断。
#   因此先读 GICD_ISENABLER，该位为 1 或读不到时，在撤挂起与改动网卡之前 ABORT。dbring 写门铃字之前对槽 0 与槽 55 做
#   同样的检查，已使能时拒绝。测试槽可以是其它槽，使能位也可能在 dbring 之后改变，因此这里另查一次。网卡测试之后再查
#   一次，见下文"测试之后的使能位"。
# - 挂起位：当测试 SPI 已经挂起时（例如上一次运行在撤挂起之前被结束），转发失败也会读到挂起位为 1。forwarded 因其它转发
#   而增加时，结论会误为 RESULT PASS。因此先撤掉挂起，再读 GICD_ISPENDR 确认为 0；读不到或仍为 1 时，在改动网卡之前
#   ABORT。dbring 在写门铃字前后撤掉槽 0 与槽 55 的挂起，其余槽的挂起位仅由这一步清除。
# 这几种 ABORT 与下文读不到 forwarded 的 ABORT 不改网卡的 MSI，行末为 "device MSI not changed"，不写 "nothing changed"。
# 此前 dbring 已写过门铃字，并撤过槽 0、55 的挂起。后两种 ABORT 与读不到 forwarded 的 ABORT 之前，另撤过测试 SPI 的挂起。
say "== INTID $INTID before the device write: check that it is not enabled, then clear its pending state"
EN=$(r32 $ISENABLER)
say "  GICD_ISENABLER bit of INTID $INTID: $(spi_bit "$EN")"
if ! is_word "$EN"; then say "ABORT: cannot read GICD_ISENABLER of the test SPI (got '$EN'); device MSI not changed"; exit 3; fi
if [ "$(spi_bit "$EN")" != 0 ]; then
  say "ABORT: the test SPI is enabled (INTID $INTID, GICD_ISENABLER 0x$EN): someone uses it; device MSI not changed"
  exit 3
fi
B0=$(r32 $ISPENDR)
spi_clear
B1=$(r32 $ISPENDR)
say "  GICD_ISPENDR bit of INTID $INTID: $(spi_bit "$B0") before clearing, $(spi_bit "$B1") after"
if ! is_word "$B1"; then
  say "ABORT: cannot read GICD_ISPENDR after clearing the test SPI (got '$B1'); device MSI not changed"; exit 3
fi
if [ "$(spi_bit "$B1")" != 0 ]; then
  say "ABORT: the test SPI was still pending after clearing (INTID $INTID, GICD_ISPENDR 0x$B1); device MSI not changed"
  exit 3
fi

say "== device writes the doorbell of slot $SLOT (INTID $INTID)"
F0=$(r32 0x07FC000C)
if ! is_word "$F0"; then say "ABORT: cannot read the forwarded count (got '$F0'); device MSI not changed"; exit 3; fi
DB=$(( 0x07FC0000 + 0x1000 * (SLOT + 1) + 0x40 ))
# 从这里起忽略信号到脚本结束（LAB_SIGS，见 lab-session.sh）
trap '' $LAB_SIGS
MSI_BAD=
msiwin "$(printf %08x $DB)" 00000000 "$(printf %04x $INTID)"
RC=$?
msi_check "$RC" || end4 "ABORT: $MSI_BAD; sync, then reboot the board"
case $RC in
  2) end4 "ABORT: msiwin changed nothing (exit 2): $(lab_msiwin_reason)" ;;
  126|127) end4 "ABORT: msiwin changed nothing (exit $RC, msiprobe did not run)" ;;
  6) end4 "ABORT: the test MSI was not set or the scan did not start (msiwin exit 6); MSI restored" ;;
  5|7) end4 "ABORT: msiwin ended with exit $RC (5 watch condition, 7 scan lost); MSI restored" ;;
  1) say "  msiwin exit 1 (stop request, or the scan ended by a signal): incomplete window, so the conclusion is an ABORT," \
         "not RESULT PASS or FAIL" ;;
esac
# 窗口是否完整（lab-session.sh 的 lab_window_full）。WIN 为 msiwin 的退出码与 iw 的结局，RESULT FAIL 行附上。
IWX=$(lab_msiwin_iw)
IWT=$(lab_iw_text "$IWX")
WIN="msiwin exit $RC, iw $IWT"
FULL=
if lab_window_full "$RC" "$IWX"; then
  FULL=1
elif [ "$RC" != 1 ]; then
  say "  incomplete window: the scan ended by itself (iw $IWT)"
fi
F1=$(r32 0x07FC000C)
ISP=$(r32 $ISPENDR)
# 读不到 forwarded 时没有有效的观察。读到 forwarded 而读不到 GICD_ISPENDR 时观察不完整，窗口完整、forwarded 不变时同样
# 如此。两种情形都不据此判定转发是否成功，以 ABORT 结束。
if ! is_word "$F1"; then
  end4 "ABORT: cannot read the forwarded count after the test (got '$F1'; GICD_ISPENDR '$ISP'; $WIN); MSI restored"
fi
if ! is_word "$ISP"; then
  end4 "ABORT: incomplete observation: cannot read GICD_ISPENDR after the test (got '$ISP'; forwarded 0x$F0 -> 0x$F1; $WIN);" \
       "MSI restored"
fi
PEND=$(spi_bit "$ISP")
# 测试之后的使能位：网卡测试期间，使用者可能使能测试 SPI。使能之后，挂起位的读值还取决于使用者的中断处理，不能单独归于
# 网卡的写入 [推断]。例如中断处理撤掉挂起位时，结论会误为 RESULT FAIL [推断]。因此紧接在读 GICD_ISPENDR 之后、撤挂起
# 之前复查 GICD_ISENABLER。该位为 1 或读不到时，不判 PASS 或 FAIL，以 ABORT 结束（见下文）。撤挂起仍然进行，与其余测试
# 之后的 ABORT 相同。代价：该位为 1 时，撤挂起可能使使用者丢失中断 [推断]。
# 限制：复查仅能发现复查时仍使能的情形。使用者在测试期间使能该 SPI、又在复查之前关闭时，结论仍可能误判 [推断]。
# 复查之后、撤挂起之前使能时，撤挂起仍可能使使用者丢失中断 [推断]。
EN2=$(r32 $ISENABLER)
say "  forwarded 0x$F0 -> 0x$F1, GICD_ISPENDR bit of INTID $INTID = $PEND"
say "  GICD_ISENABLER bit of INTID $INTID after the test: $(spi_bit "$EN2")"
lab_run "$P" gic | grep -E "^ISPENDR1[45]" | sed 's/^/  /' | say_lines
spi_clear
lab_run "$P" gic | grep -E "^ISPENDR1[45]" | sed 's/^/  after clear: /' | say_lines
newlog | say_lines
for c in "${CHECKS[@]}"; do say "  $c"; done
# PMU_M0 固件（m0/doorbell.c 的 doorbell_main）启动时把 forwarded 清 0，此后每转发一次加 1。forwarded 减小时，MCU 在测试
# 期间重新启动过，或状态页被改写 [推断]。前后两次读数不可比较，因此不据此判定；出现时须查明原因。
if [ $(( 0x$F1 )) -lt $(( 0x$F0 )) ]; then
  say "ABORT: forwarded count decreased (0x$F0 -> 0x$F1); the counts cannot be compared (MCU restarted or its status page" \
      "overwritten?); MSI restored"
  exit 3
fi
# 窗口不完整时，网卡可能没有写门铃字：forwarded 没有增加不说明转发失败。forwarded 是各槽共用的计数（m0/doorbell.c），
# 其它转发也使它增加；挂起位也可能由其它写入置位。因此窗口不完整时不判 PASS 或 FAIL，以 ABORT 结束。
# iw 没有启动时，扫描没有进行。这样的结局到达这里时，msiwin 以退出码 1 结束；其余 not started 的结局对应退出码 6，已在
# 上文结束。退出码 1 的情形分两种。结局为 MSI not enabled 时，msiwin 在使能测试 MSI 之前查到结束请求。结局为
# "not started (<信号名> pending)" 时，测试 MSI 已使能过一小段时间。两种情形的结论行相同：forwarded 与挂起位都不能归于扫描。
# 退出码 1 而 iw 的结局为 exit 0 时，msiwin 在 iw 结束之前或之后查到了结束请求（msiwin.c 的 mw_trigger 与 cmd_msiwin）。
# 这种窗口中扫描可能已完成，也可能被中断，因此同样不计入。结论行写明 iw 以 0 结束，与 iw 被信号结束或以非 0 结束的情形
# 区分。
if [ -z "$FULL" ]; then
  if [[ $IWX == "not started"* ]]; then
    say "ABORT: the scan was not started (iw $IWT); the forwarded count and the pending bit cannot be attributed to a scan" \
        "(forwarded 0x$F0 -> 0x$F1, pending bit $PEND); MSI restored"
  elif [ "$RC" = 1 ] && [[ $IWX == "exit 0 after "* ]]; then
    say "ABORT: stop requested (msiwin exit 1, iw $IWT); the scan ended with exit 0, but the window is not counted" \
        "(forwarded 0x$F0 -> 0x$F1, pending bit $PEND); MSI restored"
  elif [ $(( 0x$F1 )) -eq $(( 0x$F0 )) ] && [ "$RC" = 1 ]; then
    say "ABORT: interrupted (msiwin exit 1) before a forwarded device write was seen (forwarded 0x$F0 -> 0x$F1); MSI restored"
  elif [ $(( 0x$F1 )) -eq $(( 0x$F0 )) ]; then
    say "ABORT: scan ended by itself (iw $IWT); no forwarded device write was seen (forwarded 0x$F0 -> 0x$F1); MSI restored"
  elif [ "$RC" = 1 ]; then
    say "ABORT: interrupted (msiwin exit 1, iw $IWT); the forwarded count rose (0x$F0 -> 0x$F1, pending bit $PEND), but in" \
        "an incomplete window the device may not have written; MSI restored"
  else
    say "ABORT: scan ended by itself (iw $IWT); the forwarded count rose (0x$F0 -> 0x$F1, pending bit $PEND), but in an" \
        "incomplete window the device may not have written; MSI restored"
  fi
  exit 3
fi
# 测试之后的使能位为 1 或读不到时，不据 forwarded 与挂起位判定（原因见上文"测试之后的使能位"）。
if ! is_word "$EN2"; then
  say "ABORT: cannot read GICD_ISENABLER after the test (got '$EN2'); the pending bit cannot be attributed to the device" \
      "write (forwarded 0x$F0 -> 0x$F1, pending bit $PEND; $WIN); MSI restored"
  exit 3
fi
if [ "$(spi_bit "$EN2")" != 0 ]; then
  say "ABORT: the test SPI was enabled during the test (INTID $INTID, GICD_ISENABLER 0x$EN2); the pending bit cannot be" \
      "attributed to the device write (forwarded 0x$F0 -> 0x$F1, pending bit $PEND; $WIN); MSI restored"
  exit 3
fi
if [ $(( 0x$F1 )) -eq $(( 0x$F0 )) ]; then
  say "RESULT FAIL: the device write was not forwarded ($WIN)"; exit 3
fi
if [ "$PEND" != 1 ]; then
  say "RESULT FAIL: forwarded but the pending bit was not set (forwarded 0x$F0 -> 0x$F1; $WIN)"; exit 3
fi
say "RESULT PASS"
exit 0
