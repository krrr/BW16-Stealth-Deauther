#!/usr/bin/env python3
"""临时串口抓包脚本：可选先拉 RTS 复位板子，再抓 COM 输出。

用法：python scripts/serial_capture.py COM6 25 out.log [--reset]
"""
import sys
import time

import serial

port = sys.argv[1] if len(sys.argv) > 1 else "COM6"
seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 60
out_path = sys.argv[3] if len(sys.argv) > 3 else "serial_capture.log"
do_reset = "--reset" in sys.argv

ser = serial.Serial(port, 115200, timeout=0.2)
if do_reset:
    ser.setRTS(True)
    time.sleep(0.15)
    ser.setRTS(False)
    time.sleep(0.05)

t0 = time.time()
buf = b""
with open(out_path, "wb") as f:
    while time.time() - t0 < seconds:
        chunk = ser.read(4096)
        if not chunk:
            continue
        buf += chunk
        f.write(chunk)
        f.flush()
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            print("%7.2f %s" % (time.time() - t0, line.decode("utf-8", "replace").rstrip("\r")))
ser.close()
print("[capture done] %s" % out_path)
