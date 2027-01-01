# lab-common.sh：各实验脚本共用的函数（source 进来用）。
# 默认硬件常量来自 Radxa ROCK 5T（段 2 无线网卡，不承载 ssh），移植其他硬件可通过环境变量覆盖：
#   MSIPROBE_DIR      msiprobe 可执行文件所在目录（默认本脚本目录；兼容旧名 MSI_PROBE_DIR）
#   MSIPROBE_BDF      被测 PCIe 设备 BDF（默认 0002:21:00.0）
#   MSIPROBE_IF       被测无线网卡接口名（默认 wlP2p33s0）
#   MSIPROBE_IRQ_PAT  /proc/interrupts 中匹配该设备中断的关键词（默认 rtw89）
# 前提：nmcli device set "$MSIPROBE_IF" managed no; rfkill unblock wifi; ip link set "$MSIPROBE_IF" up
D=${MSIPROBE_BDF:-0002:21:00.0}
IF=${MSIPROBE_IF:-wlP2p33s0}
IRQ_PAT=${MSIPROBE_IRQ_PAT:-rtw89}
P=${MSIPROBE_DIR:-${MSI_PROBE_DIR:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}}/msiprobe
# 实验锁：任意两个使用本文件的脚本不能同时改动网卡的 MSI。source 本文件时（读原值与任何改动之前）以 flock 取锁。锁属于
# 打开的文件描述 LAB_LOCK_FD，持有到脚本结束（引用它的 fd 全部关闭时释放）；锁被占用时什么都不改，输出 ABORT，退出码 3。
# msiprobe msiwin 以 -L "$LAB_LOCK_FD" 在同一打开文件描述上再取一次（不冲突），确认自己处于锁内。继承了该 fd 的子进程
# （例如 run-doorbell-sw.sh 的 msiprobe fwd）在脚本结束后仍运行时，锁随之保持，直到该子进程退出；锁被占用时可用
# fuser -v "$LAB_LOCK" 查看持有者。取锁之前的 ABORT 行（含脚本名、进程号与时间）写标准输出，不写门铃脚本的日志：被拒绝的
# 一份运行不打乱持锁者在日志中的分段。门铃脚本另把该行传入 LAB_ON_REJECT（lab-session.sh 设为 lab_reject，追加到
# "<日志>.rejected"）。取得锁之后调用 LAB_ON_LOCK（门铃脚本由 lab-session.sh 设为 lab_begin，写本次运行在日志中的第一行）。
LAB_LOCK=/run/lock/msiprobe-lab.lock
# lab_lock_abort <原因>：取锁之前拒绝运行，退出码 3。当标准输出的读端已退出时，写标准输出使内核向 bash 发 SIGPIPE。当标准
# 输出或 "<日志>.rejected" 达到 RLIMIT_FSIZE 时，写入使内核发 SIGXFSZ。两者的缺省处置都结束 bash，退出码 3 不会出现。
# 因此，先忽略这两个信号，再写标准输出并忽略写入错误，然后调用 LAB_ON_REJECT（lab_reject 追加该文件），最后以 3 退出。
lab_lock_abort() {
  local l="ABORT: $1; nothing changed ($(basename "$0") pid $$ $(date '+%F %T'))"
  trap '' PIPE XFSZ
  { echo "$l"; } 2> /dev/null
  ${LAB_ON_REJECT:-:} "$l"
  exit 3
}
[ -L "$LAB_LOCK" ] && lab_lock_abort "the lab lock $LAB_LOCK is a symbolic link"
{ exec {LAB_LOCK_FD}>>"$LAB_LOCK"; } 2>/dev/null || lab_lock_abort "cannot open the lab lock $LAB_LOCK"
command -v flock > /dev/null 2>&1 || lab_lock_abort "flock (util-linux) not found"
flock -n "$LAB_LOCK_FD" || lab_lock_abort "another experiment holds the lab lock $LAB_LOCK (a leftover msiprobe fwd? see fuser -v $LAB_LOCK)"
${LAB_ON_LOCK:-:}
cnt() { grep "$IRQ_PAT" /proc/interrupts | awk -v n="$(nproc)" '{for(i=2;i<=n+1 && i<=NF;i++) if($i ~ /^[0-9]+$/) s+=$i} END {print s+0}'; }
setmsi() {   # setmsi <地址低 32 位> <地址高 32 位> <数据 16 位>
  local ctl=$(( 0x$(setpci -s $D 0x52.w) ))
  setpci -s $D 0x52.w=$(printf %04x $(( ctl & ~1 )))
  setpci -s $D 0x54.l=$1 0x58.l=$2 0x5c.w=$3
  setpci -s $D 0x52.w=$(printf %04x $(( ctl | 1 )))
  echo "  MSI addr=$(setpci -s $D 0x58.l):$(setpci -s $D 0x54.l) data=$(setpci -s $D 0x5c.w)"
}
# 让网卡扫描以发出中断，返回 timeout 的退出码（门铃脚本不用，经 msiprobe msiwin）。GNU timeout 缺省把自己放进单独的进程组，
# 不接收发给脚本进程组的信号；--foreground 使 timeout 与 iw 留在脚本的进程组中，Ctrl-C 等发给该进程组的信号使扫描随即
# 结束。-k 5 使 iw 在超时的 TERM 之后 5 s 仍未退出时收到 KILL。
trigger() {
  local c0 rc
  c0=$(cnt)
  timeout --foreground -k 5 15 iw dev $IF scan >/dev/null 2>&1
  rc=$?
  echo "  scan exit $rc; $IRQ_PAT count $c0 -> $(cnt)"
  return $rc
}
# 原值。门铃脚本（lab-session.sh 设 LAB_MSIWIN=1）不经 setpci：msiprobe msiwin 在每次改动之前读原值并做同样的检查。
if [ -z "${LAB_MSIWIN:-}" ]; then
  O_LO=$(setpci -s $D 0x54.l); O_HI=$(setpci -s $D 0x58.l); O_DATA=$(setpci -s $D 0x5c.w); O_CTL=$(setpci -s $D 0x52.w)
  # 原值的合理性检查。Linux 为这块网卡（段 2）设置的 MSI 地址是 ITS0 的 GITS_TRANSLATER（转换页 0xFE650040；段与 ITS 的
  # 对应见 notes/pcie-gica-reachability.md 的"环境、资料与工具"一节）；ITS1 的转换页为 0xFE670040；驱动从未使能 MSI 时
  # 为 0。当上一次实验被 SIGKILL 结束、没有恢复时，网卡仍指向测试地址（DRAM、SYSTEM_SRAM、门铃块或 GICA），或者地址是
  # 转换页而数据是测试值（如 run-its-track.sh 写的 01c8）。把它误作原值恢复时，网卡会继续写测试地址。因此仅接受这三个地址，
  # 并拒绝以下测试数据：
  # 5a5a（run-reach.sh、run-reach-sram7.sh）、3c3c（run-reach-sram7.sh）、beef（run-msi-targets.sh、run-msi-targets2.sh、
  # run-msi-t6.sh）、005a（run-msi-targets2.sh），以及门铃 INTID 段 01c0～01ff（含 run-its-track.sh、run-msi-targets*.sh、
  # run-imsi.sh 写的 01c8、01c9 与门铃脚本的 INTID）。该表不含全部脚本的数据：run-imsi.sh 的 0005、0007、0025、00ff、0100
  # 与 GICA 或 DRAM 地址同用，由上面的地址检查拒绝；run-taddr*.sh 在转换页 0xFE650040 上用数据 0000，与 Linux 的原值无法
  # 区分。Linux 为该设备分配的 ITS EventID 从 0 起。地址 0 而控制字的使能位为 1 时同样拒绝：驱动从未使能 MSI 时使能位为 0，
  # 这种组合不是内核的设置，把它写回会使网卡写物理地址 0。
  case "$O_HI:$O_LO" in
    00000000:fe650040|00000000:fe670040|00000000:00000000) ;;
    *) echo "ABORT: saved MSI address $O_HI:$O_LO is not the kernel's (left over by a killed test?); reboot the board"; exit 3 ;;
  esac
  case "$O_HI:$O_LO:$O_CTL" in
    00000000:00000000:*[13579bdfBDF])
      echo "ABORT: saved MSI control $O_CTL enables MSI with address 0 (left over by a killed test?); reboot the board"; exit 3 ;;
  esac
  case "$O_DATA" in
    5a5a|3c3c|beef|005a|01[c-f][0-9a-f])
      echo "ABORT: saved MSI data $O_DATA is a test value (left over by a killed test?); reboot the board"; exit 3 ;;
  esac
