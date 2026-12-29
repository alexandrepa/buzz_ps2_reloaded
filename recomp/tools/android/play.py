#!/usr/bin/env python3
"""
play.py — boot Buzz! on the adb device (emulator or TV) up to the first question, then measure CPU per thread and RSS.

Same image-driven boot as tools/dev/perf_menu.py --scene game (native_play's steps and references), through the
control socket of the Android runner: abstract socket @buzz-control, reached by `adb forward localfilesystem:`.
Screenshots are written by the runner in its files directory and copied back with `adb exec-out cat`.
Runner environment: written to <files>/env before the start (VAR=VALUE arguments), with a fresh memory card.
Results (result.json, top.txt, measured-screen.ppm/.png, current.ppm) go to $BUZZ_WORK/android/LABEL (outside Git).

Usage: tools/android/play.py LABEL [--seconds 30] [--scene channel|game] [--keys] [--screencap] [--hold] [VAR=VALUE ...]
  --keys   drive the boot with `adb shell input keyevent` (remote path: DPAD_CENTER = red, up = blue, …)
           instead of the socket's `press`: checks the remote and gamepad mapping (ps2_android_runtime.cpp)
"""
import argparse
import json
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'dev'))
import native_play as play  # noqa: E402

PKG = 'com.buzz.native'
FILES = f'/sdcard/Android/data/{PKG}/files'
ADB = os.path.join(os.environ.get('ANDROID_HOME', os.path.expanduser('~/Android/Sdk')), 'platform-tools', 'adb')
# remote keys of each colour, player 1 only (the first device that presses a key, ps2_android_runtime.cpp)
KEYEVENT = {c: 'KEYCODE_' + k for c, k in dict(red='DPAD_CENTER', blue='DPAD_UP', orange='DPAD_RIGHT',
                                                  green='DPAD_LEFT', yellow='DPAD_DOWN').items()}


def adb(*args, check=True, **kw):
    return subprocess.run([ADB, *args], check=check, capture_output=True, text=True, **kw).stdout


def device_pid():
    out = adb('shell', 'pidof', PKG, check=False).split()
    return int(out[0]) if out else None


class Proc:
    def __init__(self, pid):
        self.pid = pid

    def poll(self):
        return None if device_pid() == self.pid else 1


SCREEN_BOXES = [(.21875, .1296, .7802, .8685), (.21875, .1259, .7802, .8574)]  # --screencap: see AndroidRunner.shot


def wait_for_screencap(run, refs, label, labels, shot_path, timeout=300, limit=15.0, previous=None):
    """native_play.wait_for_screen on each box of SCREEN_BOXES: LABEL is reached when one box shows it.
    previous: (label, keys) of the step before; while its screen stays the nearest for 15 s, its keys are pressed
    again (at a dozen frames per second on the TCL TV, a press can be lost)."""
    since = time.time()
    cache = {}
    def ref(l):
        if l not in cache:
            cache[l] = play.signature(os.path.join(refs, l + '.png'), play.mode_of(l))
        return cache[l]
    t0, best = time.time(), 1e9
    while time.time() - t0 < timeout and run.alive():
        if run.shot(shot_path):
            for i in range(len(SCREEN_BOXES)):
                path = shot_path + ('.%d' % i if i else '')
                dist = {l: play.ctl.image_diff(play.signature(path, play.mode_of(l)), ref(l)) for l in labels}
                best = min(best, dist[label])
                if min(dist, key=dist.get) == label and dist[label] < limit:
                    return dist[label]
                if previous and i == 0 and min(dist, key=dist.get) != previous[0]:
                    since = time.time()
            if previous and time.time() - since > 15:
                print(json.dumps(dict(event='repress', label=previous[0])), flush=True)
                for key in previous[1]:
                    run.press(key)
                    time.sleep(1)
                since = time.time()
        time.sleep(0.7)
    raise TimeoutError(f'screen {label} not reached (best {best:.1f})')


