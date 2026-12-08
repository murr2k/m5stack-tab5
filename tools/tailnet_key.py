"""Send a Tailscale auth key to the running Tab5 firmware over USB.

usage: python tools/tailnet_key.py COM3
       Get-Clipboard | python tools/tailnet_key.py COM3

Asks for the key without echoing it (or reads the first line of stdin when it
is piped), sends it as one console line and waits for the firmware's answer.
The firmware stores the key in NVS and restarts; after its first join it
erases the key and logs in with its node key from then on. The key is never
on the command line, on screen, in the device log or in a file.

Close any serial monitor first: only one program can open the port. Run it
with the ESP-IDF Python, which has pyserial.
"""
import getpass
import re
import sys
import time

import serial

CMD = b'tailnet-key '  # TAILNET_KEY_CMD in firmware/main/tailnet.h
KEY_RE = re.compile(r'tskey-[A-Za-z0-9_-]{14,121}')  # key_chars_ok(): 20 to 127 characters
REPLY_RE = re.compile(rb'tailnet: (auth key [^\r\n]*)')
ANSI_RE = re.compile(r'\x1b\[[0-9;]*m')
STORED_RE = re.compile(r'auth key \((\d+) characters\) stored')


def read_key():
    if sys.stdin.isatty():
        return getpass.getpass('Tailscale auth key (not shown): ').strip()
    return sys.stdin.readline().strip()


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    key = read_key()
    if not KEY_RE.fullmatch(key):
        sys.exit('Not an auth key (tskey-..., 20 to 127 characters); nothing sent.')
    key_len = len(key)

    s = serial.Serial()
    s.port, s.baudrate, s.timeout = sys.argv[1], 115200, 0.2
    s.dtr = s.rts = False  # opening must not reset the chip
    try:
        s.open()
    except serial.SerialException as e:
        sys.exit(f'{sys.argv[1]}: {e}\nIs a serial monitor still open on it?')
    try:
        s.reset_input_buffer()
        # The leading line end closes anything half-typed in the device's buffer.
        s.write(b'\n' + CMD + key.encode('ascii') + b'\n')
        s.flush()
        del key
        buf, reply, end = b'', None, time.time() + 5
        while reply is None and time.time() < end:
            buf += s.read(4096)
            m = REPLY_RE.search(buf)
            if m:
                reply = ANSI_RE.sub('', m.group(1).decode(errors='replace')).strip()
    finally:
        s.close()

    if reply is None:
        sys.exit('No answer within 5 s. Is the Tab5 running firmware with the key console '
                 '(tailnet_key_console_start)? Older images ignore the line.')
    m = STORED_RE.search(reply)
    if not m:
        sys.exit(f'Tab5: {reply}')
    if int(m.group(1)) != key_len:
        sys.exit(f'Tab5 stored {m.group(1)} characters, {key_len} were sent: send it again.')
    print(f'Stored ({key_len} characters). The Tab5 restarts and joins the tailnet; '
          'after the first join it erases the key.')


if __name__ == '__main__':
    main()
