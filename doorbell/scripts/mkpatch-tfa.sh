#!/bin/bash
# mkpatch-tfa.sh：由 doorbell/src/arm-trusted-firmware（TF-A 补丁 0010 展开后的文件）生成
# doorbell/src/arm-trusted-firmware-patches/0010-*.patch；保留同目录的 0011-*.patch 不受影响。
# 做法：在目标固件树的 TF-A 子模块上建临时工作树（基于子模块当前 HEAD），依次应用固件树
# arm-trusted-firmware-patches 中的 0001～0009 并临时提交，复制 doorbell/src/arm-trusted-firmware 的文件，
# 以指定作者身份与 UTC 时间提交，用 git format-patch 导出，最后清理临时工作树与父临时目录。
# 提交说明取自同目录的 tfa-0010-msg.txt；为保持引用路径稳定，经 --stdout 写入固定文件名
# 0010-feat-rk3588-add-MSI-doorbells-forwarded-by-the-PMU-C.patch。
# 从 Windows 挂载路径复制的文件会带可执行位，提交前统一改为 644（TF-A 源码均为普通文件）。
# 支持原生 Linux/WSL 直接运行，也支持在 Windows Git Bash 中自动转发至 WSL 运行。
# 环境变量：
# - DOORBELL_TREE：目标 edk2-rk3588 路径（原生/WSL 默认为 $HOME/edk2-rk3588）。
# - DOORBELL_AUTHOR_NAME / DOORBELL_AUTHOR_EMAIL：覆盖作者与提交者信息；未设置时依次读取
#   目标仓库及全局 git config user.name/user.email，均缺失时报错退出。
# 生成后运行 sync-tree.sh 将补丁同步至固件树；build.sh 检测到补丁变化后会自动重置子模块并重新应用。
set -euo pipefail

DB=$(cd "$(dirname "$0")/.." && pwd)                    # doorbell 目录

WORKER='set -euo pipefail
  S=$1; T=$2; AN=$3; AE=$4
  M=$T/arm-trusted-firmware
  [ -d "$M" ] || { echo "ERROR: TF-A submodule not found at $M (set DOORBELL_TREE)" >&2; exit 1; }
  if [ -z "$AN" ]; then AN=$(git -C "$T" config user.name 2>/dev/null || git config user.name 2>/dev/null || true); fi
  if [ -z "$AE" ]; then AE=$(git -C "$T" config user.email 2>/dev/null || git config user.email 2>/dev/null || true); fi
  if [ -z "$AN" ] || [ -z "$AE" ]; then
    echo "ERROR: author identity missing; set git config user.name/user.email or DOORBELL_AUTHOR_NAME/DOORBELL_AUTHOR_EMAIL" >&2
    exit 1
  fi
  shopt -s nullglob
  BASE_PATCHES=("$T"/arm-trusted-firmware-patches/000[1-9]-*.patch)
  [ "${#BASE_PATCHES[@]}" -gt 0 ] || { echo "ERROR: no 0001-0009 base patches found in $T/arm-trusted-firmware-patches" >&2; exit 1; }
  PDIR="$S/src/arm-trusted-firmware-patches"
  PROTECTED_0011=("$PDIR"/0011-*.patch)
  TMPD=$(mktemp -d)
  W="$TMPD/tfa"
  trap '\''git -C "$M" worktree remove --force "$W" >/dev/null 2>&1 || true; rm -rf "$TMPD"'\'' EXIT
  git -C "$M" worktree add --detach "$W" HEAD >/dev/null 2>&1
  cd "$W"
  for p in "${BASE_PATCHES[@]}"; do patch -p1 -s < "$p"; done
  git add -A
  git -c user.name=tmp -c user.email=tmp@localhost commit -q -m "patches 0001-0009"
  cp -r "$S/src/arm-trusted-firmware/." .
  declare -a COPIED=()
  while IFS= read -r -d "" f; do
    chmod 644 "$f"
    COPIED+=("$f")
  done < <(cd "$S/src/arm-trusted-firmware" && find . -type f -print0)
  [ "${#COPIED[@]}" -gt 0 ] || { echo "ERROR: no files found under $S/src/arm-trusted-firmware" >&2; exit 1; }
  git add -- "${COPIED[@]}"
  TZ=UTC GIT_AUTHOR_NAME="$AN" GIT_AUTHOR_EMAIL="$AE" \
    GIT_COMMITTER_NAME="$AN" GIT_COMMITTER_EMAIL="$AE" \
    git commit -q -F "$S/scripts/tfa-0010-msg.txt"
  N=0010-feat-rk3588-add-MSI-doorbells-forwarded-by-the-PMU-C.patch
  rm -f "$PDIR"/0010-*.patch
  git format-patch -1 --start-number 10 --stdout HEAD > "$PDIR/$N"
  for p11 in "${PROTECTED_0011[@]}"; do
    [ -f "$p11" ] || { echo "ERROR: protected patch disappeared: $p11" >&2; exit 1; }
  done
  git diff --stat HEAD~1 HEAD | tail -1'

case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*)
    export MSYS_NO_PATHCONV=1                          # 禁止 Git Bash 改写 WSL 路径参数
    SRC=$(wsl -e wslpath -u "$(cygpath -m "$DB")")
    TREE=${DOORBELL_TREE:-$(wsl -e sh -c 'echo "$HOME"' | tr -d '\r')/edk2-rk3588}
    AUTHOR_NAME=${DOORBELL_AUTHOR_NAME:-}
    AUTHOR_EMAIL=${DOORBELL_AUTHOR_EMAIL:-}
    wsl -e bash -c "$WORKER" mkpatch-tfa "$SRC" "$TREE" "$AUTHOR_NAME" "$AUTHOR_EMAIL"
    ;;
  *)
    TREE=${DOORBELL_TREE:-$HOME/edk2-rk3588}
    AUTHOR_NAME=${DOORBELL_AUTHOR_NAME:-}
    AUTHOR_EMAIL=${DOORBELL_AUTHOR_EMAIL:-}
    bash -c "$WORKER" mkpatch-tfa "$DB" "$TREE" "$AUTHOR_NAME" "$AUTHOR_EMAIL"
    ;;
esac
ls "$DB"/src/arm-trusted-firmware-patches/
