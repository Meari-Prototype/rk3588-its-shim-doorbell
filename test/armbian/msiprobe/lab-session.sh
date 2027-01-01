# lab-session.sh：run-doorbell-sw.sh、run-doorbell-mcu.sh、run-reach-sram7.sh 在做任何改动之前 source（先于 lab-common.sh）：
# 日志、信号与 msiwin 的调用。网卡 MSI 的改动、扫描与恢复由 msiprobe msiwin 在一个进程中完成（见 msiwin.c）；脚本的 bash
# 部分仅做准备、非关键的清理与结果判定。相关流程与状态说明见 doorbell/README.md 的"运行状态检查"一节。
# 日志：LAB_LOG（缺省 /var/tmp/<脚本名去掉 .sh>.log）以追加方式打开一次，是符号链接、不是普通文件或无法打开时，在任何改动
#   之前 ABORT。say 先写日志，再写标准输出并忽略其错误（终端已关闭或管道读端已退出时，输出仅在日志中）。msiwin 追加写同一
#   日志，它的每一行以 "msiwin: " 开头；脚本自己的结论行以 RESULT 或 ABORT 开头，其余行以 "==" 或空格开头。子命令的标准
#   错误经 lab_run 逐行写入日志（行首 "  stderr: "），同时仍写到标准错误；msiwin 的标准错误直接接到日志。
#   本次运行的第一行 "== <脚本名> pid <进程号> <时间> ..." 在取得实验锁之后才写（lab-common.sh 取锁之后调用 LAB_ON_LOCK，即
#   lab_begin），同一行也写到标准输出。取锁之前被拒绝的一份运行不写日志，日志中每一段仅有持锁的那份运行。取锁之前的
#   ABORT 行（锁被占用、锁是符号链接、锁无法打开、缺少 flock；含脚本名、进程号与时间）写到标准输出，并由 lab_reject 追加
#   到 "<日志>.rejected"；日志无法打开时的 ABORT 行仅写标准输出。因此日志的最后一段可能属于另一份运行。判读之前核对该段
#   "==" 行的进程号与时间：与本次运行输出中的头行（"== <脚本名> pid ..."）相同时，该段才是本次运行。输出重定向到文件时，
#   头行即为该输出文件中出现的第一个头行。
#   写日志失败时（例如磁盘已满），日志的最后一行可能是不以换行结尾的半行。此时该行不完整，以标准输出为准。
# 信号：LAB_SIGS 是缺省动作为结束进程、且脚本的 bash 会为之装处理函数（或自己忽略）的全部信号：HUP、INT、QUIT、PIPE、TERM、
#   USR1、USR2、ALRM，以及设了 EXIT trap 的非交互 bash 另装处理函数的 ILL、TRAP、ABRT、FPE、BUS、SEGV、SYS、XCPU、XFSZ、
#   VTALRM（WSL 中 bash 5.2.21 实测：设 EXIT trap 之后 SigCgt 正好是 QUIT 以外的 17 个与 CHLD，QUIT 由 bash 自己忽略）。
#   退出处理（EXIT 处理）：EXIT trap 运行的函数（run-doorbell-sw.sh、run-reach-sram7.sh 的 finish），完成清理并输出最后的
#   结论行。各脚本从第一次改动起以 trap "" 忽略 LAB_SIGS，收到后仍运行到结束，退出处理不会被这些信号异步打断。被忽略的
#   信号由子进程继承：子进程真实的访问故障（SEGV、BUS）仍由内核强制递送、结束子进程（run-reach-sram7.sh 靠 SIGBUS 判断
#   访问区 7 出错，不受影响），kill 发来的同名信号则被忽略。bash 自身的同步故障同样由内核强制结束 bash，退出处理不运行，
#   没有结论行 [推断]。msiwin 运行触发命令之前把信号处置恢复为缺省，因此发给脚本进程组的 Ctrl-C 等信号结束正在进行的扫描，
#   msiwin 随即恢复网卡的 MSI。bash 不捕获、缺省动作为结束进程的其余信号（PROF、IO、PWR、STKFLT、实时信号等）仅发给 bash
#   时直接结束 bash，无结论行（需按日志最后一行与 msiwin 状态行判读）。三个门铃脚本在 source 本文件之前已忽略 PIPE 与 XFSZ。本文件在
#   source 时再忽略一次，供单独 source 本文件的脚本使用（见 LAB_SIGS 之后的说明）。
# 窗口标志：msiwin 函数在调用 msiprobe msiwin 之前置 LAB_IN_MSIWIN=1，返回之后先把退出码记入 LAB_MSIWIN_RC，再清除该标志；
#   退出处理见到标志未清除时，不做依赖网卡 MSI 已恢复的清理（run-doorbell-sw.sh 不向 fwd 发 quit，run-reach-sram7.sh 不
#   读写 0xFF0EF040 与测试字），输出 ABORT。LAB_SIGS 被忽略之后，bash 不在 msiwin 运行中异步运行退出处理。退出处理见到
#   标志未清除的途径是 bash 在启动 msiwin 之前因致命错误退出（例如 fork 失败：非交互 bash 随即退出并运行退出处理），此时
#   msiwin 没有启动，网卡没有被改动；run-doorbell-mcu.sh 没有退出处理，这种情形下没有结论行。
# PATH：msiwin 以 execvp 按自己环境中的 PATH 运行 iw，lab_begin 则以 bash 的 type -P 检查 iw。WSL 实测以下两种情形：
# - PATH 不在环境中时，bash 自设缺省值而不导出，execvp 改用 glibc 的缺省值 /bin:/usr/bin。二者找到的 iw 可能不同。
# - PATH 为空时，二者都仅在当前目录中查找，可能运行当前目录中的同名文件。
# 因此，PATH 为空时设为 Debian 的缺省值；无论是否为空，都导出 PATH。
[ -n "${PATH:-}" ] || PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export PATH
LAB_SIGS="HUP INT QUIT PIPE TERM USR1 USR2 ALRM ILL TRAP ABRT FPE BUS SEGV SYS XCPU XFSZ VTALRM"
# 当标准输出的读端已退出时，say 写标准输出使内核向 bash 发 SIGPIPE；当日志或标准输出达到 RLIMIT_FSIZE 时，写入使内核发
# SIGXFSZ。两者的缺省处置都结束 bash（SIGXFSZ 另产生核心转储），本次运行没有结论行。因此，source 时即忽略这两个信号：
# 写入以 EPIPE 或 EFBIG 失败，say 忽略其错误。子进程继承忽略的处置，与改动之后忽略 LAB_SIGS 时相同。
trap '' PIPE XFSZ
LAB_LOG=${LAB_LOG:-/var/tmp/$(basename "$0" .sh).log}
if [ -L "$LAB_LOG" ] || { [ -e "$LAB_LOG" ] && [ ! -f "$LAB_LOG" ]; } || ! { exec {LAB_LOG_FD}>>"$LAB_LOG"; } 2> /dev/null; then
  printf '%s\n' "ABORT: cannot open the log $LAB_LOG (a symbolic link, not a regular file, or not writable); nothing changed"
  exit 3
