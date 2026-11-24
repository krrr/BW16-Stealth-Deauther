#!/usr/bin/env python3
"""擦掉 OTA2 槽位的镜像头，强制 bootloader 回到 OTA1（串口烧录的那份）。

背景：AmebaD bootloader 先检查 OTA2(0x08106000)，只要它的镜像头签名有效就直接启动
OTA2，而 UART 烧录只写 OTA1(0x08006000)。所以之前 OTA 过、OTA2 里留着有效镜像的板子，
串口烧录完仍然跑老固件。

用法：python scripts/invalidate_ota2.py COM6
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
OTA2_ADDR = 0x08106000
OTA2_HEADER_SIZE = 0x1000  # 镜像头在第一页，签名无效即视为槽位不可用

spec = importlib.util.spec_from_file_location("up_amebad", UPLOADER)
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

port = sys.argv[1] if len(sys.argv) > 1 else "COM6"

flashloader = m.load_bin_file(os.path.join(TOOLS, "imgtool_flashloader_amebad.bin"))

ser = serial.Serial(port, 115200, timeout=2.0)
try:
    print("enter download mode ...")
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

    print("erasing OTA2 header at 0x%08X ..." % OTA2_ADDR)
    if not m.erase_block(ser, OTA2_ADDR, OTA2_HEADER_SIZE):
        print("erase failed")
        sys.exit(1)
    print("done")
finally:
    try:
        m.reset_to_boot(ser)
    except Exception:
        pass
    ser.close()
