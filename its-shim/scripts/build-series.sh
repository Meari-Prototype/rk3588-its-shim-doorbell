#!/bin/bash
# build-series.sh：逐步编译补丁系列，验证每步提交均独立可编译。
#   源树：$ITS_SHIM_TREE（必填，edk2-rk3588 工作树路径）的分支 $1（自基线起的提交），默认板型 rock-5t；
#   上游树：$ITS_SHIM_UP_TREE（必填，上游 edk2-rk3588 工作树路径），从上游基线建分支 $2，git am --keep-cr
#           同一组补丁（导出到 $3），默认板型 rock-5b（ROCK 5T 尚未合入上游）。
# 可选环境变量：
#   ITS_SHIM_BASE          同时覆盖本地与上游默认基线提交（默认 origin/rk3588-mem-atag）
#   ITS_SHIM_LOCAL_BASE    单独覆盖源树基线提交（优先于 ITS_SHIM_BASE）
#   ITS_SHIM_UP_BASE       单独覆盖上游树基线提交（优先于 ITS_SHIM_BASE）
#   ITS_SHIM_DEVICES       板型映射，格式 "local_board:LOCAL_DIR,upstream_board:UP_DIR"
#                          （默认 "rock-5t:ROCK5T,rock-5b:ROCK5B"）
#   ITS_SHIM_BUILD_CFG     构建配置目录名（默认 RELEASE_GCC）
#   ITS_SHIM_AUTHOR_NAME   覆盖提交者姓名（未设时读取 git config user.name）
#   ITS_SHIM_AUTHOR_EMAIL  覆盖提交者邮箱（未设时读取 git config user.email）
# 每步记录退出码、FV 的 sha256，以及构建日志中匹配 warning（不区分大小写）的全部行数；
# 日志写在各树旁边的 build-<分支>-<提交>.log。
# 用法（在 Linux/WSL 中运行，输出也在同一侧重定向）：
#   bash build-series.sh <local-branch> <upstream-branch> <patch-out-dir> > <log> 2>&1
# <patch-out-dir> 中的补丁以 --keep-subject 导出，仅用于 git am；发布补丁另以带 [PATCH n/5] 编号的 git format-patch 导出。
set -eu
if [ "$#" -ne 3 ]; then
  echo "usage: bash build-series.sh <local-branch> <upstream-branch> <patch-out-dir>" >&2
  exit 2
