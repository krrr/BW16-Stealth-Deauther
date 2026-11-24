#!/usr/bin/env python3
"""读回板子 flash 里 image2 的校验和，判断烧进去的到底是哪一份镜像。

用于确认 make_ota_bin.py 的补丁是否真的进了 UART 烧录的那份：
upload_amebad.py 是从 TOOLS_DIR 读文件的，而补丁只改 $BUILD_DIR 的副本。

用法：python scripts/check_flashed_image.py COM6
"""
import glob
import importlib.util
import os
import sys

import serial

PROJECT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UPLOADER = os.path.join(
    os.path.expanduser("~"), ".platformio", "platforms", "amebad",
    "builder", "upload_amebad.py")
_tools = glob.glob(os.path.join(PROJECT_DIR, "lib", "*", "Arduino_package",
                                "ameba_d_tools_windows"))
if not _tools:
    raise SystemExit("ameba_d_tools_windows not found under lib/*/Arduino_package")
TOOLS = _tools[0]
IMAGE2_ADDR = 0x08006000

spec = importlib.util.spec_from_file_location("up_amebad", UPLOADER)
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

port = sys.argv[1] if len(sys.argv) > 1 else "COM6"

candidates = {
    "BUILD_DIR (.pio)": os.path.join(PROJECT_DIR, ".pio", "build", "bw16",
                                    "km0_km4_image2.bin"),
    "TOOLS_DIR (SDK)": os.path.join(TOOLS, "km0_km4_image2.bin"),
}
for name, path in candidates.items():
    data = m.load_bin_file(path)
    print("%-18s len=%d checksum=0x%08X" % (name, len(data), m.file_checksum(data)))

flashloader = m.load_bin_file(os.path.join(TOOLS, "imgtool_flashloader_amebad.bin"))
ser = serial.Serial(port, 115200, timeout=2.0)
try:
    m.enter_download_mode(ser)
    m.flush_serial(ser)
    if not m.wait_sync(ser, 2):
        print("sync failed")
        sys.exit(1)
    m.set_max_speed(ser, 1500000)
    ok, _ = m.write_block(ser, m.FLASHLOADER_ADDR, flashloader)
    if not ok:
        print("flashloader upload failed")
        sys.exit(1)
    m.send_cmd(ser, bytes([0x04]))
    ser.baudrate = 115200
    if not m.wait_sync(ser, 2):
        print("sync after flashloader failed")
        sys.exit(1)
    if not m.send_cmd(ser, bytes([0x26, 0x01, 0x01, 0x00])):
        print("flash init failed")
        sys.exit(1)

    import struct
    size = len(m.load_bin_file(candidates["BUILD_DIR (.pio)"]))
    cmd = bytearray(8)
    cmd[0] = 0x27
    struct.pack_into("<I", cmd, 1, IMAGE2_ADDR & ~0x8000000)
    struct.pack_into("<I", cmd, 4, size)
    got = m.verify_cmd(ser, bytes(cmd[:7]))
    print("device flash checksum: 0x%08X" % (got if got is not None else 0xFFFFFFFF))
finally:
    try:
        m.reset_to_boot(ser)
    except Exception:
        pass
    ser.close()
