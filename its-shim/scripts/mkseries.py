#!/usr/bin/env python3
"""mkseries.py：把 its-shim 的最终树拆成便于审阅的补丁系列。

在固件树里从 BASE 建分支 BRANCH，提交五步。每步的文件逐字节取自 FINAL（换行保持原样）；
只有两步共用、需要中间版本的文件，由 FINAL 的文件移除后一步新增的行得到，每处移除须恰好匹配一次。
最后整棵树须与 FINAL 相同。提交说明：../series/<n>-*-en.txt（英文，用于提交；不带后缀的中文版为基准）。
作者与提交者优先取环境变量，否则读取 git config user.name/user.email；日期使用 UTC（补丁头部不含本机时区）；
Signed-off-by 由维护者在提交前自行添加。

用法：
  ITS_SHIM_BASE=<base> ITS_SHIM_FINAL=<final> [ITS_SHIM_BRANCH=<branch>] python3 -I mkseries.py
环境变量：
  ITS_SHIM_TREE          固件树路径（默认 ~/edk2-rk3588）
  ITS_SHIM_BASE          拆分所依据的基线提交或分支（必填）
  ITS_SHIM_FINAL         包含完整垫片改动的最终提交或分支（必填）
  ITS_SHIM_BRANCH        待创建的系列分支名，默认 its-shim-series（须不存在）
  ITS_SHIM_AUTHOR_NAME   覆盖作者与提交者姓名（未设时读取 git config user.name）
  ITS_SHIM_AUTHOR_EMAIL  覆盖作者与提交者邮箱（未设时读取 git config user.email）
"""
import os
import subprocess
import sys

REPO = os.environ.get("ITS_SHIM_TREE", os.path.expanduser("~/edk2-rk3588"))
# BASE：拆分所依据的基线提交；FINAL：完整垫片改动所在的最终提交；BRANCH：待创建的系列分支（须不存在）
BASE = os.environ.get("ITS_SHIM_BASE", "")
FINAL = os.environ.get("ITS_SHIM_FINAL", "")
BRANCH = os.environ.get("ITS_SHIM_BRANCH", "its-shim-series")
P = "edk2-rockchip/Silicon/Rockchip/RK3588/"
MSGS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "series")


def require(cond, msg):
    if not cond:
        sys.exit("ERROR: " + msg)


def git_config(key):
    for cmd in (["git", "-C", REPO, "config", key], ["git", "config", key]):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip()
    return ""


def get_env():
    name = os.environ.get("ITS_SHIM_AUTHOR_NAME", "").strip() or git_config("user.name")
    email = os.environ.get("ITS_SHIM_AUTHOR_EMAIL", "").strip() or git_config("user.email")
    if not name or not email:
        sys.exit("ERROR: author identity missing; set git config user.name/user.email or "
                 "ITS_SHIM_AUTHOR_NAME/ITS_SHIM_AUTHOR_EMAIL")
    return dict(os.environ, TZ="UTC", GIT_AUTHOR_NAME=name, GIT_AUTHOR_EMAIL=email,
                GIT_COMMITTER_NAME=name, GIT_COMMITTER_EMAIL=email)


def git(*args, inp=None, env=None):
    r = subprocess.run(["git", "-C", REPO] + list(args), input=inp, capture_output=True, env=env)
    if r.returncode != 0:
        sys.exit("git %s failed: %s" % (" ".join(args), r.stderr.decode(errors="replace")))
    return r.stdout


def show(path):
    return git("show", "%s:%s" % (FINAL, P + path))


def lines(b):
    return b.splitlines(keepends=True)


def text(line):
    return line.rstrip(b"\r\n").decode()


def index(ls, t, start=0):
    hits = [i for i in range(start, len(ls)) if text(ls[i]) == t]
    if len(hits) != 1:
        sys.exit("%r: matched %d times" % (t, len(hits)))
    return hits[0]


def drop_lines(b, texts):
    ls = lines(b)
    for t in texts:
        del ls[index(ls, t)]
    return b"".join(ls)


def drop_containing(b, parts):
    ls = lines(b)
    for part in parts:
        hits = [i for i, l in enumerate(ls) if part in text(l)]
        if len(hits) != 1:
            sys.exit("%r: matched %d times" % (part, len(hits)))
        del ls[hits[0]]
    return b"".join(ls)


