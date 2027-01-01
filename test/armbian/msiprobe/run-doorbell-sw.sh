#!/bin/bash
# run-doorbell-sw.sh：门铃链路验证，无需新固件（Armbian，root 运行，用现有固件）。
# 门铃字：一个 32 位内存字，设备的 MSI 写入落在这里；转发方读到非 0 后把它写回 0，再写 GICD_SETSPI_NSR 产生对应的 SPI。
# 本脚本用 CPU 代替 MCU 做转发：msiprobe fwd 锁定一页 4GB 以下、CMA 区以外的内存，门铃字在页内 0x40；脚本把段 2 无线
# 网卡的 MSI 地址改为门铃字的地址、数据改为一个保留 SPI 的 INTID，用 iw scan 让网卡发中断。msiprobe fwd 读到门铃字
# 非 0 后，先写回 0 并读回，再写 GICD_SETSPI_NSR，然后读 GICD_ISPENDR 确认挂起，最后写 GICD_CLRSPI_NSR 与 GICD_ICPENDR
# 撤掉挂起。
# 网卡的中断在测试期间无法送达驱动，扫描会超时，这是预期的。
#
# 网卡 MSI 的改动、扫描与恢复：msiprobe msiwin（见 lab-session.sh 与 msiwin.c），每次扫描一个窗口，共两次；第一次 msiwin
# 以退出码 1 结束（结束请求，或扫描被信号结束）时跳过第二次。完整的窗口（lab-session.sh 的 lab_window_full）：msiwin 以
# 退出码 4 结束（扫描超时），或 msiwin 与 iw 都以退出码 0 结束；网卡在整个窗口中都可以写门铃字。iw 以非 0 自行结束（例如
# EBUSY、EOPNOTSUPP）的窗口，以及 msiwin 以退出码 0 结束而没有取到 iw 结局的窗口不完整，第二次扫描仍进行。msiwin 以
# -f、-o 监视 msiprobe fwd：fwd 退出或输出 PAGE-MOVED 时立即恢复 MSI、再结束扫描，脚本以 ABORT 结束；每个窗口之前脚本另
# 检查一次。
# 日志与信号：见 lab-session.sh。从关闭页面迁移起忽略 LAB_SIGS（含 ABRT、SEGV 等 bash 因 EXIT trap 自装处理函数的信号）。
# 结论以日志中本次运行的最后一行为准：脚本的 RESULT 或 ABORT；最后一行是 msiwin 的行（以 "msiwin: " 开头）时，脚本在
# msiwin 窗口中被结束（SIGKILL 或 bash 不捕获的信号），MSI 状态看该行，实验结果未知。
# 退出处理（EXIT 处理）：EXIT trap 运行的函数 finish，正常结束与出错退出时执行一次，依次为：
#   1. msiwin 窗口已关闭（lab-session.sh 的窗口标志已清除）、且最近一次 msiwin 报告网卡的 MSI 为原值时，向 fwd 发 quit，fwd
#      输出 RESULT、退出并解锁那一页；否则不发 quit，fwd 继续持有该页。fwd 先于 MSI 恢复退出时，锁定页归还内核，网卡随后
#      的 MSI 写入落在内核重新分配的内存上。
#   2. 仅当第 1 步发了 quit 时恢复页面迁移的内核设置；否则保持关闭，fwd 持有的页不会被迁移。
#   3. 输出 fwd 的结果、GIC 挂起位与新的内核日志，最后输出唯一的结论行。窗口标志未清除时（见 lab-session.sh）为
#      "ABORT: ended during the msiwin window ..."：通常是 bash 在启动 msiwin 之前因致命错误（例如 fork 失败）退出，msiwin
#      没有启动，网卡没有被改动，本次运行的一段中每个 msiwin 的窗口行（"msiwin: MSI WINDOW pid N"）都有同一进程号的 END
#      行；否则以本次运行的一段中最后一个 msiwin 的 END 行为准。ABORT 行本身不含窗口行的字样，不影响按该字样计数。MSI 不是
#      原值时为 "ABORT: MSI NOT RESTORED ..." 或 "ABORT: MSI state unknown ..."；msiwin 改动之前中止（退出码 2）时，结论行
#      附 msiwin 的 ABORT 原因。
# fwd 忽略 SIGINT、SIGTERM、SIGHUP、SIGQUIT，仅在读到 quit 行时退出；它经 setsid 在单独的会话中运行，发给脚本进程组的信号
# （含 kill -9 -<脚本的进程组号>）不会送达它；fwd 动态分批扫描 4 GB 以下非 CMA 页并在命中后释放临时缓冲、仅锁定命中的 1 页
# （4 KiB；可通过 MSIPROBE_LOW_MAX_MIB / MSIPROBE_LOW_RESERVE_MIB 调整扫描上限与安全余量）。待 fwd 输出 PHYS（临时缓冲已释放）
# 后、改动网卡 MSI 之前，脚本把它的 oom_score_adj 设为 -1000，避免分配期间误保护大块临时内存，又保证测试期间 OOM killer 不选它。
# 脚本没有发 quit 就结束时（例如被 SIGKILL），fwd 读到标准输入的 EOF，继续持有该页（4 KiB）与继承的实验锁，向标准输出与 /dev/kmsg
# 写一行 WARNING；确认网卡的 MSI 已恢复（msiwin 的 "MSI restored" 行）之后，kill -9 fwd 即释放页面与锁。
# 结束整个 cgroup（例如停止 systemd 单元）时 fwd 随之结束，锁定页归还内核；此时 msiwin 也被结束而 MSI 没有恢复时，网卡仍
# 指向那一页，须立即重启开发板。
#
# 页面迁移：mlock 不阻止页面压缩与透明大页迁移已锁定的页。迁移后网卡仍写旧的物理页。
# 因此测试期间把 vm.compact_unevictable_allowed 设为 0、透明大页设为 never；fwd 另外每 20 ms 核对一次物理页。
# 判据：RESULT 行 rings 大于 0 且 pending 等于 rings，other_dwords_nonzero 为 0，same-page。
# 不完整窗口的处理：判据满足时为 RESULT PASS。没有一个完整的窗口时，扫描可能在网卡写入之前就已结束。此时 rings 为 0 而
# 其余判据满足，不判 FAIL，结论按最后一个窗口。msiwin 以退出码 1 结束时为 "ABORT: interrupted (msiwin exit 1) ..."。
# msiwin 以退出码 0 结束时为 "ABORT: scan ended by itself (iw <结局>); ..."。<结局> 为以下之一：
#   - "exit N after M ms"（iw 以非 0 自行结束）；
#   - "outcome not in the log"（日志中没有 iw 的结局行）；
#   - "outcome not read (log length unknown)"（日志长度未知，见 lab-session.sh 的 lab_iw_text）。
# 有一个完整的窗口时，rings 为 0 判 RESULT FAIL。
# fwd 没有输出 RESULT 行时（rings=n/a，例如 fwd 在最后一次检查之后退出）没有有效的观察，为 "ABORT: msiprobe fwd printed
# no RESULT line ..."。其余不满足判据的情形仍为 RESULT FAIL。RESULT FAIL 行附各窗口的 msiwin 退出码与 iw 的结局。
# 退出码：RESULT PASS（判据满足且 MSI 已恢复）时为 0；RESULT FAIL（含 PAGE-MOVED）与 ABORT 时为 3。
# 前提（同 lab-common.sh）：nmcli device set wlP2p33s0 managed no; rfkill unblock wifi; ip link set wlP2p33s0 up
# 用法：bash run-doorbell-sw.sh [INTID，默认 456]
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
INTID=${1:-456}
TMPD=$(mktemp -d)
OUT=$TMPD/msiprobe-fwd.out
CUA=/proc/sys/vm/compact_unevictable_allowed
THP=/sys/kernel/mm/transparent_hugepage/enabled
lab_run "$P" gic | grep -E "^ISPENDR1[45]" | sed 's/^/  /' | say_lines

