#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# tools/gen_busybox_config.py — 按 apps/busybox.applets 白名单生成 busybox .config
#
# 用法：
#   python3 tools/gen_busybox_config.py <busybox 源码目录>
#
# 前置：源码目录里已经跑过 `make defconfig`（有 .config）。
#
# 原理：busybox 是 Kconfig 驱动的，每个 applet 对应一个 CONFIG_<SYM>。
# applet 名 → CONFIG 符号的映射从源码里的
#   //applet:IF_<SYM>(APPLET...(name, ...))
# 提取（APPLET / APPLET_NOEXEC / APPLET_NOFORK / APPLET_ODDNAME /
# APPLET_SCRIPTED，以及 IF_NOT_MODPROBE_SMALL(...) 这种嵌套）。
#
# 白名单外的 applet 一律写 `# CONFIG_<SYM> is not set`，**不修改任何上游
# 源文件** —— 以后升级 busybox 只需要换 tarball + 重跑本脚本。
#
# 另外强制：
#   CONFIG_STATIC=y / CONFIG_STATIC_LIBGCC=y  —— rootfs 里没有 libc
#   CONFIG_SH_IS_ASH=y                        —— "sh" applet 由 ash 提供

import glob
import os
import re
import sys

# 顶层 shell 别名：是否保留 sh/ash 由白名单决定
SHELL_ALIASES = ("sh", "ash")

APPLET_RE = re.compile(r"//applet:IF_([A-Z0-9_]+)\(.*?APPLET(?:_NOEXEC|_NOFORK|_ODDNAME|_SCRIPTED)?\(\s*([^,\s]+)\s*,")


def load_whitelist(path):
    keep = []
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        keep.append(line)
    return keep


def build_mapping(src):
    """applet 名 -> [(CONFIG 符号, 源码文件)]"""
    name2sym = {}
    for f in glob.glob(src + "/**/*.c", recursive=True):
        for line in open(f, errors="ignore"):
            m = APPLET_RE.search(line)
            if not m:
                continue
            sym = m.group(1)
            name = m.group(2).strip('"')
            name2sym.setdefault(name, set()).add(sym)
    return name2sym


def main(argv):
    if len(argv) != 2:
        sys.exit("usage: gen_busybox_config.py <busybox-src>")

    src = argv[1]
    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    manifest = os.path.join(repo, "apps", "busybox.applets")
    keep = load_whitelist(manifest)
    name2sym = build_mapping(src)
    sym2names = {}
    for name, syms in name2sym.items():
        for sym in syms:
            sym2names.setdefault(sym, set()).add(name)

    unknown = sorted(n for n in keep if n not in name2sym and n not in SHELL_ALIASES)
    if unknown:
        sys.exit("ERROR: %s 里的 applet 在 busybox 源码里找不到对应 CONFIG 符号: %s" % (manifest, ", ".join(unknown)))

    cfg_path = src + "/.config"
    lines = open(cfg_path, encoding="utf-8").read().splitlines()

    out = []
    disabled = 0
    kept = 0
    for line in lines:
        m = re.match(r"CONFIG_([A-Z0-9_]+)=y$", line)
        if m:
            sym = m.group(1)
            if sym in sym2names and not (sym2names[sym] & set(keep)):
                out.append("# CONFIG_%s is not set" % sym)
                disabled += 1
                continue
            if sym in sym2names:
                kept += 1
        out.append(line)

    # shell 别名与静态链接：无论 defconfig 怎么选，都强制成我们要的
    drop = re.compile(r"#? ?CONFIG_(SH_IS_ASH|STATIC|STATIC_LIBGCC)\b")
    out = [l for l in out if not drop.match(l)]
    # x86 专属的 SHA-NI 硬件加速：defconfig 默认开，但 aarch64/riscv64 上
    # 引用的 sha*_process_block64_shaNI 只有 x86 实现，会直接链接失败
    # （aarch64 实测 libbb/hash_md5_sha.c: undeclared sha1_process_block64_shaNI）。
    for opt in ("SHA1_HWACCEL", "SHA256_HWACCEL"):
        out = [l for l in out if not re.match(r"#? ?CONFIG_%s\b" % opt, l)]
        out.append("# CONFIG_%s is not set" % opt)

    # mount：本内核的 mount(2) 直接接受**镜像文件**（文件后端 loop 块设备，
    # 见 fs/ext4/port/loop.c），不需要 busybox 去 /dev/loop-control 建
    # loop 设备 —— 那些设备节点不存在，busybox 会报
    # "mount: can't setup loop device: Invalid argument"。
    # 关掉 FEATURE_MOUNT_LOOP 后 mount 把文件源原样传给 mount(2)。
    for opt in ("FEATURE_MOUNT_LOOP", "FEATURE_MOUNT_LOOP_CREATE"):
        out = [l for l in out if not re.match(r"#? ?CONFIG_%s\b" % opt, l)]
        out.append("# CONFIG_%s is not set" % opt)

    out += [
        "CONFIG_SH_IS_ASH=y",
        "CONFIG_STATIC=y",
        "CONFIG_STATIC_LIBGCC=y",
    ]

    open(cfg_path, "w", encoding="utf-8").write("\n".join(out) + "\n")
    print("[busybox-config] kept=%d applet-symbols, disabled=%d, whitelist=%d" % (kept, disabled, len(keep)))


if __name__ == "__main__":
    main(sys.argv)
