#!/usr/bin/env python3
"""
retry_round.py — Replay the same moment of a game many times to catch an intermittent freeze.

Loads SLOT (a state saved by `autoplay.py --save-on-round <type>`), plays with random inputs
until a round of type TARGET has shown --questions questions (success) or until no new
question appears for --freeze-seconds (freeze). Repeats --tries times; each attempt uses
different random inputs, so timing-dependent problems show up.

Usage: python3 retry_round.py --slot 4 --target pointstealer [--tries 20] [--questions 2]
"""
import argparse
import json
import os
import random
import shutil
import time

import pcsx2ctl as ctl

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--slot', type=int, default=4)
    ap.add_argument('--target', required=True)
    ap.add_argument('--tries', type=int, default=20)
    ap.add_argument('--questions', type=int, default=2)
    ap.add_argument('--freeze-seconds', type=float, default=120)
    a = ap.parse_args()
    run_dir = os.path.join(HERE, 'runs', 'retry_' + time.strftime('%Y%m%d_%H%M%S'))
    os.makedirs(run_dir)
    fh = open(os.path.join(run_dir, 'events.jsonl'), 'w')

    def log(**e):
        e['t'] = time.strftime('%H:%M:%S')
        line = json.dumps(e, ensure_ascii=False)
        print(line, flush=True)
        fh.write(line + '\n')
        fh.flush()

    pine = ctl.Pine()
    results = []
    for n in range(a.tries):
        rnd = random.Random()
        pine.load_state(a.slot)
        time.sleep(3)
        last, since, seen_target, pack = None, time.time(), 0, None
        outcome = None
        while outcome is None:
            try:
                q = ctl.current_question(pine)
            except Exception:
                q = None
            if q and q['db_id'] and (q['db_id'], q['speech_id']) != last:
                last, since, pack = (q['db_id'], q['speech_id']), time.time(), q.get('pack')
                if (pack or '').endswith('_' + a.target):
                    seen_target += 1
                    if seen_target >= a.questions:
                        outcome = 'ok'
            if outcome is None and time.time() - since > a.freeze_seconds:
                outcome = 'freeze'
                p = ctl.screenshot()
                if p:
                    shutil.move(p, os.path.join(run_dir, f'freeze_try{n}.png'))
                state, cpu = ctl.capture_pc(pine, slot=9)
                shutil.copy(state, os.path.join(run_dir, f'freeze_try{n}.p2s'))
            if outcome is None:
                if rnd.random() < 0.25:
                    ctl.press('p1.red', after=0.2)
                    ctl.press('p2.red', after=0.2)
                ctl.press('p1.' + rnd.choice(ctl.ANSWER_COLORS), after=0.3)
                ctl.press('p2.' + rnd.choice(ctl.ANSWER_COLORS), after=0.3)
                time.sleep(1.0)
        results.append(outcome)
        log(event='try', n=n, outcome=outcome, target_questions=seen_target, last_pack=pack)
    log(event='summary', ok=results.count('ok'), freeze=results.count('freeze'), tries=a.tries)


if __name__ == '__main__':
    main()