thp_mode() { sed 's/.*\[\(.*\)\].*/\1/' "$THP"; }
O_CUA=; O_THP=; FPID=; FWD_IN=; MSI_BAD=; RES=; ABORT_MSG=; WINS=; FULL=0; WHY=
finish() {   # 退出处理（EXIT 处理），见开头"退出处理"一段
  trap - EXIT
  local ok=0
  lab_msi_restored && ok=1
  if [ -n "$FPID" ]; then
    if [ "$ok" = 1 ]; then
      { echo quit >&"$FWD_IN"; } 2> /dev/null
      { exec {FWD_IN}>&-; } 2> /dev/null
      wait "$FPID" 2> /dev/null
    else
      say "  msiprobe fwd (pid $FPID) keeps the page locked"
    fi
  fi
  if [ "$ok" = 1 ]; then
    [ -n "$O_CUA" ] && echo "$O_CUA" > "$CUA"
    [ -n "$O_THP" ] && echo "$O_THP" > "$THP"
    say "  page migration settings restored: compact_unevictable_allowed=${O_CUA:-n/a} thp=${O_THP:-n/a}"
  else
    say "  page migration left off (before the test: compact_unevictable_allowed=${O_CUA:-n/a} thp=${O_THP:-n/a})"
  fi
  [ -n "$FPID" ] && grep -E '^(RING|RESULT|WARNING|PAGE-MOVED|NOTE)' "$OUT" | tail -20 | sed 's/^/  /' | say_lines
  lab_run "$P" gic | grep -E "^ISPENDR1[45]" | sed 's/^/  /' | say_lines
  newlog | say_lines
  if [ "$ok" = 1 ]; then
    rm -rf "$TMPD"
  else
    say "  fwd output kept at $OUT"
  fi
  if [ -n "$LAB_IN_MSIWIN" ]; then
    say "ABORT: ended during the msiwin window: msiwin most likely did not start (bash failed, for example to fork), then" \
        "the device is unchanged and every msiwin window line in this run's part of the log has its END line; otherwise" \
        "the END line of the last msiwin in this run's part gives the MSI state; msiprobe fwd (pid $FPID) keeps the page" \
        "and the lab lock: kill -9 $FPID if msiwin did not start or once it reports MSI restored, otherwise sync, then" \
        "reboot the board"
    exit 3
  fi
  if [ -n "$MSI_BAD" ]; then say "ABORT: $MSI_BAD; msiprobe fwd (pid $FPID) keeps the page; sync, then reboot the board"; exit 3; fi
  if [ -z "$RES" ]; then say "ABORT: ${ABORT_MSG:-exited before the result}"; exit 3; fi
  if grep -q 'PAGE-MOVED' "$OUT"; then say "RESULT FAIL: page moved ($WINS)"; exit 3; fi
  local rings= pend= other= same=
  read -r rings pend other same < <(sed -n 's/^RESULT rings=\([0-9]*\) pending=\([0-9]*\) other_dwords_nonzero=\([0-9]*\) \([a-zA-Z-]*\).*/\1 \2 \3 \4/p' "$OUT")
  if [ -n "$rings" ] && [ "$rings" -gt 0 ] && [ "$pend" = "$rings" ] && [ "$other" = 0 ] && [ "$same" = same-page ]; then
    say "RESULT PASS"; exit 0
  fi
  # fwd 没有输出 RESULT 行（四个字段由同一行取得，要么都有，要么都没有）：没有有效的观察，不据此判定
  if [ -z "$rings" ]; then say "ABORT: msiprobe fwd printed no RESULT line (rings=n/a; $WINS); MSI restored"; exit 3; fi
  # 没有完整的窗口时，网卡可能尚未写门铃字：rings 为 0 不说明转发失败
  if [ "$FULL" = 0 ] && [ "$rings" = 0 ] && [ "$pend" = 0 ] && [ "$other" = 0 ] && [ "$same" = same-page ]; then
    say "ABORT: $WHY (rings=0); MSI restored"; exit 3
  fi
  say "RESULT FAIL: rings=$rings pending=$pend other=$other $same ($WINS)"; exit 3
}
# 从这里起忽略信号到脚本结束（LAB_SIGS，含 bash 因 EXIT trap 自装处理函数的 ABRT、SEGV 等，见 lab-session.sh）
trap '' $LAB_SIGS
trap finish EXIT

