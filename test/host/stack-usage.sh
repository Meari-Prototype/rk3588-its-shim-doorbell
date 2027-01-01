#!/bin/sh
# stack-usage.sh：由 GCC 的 -fstack-usage 和 -fcallgraph-info 求 ITS 垫片 EL2 栈的最坏用量：
# 用真实构建的编译选项（取自它的 GNUmakefile，去掉 LTO 以保留每个函数的数据）编译 ItsShimTrap.c、ItsShimInstall.c
# 和 ItsShimDecode.c，从各 EL2 入口走调用图。在 Linux/WSL 中运行：sh stack-usage.sh [固件树]。
set -e
T=${1:-${ITS_SHIM_TREE:-$HOME/edk2-rk3588}}
B=$T/workspace/Build/ROCK5T/RELEASE_GCC/AARCH64/Silicon/Rockchip/RK3588/Library/ItsShimLib/ItsShimLib
S=$T/edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
FLAGS=$(sed -n 's/^CC_FLAGS = //p' "$B/GNUmakefile" | sed -e 's/\$(PLATFORM_FLAGS)//' -e 's/-flto//g' -e 's/-Werror//g' -e "s|-include AutoGen.h|-include $B/DEBUG/AutoGen.h|g")
INC=$(tr '\n' ' ' < "$B/OUTPUT/inc.lst")
cd "$O"
for f in ItsShimTrap ItsShimInstall ItsShimDecode; do
  aarch64-linux-gnu-gcc -c $FLAGS -fstack-usage -fcallgraph-info=su $INC "$S/$f.c" -o "$f.o"
done
python3 - "$O" <<'PY'
import glob, os, re, sys
d = sys.argv[1]
size, calls = {}, {}
for ci in glob.glob(os.path.join(d, '*.ci')):
    with open(ci, encoding='utf-8') as fh:
        txt = fh.read()
    for m in re.finditer(r'node: \{ title: "([^"]+)" label: "([^"]*)"', txt):
        title, label = m.group(1), m.group(2)
        sm = re.search(r'\\n(\d+) bytes \((static|dynamic[^)]*)\)', label)
        name = title.split(':')[-1]
        # 在别的文件里定义的函数显示为没有大小的节点：保留定义它的那个文件的数据。
        size[name] = max(size.get(name, 0), int(sm.group(1)) if sm else 0)
        if sm and sm.group(2) != 'static':
            print('NOTE: dynamic stack use in', name)
    for m in re.finditer(r'edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"', txt):
        calls.setdefault(m.group(1).split(':')[-1], set()).add(m.group(2).split(':')[-1])
def worst(f, seen=()):
    if f in seen:
        return (10**9, [f, '(recursion)'])
    best = (0, [])
    for c in calls.get(f, ()):
        w = worst(c, seen + (f,))
        if w[0] > best[0]:
            best = w
    return (size.get(f, 0) + best[0], [f] + best[1])
FRAME = 288   # 向量在进入 C 处理程序之前压栈的 ITS_SHIM_FRAME_SIZE
for entry in ('ItsShimHandleLower', 'ItsShimSecondaryMain', 'ItsShimPanic'):
    w, path = worst(entry)
    print(f'{entry}: {w} bytes in C, {w + FRAME} with the exception frame; deepest path: ' + ' -> '.join(path))
PY