fi
say() { { printf '%s\n' "$*" >&"$LAB_LOG_FD"; } 2> /dev/null; { printf '%s\n' "$*"; } 2> /dev/null; }
sayf() { local s; printf -v s "$@"; say "$s"; }
say_lines() { local l; while IFS= read -r l || [ -n "$l" ]; do say "$l"; done; }
# say_err：写日志与标准错误（在命令替换中调用时不混进被捕获的标准输出）。重定向从左到右处理：先把标准输出指向标准错误，
# 再把 printf 自己的错误信息接到 /dev/null；标准错误已关闭或无法写入时不输出任何错误信息。
say_err() { { printf '%s\n' "$*" >&"$LAB_LOG_FD"; } 2> /dev/null; printf '%s\n' "$*" >&2 2> /dev/null; }
# lab_run <命令...>：运行命令，标准输出与退出码不变；命令结束之后把它的标准错误逐行经 say_err 写出（行首 "  stderr: "）。
# 同步写出，不会落在之后的行（例如结论行）后面。
lab_run() {
  local err rc l
  { err=$("$@" 2>&1 1>&3 3>&-); rc=$?; } 3>&1
  if [ -n "$err" ]; then
    while IFS= read -r l || [ -n "$l" ]; do say_err "  stderr: $l"; done <<< "$err"
  fi
  return $rc
}
# lab_begin：写本次运行在日志中的第一行，然后在任何改动之前检查 msiprobe、文件长度限制、iw 与网卡。lab-common.sh 取得实验锁
# 之后经 LAB_ON_LOCK 调用。任一项不通过时输出 ABORT，以 3 退出，什么都没有改动。
# 写出头行之后置 LAB_BEGUN=1。此后 source lab-common.sh 失败时，门铃脚本的 ABORT 行经 say 同时写入日志（见各脚本开头）。
# - msiprobe 无参数运行一次。当前版本仅向标准错误输出用法并以 2 退出（msiprobe.c 的 main）。以下三种情形不通过：
#   - 退出码不是 2：msiprobe 无法运行（不存在、没有执行权限、是目录或架构不符）；
#   - 用法中没有 "sram7 read OPEN-TFA" 或当前 msiwin 的用法行（LAB_MSIWIN_USAGE）：msiprobe 是缺少子命令或选项的旧版；
#   - 用法中 "msiwin protocol <N>" 一行的 N 不等于 LAB_MSIWIN_PROTOCOL，或没有这一行：msiwin 的行为与本脚本期望的不同。
#   不检查时，这些情形在脚本后面的某一步才失败，或脚本按另一种行为判定，结论随之而异；run-doorbell-sw.sh 经 setsid 启动
#   fwd 时，execvp 对架构不符的文件改以 /bin/sh 解释，可能在当前目录建立文件。因此，在任何改动之前以明确的原因结束。
# - 文件长度限制（ulimit -f）须为 unlimited。当该限制有限时，日志达到该长度之后，脚本与 msiwin 的写入以 EFBIG 失败，或在
#   行中间截断；日志不再能按判读规则读出。msiwin 的 MSI WINDOW 行无法写入时不改动，结论随日志的长度而异。
# - iw：msiwin 在改动网卡的 MSI 之后以 execvp 运行 "iw dev <网卡> scan"。PATH 中没有可执行的 iw 时，扫描无法启动（msiwin
#   退出码 6），这次改动没有意义。type -P 在 PATH 中仅找到没有执行权限的同名文件时，也输出其路径并返回 0（WSL 中
#   bash 5.2.21 实测），因此另以 -x 检查。PATH 已在 source 本文件时导出（见 LAB_SIGS 之前的说明），检查的 PATH 与 msiwin
#   使用的相同。Debian 的 iw 装在 /usr/sbin；以不加 "-" 的 su 切换到 root 时，PATH 可能不含 /usr/sbin [推断]。
# - 网卡（lab-common.sh 的 IF）：$LAB_SYSNET/<网卡> 须存在，flags 的 IFF_UP 位（bit0）须为 1。当网卡不存在或没有 up 时，
#   iw 的扫描立即失败，网卡不发 MSI，这次改动没有意义。另拒绝 operstate 为 notpresent，仅作防御。当前内核不使用该值，
#   这一判据实际不会触发 [推断]。依据为内核文档 Documentation/networking/operstates.rst 对 notpresent 的说明；本地没有
#   该文件，未核对原文。不按 operstate 为 down 拒绝：无线网卡 up 而未关联时没有载波，operstate 为 down [推断]。此时扫描
#   仍正常进行。
# LAB_MSIWIN_USAGE 须与 msiprobe.c 的 main 输出的 msiwin 用法行一致，LAB_MSIWIN_PROTOCOL 须与 msiwin.c 的 MW_PROTOCOL 相同；
# 改动其中一处时同时修改对应的另一处。
# LAB_NEED_WIFI：缺省为 1，lab_begin 检查 iw 与无线网卡 $IF；仅访问 CPU 侧（不调用 msiwin）的模式可在 source 本文件前设为 0。
LAB_MSIWIN_USAGE='msiwin [-d BDF] [-l LOG] [-L LOCKFD] [-t SECS] [-k SECS] [-f PID] [-o FILE] ADDR_LO ADDR_HI DATA -- CMD...'
LAB_MSIWIN_PROTOCOL=1
LAB_SYSNET=/sys/class/net
LAB_NEED_WIFI=${LAB_NEED_WIFI:-1}
lab_begin() {
  local rc u l got=none p n fl= os=
  say "== $(basename "$0") pid $$ $(date '+%F %T'): output also appended to $LAB_LOG"
  LAB_BEGUN=1
  u=$("$P" 2>&1 > /dev/null)
  rc=$?
  if [ "$rc" != 2 ]; then
    say "ABORT: msiprobe not runnable: $P (exit $rc without arguments, expected the usage exit 2: missing, not executable," \
        "a directory, or built for another architecture); nothing changed"
    exit 3
  fi
  if [[ $u != *"sram7 read OPEN-TFA"* || $u != *"$LAB_MSIWIN_USAGE"* ]]; then
    say "ABORT: msiprobe is an old build: $P (its usage lacks \"sram7 read OPEN-TFA\" or the msiwin line" \
        "\"$LAB_MSIWIN_USAGE\"; rebuild it from msiprobe.c); nothing changed"
    exit 3
  fi
  while IFS= read -r l; do
    [[ $l =~ ^msiwin\ protocol\ ([0-9]+)$ ]] && got=${BASH_REMATCH[1]}
  done <<< "$u"
  if [ "$got" != "$LAB_MSIWIN_PROTOCOL" ]; then
    say "ABORT: msiprobe msiwin protocol mismatch (want $LAB_MSIWIN_PROTOCOL, got $got); nothing changed"
    exit 3
  fi
  if [ "$(ulimit -f)" != unlimited ]; then
    say "ABORT: the file size limit (ulimit -f) is $(ulimit -f), not unlimited: writes to the log could fail or stop" \
        "mid-line; nothing changed"
    exit 3
  fi
  if [ "$LAB_NEED_WIFI" = 1 ]; then
    if ! { p=$(type -P iw) && [ -x "$p" ]; }; then
      say "ABORT: iw not found or not executable in PATH=$PATH (Debian installs it in /usr/sbin; use su - or sudo);" \
          "nothing changed"
      exit 3
    fi
    n=$LAB_SYSNET/$IF
    { read -r fl < "$n/flags"; read -r os < "$n/operstate"; } 2> /dev/null
    if [ ! -d "$n" ] || [[ ! $fl =~ ^0x[0-9a-fA-F]+$ ]] || (( (fl & 1) == 0 )) || [ "$os" = notpresent ]; then
      say "ABORT: network interface $IF missing or not up ($n: flags ${fl:-n/a}, operstate ${os:-n/a}); see the" \
          "prerequisites in lab-common.sh; nothing changed"
      exit 3
    fi
  fi
}
LAB_ON_LOCK=lab_begin
# lab_reject <ABORT 行>：取锁之前被拒绝时（lab-common.sh 的 lab_lock_abort 写出该行之后经 LAB_ON_REJECT 调用），把该行
# 追加到 "<日志>.rejected"，不写日志。打开方式与日志相同：追加，拒绝符号链接与非普通文件。无法写入时忽略，退出码仍为 3。
# 当该文件已达到 RLIMIT_FSIZE 时，追加的写入使内核发出 SIGXFSZ；缺省处置下写入的进程被结束，并产生核心转储。lab_lock_abort
# 调用本函数之前已忽略 SIGXFSZ（本文件在 source 时也已忽略）。写入另在子 Shell 中进行，子 Shell 再忽略一次 SIGXFSZ：单独
# 调用本函数时，写入同样以 EFBIG 失败，本 bash 不受影响。
lab_reject() {
  local f="$LAB_LOG.rejected"
  [ -L "$f" ] || { [ -e "$f" ] && [ ! -f "$f" ]; } || ( trap '' XFSZ; printf '%s\n' "$1" >> "$f" ) 2> /dev/null
  return 0
}
LAB_ON_REJECT=lab_reject
LAB_MSIWIN=1
LAB_RUN=lab_run   # lab-common.sh 的 r32 经它运行 msiprobe
LAB_IN_MSIWIN=; LAB_MSIWIN_RC=; LAB_MSIWIN_OFF=

