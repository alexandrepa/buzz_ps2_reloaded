#!/usr/bin/env python3
"""Measure CPU/memory and guest VBlank intervals on a menu or the first question.

Uses native_play's image-driven boot and a fresh scratch memory card. The
2 ms control-socket sampling measures guest VBlank pacing, not GPU scanout;
missed sampler ticks are reported separately. Never owns other processes.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import time

import native_play as play


def cpu_sample(pid):
    proc = Path('/proc') / str(pid)
    threads = {}
    for path in (proc / 'task').iterdir():
        try:
            fields = (path / 'stat').read_text().rsplit(')', 1)[1].split()
            threads[path.name] = ((path / 'comm').read_text().strip(), int(fields[11]) + int(fields[12]))
        except FileNotFoundError:
            pass
    status = {}
    for line in (proc / 'status').read_text().splitlines():
        if line.startswith(('VmRSS:', 'VmSwap:', 'Threads:')):
            fields = line.split()
            status[fields[0].rstrip(':')] = int(fields[1])
    return threads, status


def gpu_sample(pid):
    """Active GPU time of the process in ns (kernel drm-engine-* counters), one count per DRM client."""
    clients = {}
    for path in (Path('/proc') / str(pid) / 'fdinfo').iterdir():
        try:
            text = path.read_text()
        except OSError:
            continue
        if 'drm-client-id' not in text:
            continue
        fields = dict(line.split(':', 1) for line in text.splitlines() if ':' in line)
        clients[fields['drm-client-id'].strip()] = sum(
            int(value.split()[0]) for key, value in fields.items() if key.startswith('drm-engine-') and value.split()[-1] == 'ns')
    return sum(clients.values()) if clients else None


def perf_binary():
    """A perf that runs (the /usr/bin wrapper wants the tools of the running kernel), or None."""
    import glob, shutil, subprocess
    for path in [os.environ.get('BUZZ_PERF'), *sorted(glob.glob('/usr/lib/linux-tools/*/perf'), reverse=True), shutil.which('perf')]:
        if path and subprocess.run([path, 'stat', '-e', 'instructions:u', 'true'], capture_output=True).returncode == 0:
            return path
    return None


def perf_counts(text):
    """perf stat -x, --per-thread output -> {thread name: {event: count}} (threads of one name added up)."""
    counts = {}
    for line in text.splitlines():
        fields = line.split(',')
        if len(fields) > 3 and fields[1].isdigit():
            name = fields[0].rsplit('-', 1)[0]
            event = fields[3].split(':')[0]
            counts.setdefault(name, {}).setdefault(event, 0)
            counts[name][event] += int(fields[1])
    return counts


def percentile(values, fraction):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int((len(ordered) - 1) * fraction))] if ordered else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('label')
    parser.add_argument('--seconds', type=float, default=30)
    parser.add_argument('--scene', choices=['channel', 'game'], default='channel')
    parser.add_argument('--runner', default=play.RUNNER, help='executable used for an A/B comparison')
    parser.add_argument('--hold', action='store_true', help='keep this runner open after measurement and release its socket for native_play --attach')
    parser.add_argument('--capture', help='once on the scene, record a capture (tools/rwcap): PATH.bin = GS only, PATH.rwt = RenderWare trace + VU + GS (PS2X_RWTRACE=1), otherwise the prefix of PREFIX.vu + PREFIX.gs')
    parser.add_argument('--capture-frames', type=int, default=2)
    parser.add_argument('env', nargs='*', help='runner environment, VAR=VALUE')
    args = parser.parse_intermixed_args()
    work = Path(os.environ.get('BUZZ_WORK', '/tmp/buzz-dev/performance')) / args.label
    work.mkdir(parents=True, exist_ok=False)
    env = dict(PS2X_GS_GPU_STATS='1', PS2X_VSYNC_LOG='120')
    env.update(item.split('=', 1) for item in args.env)
    play.RUNNER = str(Path(args.runner).resolve())
    binary_hash = hashlib.sha256(Path(play.RUNNER).read_bytes()).hexdigest()
    runner = play.Runner(str(work), env, str(work / 'runner.log'))
    runner.sock.settimeout(15)
    boot_started = time.monotonic()
    try:
        steps = play.STEPS if args.scene == 'game' else play.STEPS[:next(
            i for i, (label, _) in enumerate(play.STEPS) if label == '07_channel_list') + 1]
        labels = [label for label, _ in steps]
        refs = os.environ.get('BUZZ_REFS') or play.default_refs(dict(item.split('=', 1) for item in args.env))
        for label, keys in steps:
            distance = play.wait_for_screen(runner, refs, label, labels, str(work / 'current.ppm'))
            print(json.dumps(dict(event='screen', label=label, distance=round(distance, 2), pid=runner.proc.pid,
                                  seconds=round(time.monotonic() - boot_started, 2))), flush=True)
            if label == '07_channel_list' and args.scene == 'channel':
                break
            time.sleep(1)
            if keys is None:
                keys = ['p1.blue', 'p1.blue', 'p1.red']
            for key in keys:
                runner.press(key)
                time.sleep(1)
        question = None
        if args.scene == 'game':
            pine = play.RamPine(runner)
            deadline = time.monotonic() + 180
            next_confirm = next_category = 0
            while time.monotonic() < deadline:
                question = play.ctl.current_question(pine)
                if question and question['db_id']:
                    break
                if time.monotonic() >= next_confirm:
                    for player in ('p1', 'p2'):
                        runner.press(player + '.red', 200)
                    next_confirm = time.monotonic() + 4
                if time.monotonic() >= next_category:
                    for player in ('p1', 'p2'):
                        runner.press(player + '.blue', 200)
                    next_category = time.monotonic() + 10
                time.sleep(.5)
            else:
                raise TimeoutError('first question not reached')
        time.sleep(3)
        runner.shot(str(work / 'measured-screen.ppm'))
        if args.capture:
            kind = 'gscap' if args.capture.endswith('.bin') else 'rwcap' if args.capture.endswith('.rwt') else 'vucap'
            target = Path(args.capture).resolve()
            if kind == 'rwcap':  # PREFIX.rwt + PREFIX.vu + PREFIX.gs, needs PS2X_RWTRACE=1
                target = target.with_suffix('')
            if runner.cmd(f'{kind} {target} {args.capture_frames}') != 'ok':
                raise RuntimeError(f'{kind} refused')
            deadline = time.monotonic() + 60
            while runner.cmd(kind) != 'done':
                if time.monotonic() > deadline or not runner.alive():
                    raise TimeoutError('GS capture not written')
                time.sleep(.2)
            print(json.dumps(dict(event='capture', path=args.capture, question=question)), flush=True)
        initial, _ = cpu_sample(runner.proc.pid)
        gpu_initial = gpu_sample(runner.proc.pid)
        print(json.dumps(dict(event='measurement', scene=args.scene, question=question, pid=runner.proc.pid)), flush=True)
        hz = os.sysconf('SC_CLK_TCK')
        perf = perf_binary()  # user-mode instructions and cycles per thread (needs kernel.perf_event_paranoid <= 2)
        if perf:
            import subprocess
            perf = subprocess.Popen([perf, 'stat', '-x,', '-e', 'instructions:u,cycles:u', '--per-thread', '-p',
                                     str(runner.proc.pid), 'sleep', str(args.seconds)], stderr=subprocess.PIPE, text=True)
        first_tick = last_tick = int(runner.cmd('tick'))
        start = previous = time.monotonic()
        timestamps = []
        missed = 0
        while time.monotonic() - start < args.seconds and runner.alive():
            tick = int(runner.cmd('tick'))
            now = time.monotonic()
            if tick != last_tick:
                timestamps.append((now - start, tick, (now - previous) * 1000))
                missed += max(0, tick - last_tick - 1)
                last_tick, previous = tick, now
            time.sleep(.002)
        elapsed = time.monotonic() - start
        final, status = cpu_sample(runner.proc.pid)
        gpu_final = gpu_sample(runner.proc.pid)
        perf_threads = perf_counts(perf.communicate(timeout=30)[1]) if perf else None
        gpu_percent = None if gpu_initial is None or gpu_final is None else (gpu_final - gpu_initial) / 1e9 / elapsed * 100
        cpu = {name + ':' + tid: round((ticks - initial.get(tid, ('', ticks))[1]) / hz / elapsed * 100, 2)
               for tid, (name, ticks) in final.items()}
        intervals = [row[2] for row in timestamps[1:]]
        result = dict(label=args.label, scene=args.scene, question=question, pid=runner.proc.pid, runner=play.RUNNER,
                      sha256=binary_hash, env=env, elapsed_seconds=elapsed,
                      guest_vblank_hz=(last_tick - first_tick) / elapsed,
                      interval_ms=dict(p50=percentile(intervals, .5), p95=percentile(intervals, .95),
                                       p99=percentile(intervals, .99), maximum=max(intervals, default=0)),
                      sampler_missed_ticks=missed, cpu_percent=sum(cpu.values()), thread_cpu_percent=cpu,
                      gpu_percent=gpu_percent, perf_threads=perf_threads,
                      memory_kib=status, boot_seconds=start - boot_started)
        (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        (work / 'ticks.json').write_text(json.dumps(timestamps) + '\n')
        print(json.dumps(result), flush=True)
        if args.hold:
            runner.disconnect()
            handoff = dict(socket=runner.sock_path, pid=runner.proc.pid)
            (work / 'hold.json').write_text(json.dumps(handoff) + '\n')
            print(json.dumps(dict(event='hold', **handoff)), flush=True)
            while runner.alive():
                time.sleep(1)
    finally:
        runner.close()


if __name__ == '__main__':
    main()
