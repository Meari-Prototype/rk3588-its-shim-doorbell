#!/bin/sh
# state-offsets.sh：按固件编译器看到的样子打印 ITS_SHIM_STATE 的布局，供
# test/armbian/shimstat.py 使用：用真实构建的头文件路径和编译选项（aarch64，-S）编译一张 OFFSET_OF/sizeof
# 取值表，再把数字读回来。在 Linux/WSL 中运行：sh state-offsets.sh [固件树]
set -e
T=${1:-${ITS_SHIM_TREE:-$HOME/edk2-rk3588}}
B=$T/workspace/Build/ROCK5T/RELEASE_GCC/AARCH64/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShimLib
S=$T/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib
O=$(mktemp -d)
trap 'cd /; rm -rf "$O"' EXIT
cd "$O"
NAMES="Mode ReservedAccesses Refused Log Rejected BankCount Bank GicdIdBits Prop GictErrors GictAccessible GictRecords DirectLpi FvProtected Its Gicr Cpu"
ITSF="Base Cbaser Written Cwriter Lock StallLogged ProbeState StuckLogged WaitCreadr WaitSince BaserPresent"
{
  echo '#include <PiPei.h>'
  echo '#include <Library/ItsShimLib.h>'
  echo '#include "ItsShimInternal.h"'
  echo 'const UINT64 Table[] = {'
  for n in $NAMES; do echo "  OFFSET_OF (ITS_SHIM_STATE, $n),"; done
  for n in $ITSF; do echo "  OFFSET_OF (ITS_SHIM_ITS, $n),"; done
  echo '  sizeof (ITS_SHIM_ITS), sizeof (ITS_SHIM_GICR), sizeof (ITS_SHIM_CPU), OFFSET_OF (ITS_SHIM_CPU, Entries),'
  echo '  OFFSET_OF (ITS_SHIM_CPU, OnPending), OFFSET_OF (ITS_SHIM_CPU, OnBigEndian), sizeof (ITS_SHIM_STATE)'
  echo '};'
} > t.c
FLAGS=$(sed -n 's/^CC_FLAGS = //p' "$B/GNUmakefile" | sed -e 's/\$(PLATFORM_FLAGS)//' -e 's/-flto//g' -e 's/-Werror//g' -e "s|-include AutoGen.h|-include $B/DEBUG/AutoGen.h|g")
INC=$(tr '\n' ' ' < "$B/OUTPUT/inc.lst")
aarch64-linux-gnu-gcc -S $FLAGS -I"$S" $INC t.c -o t.s
VALS=$(sed -n 's/^\s*\.xword\s\+//p' t.s | tr '\n' ' ')
set -- $VALS
for n in $NAMES; do echo "STATE.$n $1"; shift; done
for n in $ITSF; do echo "ITS.$n $1"; shift; done
echo "sizeof.ITS $1"; echo "sizeof.GICR $2"; echo "sizeof.CPU $3"; echo "CPU.Entries $4"; echo "CPU.OnPending $5"; echo "CPU.OnBigEndian $6"; echo "sizeof.STATE $7"
