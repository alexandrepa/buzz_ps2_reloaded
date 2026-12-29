#!/usr/bin/env python3
"""ctl.py SOCKET CMD... — send commands to a runner started with PS2X_CONTROL (see native_play.py --hold).
Extra helpers: 'str ADDR' (C string), 'words ADDR N' (N little-endian words)."""
import socket
import sys


def main():
    sock = socket.socket(socket.AF_UNIX)
    sock.connect(sys.argv[1])
    f = sock.makefile('rw')

    def cmd(line):
        f.write(line + '\n')
        f.flush()
        return f.readline().strip()

    for line in sys.argv[2:]:
        op, *args = line.split()
        if op == 'str':
            raw = bytes.fromhex(cmd(f'read {args[0]} 128'))
            print(args[0], repr(raw.split(b'\0')[0].decode('latin-1')))
        elif op == 'words':
            raw = bytes.fromhex(cmd(f'read {args[0]} {4 * int(args[1])}'))
            print(args[0], ' '.join('%08x' % int.from_bytes(raw[i:i + 4], 'little') for i in range(0, len(raw), 4)))
        else:
            reply = cmd(line)
            print(reply)
            if op in ('pshot', 'shot') and reply == 'none':
                sys.exit('no frame captured: nothing was presented for 5 s (an intro video is playing?); try again')


if __name__ == '__main__':
    main()
