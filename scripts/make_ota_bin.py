#!/usr/bin/env python3
import os
import sys
import struct

def calculate_checksum(data):
    """Calculate the byte-sum checksum of the binary data."""
    return sum(data) & 0xFFFFFFFF


# ---------------------------------------------------------------------------
# XIP 校准补丁：把 rtl8721d_hal_init 里两处校准调用改成 NOP
# ---------------------------------------------------------------------------
# issue: 每次 IPS 唤醒都会走 ips_leave -> rtw_hal_init -> rtl8721d_hal_init，
#        其中 phy_syn_calibrate_part2（内含 phy_poll_lck_8721d，51 次 x 1ms 轮询，
#        最多 51ms）和 phy_iq_calibrate（固定 10ms + 12 次 x 2ms 轮询，约 34ms/次）
#        占了 ips_leave 142ms 的绝大部分。睡眠几秒一次的场景下这是纯粹的重复劳动。
# fix:   这两条 bl 换成 nop，改由 src/rf_cal.cpp 在运行期按间隔重新校准。
#
# 实测效果（resumeSoftAP 分段计时）：
#   ips_leave      142ms -> 32ms   (-77%)
#   唤醒链路合计   256ms -> 189ms  (-67ms)
#   剩余 32ms 是 ROM 里的 RF/BB 寄存器表加载，无法 patch。
#
# 注意：
#   1. 必须在链接之后改，不能在 .o 里改 —— 这两条 bl 带 R_ARM_THM_CALL 重定位，
#      提前改成 nop 会被链接器重新写回跳转位移。
#   2. 不能硬编码机器码。bl 编码的是 PC 相对位移，镜像布局一变（增删源文件、
#      链接顺序变化）编码就跟着变。实测每次改代码，编码都会变
#      （f7ef f80b -> cdf7b1fa -> cdf7b3fa）。所以这里每次构建都从 axf 现场反汇编取。
#   3. 运行时不可能做到这件事：0x0E000000 是 XIP flash 映射窗口，
#      链接脚本里是 KM4_IMG2 (rx)，只读可执行，想改只能擦写 flash。
#   4. 也不能「把函数拷到 RAM 再改」—— rtl8721d_hal_init 里有几十条 PC 相对 bl，
#      搬家后偏移全部错位，它不是 PIC 代码。
#
# 开关：
#   RF_CAL_NOP=0                    完全关闭补丁（A/B 基线）
#   RF_CAL_PATCH_MODE=surgical      默认。只砍 part2 内部的 LCK 轮询 + IQK，
#                                   保留 part2 的 RF 配置与 X2K trim
#   RF_CAL_PATCH_MODE=full          整段砍掉 part2 + IQK（早期做法，会丢 X2K trim）
#   RF_CAL_PATCH_MODE=iqk           只砍 IQK，part2 完整保留（最保守）
# ---------------------------------------------------------------------------
CAL_NOP = bytes([0x00, 0xBF, 0x00, 0xBF])   # nop.n; nop.n

# (宿主函数, 目标函数)：把宿主函数里对目标的 bl 改成 nop
CAL_PATCH_MODES = {
    # 只砍 part2 内部的 LCK 轮询（最多 51ms），保留其后的 RF 配置和 X2K trim。
    # 依据：实测 dm 里的 IQK 矩阵和 cmn_info 跨 IPS 完整留存，
    #       丢的不是校准数据，而是「硬件寄存器在 PHY 重初始化后没被重新写入」。
    #       所以 part2 尾部的 odm_set_rf_reg / x2k / x2_check 必须保留。
    "surgical": [
        ("phy_syn_calibrate_part2_8721d", "phy_poll_lck_8721d"),
        ("rtl8721d_hal_init", "phy_iq_calibrate_8721d"),
    ],
    # 整段砍掉 part2。早期的做法，会把 X2K 频率 trim 一起丢掉，
    # 唤醒后表现为「有电流尖峰但对方收不到帧」。
    "full": [
        ("rtl8721d_hal_init", "phy_syn_calibrate_part2_8721d"),
        ("rtl8721d_hal_init", "phy_iq_calibrate_8721d"),
    ],
    # 只砍 IQK，part2 完全保留（最保守，用于确认 part2 是否必需）
    "iqk": [
        ("rtl8721d_hal_init", "phy_iq_calibrate_8721d"),
    ],
}

DEFAULT_PATCH_MODE = "iqk"


def _patch_entries():
    """RF_CAL_PATCH_MODE 选择补丁组合；无效值回退到默认。"""
    mode = os.environ.get("RF_CAL_PATCH_MODE", DEFAULT_PATCH_MODE).strip() or DEFAULT_PATCH_MODE
    if mode not in CAL_PATCH_MODES:
        print("calibration patch: RF_CAL_PATCH_MODE=%r 无效，回退为 %s" % (mode, DEFAULT_PATCH_MODE))
        mode = DEFAULT_PATCH_MODE
    print("calibration patch: mode=%s" % mode)
    return CAL_PATCH_MODES[mode]


