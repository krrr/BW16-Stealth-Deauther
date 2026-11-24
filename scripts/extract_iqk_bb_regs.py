#!/usr/bin/env python3
"""
从 application.axf 里提取 IQK 调用链上所有 odm_set_bb_reg 的目标寄存器地址。

用途：为 src/rf_cal 的 BB 寄存器快照/恢复提供「必须覆盖的寄存器清单」。
原理：odm_set_bb_reg(dm, addr, mask, val) 走 r0..r3；反汇编里 addr 通常由
      movw/movs/ldr 字面量装进 r1。这里跟踪 r1/r2/r3 的最后一次赋值，
      遇到 bl odm_set_bb_reg 就把当时的 addr 记下来。

用法：
    python scripts/extract_iqk_bb_regs.py [axf_path]
"""
import os
import re
import subprocess
import sys

# IQK 调用链上的函数名 -> 扫描长度（地址每次构建都会变，运行时从 nm 取）
FUNCS = [
    ("phy_iq_calibrate_8721d",            0x300),
    ("_phy_iq_calibrate_8721d",           0x300),
    ("phy_path_a_iqk_8721d",              0x300),
    ("phy_path_a_rx_iqk_8721d",           0x400),
    ("phy_path_a_fill_iqk_matrix_8721d_part_0", 0x200),
    ("_phy_path_a_fill_iqk_matrix_8721d", 0x100),
    ("_phy_path_a_fill_iqk_matrix_8721d.part.0", 0x200),
    ("set_iqk_matrix_8721d",              0x100),
    ("phy_simularity_compare_8721d",      0x100),
]

LINE_RE = re.compile(
    r"^\s*([0-9a-fA-F]+):\s+([0-9a-fA-F]{4})(?:\s+([0-9a-fA-F]{4}))?\s+(\S.*)?$"
)
REG_IMM_RE = re.compile(r"^(movw|movs|mov|mov\.w)\s+(r[0-9]+),\s*#(\d+)")
ADD_IMM_RE = re.compile(r"^adds?\s+(r[0-9]+),\s*(r[0-9]+),\s*#(\d+)")


def tool_path(axf, name):
    """优先用 OBJDUMP/NM 环境变量；退化为 PATH 上的 arm-none-eabi-*。"""
    env = os.environ.get(name.upper())
    if env:
        return env
    return "arm-none-eabi-" + name.lower()


def resolve_symbols(nm, axf):
    out = subprocess.check_output([nm, axf], stderr=subprocess.STDOUT).decode(errors="ignore")
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3:
            try:
                syms[parts[2]] = int(parts[0], 16)
            except ValueError:
                pass
    return syms


def disassemble(objdump, axf, start, length):
    out = subprocess.check_output(
        [objdump, "-d", "--start-address=0x%X" % start, "--stop-address=0x%X" % (start + length), axf],
        stderr=subprocess.STDOUT,
    ).decode(errors="ignore")
    items = []
    for line in out.splitlines():
        m = LINE_RE.match(line)
        if not m:
            continue
        va = int(m.group(1), 16)
        items.append((va, (m.group(4) or "").strip()))
    return items


def main():
    axf = sys.argv[1] if len(sys.argv) > 1 else ".pio/build/bw16/application.axf"
    objdump = tool_path(axf, "objdump")
    nm = tool_path(axf, "nm")
    syms = resolve_symbols(nm, axf)

    found = {}   # addr -> set of (func, mask)

    for name, length in FUNCS:
        start = syms.get(name)
        if start is None:
            print("! 符号缺失: %s" % name)
            continue

        regs = {}       # reg -> value
        for va, text in disassemble(objdump, axf, start, length):
            if not text:
                continue

            m = REG_IMM_RE.match(text)
            if m:
                regs[m.group(2)] = int(m.group(3))
                continue

            m = ADD_IMM_RE.match(text)
            if m:
                base = regs.get(m.group(2))
                if base is not None:
                    regs[m.group(1)] = (base + int(m.group(3))) & 0xFFFFFFFF
                else:
                    regs.pop(m.group(1), None)
                continue

            if re.match(r"^(ldr|ldrb|ldrh)\s", text):
                m2 = re.match(r"^(ldr|ldrb|ldrh)\s+(r[0-9]+),", text)
                if m2:
                    regs.pop(m2.group(2), None)   # 字面量池的值无法静态解析，标记未知
                continue

            # 注意：必须同时匹配 bl 和 b.w（尾调用）。曾经只匹配 bl，
            # 结果漏掉了 _phy_path_a_fill_iqk_matrix_8721d.part.0 末尾的
            # `b.w odm_set_bb_reg`（目标 0x0CA0）和 set_iqk_matrix_8721d 里的
            # 两处 b.w（0x0C4C 的 bit24），清单少了两项还显示"无未知项"。
            if re.match(r"^(bl|blx|b\.w)\s", text) and "odm_set_bb_reg" in text:
                addr = regs.get("r1")
                if addr is None:
                    found.setdefault("<unknown>", set()).add((name, None))
                else:
                    found.setdefault(addr, set()).add((name, regs.get("r2")))
                continue

            # 其它写寄存器的指令会让跟踪失准，保守起见清掉被写的寄存器
            m3 = re.match(r"^(\w+)\s+(r[0-9]+),", text)
            if m3 and m3.group(1) in ("lsls", "lsrs", "orrs", "ands", "bics", "eors", "add", "sub", "muls"):
                regs.pop(m3.group(2), None)

    known = sorted(a for a in found if isinstance(a, int))
    print("=== IQK 链上 odm_set_bb_reg 目标寄存器（共 %d 个已知 + %d 组未知）==="
          % (len(known), 1 if "<unknown>" in found else 0))
    for a in known:
        callers = ", ".join(sorted({c for c, _ in found[a]}))
        masks = ",".join(sorted({"0x%X" % m for _, m in found[a] if m is not None})) or "-"
        print("  0x%04X  mask=%s  <- %s" % (a, masks, callers))

    if "<unknown>" in found:
        print("\n  未能静态解析 addr 的调用点：")
        for c, _ in sorted(found["<unknown>"]):
            print("    %s" % c)

    return 0


if __name__ == "__main__":
    sys.exit(main())