if [ -w "$CUA" ]; then O_CUA=$(cat "$CUA"); echo 0 > "$CUA"; fi
if [ -w "$THP" ]; then O_THP=$(thp_mode); echo never > "$THP"; fi
say "  page migration off: compact_unevictable_allowed ${O_CUA:-n/a} -> $(cat "$CUA" 2> /dev/null || echo n/a)," \
    "thp ${O_THP:-n/a} -> $( [ -r "$THP" ] && thp_mode || echo n/a)"

# fwd 的标准输入接在协进程管道上（协进程结束后 bash 会撤销 FWD 与 FWD_PID，因此先各存一份）。协进程不是进程组组长，
# setsid 不 fork，直接建立新会话后 exec fwd，FWD_PID 即 fwd 的进程号。fwd 继承实验锁的 fd（见 lab-common.sh）。
# 先删除上一次运行留下的 $OUT：否则协进程截断它之前，下面的 grep 可能读到上一次的 PHYS 行。
rm -f "$OUT"
coproc FWD { exec setsid "$P" fwd "$INTID" > "$OUT" 2>&1; }
FWD_IN=${FWD[1]}; FPID=$FWD_PID

# check_fwd：fwd 仍在运行且没有输出 PAGE-MOVED 时返回；否则记下原因，以 ABORT 退出。退出处理仍按最近一次 msiwin 是否报告
# MSI 已恢复（或尚未运行 msiwin）决定是否向 fwd 发 quit：是时发 quit（fwd 已退出时写入失败，忽略），否则不发。
check_fwd() {
  if ! kill -0 "$FPID" 2> /dev/null; then ABORT_MSG="msiprobe fwd exited: $(tail -3 "$OUT" | tr '\n' ' ')"; exit 3; fi
  if grep -q '^PAGE-MOVED' "$OUT"; then ABORT_MSG="$(grep '^PAGE-MOVED' "$OUT" | head -1)"; exit 3; fi
}

