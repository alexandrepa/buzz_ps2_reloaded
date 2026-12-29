#!/usr/bin/env python3
"""
phone_client.py — a phone buzzer without a phone (docs/PHONE_BUZZERS.md): speaks the page's WebSocket protocol.

  phone_client.py [--url http://127.0.0.1:8282/] [--player 1] [--press red[:ms]] ... [--watch S] [--pings N]

Connects, takes buzzer --player, measures the round trip (--pings), presses each --press in order (default 150 ms,
0.6 s apart), then prints the 'state' messages (taken buzzers, light) received for --watch seconds. One JSON line
at the end: {"player", "state", "rtt_ms": {...}, "lit_changes": n}. Standard library only.
"""
import argparse
import base64
import json
import os
import socket
import statistics
import struct
import sys
import time
import urllib.parse

COLOURS = {'red': 0, 'yellow': 1, 'green': 2, 'orange': 3, 'blue': 4}


class Ws:
    def __init__(self, host, port):
        self.s = socket.create_connection((host, port), timeout=5)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f'GET /ws HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                        f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
        head = b''
        while b'\r\n\r\n' not in head:
            chunk = self.s.recv(1024)
            if not chunk:
                raise SystemExit('handshake: connection closed')
            head += chunk
        head, self.buf = head.split(b'\r\n\r\n', 1)
        if b' 101 ' not in head.split(b'\r\n')[0]:
            raise SystemExit('handshake refused: ' + head.decode(errors='replace'))

    def send(self, text):
        data, mask = text.encode(), os.urandom(4)
        hdr = bytes([0x81, 0x80 | len(data)]) if len(data) < 126 else bytes([0x81, 0x80 | 126]) + struct.pack('>H', len(data))
        self.s.sendall(hdr + mask + bytes(b ^ mask[i & 3] for i, b in enumerate(data)))

    def recv(self, timeout):
        """One text frame, or None after `timeout` seconds."""
        deadline = time.time() + timeout
        while True:
            if len(self.buf) >= 2:
                n, pos = self.buf[1] & 0x7F, 2
                if n == 126 and len(self.buf) >= 4:
                    n, pos = struct.unpack('>H', self.buf[2:4])[0], 4
                if len(self.buf) >= pos + n and not (self.buf[1] & 0x7F == 126 and pos == 2):
                    op, payload, self.buf = self.buf[0] & 0x0F, self.buf[pos:pos + n], self.buf[pos + n:]
                    if op == 1:
                        return payload.decode()
                    if op == 8:
                        raise SystemExit('closed by the runner')
                    continue
            left = deadline - time.time()
            if left <= 0:
                return None
            self.s.settimeout(left)
            try:
                chunk = self.s.recv(4096)
            except socket.timeout:
                return None
            if not chunk:
                raise SystemExit('connection closed')
            self.buf += chunk


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--url', default='http://127.0.0.1:8282/')
    ap.add_argument('--player', type=int, default=1)
    ap.add_argument('--token', default=None)
    ap.add_argument('--press', action='append', default=[], help='colour[:ms], e.g. red or blue:300')
    ap.add_argument('--gap', type=float, default=0.6, help='seconds between presses')
    ap.add_argument('--pings', type=int, default=20)
    ap.add_argument('--watch', type=float, default=1.0)
    a = ap.parse_args()
    u = urllib.parse.urlparse(a.url)
    ws = Ws(u.hostname, u.port or 80)
    log = lambda *x: print(*x, file=sys.stderr, flush=True)
    state, lit_changes, last_lit = None, 0, None

    def handle(msg):
        nonlocal state, lit_changes, last_lit
        if msg.startswith('ping '):
            ws.send('pong ' + msg[5:])
        elif msg.startswith('state '):
            state = msg
            lit = msg.split()[3]
            if last_lit is not None and lit != last_lit:
                lit_changes += 1
            last_lit = lit
            log(f'{time.strftime("%H:%M:%S")} {msg}')

    ws.send('hello ' + (a.token or f'pytest-{a.player}-{os.getpid()}'))
    ws.send(f'join {a.player}')
    deadline = time.time() + 3
    while time.time() < deadline and not (state and state.split()[2] == str(a.player)):
        m = ws.recv(deadline - time.time())
        if m:
            handle(m)
    if not (state and state.split()[2] == str(a.player)):
        raise SystemExit(f'buzzer {a.player} not obtained (state: {state})')
    rtts = []
    for _ in range(a.pings):
        t0 = time.perf_counter()
        ws.send(f'ping {t0:.6f}')
        while True:
            m = ws.recv(2)
            if m is None:
                break
            if m.startswith('pong '):
                rtts.append((time.perf_counter() - float(m[5:])) * 1000)
                break
            handle(m)
    for p in a.press:
        colour, _, ms = p.partition(':')
        ws.send(f'd {COLOURS[colour]}')
        log(f'{time.strftime("%H:%M:%S")} press p{a.player}.{colour}')
        time.sleep((int(ms) if ms else 150) / 1000)
        ws.send(f'u {COLOURS[colour]}')
        end = time.time() + a.gap
        while (m := ws.recv(max(0.0, end - time.time()))) is not None:
            handle(m)
    end = time.time() + a.watch
    while time.time() < end:
        m = ws.recv(end - time.time())
        if m:
            handle(m)
    rtt = {'n': len(rtts)}
    if rtts:
        rtt.update(median=round(statistics.median(rtts), 3), max=round(max(rtts), 3))
    print(json.dumps({'player': a.player, 'state': state, 'rtt_ms': rtt, 'lit_changes': lit_changes}))


if __name__ == '__main__':
    main()
