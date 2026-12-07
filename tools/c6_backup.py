"""Back up (or check) the Tab5's ESP32-C6 flash over J1, with c6_isp on the P4.

Needs: c6_isp flashed and running on the P4 (USB console, e.g. COM3), a
3.3 V USB-UART on J1 (adapter RX to pin 2, TX to pin 3, GND to pin 6, e.g.
COM5), and esptool 4.x (the v5.5.3 venv's). Steps:

  c6_backup.py P4PORT C6PORT cmd status       ask c6_isp for C6 state
  c6_backup.py P4PORT C6PORT enter            reset the C6; with J1 pin 5
                                              jumpered to GND it enters ROM
                                              download mode (prints the banner)
  c6_backup.py P4PORT C6PORT read OUTDIR      flash-id, then read the whole
                                              flash twice and compare; writes
                                              c6-flash-<date>.bin + .sha256
  c6_backup.py P4PORT C6PORT exit             (jumper removed) reset the C6
                                              and show its normal boot banner

The image may hold the C6's saved Wi-Fi credentials (its NVS): keep it out
of every repository.
"""
import datetime
import hashlib
import os
import re
import subprocess
import sys
import time

import serial

ESPTOOL = r"C:\Espressif\tools\python\v5.5.3\venv\Scripts\esptool.exe"


def p4_cmd(port, cmd, wait=1.0):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 0.1
    s.dtr = False
    s.rts = False   # never reset the P4 from here
    s.open()
    s.reset_input_buffer()
    s.write((cmd + "\n").encode())
    t0, out = time.time(), b""
    while time.time() - t0 < wait:
        out += s.read(4096)
        if b"c6_isp: " + cmd.split()[0].encode() in out and out.endswith(b"\n"):
            break
    s.close()
    lines = [l for l in out.decode(errors="replace").splitlines() if "c6_isp:" in l]
    if not lines:
        sys.exit(f"no answer from c6_isp on {port}: is it flashed and running?")
    print("\n".join(lines))


def c6_listen(port, secs):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 0.1
    s.dtr = False
    s.rts = False
    s.open()
    s.reset_input_buffer()
    return s


def show(s, secs, keep=12):
    t0, out = time.time(), b""
    while time.time() - t0 < secs:
        out += s.read(4096)
    s.close()
    text = out.decode(errors="replace")
    # MACs and SSIDs stay local: mask them in what is printed
    text = re.sub(r"(?i)\b([0-9a-f]{2}:){5}[0-9a-f]{2}\b", "<mac>", text)
    text = re.sub(r"SSID:\S*", "SSID:<ssid>", text)
    lines = [l for l in text.splitlines() if l.strip()]
    print("\n".join(lines[:keep]))
    return text


def esptool(c6port, *args):
    cmd = [ESPTOOL, "--chip", "esp32c6", "-p", c6port, "-b", "921600",
           "--before", "no_reset", "--after", "no_reset", *args]
    print("+", " ".join(cmd[1:]), flush=True)
    r = subprocess.run(cmd, capture_output=True, text=True)
    out = r.stdout + r.stderr
    out = re.sub(r"(?i)\b([0-9a-f]{2}:){5}[0-9a-f]{2}\b", "<mac>", out)
    if r.returncode:
        sys.exit(out[-2000:])
    return out


def main():
    p4, c6, step = sys.argv[1], sys.argv[2], sys.argv[3]
    if step == "cmd":
        p4_cmd(p4, sys.argv[4])
    elif step in ("enter", "exit"):
        s = c6_listen(c6, 0)
        p4_cmd(p4, "reset")
        text = show(s, 3.0)
        if step == "enter" and "waiting for download" not in text:
            sys.exit("C6 did not report 'waiting for download': is J1 pin 5 on GND?")
        if step == "exit" and "waiting for download" in text:
            sys.exit("C6 is still in download mode: remove the J1 pin 5 jumper")
    elif step == "read":
        outdir = sys.argv[4]
        out = esptool(c6, "flash_id")
        m = re.search(r"Detected flash size: (\d+)MB", out)
        if not m:
            sys.exit(out[-2000:])
        size = int(m.group(1)) << 20
        print(f"flash size {size >> 20} MB")
        stamp = datetime.date.today().isoformat()
        paths = [os.path.join(outdir, f"c6-flash-{stamp}.bin"),
                 os.path.join(outdir, f"c6-flash-{stamp}.verify.bin")]
        digests = []
        for p in paths:
            esptool(c6, "read_flash", "0", hex(size), p)
            digests.append(hashlib.sha256(open(p, "rb").read()).hexdigest())
        if digests[0] != digests[1]:
            sys.exit("the two reads differ: do not trust either; check the wiring")
        os.remove(paths[1])
        with open(paths[0] + ".sha256", "w") as f:
            f.write(f"{digests[0]}  {os.path.basename(paths[0])}\n")
        print(f"ok: {paths[0]} ({size} bytes), both reads identical")
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
