"""UDP echo test against the Tab5's tailnet echo service (port 9000).

usage: udp_echo_test.py HOST [--port 9000] [--count 30] [--sizes 64,1252,1253,1400]

Sends COUNT datagrams of each size, one at a time, and checks each reply
byte for byte. Sizes above 1252 bytes are IP-fragmented on the tailnet
(MTU 1280), so they also test lwIP reassembly on the device. Prints RTT
median/max and loss per size. HOST is the device's tailnet name or address;
it is never printed.
"""
import argparse
import os
import socket
import statistics
import sys
import time

ap = argparse.ArgumentParser()
ap.add_argument("host")
ap.add_argument("--port", type=int, default=9000)
ap.add_argument("--count", type=int, default=30)
ap.add_argument("--sizes", default="64,1252,1253,1400")
ap.add_argument("--timeout", type=float, default=2.0)
a = ap.parse_args()

addr = (socket.gethostbyname(a.host), a.port)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(a.timeout)
failed = False
for size in [int(x) for x in a.sizes.split(",")]:
    rtts, bad = [], 0
    for i in range(a.count):
        payload = i.to_bytes(4, "big") + os.urandom(size - 4)
        t0 = time.perf_counter()
        s.sendto(payload, addr)
        try:
            while True:
                data, _ = s.recvfrom(65535)
                if data[:4] == payload[:4]:
                    break   # drop late replies to earlier datagrams
        except socket.timeout:
            continue
        if data != payload:
            bad += 1
            continue
        rtts.append((time.perf_counter() - t0) * 1000)
    lost = a.count - len(rtts) - bad
    med = f"{statistics.median(rtts):.0f}" if rtts else "-"
    mx = f"{max(rtts):.0f}" if rtts else "-"
    print(f"size {size:5d}: {len(rtts)}/{a.count} ok, {lost} lost, {bad} corrupt, "
          f"RTT median {med} ms, max {mx} ms")
    failed |= len(rtts) != a.count
sys.exit(1 if failed else 0)
