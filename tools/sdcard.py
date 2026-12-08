"""Files on the Tab5's SD card over the USB cable, while the firmware runs.

usage: python tools/sdcard.py COM3 ls [dir]
       python tools/sdcard.py COM3 put <file>... [--to <dir>]
       python tools/sdcard.py COM3 rm <path>...

put copies each file to <dir>/<its name> on the card. Without --to, .bin
files go to firmware/ (where the firmware picker looks) and anything else to
the card's root. The Tab5 checks each file's CRC-32 before it replaces one of
the same name. Paths are relative to the card's root: letters, digits and
._- only. Close any serial monitor first: only one program can open the port.
Run it with the ESP-IDF Python, which has pyserial. The protocol is described
in firmware/main/console.c.
"""
import argparse
import os
import re
import sys
import time
import zlib

import serial

REPLY_RE = re.compile(rb'@sd ([^\r\n]*)\r?\n')
PATH_RE = re.compile(r'[A-Za-z0-9._-]+(/[A-Za-z0-9._-]+)*')


class Tab5Error(Exception):
    pass


class Tab5:
    def __init__(self, port):
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout = port, 115200, 0.05
        self.s.dtr = self.s.rts = False  # opening must not reset the chip
        try:
            self.s.open()
        except serial.SerialException as e:
            raise Tab5Error(f'{port}: {e}\nIs a serial monitor still open on it?') from e
        self.buf = b''

    def command(self, line):
        self.s.reset_input_buffer()
        self.buf = b''
        # The leading line end closes anything half-typed in the device's buffer.
        self.s.write(b'\n' + line.encode('ascii') + b'\n')

    def reply(self, timeout=10):
        """The next "@sd ..." reply, without the prefix; log lines are skipped."""
        end = time.time() + timeout
        while True:
            m = REPLY_RE.search(self.buf)
            if m:
                self.buf = self.buf[m.end():]
                text = m.group(1).decode(errors='replace')
                if text.startswith('error'):
                    raise Tab5Error(f'Tab5: {text}')
                return text
            if time.time() > end:
                raise Tab5Error('No answer from the Tab5. Is it running firmware with the USB console '
                                '(console.c)? Older images ignore the command.')
            # At least one byte (or the 50 ms timeout), then whatever is
            # waiting: read(4096) would sit out the timeout on every ack.
            self.buf += self.s.read(max(1, self.s.in_waiting))
            if len(self.buf) > 65536:  # log lines; a reply is short
                self.buf = self.buf[-4096:]

    def close(self):
        self.s.close()


def check_path(p):
    if not PATH_RE.fullmatch(p) or len(p) > 100 or any(part in ('.', '..') for part in p.split('/')):
        raise Tab5Error(f'{p}: not a card path (letters, digits and ._- only, at most 100 characters)')


def ls(t, d):
    if d:
        check_path(d)
    t.command(f'sd-ls {d}'.rstrip())
    while True:
        r = t.reply()
        kind, _, rest = r.partition(' ')
        if kind == 'end':
            return
        size, _, name = rest.partition(' ')
        print(f'{"":>10}  {name}/' if kind == 'd' else f'{int(size):>10}  {name}')


def put(t, local, remote):
    check_path(remote)
    with open(local, 'rb') as fh:
        data = fh.read()
    crc = zlib.crc32(data)
    t.command(f'sd-put {remote} {len(data)} {crc:08x}')
    m = re.fullmatch(r'ready (\d+)', t.reply())
    if not m:
        raise Tab5Error('unexpected answer to sd-put')
    chunk, sent, t0 = int(m.group(1)), 0, time.time()
    while sent < len(data):
        n = min(chunk, len(data) - sent)
        t.s.write(data[sent:sent + n])
        sent += n
        r = t.reply(15)
        if r != f'ok {sent}':
            raise Tab5Error(f'transfer out of step at {sent} bytes ({r!r})')
        print(f'\r{remote}: {sent * 100 // len(data):3d} %', end='', flush=True)
    r = t.reply(15)
    if r != f'done {len(data)} {crc:08x}':
        raise Tab5Error(f'unexpected end of transfer ({r!r})')
    secs = time.time() - t0
    print(f'\r{remote}: {len(data)} bytes in {secs:.1f} s ({len(data) / 1024 / max(secs, 1e-3):.0f} KB/s), CRC OK')


def rm(t, path):
    check_path(path)
    t.command(f'sd-rm {path}')
    t.reply()
    print(f'{path}: removed')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('port')
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('ls')
    p.add_argument('dir', nargs='?', default='')
    p = sub.add_parser('put')
    p.add_argument('files', nargs='+')
    p.add_argument('--to', help='folder on the card (default: firmware for .bin, else the root)')
    p = sub.add_parser('rm')
    p.add_argument('paths', nargs='+')
    a = ap.parse_args()

    try:
        t = Tab5(a.port)
        try:
            if a.cmd == 'ls':
                ls(t, a.dir.strip('/'))
            elif a.cmd == 'put':
                for f in a.files:
                    name = os.path.basename(f)
                    d = a.to if a.to is not None else ('firmware' if name.lower().endswith('.bin') else '')
                    d = d.strip('/')
                    put(t, f, f'{d}/{name}' if d else name)
            else:
                for p in a.paths:
                    rm(t, p.strip('/'))
        finally:
            t.close()
    except (Tab5Error, OSError) as e:
        print(file=sys.stderr)
        sys.exit(str(e))


if __name__ == '__main__':
    main()
