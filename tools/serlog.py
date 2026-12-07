import sys, time, serial
port, secs = sys.argv[1], float(sys.argv[2])
reset = len(sys.argv) > 3 and sys.argv[3] == 'reset'
s = serial.Serial()
s.port, s.baudrate, s.timeout = port, 115200, 0.2
s.dtr = False; s.rts = False
s.open()
if reset:
    # usbser.sys only sends SET_CONTROL_LINE_STATE when DTR is written too
    s.rts = True; s.dtr = s.dtr; time.sleep(0.2); s.rts = False; s.dtr = s.dtr
t0 = time.time(); buf = b''
while time.time() - t0 < secs:
    try:
        chunk = s.read(4096)
    except serial.SerialException as e:
        print(f"{time.time()-t0:6.2f} [serial: {e}; reopening]", flush=True); s.close(); time.sleep(1.5)
        try: s.open()
        except Exception: pass
        continue
    if chunk:
        buf += chunk
        *lines, buf = buf.split(b'\n')
        for l in lines:
            print(f"{time.time()-t0:6.2f} {l.decode(errors='replace').rstrip()}", flush=True)
s.close()
