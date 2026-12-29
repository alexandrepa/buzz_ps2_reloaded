#!/usr/bin/env python3
"""
fps30_compare.py — compare the pace of the game between two runner settings (default: 60 Hz against PS2X_FPS30=1).

Plays the same automatic game (native_play.py, same seed, fresh memory card) once per setting and per repetition,
one after the other, then prints the instant of every boot screen, of the first question, and the median
interval between two questions of each round type, with the gap in percent.

Usage: fps30_compare.py [--minutes 0.2] [--n 1] [--a VAR=…] [--b PS2X_FPS30=1] [--solo] [--reuse-a DIR_A[,DIR_A2]]
       fps30_compare.py --dirs DIR_A[,DIR_A2] DIR_B[,DIR_B2]     (only compare existing play_* directories)
"""
import argparse
import glob
import json
import os
import statistics
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def play(name, env, minutes, solo, seed):
    work = os.path.join(os.environ.get('BUZZ_WORK', '/tmp/buzz-dev'), 'fps30', name)
    os.makedirs(work, exist_ok=True)
    cmd = [sys.executable, os.path.join(HERE, 'native_play.py'), '--minutes', str(minutes), '--seed', str(seed)]
    if solo:
        cmd.append('--solo')
    with open(os.path.join(work, 'driver.log'), 'w') as out:
        subprocess.run(cmd + env, env=dict(os.environ, BUZZ_WORK=work), stdout=out, stderr=subprocess.STDOUT)
    return max(glob.glob(os.path.join(work, 'play_*')))


def read(run_dir):
    """{'screens': {label: seconds}, 'gaps': {round: [seconds]}, 'questions': n}"""
    events = [json.loads(l) for l in open(os.path.join(run_dir, 'events.jsonl'))]
    t0 = events[0]['ts']
    out = {'screens': {}, 'gaps': {}, 'questions': 0}
    last = None
    for e in events:
        if e['event'] == 'step':
            out['screens'][e['label']] = e['ts'] - t0
        elif e['event'] == 'question':
            rtype = (e.get('pack') or '').split('_')[-1]
            if e['n'] == 1:
                out['screens']['first_question'] = e['ts'] - t0
            if last and last[0] == rtype:
                out['gaps'].setdefault(rtype, []).append(e['ts'] - last[1])
            last = (rtype, e['ts'])
            out['questions'] = e['n']
        elif e['event'] in ('freeze', 'stuck'):
            out['screens']['!' + e['event']] = e['ts'] - t0
    return out


def table(runs_a, runs_b, name_a, name_b):
    a, b = [read(d) for d in runs_a], [read(d) for d in runs_b]
    mean = lambda rs, f: statistics.mean(v for v in (f(r) for r in rs) if v is not None) if any(f(r) is not None for r in rs) else None
    rows = []
    labels = []
    for r in a + b:
        labels += [l for l in r['screens'] if l not in labels]
    for l in labels:
        rows.append((l, mean(a, lambda r: r['screens'].get(l)), mean(b, lambda r: r['screens'].get(l)), ''))
    rounds = []
    for r in a + b:
        rounds += [k for k in r['gaps'] if k not in rounds]
    for k in rounds:
        ga = [g for r in a for g in r['gaps'].get(k, [])]
        gb = [g for r in b for g in r['gaps'].get(k, [])]
        rows.append(('median ' + k, statistics.median(ga) if ga else None, statistics.median(gb) if gb else None,
                     'n=%d/%d' % (len(ga), len(gb))))
    print('%-24s %9s %9s %7s' % ('seconds', name_a[:9] or '-', name_b[:9] or '-', 'gap'))
    for l, va, vb, note in rows:
        gap = '%+.1f%%' % (100 * (vb - va) / va) if va and vb else ''
        f = lambda v: '%9.1f' % v if v is not None else '%9s' % '-'
        print('%-24s %s %s %7s %s' % (l, f(va), f(vb), gap, note))
    print('questions: %s / %s' % ([r['questions'] for r in a], [r['questions'] for r in b]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--minutes', type=float, default=0.2, help='length of the game phase (after the name screen)')
    ap.add_argument('--n', type=int, default=1, help='games per setting, alternated')
    ap.add_argument('--a', default='', help='environment of the reference, space separated')
    ap.add_argument('--b', default='PS2X_FPS30=1')
    ap.add_argument('--solo', action='store_true')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--reuse-a', help='reference run directories already played (comma separated): only play B')
    ap.add_argument('--dirs', nargs=2, metavar=('A', 'B'), help='compare existing run directories (comma separated)')
    a = ap.parse_args()
    if a.dirs:
        runs_a, runs_b = a.dirs[0].split(','), a.dirs[1].split(',')
    else:
        runs_a, runs_b = [], []
        if a.reuse_a:
            runs_a = a.reuse_a.split(',')
        for i in range(a.n):
            if not a.reuse_a:
                runs_a.append(play('a%d' % i, a.a.split(), a.minutes, a.solo, a.seed + i))
            runs_b.append(play('b%d' % i, a.b.split(), a.minutes, a.solo, a.seed + i))
        print('runs: %s | %s' % (','.join(runs_a), ','.join(runs_b)))
    table(runs_a, runs_b, a.a, a.b)


if __name__ == '__main__':
    main()