# 等 msiprobe 打印门铃字的地址（大内存机器上按批扫描 Normal 区可能需要数秒）；它出错退出时不再等
for i in $(seq 1 600); do grep -q '^PHYS' "$OUT" && break; kill -0 "$FPID" 2> /dev/null || break; sleep 0.1; done
DB=$(awk '/^PHYS/ {print $4}' "$OUT")
if [ -z "$DB" ]; then ABORT_MSG="$(tr '\n' ' ' < "$OUT")"; exit 3; fi
# 门铃字须在页内 0x40，且在 2 MB 以上（低地址是固件与 BL31 的内存；页帧号为 0 说明没有权限读 pagemap）、4 GB 以下
if [ $(( DB & 0xFFF )) -ne $(( 0x40 )) ] || [ $(( DB )) -lt $(( 0x200000 )) ] || [ $(( DB )) -ge $(( 0xF0000000 )) ]; then
  ABORT_MSG="doorbell $DB out of range"; exit 3
fi
# 此时 fwd 已释放临时占位缓冲、仅锁定 1 页（4 KiB）；在改动网卡 MSI 之前再设 oom_score_adj=-1000
echo -1000 > "/proc/$FPID/oom_score_adj" 2> /dev/null || say "  WARNING: cannot set oom_score_adj of msiprobe fwd"
say "== device -> doorbell $DB, data $INTID"
# window：一个 msiwin 窗口，返回其退出码。网卡的 MSI 不是原值时、fwd 出问题或测试值没能写入时退出
window() {
  local rc
  check_fwd
  msiwin "$(printf %08x $(( DB )))" 00000000 "$(printf %04x "$INTID")" -f "$FPID" -o "$OUT"
  rc=$?
  msi_check "$rc" || exit 3
  case $rc in
    2) ABORT_MSG="msiwin changed nothing (exit 2): $(lab_msiwin_reason)"; exit 3 ;;
    126|127) ABORT_MSG="msiwin changed nothing (exit $rc, msiprobe did not run)"; exit 3 ;;
    5) check_fwd; ABORT_MSG="msiwin stopped the scan early: msiprobe fwd exited or reported PAGE-MOVED"; exit 3 ;;
    6) ABORT_MSG="the test MSI was not set or the scan did not start (msiwin exit 6)"; exit 3 ;;
    7) ABORT_MSG="msiwin lost the scan command (exit 7, MSI restored)"; exit 3 ;;
  esac
  check_fwd
  return $rc
}
# note_window <序号> <msiwin 的退出码>：记下该窗口的 msiwin 退出码与 iw 的结局（WINS，RESULT FAIL 行附上）。完整的窗口
# 计入 FULL；不完整的窗口把原因记入 WHY（没有完整的窗口时用于 ABORT 行）。window 仅返回 0、1、4（其余退出码已在其中退出）。
note_window() {
  local iw it
  iw=$(lab_msiwin_iw)
  it=$(lab_iw_text "$iw")
  WINS="${WINS:+$WINS; }window $1: msiwin exit $2, iw $it"
  if lab_window_full "$2" "$iw"; then FULL=$(( FULL + 1 )); return 0; fi
  if [ "$2" = 1 ]; then
    WHY="interrupted (msiwin exit 1) before a device write to the doorbell was seen"
  else
    WHY="scan ended by itself (iw $it); no device write to the doorbell was seen"
    say "  window $1 incomplete: the scan ended by itself (iw $it)"
  fi
}
# WINS、FULL、WHY 先于 RES 赋值：退出处理见到 RES=done 时，它们已是最终值。
window
rc=$?
note_window 1 "$rc"
if [ "$rc" = 1 ]; then
  say "  msiwin exit 1 (stop request, or the scan ended by a signal); second scan skipped"
else
  window
  rc=$?
  note_window 2 "$rc"
  if [ "$rc" = 1 ] && [ "$FULL" -gt 0 ]; then
    say "  msiwin exit 1 in the second scan (stop request, or the scan ended by a signal); the first scan was a complete" \
        "window, so rings=0 counts as a FAIL"
  elif [ "$rc" = 1 ]; then
    say "  msiwin exit 1 in the second scan (stop request, or the scan ended by a signal); no complete window"
  fi
fi
RES=done
exit 0
