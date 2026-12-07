"""Drive tests/ppa_stress on the Tab5 over its USB console and collect results.

usage: ppa_stress_run.py PORT LOGFILE [--first K] [--only [--repeat R]]

Resets the P4 (RTS pulse on the USB-Serial-JTAG port), sends "run K", and
records every "PPA ..." line. After a STALL (the app halts) or 60 s of
silence (a hang), it resets again and continues with the next case. Prints a
summary at the end; the full log, including register dumps, goes to LOGFILE.
With --only it runs case K alone, R times (--repeat), resetting before each
run, to measure how often one geometry stalls.
"""
import argparse
import re
import time

import serial

ap = argparse.ArgumentParser()
ap.add_argument("port")
ap.add_argument("log")
ap.add_argument("--first", type=int, default=0)
ap.add_argument("--only", action="store_true")
ap.add_argument("--repeat", type=int, default=1)
a = ap.parse_args()

log = open(a.log, "a", encoding="utf-8")


def open_port():
    for _ in range(40):
        try:
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = a.port, 115200, 0.2
            s.dtr = False
            s.rts = False
            s.open()
            return s
        except serial.SerialException:
            time.sleep(0.5)
    raise SystemExit(f"cannot open {a.port}")


def reset(s):
    # usbser.sys only sends SET_CONTROL_LINE_STATE when DTR is written too
    s.rts = True
    s.dtr = s.dtr
    time.sleep(0.2)
    s.rts = False
    s.dtr = s.dtr


def lines(s, idle_s):
    """Yield decoded lines; None after idle_s seconds without one."""
    buf, last = b"", time.time()
    while True:
        try:
            chunk = s.read(4096)
        except serial.SerialException:
            s.close()
            time.sleep(1.5)
            s.open()
            continue
        if chunk:
            buf += chunk
            last = time.time()
            *done, buf = buf.split(b"\n")
            for l in done:
                yield l.decode(errors="replace").rstrip()
        elif time.time() - last > idle_s:
            yield None
            last = time.time()


s = open_port()
first, results, stalls, hangs = a.first, {}, [], []
mode = "?"
if a.only:
    ok = 0
    for r in range(a.repeat):
        reset(s)
        log.write(f"--- reset, only {a.first} (run {r + 1}/{a.repeat})\n")
        sent = False
        for l in lines(s, 60):
            if l is None:
                print(f"run {r + 1}: HANG", flush=True)
                hangs.append(a.first)
                break
            log.write(l + "\n")
            log.flush()
            if l.startswith("PPA READY") and not sent:
                mode = re.search(r"mode=(\w+)", l).group(1)
                s.write(f"run {a.first}\n".encode())
                sent = True
            elif l.startswith(f"PPA CASE {a.first} "):
                ok += 1
                print(f"run {r + 1}: {l}", flush=True)
                break
            elif l.startswith(f"PPA STALL {a.first} ") or l.startswith(f"PPA ERROR {a.first} "):
                stalls.append(l)
                print(f"run {r + 1}: {l}", flush=True)
                break
    s.close()
    print(f"=== mode={mode} case {a.first}: {ok} ok, {len(stalls)} stalls, {len(hangs)} hangs in {a.repeat} runs")
    log.write(f"=== mode={mode} case {a.first}: {ok} ok, {len(stalls)} stalls, {len(hangs)} hangs in {a.repeat} runs\n")
    raise SystemExit(0)
while True:
    reset(s)
    log.write(f"--- reset, run {first}\n")
    sent = False
    nxt = None
    for l in lines(s, 60):
        if l is None:
            if not sent:
                raise SystemExit("no 'PPA READY' within 60 s: is ppa_stress flashed?")
            last_done = max([k for k in results if k >= first], default=first - 1)
            hangs.append(last_done + 1)
            print(f"HANG during case {last_done + 1}: resetting", flush=True)
            nxt = last_done + 2
            break
        log.write(l + "\n")
        log.flush()
        if l.startswith("PPA READY") and not sent:
            mode = re.search(r"mode=(\w+)", l).group(1)
            s.write(f"run {first}\n".encode())
            sent = True
        elif l.startswith("PPA CASE"):
            k = int(l.split()[2])
            results[k] = l
            print(l, flush=True)
        elif l.startswith("PPA STALL") or l.startswith("PPA ERROR"):
            print(l, flush=True)
            stalls.append(l)
        elif l.startswith("PPA HALT"):
            nxt = int(l.split()[2]) + 1
            break
        elif l.startswith("PPA DONE"):
            nxt = -1
            break
    if nxt is None or nxt < 0:
        break
    first = nxt

s.close()
print(f"=== mode={mode}: {len(results)} cases completed, {len(stalls)} stalls, {len(hangs)} hangs")
for l in stalls:
    print("   " + l)
for k in hangs:
    print(f"   HANG case {k}")
log.write(f"=== mode={mode}: {len(results)} ok, {len(stalls)} stalls, {len(hangs)} hangs\n")
