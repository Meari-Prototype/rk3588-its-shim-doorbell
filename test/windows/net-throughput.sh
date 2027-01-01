#!/bin/sh
# net-throughput.sh：在宿主机上运行。测量经 scp 从开发板下载源文件，以及上传至
# 开发板临时目录 nettest.bin（完成后删除）的双向吞吐量，输出单位为 MB/s。
# 用法：BOARD_WIN_HOST=<SSH 目标> sh net-throughput.sh <开发板源文件> [临时目录，默认 C:/Windows/Temp] [SSH 目标]
# 可用环境变量 BOARD_WIN_HOST 或第 3 个参数指定 SSH 目标（例如 user@<BOARD_IP> 或 SSH 配置别名）。
set -eu
SRC=${1:?usage: BOARD_WIN_HOST=<ssh-target> net-throughput.sh <remote-src-file> [remote-tmp-dir] [ssh-target]}
RT=${2:-C:/Windows/Temp}
WIN=${3:-${BOARD_WIN_HOST:?ERROR: set BOARD_WIN_HOST (e.g. user@<BOARD_IP>) or pass it as the 3rd argument}}

# PowerShell 单引号转义：把 ' 替换为 ''
ps_sq() { printf '%s' "$1" | sed "s/'/''/g"; }
SRC_PS=$(ps_sq "$SRC")
RT_PS=$(ps_sq "$RT")
REMOTE_DST="$RT/nettest.bin"
REMOTE_DST_PS=$(ps_sq "$REMOTE_DST")

now_sec() {
  local t
  t=$(date +%s.%N 2>/dev/null || true)
  case "$t" in
    *N*|"")
      if command -v python3 >/dev/null 2>&1; then
        python3 -c 'import time; print("%.6f" % time.time())'
      else
        date +%s
      fi
      ;;
    *) printf '%s\n' "$t" ;;
  esac
}

TMP=$(mktemp -d)
UPLOADED=0
cleanup() {
  if [ "$UPLOADED" -eq 1 ]; then
    ssh -o BatchMode=yes -o LogLevel=ERROR "$WIN" "Remove-Item -LiteralPath '$REMOTE_DST_PS' -Force -ErrorAction SilentlyContinue" >/dev/null 2>&1 || true
  fi
  rm -rf "$TMP"
}
trap cleanup EXIT

SIZE=$(ssh -o BatchMode=yes -o LogLevel=ERROR "$WIN" "(Get-Item -LiteralPath '$SRC_PS').Length" | tr -d '\r\n ')
case "$SIZE" in
  ''|*[!0-9]*|0) echo "ERROR: invalid remote file size '${SIZE:-}' for '$SRC'" >&2; exit 1 ;;
esac

T0=$(now_sec)
scp -q -o BatchMode=yes "$WIN:$SRC" "$TMP/f.bin"
T1=$(now_sec)
UPLOADED=1
T2=$(now_sec)
scp -q -o BatchMode=yes "$TMP/f.bin" "$WIN:$REMOTE_DST"
T3=$(now_sec)
ssh -o BatchMode=yes -o LogLevel=ERROR "$WIN" "Remove-Item -LiteralPath '$REMOTE_DST_PS' -Force"
UPLOADED=0

awk -v s="$SIZE" -v a="$T0" -v b="$T1" -v c="$T2" -v d="$T3" 'BEGIN {
  dl = b - a; ul = d - c; mb = s / 1048576.0;
  printf "file %.1f MB | download %s (%.2f s) | upload %s (%.2f s)\n",
    mb, (dl > 0 ? sprintf("%.1f MB/s", mb / dl) : "n/a"), dl,
    (ul > 0 ? sprintf("%.1f MB/s", mb / ul) : "n/a"), ul
}'