# msiwin <地址低> <地址高> <数据> [msiwin 的其它选项]：经 msiprobe msiwin 改网卡的 MSI、扫描（iw dev $IF scan）、恢复并读回，
# 返回其退出码，前后输出网卡的中断计数。测试地址须在 4 GiB 以下（地址高为 00000000）且不低于 0x200000，否则 msiwin 在改动
# 之前中止（退出码 2）。退出码（msiwin.c 的 MW_EXIT_*）：0 扫描自行结束；1 结束请求或扫描被信号结束（msiwin 收到 INT、
# TERM、HUP、QUIT：扫描没有启动、被提前结束，或在扫描结束之后、msiwin 的最后一次检查之前到达）；4 扫描超时；5 监视条件
# 成立（扫描没有启动或被提前结束）；6 测试值没能写入或扫描命令没能启动（fork 或 exec 失败）；7 msiwin 失去了扫描命令
# （waitpid 出错，结局不明）。这些情形下 MSI 已恢复。2 改动之前中止（原因见 lab_msiwin_reason）；3 恢复不符。窗口标志见
# 开头。
# LAB_MSIWIN_OFF：启动 msiwin 之前日志的长度（字节），两个取行函数从这里读起。当 wc 失败时，若按 0 读，会从头读整份日志，
# 本次 msiwin 没有写出的行可能取自其它运行。因此，wc 失败或输出不是数字时置空，两个取行函数不读日志。
msiwin() {
  local lo=$1 hi=$2 data=$3 c0 rc
  shift 3
  c0=$(cnt)
  LAB_MSIWIN_OFF=$(wc -c 2> /dev/null < "$LAB_LOG") || LAB_MSIWIN_OFF=
  [[ $LAB_MSIWIN_OFF =~ ^[0-9]+$ ]] || LAB_MSIWIN_OFF=
  LAB_IN_MSIWIN=1
  "$P" msiwin -d "$D" -l "$LAB_LOG" -L "$LAB_LOCK_FD" "$@" "$lo" "$hi" "$data" -- iw dev "$IF" scan 2>&"$LAB_LOG_FD"
  rc=$?
  LAB_MSIWIN_RC=$rc
  LAB_IN_MSIWIN=
  say "  msiwin exit $rc; $IRQ_PAT count $c0 -> $(cnt)"
  return $rc
}
# lab_log_since：最近一次 msiwin 运行期间写入日志的部分（LAB_MSIWIN_OFF 之后）。LAB_MSIWIN_OFF 为空时（尚未运行 msiwin，
# 或 wc 失败）不输出任何内容。
lab_log_since() {
  [ -n "$LAB_MSIWIN_OFF" ] || return 0
  tail -c +$(( LAB_MSIWIN_OFF + 1 )) "$LAB_LOG" 2> /dev/null
}
# lab_msiwin_reason：最近一次 msiwin 运行期间日志中最后一条 "msiwin: ABORT: <原因>; nothing changed (msiwin pid N)" 的原因
# （退出码 2 时附在脚本的结论行上）。原值像上一次实验的遗留（"left over by a killed test?"）时，原因本身以
# "sync, then reboot the board" 结尾。没有取到这一行时输出说明。LAB_MSIWIN_OFF 为空时说明没有读日志，否则说明日志中没有
# 这一行（例如 ABORT 行也无法写入日志）。
lab_msiwin_reason() {
  local r
  r=$(lab_log_since | sed -n 's/^msiwin: ABORT: \(.*\); nothing changed (msiwin pid [0-9]*)$/\1/p' | tail -n 1)
  if [ -n "$r" ]; then
    printf '%s\n' "$r"
  elif [ -n "$LAB_MSIWIN_OFF" ]; then
    printf '%s\n' "no msiwin ABORT line in the log"
  else
    printf '%s\n' "msiwin ABORT line not read (log length unknown)"
  fi
}
# lab_msiwin_iw：最近一次 msiwin 运行期间日志中最后一条 iw 结局行（msiwin.c 的 mw_trigger 与 cmd_msiwin 输出）对应的说明：
# - "TRIGGER exit <N> after <M> ms"、"TRIGGER killed by signal <N> (<信号名>) after <M> ms"：去掉 "msiwin: TRIGGER " 的部分；
# - "TRIGGER not started: <原因>"（结束请求已挂起，或 pipe、fork、exec 失败）：not started (<原因>)，例如
#   not started (INT pending)；
# - "MSI not enabled: <原因>; trigger not run"（改动中途失败，或使能 MSI 之前查到监视条件或结束请求；iw 没有运行）：
#   not started (MSI not enabled: <原因>)；
# - "TRIGGER lost: <原因>; its outcome is unknown"（waitpid 出错）：lost (<原因>; outcome unknown)；
# - "TRIGGER not reaped 1 s after SIGKILL; ..."：not reaped 1 s after SIGKILL；msiwin 退出之前仍没有回收时其后另有
#   "TRIGGER pid <N> still not reaped; left to init"：not reaped after SIGKILL, left to init (pid <N>)。
# 一次 msiwin 至多输出其中一种（最后一种的两行先后出现）。日志中没有这些行（例如该行无法写入日志），或 LAB_MSIWIN_OFF 为空
# 时输出空串。
lab_msiwin_iw() {
  lab_log_since | sed -n -E \
    -e 's/^msiwin: TRIGGER ((exit [0-9]+|killed by signal [0-9]+ \([^)]*\)) after [0-9]+ ms)$/\1/p' -e t \
    -e 's/^msiwin: TRIGGER not started: (.*)$/not started (\1)/p' -e t \
    -e 's/^msiwin: MSI not enabled: (.*); trigger not run$/not started (MSI not enabled: \1)/p' -e t \
    -e 's/^msiwin: TRIGGER lost: (.*); its outcome is unknown$/lost (\1; outcome unknown)/p' -e t \
    -e 's/^msiwin: TRIGGER not reaped 1 s after SIGKILL; not waiting any longer$/not reaped 1 s after SIGKILL/p' -e t \
    -e 's/^msiwin: TRIGGER pid ([0-9]+) still not reaped; left to init$/not reaped after SIGKILL, left to init (pid \1)/p' |
    tail -n 1
}
# lab_iw_text <lab_msiwin_iw 的输出>：结论行中 iw 的结局。输出为空时说明原因：LAB_MSIWIN_OFF 为空时为
# "outcome not read (log length unknown)"（没有读日志），否则为 "outcome not in the log"。
lab_iw_text() {
  if [ -n "$1" ]; then
    printf '%s\n' "$1"
  elif [ -n "$LAB_MSIWIN_OFF" ]; then
    printf '%s\n' "outcome not in the log"
  else
    printf '%s\n' "outcome not read (log length unknown)"
  fi
}
# lab_window_full <msiwin 的退出码> <lab_msiwin_iw 的输出>：完整的窗口返回 0，否则返回 1。完整的窗口：
# - msiwin 以退出码 4 结束（扫描超时）。iw 已运行到超时，不论日志中 iw 的结局为何，窗口都完整；
# - msiwin 以退出码 0 结束，且 iw 的结局为 exit 0。
# iw 以非 0 自行结束时（例如 EBUSY、EOPNOTSUPP），扫描可能没有进行，网卡不一定发出过 MSI。msiwin 以退出码 0 结束而没有
# 取到 iw 的结局时，iw 的退出码未知。因此，这两种窗口与退出码 1 的窗口一样不完整，没有观察到转发时不判 FAIL。
lab_window_full() {
  case $1:$2 in
    4:* | "0:exit 0 after "*) return 0 ;;
  esac
  return 1
}
# msi_check <msiwin 的退出码>：网卡的 MSI 不是原值或无法确认时，把原因写入 MSI_BAD 并返回 1（126、127 为 msiprobe 没能
# 运行，什么都没改）
msi_check() {
  case "$1" in
    0|1|2|4|5|6|7|126|127) return 0 ;;
    3) MSI_BAD="MSI NOT RESTORED (msiwin reported RESTORE-MISMATCH)" ;;
    *) MSI_BAD="MSI state unknown: msiwin ended with exit $1 (killed by a signal?)" ;;
  esac
  return 1
}
# lab_msi_restored：退出处理用。msiwin 窗口已关闭（LAB_IN_MSIWIN 为空）、且最近一次 msiwin 的退出码表明网卡的 MSI 为原值
# （或尚未运行 msiwin）时返回 0；退出码表明不是原值时另经 msi_check 置 MSI_BAD
lab_msi_restored() {
  [ -z "$LAB_IN_MSIWIN" ] || return 1
  [ -z "$LAB_MSIWIN_RC" ] || msi_check "$LAB_MSIWIN_RC" || return 1
  [ -z "${MSI_BAD:-}" ]
}