fi
# restore：恢复原 MSI 地址、数据与控制字（含原使能位，不一律置 1）；可重复调用。
# 当地址或数据没有写入时，若写回原控制字，原先使能的 MSI 会以错误的地址或数据重新打开，网卡继续写测试地址。
# 因此先关闭 MSI，写地址与数据并读回比对，一致后才写原控制字，再读回比对控制字。地址或数据读回不一致时不写原控制字，
# MSI 保持关闭（ctl&~1），返回 1；控制字读回不一致时也返回 1。
restore() {
  local ctl=$(( 0x$(setpci -s $D 0x52.w) ))
  setpci -s $D 0x52.w=$(printf %04x $(( ctl & ~1 )))
  setpci -s $D 0x54.l=$O_LO 0x58.l=$O_HI 0x5c.w=$O_DATA
  local lo=$(setpci -s $D 0x54.l) hi=$(setpci -s $D 0x58.l) data=$(setpci -s $D 0x5c.w)
  if [ "$lo:$hi:$data" != "$O_LO:$O_HI:$O_DATA" ]; then
    echo "  RESTORE-MISMATCH: addr=$hi:$lo data=$data, expected addr=$O_HI:$O_LO data=$O_DATA; MSI left disabled (ctl=$(setpci -s $D 0x52.w))"
    return 1
  fi
  setpci -s $D 0x52.w=$O_CTL
  local c=$(setpci -s $D 0x52.w)
  echo "  MSI restored addr=$hi:$lo data=$data ctl=$c"
  [ "$c" = "$O_CTL" ] && return 0
  echo "  RESTORE-MISMATCH: expected ctl=$O_CTL"
  return 1
}
# r32：门铃脚本经 lab-session.sh 的 lab_run 运行（LAB_RUN），msiprobe 的标准错误随之写入日志
r32() { ${LAB_RUN:-} $P r32 $1 | awk '{print $3}'; }
opsr() { $P r64 $1 | awk '{v=$3; printf "%s complete=%d pass=%d", v, (substr(v,1,1) ~ /[89a-f]/), (substr(v,1,1) ~ /[4-7c-f]/)}'; }
K0=$(dmesg | wc -l)
# newlog：内核日志中新增的行（最多 20 行），缩进两格，使门铃脚本日志中除结论行与 msiwin 的行以外都以 "==" 或空格开头
newlog() { echo "== new kernel log lines"; dmesg | tail -n +$((K0 + 1)) | tail -20 | sed 's/^/  /'; }
