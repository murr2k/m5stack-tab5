"""Log one or more serial ports (P4 USB console, C6 console on J1) with timestamps.

usage: c6listen.py SECS PORT[,PORT...] [--baud N] [--reset-p4 COMx] [--raw]
--reset-p4 pulses RTS on the P4's USB-Serial-JTAG port 1 s after opening, so
the P4 reboots and ESP-Hosted resets the C6 (its boot log then appears).
Prints per-port byte counts at the end, and a hex preview when a port gets
bytes that are not printable text (wrong baud, or noise).
"""
import argparse
import sys
import time

import serial

ap = argparse.ArgumentParser()
ap.add_argument("secs", type=float)
ap.add_argument("ports")
ap.add_argument("--baud", type=int, default=115200)
ap.add_argument("--reset-p4")
ap.add_argument("--raw", action="store_true")
a = ap.parse_args()
sys.stdout.reconfigure(encoding="utf-8", errors="replace")

ss = {}
for p in a.ports.split(","):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = p, a.baud, 0
    s.dtr = False
    s.rts = False
    s.open()
    s.reset_input_buffer()
    ss[p] = s

t0 = time.time()
reset_done = not a.reset_p4
bufs = {p: b"" for p in ss}
raw = {p: bytearray() for p in ss}
while time.time() - t0 < a.secs:
    if not reset_done and time.time() - t0 > 1.0:
        # reuse the handle when the P4 port is also being logged
        r = ss.get(a.reset_p4)
        if r is None:
            r = serial.Serial()
            r.port, r.baudrate = a.reset_p4, 115200
            r.dtr = False
            r.rts = False
            r.open()
        # usbser.sys only sends SET_CONTROL_LINE_STATE when DTR is written too
        r.rts = True; r.dtr = r.dtr; time.sleep(0.2); r.rts = False; r.dtr = r.dtr
        if a.reset_p4 not in ss:
            r.close()
        print(f"{time.time() - t0:7.3f} [P4 reset via {a.reset_p4}]", flush=True)
        reset_done = True
    got = False
    for p, s in ss.items():
        try:
            chunk = s.read(4096)
        except serial.SerialException:
            # the P4's USB-Serial-JTAG port drops while the chip resets
            s.close()
            time.sleep(1.0)
            try:
                s.open()
            except serial.SerialException:
                pass
            continue
        if not chunk:
            continue
        got = True
        raw[p] += chunk
        bufs[p] += chunk
        *lines, bufs[p] = bufs[p].split(b"\n")
        for l in lines:
            print(f"{time.time() - t0:7.3f} {p} {l.decode(errors='replace').rstrip()}", flush=True)
    if not got:
        time.sleep(0.01)

for p, s in ss.items():
    s.close()
    if bufs[p]:
        print(f"   tail {p} {bufs[p].decode(errors='replace')!r}")
    data = bytes(raw[p])
    printable = sum(32 <= c < 127 or c in (9, 10, 13) for c in data)
    print(f"== {p}: {len(data)} bytes, {printable} printable")
    if data and (a.raw or printable < 0.8 * len(data)):
        print("   hex:", data[:96].hex(" "))