def acpi_c_without_its():
    """含第 1 步 CFG1 改动、但不含第 3 步 ITS 描述的 AcpiPlatformDxe.c。"""
    ls = lines(show("Drivers/AcpiPlatformDxe/AcpiPlatformDxe.c"))
    for t in ["#include <IndustryStandard/IoRemappingTable.h>", "#include <Protocol/AcpiTable.h>",
              "#include <Library/ArmLib.h>", "#include <Library/HobLib.h>",
              "#include <Library/ItsShimLib.h>", "STATIC BOOLEAN  mItsShimActive = FALSE;"]:
        del ls[index(ls, t)]
    # ITS 那一段：从它的 "//" 横幅到 GetInitializedPcieSegments() 的注释之前
    s = index(ls, "// GIC ITS behind the EL2 shim (see ItsShimLib.h).") - 1
    e = index(ls, "  Find the PCIe segments that have a root bridge.") - 1
    require(s >= 1 and text(ls[s]) == "//" and text(ls[e]) == "/**" and text(ls[s - 1]) == "",
            "AcpiPlatformDxe.c ITS banner layout did not match expected lines")
    del ls[s:e]
    i = index(ls, "  mItsShimActive = IsItsShimActive () && AcpiDescribeItsShim ();")
    require(i + 1 < len(ls) and text(ls[i + 1]) == "",
            "AcpiPlatformDxe.c mItsShimActive call layout mismatch")
    del ls[i:i + 2]
    i = index(ls, "  if (mItsShimActive && (PcieEcamMode == ACPI_PCIE_ECAM_COMPAT_MODE_NXPMX6)) {")
    require(i + 7 < len(ls) and
            text(ls[i + 5]) == "    PcieEcamMode = ACPI_PCIE_ECAM_COMPAT_MODE_SINGLE_DEV;" and
            text(ls[i + 6]) == "  }" and text(ls[i + 7]) == "",
            "AcpiPlatformDxe.c PcieEcamMode block layout mismatch")
    del ls[i:i + 8]
    i = index(ls, "      if (mItsShimActive) {")
    require(i + 3 < len(ls) and "AcpiIortMapToDevice1" in text(ls[i + 1]) and
            text(ls[i + 2]) == "      }" and text(ls[i + 3]) == "",
            "AcpiPlatformDxe.c AcpiIortMapToDevice1 block layout mismatch")
    del ls[i:i + 4]
    b = b"".join(ls)
    for word in (b"ItsShim", b"Iort", b"IORT", b"ITS_SHIM", b"mItsShimActive"):
        require(word not in b, "unexpected leftover symbol in step 1 AcpiPlatformDxe.c: %s" % word.decode())
    return b


def final_files(prefix):
    out = git("ls-tree", "-r", "--name-only", FINAL, P + prefix).decode().split()
    return {f[len(P):]: show(f[len(P):]) for f in out}


def steps():
    acpi_inf_no_its = drop_lines(show("Drivers/AcpiPlatformDxe/AcpiPlatformDxe.inf"),
                                 ["  ArmLib", "  HobLib", "  gRK3588ItsShimHobGuid", "  gEfiAcpiTableProtocolGuid"])
    dec_lib = drop_containing(show("RK3588.dec"), ["PcdItsShimModeDefault|0|UINT8", "PcdItsShimMode|0|UINT8"])
    dsc_lib = drop_containing(show("RK3588Base.dsc.inc"),
                              ["PcdItsShimModeDefault|FALSE", 'PcdItsShimMode|L"ItsShimMode"'])
    lib = final_files("Library/ItsShimLib/")
    lib.update({p: show(p) for p in ["Include/Library/ItsShimLib.h", "Include/VarStoreData.h"]})
    lib.update({"RK3588.dec": dec_lib, "RK3588Base.dsc.inc": dsc_lib})
    return [
        ("1-cfg1-en.txt", {
            "Include/Library/Rk3588Pcie.h": show("Include/Library/Rk3588Pcie.h"),
            "Library/Rk3588PciHostBridgeLib/PciHostBridgeInit.c":
                show("Library/Rk3588PciHostBridgeLib/PciHostBridgeInit.c"),
            "Drivers/AcpiPlatformDxe/AcpiPlatformDxe.c": acpi_c_without_its(),
            "Drivers/AcpiPlatformDxe/AcpiPlatformDxe.inf": acpi_inf_no_its}),
        ("2-lib-en.txt", lib),
        ("3-acpi-en.txt", {p: show(p) for p in ["Drivers/AcpiPlatformDxe/AcpiPlatformDxe.c",
                                             "Drivers/AcpiPlatformDxe/AcpiPlatformDxe.inf"]}),
        ("4-dxe-en.txt", {p: show(p) for p in ["Drivers/RK3588Dxe/ConfigTable.c", "Drivers/RK3588Dxe/RK3588Dxe.inf",
                                            "Drivers/RK3588Dxe/RK3588DxeHii.uni",
                                            "Drivers/RK3588Dxe/RK3588DxeHii.vfr",
                                            "RK3588.dec", "RK3588Base.dsc.inc"]}),
        ("5-platform-en.txt", {p: show(p) for p in ["Library/PlatformLib/PlatformLib.inf",
                                                 "Library/PlatformLib/Rk3588.c",
                                                 "Library/PlatformLib/Rk3588Mem.c"]}),
    ]


def main():
    if not BASE or not FINAL:
        sys.exit("usage: ITS_SHIM_BASE=<base> ITS_SHIM_FINAL=<final> [ITS_SHIM_BRANCH=<branch>] python3 -I mkseries.py")
    env = get_env()
    if git("status", "--porcelain", "--", "edk2-rockchip").strip():
        sys.exit("ERROR: uncommitted changes under edk2-rockchip")
    if git("branch", "--list", BRANCH).strip():
        sys.exit("ERROR: branch %s already exists" % BRANCH)
    plan = steps()
    git("checkout", "-q", "-b", BRANCH, BASE)
    for msg, files in plan:
        for path, data in files.items():
            full = os.path.join(REPO, P + path)
            os.makedirs(os.path.dirname(full), exist_ok=True)
            with open(full, "wb") as f:
                f.write(data)
        git("add", "--", *[P + p for p in files])
        git("commit", "-q", "-F", os.path.join(MSGS, msg), env=env)
        print(git("log", "-1", "--format=%h %s").decode().strip())
        print("  " + git("diff", "--shortstat", "HEAD~1", "HEAD").decode().strip())
    rest = git("diff", "--stat", FINAL, "HEAD", "--", "edk2-rockchip").decode().strip()
    print("tree matches %s: %s" % (FINAL, "yes" if not rest else "no\n" + rest))
    if rest:
        sys.exit(1)


if __name__ == "__main__":
    main()
