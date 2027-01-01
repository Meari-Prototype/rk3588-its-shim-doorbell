#!/bin/bash
# sync-tree.sh：将 doorbell/src 中针对 edk2-rk3588 的改动文件（edk2-rockchip、
# edk2-patches、arm-trusted-firmware-patches（含 0010 与可选挂起唤醒补丁 0011）、
# build.sh（含 --rk3588-suspend-wakeup 参数）、README.md）同步至目标固件树。
# 仅复制内容不同的文件，不执行提交。doorbell/src/arm-trusted-firmware 为补丁 0010 展开镜像，
# 经 mkpatch-tfa.sh 生成补丁后同步，不直接复制。
#
# 支持原生 Linux/WSL 直接运行，也支持在 Windows Git Bash 中自动转发至 WSL 运行。
# 可选环境变量：
# - DOORBELL_TREE：目标 edk2-rk3588 路径（默认为 $HOME/edk2-rk3588）。
# - DOORBELL_BRANCH：若指定，要求目标仓库当前位于该分支；未指定时不限制分支。
# - DOORBELL_BASE_COMMIT：若指定，额外对比该基线提交检查已提交文件的权限变化；
#   设置 GIT_NO_LAZY_FETCH=1，避免在部分克隆中触发远端拉取。
#
# 从 Windows 挂载路径复制新建的文件会带上可执行位。因此仅对新建文件设置权限（.sh 为 755，
# 其余为 644）；已有文件经 cp 原地覆盖，保留目标树原本的权限（上游部分源码文件为 755）。
# 同步后检查相对 HEAD（及可选的 DOORBELL_BASE_COMMIT）的权限变化（加 --no-renames），防止误改文件模式。
# 更新补丁后同时 touch 补丁目录，以兼容仅按目录修改时间判断的构建脚本。
set -euo pipefail

DB=$(cd "$(dirname "$0")/.." && pwd)                    # doorbell 目录

WORKER='set -euo pipefail
  S=$1; T=$2; BR=$3; BASE=$4
  export GIT_NO_LAZY_FETCH=1
  if [ ! -d "$T" ] || ! git -C "$T" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "ERROR: target git worktree not found at $T (set DOORBELL_TREE)" >&2
    exit 1
  fi
  if [ -n "$BR" ]; then
    CUR=$(git -C "$T" branch --show-current)
    if [ "$CUR" != "$BR" ]; then
      echo "ERROR: expected branch $BR in $T, found ${CUR:-detached HEAD}" >&2
      exit 1
    fi
  fi
  cd "$S"
  declare -a FILES=()
  while IFS= read -r -d "" f; do
    FILES+=("$f")
  done < <(find edk2-rockchip edk2-patches arm-trusted-firmware-patches build.sh README.md -type f -print0)
  for f in "${FILES[@]}"; do
    cmp -s "$f" "$T/$f" && continue
    if [ -e "$T/$f" ]; then
      cp "$f" "$T/$f"; echo "updated $f"
    else
      mkdir -p "$T/$(dirname "$f")"; cp "$f" "$T/$f"; echo "added $f"
      case "$f" in *.sh) chmod 755 "$T/$f" ;; *) chmod 644 "$T/$f" ;; esac
    fi
    case "$f" in
      arm-trusted-firmware-patches/*) touch "$T/arm-trusted-firmware-patches" ;;
      edk2-patches/*) touch "$T/edk2-patches" ;;
    esac
  done
  if git -C "$T" diff --no-renames --summary HEAD | grep "mode change"; then
    echo "ERROR: file modes in $T differ from HEAD; restore them before committing" >&2
    exit 1
  fi
  if [ -n "$BASE" ]; then
    SUMMARY=$(git -C "$T" diff --no-renames --summary "$BASE" -- "${FILES[@]}")
    if printf "%s\n" "$SUMMARY" | grep "mode change"; then
      echo "ERROR: file modes in $T differ from base commit $BASE for the files above; restore them" >&2
      exit 1
    fi
  fi
  git -C "$T" status --short'

BRANCH=${DOORBELL_BRANCH:-}
BASE_COMMIT=${DOORBELL_BASE_COMMIT:-}
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*)
    export MSYS_NO_PATHCONV=1                          # 禁止 Git Bash 改写 WSL 路径参数
    SRC=$(wsl -e wslpath -u "$(cygpath -m "$DB")")/src
    TREE=${DOORBELL_TREE:-$(wsl -e sh -c 'echo "$HOME"' | tr -d '\r')/edk2-rk3588}
    wsl -e bash -c "$WORKER" sync-tree "$SRC" "$TREE" "$BRANCH" "$BASE_COMMIT"
    ;;
  *)
    SRC="$DB/src"
    TREE=${DOORBELL_TREE:-$HOME/edk2-rk3588}
    bash -c "$WORKER" sync-tree "$SRC" "$TREE" "$BRANCH" "$BASE_COMMIT"
    ;;
esac