def _resolve_tool(env, name):
    """定位 arm-none-eabi-<name>，依次尝试 SCons 变量、$CC 同目录、PATH。"""
    if env is not None:
        raw = env.subst("$" + name.upper())
        if raw and not raw.startswith("$") and os.path.isfile(raw):
            return raw
        cc = env.subst("$CC")
        if cc and not cc.startswith("$"):
            d = os.path.dirname(cc)
            for base in ("arm-none-eabi-" + name.lower(), name.lower()):
                for ext in (".exe", ""):
                    p = os.path.join(d, base + ext)
                    if os.path.isfile(p):
                        return p
    return "arm-none-eabi-" + name.lower()


def _disassemble_range(objdump, axf_path, start, stop):
    """把 objdump 输出解析成 [(VA, 机器码字节, 助记符)]。"""
    import re
    import subprocess

    text = subprocess.check_output(
        [objdump, "-d", "--start-address=0x%X" % start, "--stop-address=0x%X" % stop, axf_path],
        stderr=subprocess.STDOUT,
    ).decode(errors="ignore")

    pat = re.compile(r"^\s*([0-9a-fA-F]+):\s+([0-9a-fA-F]{4})(?:\s+([0-9a-fA-F]{4}))?\s+(\S.*)?$")
    items = []
    for line in text.splitlines():
        m = pat.match(line)
        if not m:
            continue
        va = int(m.group(1), 16)
        hw1 = int(m.group(2), 16)
        if m.group(3):
            hw2 = int(m.group(3), 16)
            raw = bytes([hw1 & 0xFF, hw1 >> 8, hw2 & 0xFF, hw2 >> 8])
        else:
            raw = bytes([hw1 & 0xFF, hw1 >> 8])
        items.append((va, raw, (m.group(4) or "").strip()))
    return items


def _find_bl_site(env, axf_path, host_func, target_func, window=0x400):
    """
    反汇编 host_func，定位第一条对 target_func 的 bl。
    返回 (VA, bl 的 4 字节机器码, 带前后文指令的匹配模式)。

    为什么需要前后文：bl 只编码 PC 相对位移，不同调用点距离相同时机器码完全一样。
    实测 phy_poll_lck_8721d 那条 bl 的编码在镜像里出现了两次，靠前后各 4 字节才唯一。
    """
    import re

    nm = _resolve_tool(env, "nm")
    objdump = _resolve_tool(env, "objdump")

    import subprocess
    syms = subprocess.check_output([nm, axf_path], stderr=subprocess.STDOUT).decode(errors="ignore")
    host = None
    for line in syms.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == host_func:
            host = int(parts[0], 16)
            break
    if host is None:
        raise RuntimeError("calibration patch: symbol %s not found in %s" % (host_func, axf_path))

    items = _disassemble_range(objdump, axf_path, host, host + window)

    for i, (va, raw, text) in enumerate(items):
        if not re.match(r"^bl\s", text):
            continue
        m = re.search(r"<([^>]+)>\s*$", text)
        if not m or m.group(1) != target_func:
            continue

        prev = b""
        j = i - 1
        while j >= 0 and len(prev) < 4:
            prev = items[j][1] + prev
            j -= 1
        prev = prev[-4:]

        nxt = b""
        j = i + 1
        while j < len(items) and len(nxt) < 4:
            nxt += items[j][1]
            j += 1
        nxt = nxt[:4]

        return va, raw, prev + raw + nxt

    raise RuntimeError(
        "calibration patch: 未在 %s 里找到对 %s 的 bl，SDK 可能已变更" % (host_func, target_func)
    )


def patch_calibration_calls(bin_path, axf_path, env=None):
    """按当前模式把指定 bl 改成 NOP。每处必须唯一命中，否则中止构建。"""
    entries = _patch_entries()

    with open(bin_path, "rb") as f:
        data = bytearray(f.read())

    for host_func, target_func in entries:
        _va, raw, pattern = _find_bl_site(env, axf_path, host_func, target_func)
        print("calibration patch: bl %s -> %s (%s)" % (host_func, target_func, raw.hex()))

        hits = []
        start = 0
        while True:
            i = data.find(pattern, start)
            if i < 0:
                break
            hits.append(i)
            start = i + 1

        if len(hits) != 1:
            raise RuntimeError(
                "calibration patch failed: %s -> %s 的上下文模式在镜像中出现 %d 次，期望 1 次。"
                % (host_func, target_func, len(hits))
            )

        # 命中位置是上下文起点，真正的 bl 在其后 (pattern 长度 - 4 - 4) 处
        off = hits[0] + (len(pattern) - len(raw) - 4)
        data[off:off + 4] = CAL_NOP
        print("calibration patch: NOP at file offset 0x%X" % off)

    with open(bin_path, "wb") as f:
        f.write(data)
    return True



