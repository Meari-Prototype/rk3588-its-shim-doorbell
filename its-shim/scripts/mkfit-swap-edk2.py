#!/usr/bin/env python3
"""重建切块 FIT，仅替换其中的 UEFI 部分（edk2、edk2-1……）。

其余所有部分（TF-A、OP-TEE、设备树、nvdata 占位与配置）均逐字节取自基础 FIT，
因此更新开发板已有 FIT 时无需重编 TF-A。

用法：python3 -I mkfit-swap-edk2.py <base.itb> <BL33_AP_UEFI.Fv> <输出目录> <mkimage>
可选环境变量：
  MKFIT_PART_SIZE  切块大小（默认 0x100000）
  MKFIT_CONF_NODE  FIT 配置节点路径（默认 /configurations/conf）
需要 dtc 与 fdtget。写出 <输出目录>/split.its、split.itb 以及各部分。
"""
import hashlib
import os
import re
import subprocess
import sys

if len(sys.argv) != 5:
    sys.exit("usage: python3 -I mkfit-swap-edk2.py <base.itb> <BL33_AP_UEFI.Fv> <out-dir> <mkimage>")
base_itb, fv_path, out, mkimage = sys.argv[1:5]
PART = int(os.environ.get("MKFIT_PART_SIZE", "0x100000"), 0)
CONF_NODE = os.environ.get("MKFIT_CONF_NODE", "/configurations/conf")
if PART <= 0:
    sys.exit("ERROR: MKFIT_PART_SIZE must be > 0")


def require(cond, msg):
    if not cond:
        sys.exit("ERROR: " + msg)


os.makedirs(out, exist_ok=True)
with open(base_itb, "rb") as f:
    base = f.read()
dts = subprocess.run(["dtc", "-q", "-I", "dtb", "-O", "dts", base_itb],
                     check=True, capture_output=True, text=True).stdout


def fdtget(itb, node, prop, kind="u"):
    r = subprocess.run(["fdtget", "-t", kind, itb, node, prop], capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None


def is_edk2_part(name):
    return name == "edk2" or re.fullmatch(r"edk2-\d+", name) is not None


def edk2_index(name):
    return 0 if name == "edk2" else int(name[5:])


def image_data(itb, blob, name):
    """取一个映像的外部数据，并与 FIT 里存储的 sha256 核对。

    数据从 FIT 头之后、按某个对齐值向上取整的位置开始（主线 mkimage 为 4，
    Rockchip 的为 512）；取数据与存储的哈希相符的那一个。
    """
    node = "/images/" + name
    size_s = fdtget(itb, node, "data-size")
    off_s = fdtget(itb, node, "data-offset")
    want_s = fdtget(itb, node + "/hash", "value", "x")
    require(size_s is not None and off_s is not None and want_s is not None,
            "%s: missing data-size, data-offset, or hash/value in %s" % (name, itb))
    size = int(size_s)
    off = int(off_s)
    want = bytes.fromhex("".join(w.zfill(8) for w in want_s.split()))
    header = int.from_bytes(blob[4:8], "big")
    for align in (4, 0x200, 0x1000):
        start = ((header + align - 1) & ~(align - 1)) + off
        data = blob[start:start + size]
        if len(data) == size and hashlib.sha256(data).digest() == want:
            return data
    raise SystemExit("%s: no data matching its hash in %s" % (name, itb))


with open(fv_path, "rb") as f:
    fv = f.read()
uefi = {("edk2" if i == 0 else "edk2-%d" % i): fv[i * PART:(i + 1) * PART]
        for i in range((len(fv) + PART - 1) // PART)}

images = re.search(r"\n\timages \{\n(.*?)\n\t\};\n", dts, re.S)
require(images is not None, "could not locate /images block in decompiled DTS of %s" % base_itb)
nodes = re.findall(r"\t\t(\S+) \{\n(.*?)\n\t\t\};", images.group(1), re.S)
require(len(nodes) > 0, "no image nodes found under /images in %s" % base_itb)
new_nodes = []
for name, body in nodes:
    if "data-offset" in body:
        if is_edk2_part(name):
            require(name in uefi, "input FV is shorter than base FIT (missing %s)" % name)
            data = uefi.pop(name)
            want_sz_s = fdtget(base_itb, "/images/" + name, "data-size")
            require(want_sz_s is not None and len(data) == int(want_sz_s),
                    "part %s size mismatch: got %d, base FIT expects %s" % (name, len(data), want_sz_s))
        else:
            data = image_data(base_itb, base, name)
        with open(os.path.join(out, name + ".bin"), "wb") as f:
            f.write(data)
        body = re.sub(r"\t\t\tdata-(size|offset) = [^\n]*;\n?", "", body)
        body = '\t\t\tdata = /incbin/("./%s.bin");\n' % name + body
    new_nodes.append("\t\t%s {\n%s\n\t\t};" % (name, body))
require(not uefi, "FV has more parts than the base FIT: %s" % sorted(uefi))

its = dts[:images.start(1)] + "\n\n".join(new_nodes) + dts[images.end(1):]
its = re.sub(r"\n\s*value = \[[^\]]*\];", "", its)
its = re.sub(r"\n\t(totalsize|timestamp) = [^\n]*;", "", its)
with open(os.path.join(out, "split.its"), "w", encoding="utf-8") as f:
    f.write(its)

itb = os.path.join(out, "split.itb")
subprocess.run([mkimage, "-f", "split.its", "-E", "split.itb"], cwd=out, check=True,
               stdout=subprocess.DEVNULL)

# 核对：除 UEFI 部分以外的每个映像均与基础 FIT 逐字节相同，
# UEFI 部分与输入 FV 一致，配置与 nvdata 未变。
with open(itb, "rb") as f:
    new = f.read()
for name, _ in nodes:
    node = "/images/" + name
    if fdtget(base_itb, node, "data-offset") is None:
        for prop in ("data-position", "data-size", "load"):
            require(fdtget(base_itb, node, prop) == fdtget(itb, node, prop),
                    "placeholder property mismatch: %s/%s" % (name, prop))
        print("  %-7s unchanged placeholder" % name)
        continue
    got = image_data(itb, new, name)
    want = fv[edk2_index(name) * PART:][:PART] if is_edk2_part(name) else image_data(base_itb, base, name)
    require(got == want, "image data mismatch after rebuild: %s" % name)
    for prop, kind in (("load", "x"), ("type", "s"), ("os", "s"), ("arch", "s")):
        require(fdtget(base_itb, node, prop, kind) == fdtget(itb, node, prop, kind),
                "image property mismatch: %s/%s" % (name, prop))
    same = fdtget(base_itb, node + "/hash", "value", "x") == fdtget(itb, node + "/hash", "value", "x")
    print("  %-7s %s sha256 %s" % (name, "same as base" if same else "replaced    ",
                                   hashlib.sha256(got).hexdigest()[:16]))
for prop in ("firmware", "loadables", "fdt"):
    require(fdtget(base_itb, CONF_NODE, prop, "s") == fdtget(itb, CONF_NODE, prop, "s"),
            "configuration property mismatch: %s/%s" % (CONF_NODE, prop))
print("split.itb %s %d bytes" % (hashlib.sha256(new).hexdigest(), len(new)))
