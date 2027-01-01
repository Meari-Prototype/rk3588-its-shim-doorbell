#!/bin/bash
# check3.sh：离线检查当前构建中 EL2 可达代码是否使用 FP/SIMD（调用 check4.py），
# 以及向量表与副核入口的运行时物理地址是否 2 KB 对齐。
# 用法：ITS_SHIM_TREE=<edk2-rk3588 路径> bash check3.sh
# 可选环境变量：
#   ITS_SHIM_BOARD_DIR   Build 下的板型目录名（默认 ROCK5T）
#   ITS_SHIM_BUILD_CFG   Build 下的构建配置目录名（默认 RELEASE_GCC）
#   ITS_SHIM_BUILD_DIR   直接覆盖完整构建目录（优先于前两项）
#   ITS_SHIM_VECTORS     ItsShimVectors.S 路径
#   ITS_SHIM_TC_PREFIX   交叉工具链前缀（默认 aarch64-linux-gnu-）
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
T=${ITS_SHIM_TREE:?set ITS_SHIM_TREE to the edk2-rk3588 tree}
BOARD_DIR=${ITS_SHIM_BOARD_DIR:-ROCK5T}
BUILD_CFG=${ITS_SHIM_BUILD_CFG:-RELEASE_GCC}
B=${ITS_SHIM_BUILD_DIR:-$T/workspace/Build/$BOARD_DIR/$BUILD_CFG}
S=$B/AARCH64/ArmPlatformPkg/PeilessSec/PeilessSec/DEBUG/PeilessSec.debug
MAP=$B/FV/BL33_AP_UEFI.Fv.map
VECTORS=${ITS_SHIM_VECTORS:-$T/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib/AArch64/ItsShimVectors.S}
PRE=${ITS_SHIM_TC_PREFIX:-aarch64-linux-gnu-}

[ -f "$S" ] || { echo "ERROR: PeilessSec.debug not found: $S" >&2; exit 1; }
[ -f "$MAP" ] || { echo "ERROR: FV map not found: $MAP" >&2; exit 1; }
[ -f "$VECTORS" ] || { echo "ERROR: ItsShimVectors.S not found: $VECTORS" >&2; exit 1; }

python3 -I "$HERE/check4.py" "$S" "$VECTORS" "$PRE"
TB=$(grep -A1 "PeilessSec" "$MAP" | grep -o "textbaseaddress=0x[0-9a-f]*" | head -1 | cut -d= -f2 || true)
TX=0x$("${PRE}readelf" -SW "$S" | sed -n 's/.*\] \.text  *PROGBITS  *\([0-9a-f]*\).*/\1/p' | head -1)
if [ -z "$TB" ] || [ "$TX" = "0x" ]; then
  echo "ERROR: failed to parse text base (TB='${TB:-}', TX='${TX:-}')" >&2
  exit 1
fi
echo "TE .text base $TB, ELF .text $TX"
"${PRE}nm" "$S" | grep -E " (ItsShimVectors|ItsShimSecondaryEntry)$" | while IFS= read -r a t n; do
  pa=$(( 0x$a - TX + TB ))
  printf "%-22s PA 0x%x  2KB-aligned=%s\n" "$n" "$pa" "$([ $((pa & 0x7ff)) -eq 0 ] && echo yes || echo no)"
done