def make_ota_bin(input_path, output_path):
    if not os.path.exists(input_path):
        print(f"Error: Input file '{input_path}' not found.")
        sys.exit(1)

    print(f"Reading input: {input_path}")
    with open(input_path, "rb") as f:
        payload = f.read()

    payload_len = len(payload)
    checksum = calculate_checksum(payload)
    
    print(f"Payload Size: {payload_len} bytes")
    print(f"Payload Checksum: 0x{checksum:08X}")

    # OTA Header Layout (32 bytes total):
    # 1. update_file_hdr (8 bytes):
    #    - FwVer (4 bytes): 0xFFFFFFFF
    #    - HdrNum (4 bytes): 1
    # 2. update_file_img_hdr (24 bytes) for target image:
    #    - ImgId (4 bytes): b'OTA\x00'
    #    - ImgHdrLen (4 bytes): 24
    #    - Checksum (4 bytes): checksum
    #    - ImgLen (4 bytes): payload_len
    #    - Offset (4 bytes): 32 (start of payload data)
    #    - FlashAddr (4 bytes): 0x08006000 (ignored, set to default)

    header = bytearray(32)

    # 1. update_file_hdr
    struct.pack_into("<I", header, 0, 0xFFFFFFFF)  # FwVer
    struct.pack_into("<I", header, 4, 1)           # HdrNum = 1

    # 2. update_file_img_hdr
    header[8:12] = b'OTA\x00'                      # ImgId
    struct.pack_into("<I", header, 12, 24)         # ImgHdrLen
    struct.pack_into("<I", header, 16, checksum)   # Checksum
    struct.pack_into("<I", header, 20, payload_len)# ImgLen
    struct.pack_into("<I", header, 24, 32)          # Offset
    struct.pack_into("<I", header, 28, 0x08006000) # FlashAddr

    print("Generating OTA file header (32 bytes)...")
    
    with open(output_path, "wb") as f:
        f.write(header)
        f.write(payload)

    print(f"Success! Generated: {output_path} ({len(header) + payload_len} bytes)")
    return True

# ---------------------------------------------------------------------------
# UART 烧录读的是 SDK tools 目录里的那份镜像，补丁必须同步过去
# ---------------------------------------------------------------------------
# 链路：postbuild 工具从 axf 生成 <Arduino_package>/ameba_d_tools_*/km0_km4_image2.bin，
#       再复制一份到 $BUILD_DIR；我们的补丁只改 $BUILD_DIR 的副本，
#       而 upload_amebad.py 加载镜像时读的是 tools 目录那份。
# 结果：UART 烧录一直是**没打补丁**的镜像（2026-11-24 用校验和确认过：
#       板内 0xF419B262 == tools 原版，.pio 补丁版是 0xB4797994）。
# 这里在补丁打完（或明确跳过）后把成品同步回 tools 目录，保证 UART 与 OTA 同源。
def sync_image_to_tools_dir(bin_path, project_dir="."):
    import glob
    import shutil

    pattern = os.path.join(project_dir, "lib", "*", "Arduino_package",
                           "ameba_d_tools_*", "km0_km4_image2.bin")
    dsts = glob.glob(pattern)
    if not dsts:
        print("calibration patch: tools dir not found - UART upload will flash an "
              "UNPATCHED image!")
        return

    for dst in dsts:
        try:
            shutil.copy2(bin_path, dst)
            print("calibration patch: synced to %s" % dst)
        except OSError as exc:
            print("calibration patch: sync to %s failed: %s" % (dst, exc))


# ---------------------------------------------------------------------------
# PlatformIO SCons post-action hook
# ---------------------------------------------------------------------------
try:
    Import("env")

    def _postaction_make_ota(target, source, env):
        build_dir = env.subst("$BUILD_DIR")
        input_file = os.path.join(build_dir, "km0_km4_image2.bin")
        output_file = os.path.join(build_dir, "ota_all.bin")

        # 先打补丁再算校验和，保证 OTA 与 UART 烧录用的是同一份镜像
        # A/B 对比：设环境变量 RF_CAL_NOP=0 关闭补丁
        if os.environ.get("RF_CAL_NOP", "1") != "0":
            axf_path = os.path.join(
                build_dir, "%s%s" % (env.subst("$PROGNAME"), env.subst("$PROGSUFFIX"))
            )
            patch_calibration_calls(input_file, axf_path, env)
        else:
            print("calibration patch: skipped (RF_CAL_NOP=0)")

        # 同步到 UART 烧录实际读取的 tools 目录（见上面的说明）
        sync_image_to_tools_dir(input_file, env.subst("$PROJECT_DIR"))

        make_ota_bin(input_file, output_file)

    progname = env.subst("$PROGNAME")
    progsuffix = env.subst("$PROGSUFFIX")
    target_axf = os.path.join(env.subst("$BUILD_DIR"), f"{progname}{progsuffix}")
    env.AddPostAction(target_axf, _postaction_make_ota)

except NameError:
    # Not running inside PlatformIO / SCons
    pass

if __name__ == "__main__":
    # Default paths matching PlatformIO structure
    default_input = os.path.join(".pio", "build", "bw16", "km0_km4_image2.bin")
    default_output = os.path.join(".pio", "build", "bw16", "ota_all.bin")

    input_file = sys.argv[1] if len(sys.argv) > 1 else default_input
    output_file = sys.argv[2] if len(sys.argv) > 2 else default_output

    if not make_ota_bin(input_file, output_file):
        sys.exit(1)