class AndroidRunner:
    """The parts of native_play.Runner that wait_for_screen, RamPine and the boot use."""

    def __init__(self, work, env, keys=False):
        self.keys = keys
        self.screencap = False
        self.work = work
        self.sock_path = str(work / 'control.sock')
        adb('shell', 'am', 'force-stop', PKG)
        mc = f'{FILES}/mc_play'
        adb('shell', f'rm -rf {mc} {FILES}/shot.ppm; mkdir -p {mc}; chmod 777 {mc}')
        env = dict(dict(PS2X_MC_ROOT=mc, PS2X_VSYNC_LOG='600'), **env)
        (work / 'env').write_text(''.join(f'{k}={v}\n' for k, v in env.items()))
        adb('push', str(work / 'env'), f'{FILES}/env')
        adb('shell', f'chmod 666 {FILES}/env')
        adb('logcat', '-c', check=False)
        adb('shell', 'am', 'start', '-n', f'{PKG}/android.app.NativeActivity')
        for _ in range(100):
            pid = device_pid()
            if pid:
                break
            time.sleep(0.2)
        else:
            raise RuntimeError('the activity did not start')
        self.proc = Proc(pid)
        adb('forward', '--remove', f'localfilesystem:{self.sock_path}', check=False)
        adb('forward', f'localfilesystem:{self.sock_path}', 'localabstract:buzz-control')
        deadline = time.monotonic() + 60
        while True:  # adb accepts before the runner listens, then closes: retry until a reply comes back
            try:
                self.connect()
                if self.cmd('tick').isdigit():
                    break
            except OSError:
                pass
            self.disconnect()
            if time.monotonic() > deadline or not self.alive():
                raise RuntimeError('no control socket on the device')
            time.sleep(0.5)

    def connect(self):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(60)  # TCL TV: a capture can exceed 15 s during loading
        self.sock.connect(self.sock_path)
        self.file = self.sock.makefile('rw')

    def disconnect(self):
        for f in (getattr(self, 'file', None), getattr(self, 'sock', None)):
            if f:
                f.close()
        self.file = self.sock = None

    def cmd(self, line):
        self.file.write(line + '\n')
        self.file.flush()
        return self.file.readline().strip()

    def alive(self):
        return self.proc.poll() is None

    def press(self, button, ms=300):
        player, colour = button.split('.')
        if self.keys and player == 'p1':
            adb('shell', 'input', 'keyevent', KEYEVENT[colour])
        else:
            self.cmd(f'press {button} {ms}')
        time.sleep(0.15)

    def shot(self, path):
        if self.screencap:
            # adb screencap (1 to 2 s) instead of the socket's shot, a CPU render of the frame (47 s on the TCL TV).
            # With a fresh memory card the game is 4:3; the 640 x 512 frame of the 4:3 references sits in one of these
            # boxes of the screen, as the GS display window of the screen goes (fitted on the TCL TV's 1920 x 1080
            # screenshots: 00 and 01 at 3.8 and 4.3 in the first, 07 at 8.4 in the second); path, then path.1
            png = subprocess.run([ADB, 'exec-out', 'screencap', '-p'], check=True, stdout=subprocess.PIPE).stdout
            from io import BytesIO
            from PIL import Image
            with Image.open(BytesIO(png)) as im:
                w, h = im.size
                for i, (x0, y0, x1, y1) in enumerate(SCREEN_BOXES):
                    box = (round(w * x0), round(h * y0), round(w * x1), round(h * y1))
                    im.convert('RGB').crop(box).save(path + ('.%d' % i if i else ''), format='PPM')
            return True
        if not self.cmd(f'shot {FILES}/shot.ppm').startswith('ok'):
            return False
        with open(path, 'wb') as f:
            subprocess.run([ADB, 'exec-out', 'cat', f'{FILES}/shot.ppm'], check=True, stdout=f)
        return os.path.getsize(path) > 0

    def read(self, addr, size=4):
        data = bytes.fromhex(self.cmd(f'read {addr:x} {size}'))
        return int.from_bytes(data, 'little') if size <= 8 else data

    def close(self, stop=True):
        self.disconnect()
        adb('forward', '--remove', f'localfilesystem:{self.sock_path}', check=False)
        if stop:
            adb('shell', 'am', 'force-stop', PKG, check=False)