fi
SER=$1; UP=$2; PD=$3
L=${ITS_SHIM_TREE:?set ITS_SHIM_TREE to the source edk2-rk3588 tree}
U=${ITS_SHIM_UP_TREE:?set ITS_SHIM_UP_TREE to the upstream edk2-rk3588 tree}
DEFAULT_BASE=${ITS_SHIM_BASE:-origin/rk3588-mem-atag}
LB=${ITS_SHIM_LOCAL_BASE:-$DEFAULT_BASE}
UB=${ITS_SHIM_UP_BASE:-$DEFAULT_BASE}
DEVICES=${ITS_SHIM_DEVICES:-rock-5t:ROCK5T,rock-5b:ROCK5B}
IFS=',' read -r DEV_LOCAL DEV_UP <<< "$DEVICES"
LB_BOARD=${DEV_LOCAL%%:*}; LB_DIR=${DEV_LOCAL#*:}
UB_BOARD=${DEV_UP%%:*}; UB_DIR=${DEV_UP#*:}
if [ -z "$LB_BOARD" ] || [ -z "$LB_DIR" ] || [ "$LB_BOARD" = "$LB_DIR" ] || \
   [ -z "$UB_BOARD" ] || [ -z "$UB_DIR" ] || [ "$UB_BOARD" = "$UB_DIR" ]; then
  echo "ERROR: ITS_SHIM_DEVICES must be 'local_board:LOCAL_DIR,upstream_board:UP_DIR' (got '$DEVICES')" >&2
  exit 2
fi
BUILD_CFG=${ITS_SHIM_BUILD_CFG:-RELEASE_GCC}
# 提交者优先取环境变量，否则读取 git config；日期使用 UTC，补丁头部不包含本机时区
AN=${ITS_SHIM_AUTHOR_NAME:-$(git -C "$L" config user.name 2>/dev/null || git config user.name 2>/dev/null || true)}
AE=${ITS_SHIM_AUTHOR_EMAIL:-$(git -C "$L" config user.email 2>/dev/null || git config user.email 2>/dev/null || true)}
if [ -z "$AN" ] || [ -z "$AE" ]; then
  echo "ERROR: committer identity missing; set git config user.name/user.email or ITS_SHIM_AUTHOR_NAME/ITS_SHIM_AUTHOR_EMAIL" >&2
  exit 1
fi
export TZ=UTC
export GIT_COMMITTER_NAME=$AN
export GIT_COMMITTER_EMAIL=$AE
FV=workspace/Build/%s/$BUILD_CFG/FV/BL33_AP_UEFI.Fv

step() {  # 参数：树 开发板 开发板目录名 提交 日志前缀
  local t=$1 b=$2 d=$3 c=$4 p=$5 log r f fv_hash warn_cnt
  git -C "$t" checkout -q "$c" || { echo "checkout failed: $c" >&2; return 1; }
  log=$p-$(git -C "$t" rev-parse --short HEAD).log
  r=0
  ( cd "$t" && ./build.sh -d "$b" -r RELEASE --open-tfa false ) > "$log" 2>&1 || r=$?
  f=$t/$(printf "$FV" "$d")
  if [ "$r" -eq 0 ] && [ -f "$f" ]; then
    fv_hash=$(sha256sum "$f" | cut -c1-16)
  else
    fv_hash=none
  fi
  warn_cnt=$(grep -c -i 'warning' "$log" || true)
  printf '%s  %-60s exit %s  FV %s  warnings %s\n' "$(git -C "$t" log -1 --format=%h)" \
    "$(git -C "$t" log -1 --format=%s | cut -c1-60)" "$r" "$fv_hash" "$warn_cnt"
  [ "$r" -eq 0 ]
}

echo "== local baseline ($LB_BOARD), branch $SER"
test -z "$(git -C "$L" status --porcelain -- edk2-rockchip)" || { echo "ERROR: dirty edk2-rockchip in local tree" >&2; exit 1; }
LOCAL_COMMITS=$(git -C "$L" rev-list --reverse "$LB".."$SER")
test -n "$LOCAL_COMMITS" || { echo "ERROR: no commits in $LB..$SER" >&2; exit 1; }
for c in $LOCAL_COMMITS; do step "$L" "$LB_BOARD" "$LB_DIR" "$c" "$(dirname "$L")/build-$SER"; done
git -C "$L" checkout -q "$SER"

echo "== export patches to $PD"
test ! -e "$PD" || { echo "ERROR: output directory already exists: $PD" >&2; exit 1; }
git -C "$L" format-patch -q --no-signature --keep-subject -o "$PD" "$LB".."$SER"
ls "$PD"

echo "== upstream baseline ($UB_BOARD), branch $UP"
test -z "$(git -C "$U" status --porcelain -- edk2-rockchip)" || { echo "ERROR: dirty edk2-rockchip in upstream tree" >&2; exit 1; }
git -C "$U" checkout -q -b "$UP" "$UB"
git -C "$U" am -q --keep-cr "$PD"/*.patch || { echo "ERROR: git am failed" >&2; git -C "$U" am --abort; exit 1; }
B=$(git -C "$U" rev-parse "$UB")
UP_COMMITS=$(git -C "$U" rev-list --reverse "$B".."$UP")
for c in $UP_COMMITS; do step "$U" "$UB_BOARD" "$UB_DIR" "$c" "$(dirname "$U")/build-$UP"; done
git -C "$U" checkout -q "$UP"
echo "== compare final trees (changed files between $LB and $SER)"
for f in $(git -C "$L" diff --name-only "$LB" "$SER"); do
  cmp -s <(git -C "$L" show "$SER:$f") <(git -C "$U" show "$UP:$f") || echo "diff: $f"
done
echo "== done"