def cpu_sample(pid):
    """Per-thread utime+stime ticks and VmRSS/VmSwap/Threads of the device process (shell is in group readproc)."""
    out = adb('shell', f'cd /proc/{pid}/task && for t in *; do echo "T $t|$(cat $t/comm)|$(cat $t/stat)"; done; '
                       f'grep -E "VmRSS|VmSwap|Threads" /proc/{pid}/status')
    threads, status = {}, {}
    for line in out.splitlines():
        if line.startswith('T '):
            tid, comm, stat = line[2:].split('|', 2)
            if stat:
                fields = stat.rsplit(')', 1)[1].split()
                threads[tid] = (comm, int(fields[11]) + int(fields[12]))
        elif ':' in line:
            key, value = line.split(':', 1)
            status[key] = int(value.split()[0])
    return threads, status


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('label')
    ap.add_argument('--seconds', type=float, default=30)
    ap.add_argument('--scene', choices=['channel', 'game'], default='game')
    ap.add_argument('--keys', action='store_true', help='boot with adb input keyevent (remote mapping)')
    ap.add_argument('--screencap', action='store_true', help='judge screens on adb screencap (slow socket shot)')
    ap.add_argument('--hold', action='store_true', help='leave the game running after the measurement')
    ap.add_argument('env', nargs='*', help='runner environment, VAR=VALUE')
    a = ap.parse_intermixed_args()
    work = Path(os.environ.get('BUZZ_WORK', '/tmp/buzz-dev')) / 'android' / a.label
    work.mkdir(parents=True, exist_ok=False)
    env = dict(item.split('=', 1) for item in a.env)
    t0 = time.monotonic()
    run = AndroidRunner(work, env, keys=a.keys)
    run.screencap = a.screencap

    def event(**e):
        print(json.dumps(dict(e, seconds=round(time.monotonic() - t0, 1))), flush=True)

    try:
        steps = play.STEPS if a.scene == 'game' else play.STEPS[:next(
            i for i, (label, _) in enumerate(play.STEPS) if label == '07_channel_list') + 1]
        labels = [label for label, _ in steps]
        refs = os.environ.get('BUZZ_REFS') or play.default_refs(env)
        if a.screencap and not os.environ.get('BUZZ_REFS'):  # the screen shows the 4:3 picture, not the anamorphic frame
            refs = play.default_refs(dict(env, PS2X_WIDESCREEN='0'))
        previous = None
        for label, keys in steps:
            if a.screencap:
                d = wait_for_screencap(run, refs, label, labels, str(work / 'current.ppm'), previous=previous)
            else:
                d = play.wait_for_screen(run, refs, label, labels, str(work / 'current.ppm'), timeout=300)
            event(event='screen', label=label, distance=round(d, 1))
            if label == '07_channel_list' and a.scene == 'channel':
                break
            time.sleep(1)
            for key in keys or ['p1.blue', 'p1.blue', 'p1.red']:
                run.press(key)
                time.sleep(1)
            previous = (label, keys or ['p1.blue', 'p1.blue', 'p1.red'])
        question = None
        if a.scene == 'game':
            pine, deadline, next_confirm, next_category = play.RamPine(run), time.monotonic() + (600 if a.screencap else 240), 0, 0
            while time.monotonic() < deadline:
                question = play.ctl.current_question(pine)
                if question and question['db_id']:
                    break
                if time.monotonic() >= next_confirm:
                    for player in ('p1', 'p2'):
                        run.press(player + '.red', 200)
                    next_confirm = time.monotonic() + 4
                if time.monotonic() >= next_category:
                    for player in ('p1', 'p2'):
                        run.press(player + '.blue', 200)
                    next_category = time.monotonic() + 10
                time.sleep(.5)
            else:
                raise TimeoutError('first question not reached')
            event(event='question', question=question)
        time.sleep(3)
        run.shot(str(work / 'measured-screen.ppm'))
        initial, _ = cpu_sample(run.proc.pid)
        tick0, start = int(run.cmd('tick')), time.monotonic()
        time.sleep(a.seconds)
        tick1, elapsed = int(run.cmd('tick')), time.monotonic() - start
        final, status = cpu_sample(run.proc.pid)
        (work / 'top.txt').write_text(adb('shell', 'top', '-H', '-b', '-n', '1', '-p', str(run.proc.pid)))
        hz = 100  # USER_HZ on Android
        cpu = {f'{name}:{tid}': round((ticks - initial.get(tid, ('', ticks))[1]) / hz / elapsed * 100, 2)
               for tid, (name, ticks) in final.items()}
        cpu = dict(sorted(((k, v) for k, v in cpu.items() if v > 0), key=lambda kv: -kv[1]))
        result = dict(label=a.label, scene=a.scene, question=question, env=env, device=adb('get-serialno').strip(),
                      elapsed_seconds=round(elapsed, 2), guest_vblank_hz=round((tick1 - tick0) / elapsed, 2),
                      cpu_percent=round(sum(cpu.values()), 1), thread_cpu_percent=cpu, memory_kib=status,
                      boot_seconds=round(start - t0, 1))
        (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        try:
            from PIL import Image
            Image.open(work / 'measured-screen.ppm').save(work / 'measured-screen.png')
        except Exception:
            pass
        top = ', '.join(f'{k.split(":")[0]} {v}' for k, v in list(cpu.items())[:6])
        print(f'{a.label}: processus {result["cpu_percent"]} %, VBlank {result["guest_vblank_hz"]} Hz, '
              f'RSS {status.get("VmRSS", 0) // 1024} MB, boot {result["boot_seconds"]} s ; {top}')
        print(f'results: {work}')
    finally:
        run.close(stop=not a.hold)


if __name__ == '__main__':
    main()
