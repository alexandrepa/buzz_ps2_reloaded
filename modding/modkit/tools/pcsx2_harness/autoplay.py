#!/usr/bin/env python3
"""
autoplay.py — Play Buzz! automatically in a running PCSX2 and stop on a freeze.

Two players answer at random (and buzz with red now and then) while the harness
logs every question the engine loads (read from RAM through PINE). A freeze is
declared when no new question is loaded for --freeze-seconds although inputs keep
being sent (the screen may still animate: that is the typical Buzz! hang). On a
freeze the EE PC is sampled twice through savestates, the screen is kept, and
everything goes to runs/<timestamp>/.

Usage:
  python3 autoplay.py [--minutes 30] [--freeze-seconds 120] [--load-slot 1] [--continue-slot 1]
"""
import argparse
import json
import os
import random
import shutil
import time

import pcsx2ctl as ctl

HERE = os.path.dirname(os.path.abspath(__file__))
# Round types the PS2 game plans use (RoundSetup.clu); allthatapply packs are never loaded.
ROUND_TYPES = ('fastestfinger', 'pointbuilder', 'highstakes', 'stoptheclock', 'finalcountdown',
               'passthebomb', 'piefight', 'pointstealer')


def log(fh, **event):
    event['t'] = time.strftime('%H:%M:%S')
    line = json.dumps(event, ensure_ascii=False)
    print(line, flush=True)
    fh.write(line + '\n')
    fh.flush()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--minutes', type=float, default=30)
    ap.add_argument('--freeze-seconds', type=float, default=120,
                    help='no new question for this long (animations may keep the screen moving)')
    ap.add_argument('--continue-slot', type=int, default=None,
                    help='after a freeze, load this savestate and keep playing instead of stopping')
    ap.add_argument('--load-slot', type=int, default=None, help='load this savestate first')
    ap.add_argument('--seed', type=int, default=None)
    ap.add_argument('--save-on-round', default=None,
                    help='save a state (slot --save-slot) when a round of this type starts, e.g. piefight')
    ap.add_argument('--save-slot', type=int, default=4)
    ap.add_argument('--keep-thumbs', action='store_true',
                    help='keep a 320px JPEG of every screenshot in RUN/shots (menus, theme choice...)')
    ap.add_argument('--until-rounds', type=int, default=0,
                    help='stop once every PS2 round type has been seen with at least N questions')
    a = ap.parse_args()
    rnd = random.Random(a.seed)

    run_dir = os.path.join(HERE, 'runs', time.strftime('%Y%m%d_%H%M%S'))
    os.makedirs(run_dir)
    fh = open(os.path.join(run_dir, 'events.jsonl'), 'w')
    pine = ctl.Pine()
    if a.load_slot is not None:
        pine.load_state(a.load_slot)
        time.sleep(3)
    log(fh, event='start', status=pine.status(), game=pine.game_id(), run_dir=run_dir)

    t_end = time.time() + a.minutes * 60
    last_q = None
    last_sig = None
    still_since = time.time()
    q_since = time.time()
    n_questions = 0
    n_freezes = 0
    pending_media = None
    per_round = {r: 0 for r in ROUND_TYPES}
    last_pack = None
    last_shot_path = None
    next_shot = 0
    while time.time() < t_end:
        # --- what is the engine showing?
        try:
            q = ctl.current_question(pine)
        except Exception as e:      # PINE hiccup: keep going
            q = None
            log(fh, event='pine_error', error=str(e))
        key = (q['db_id'], q['speech_id']) if q else None
        if q and q['db_id'] and key != last_q:
            n_questions += 1
            last_q = key
            q_since = time.time()
            log(fh, event='question', n=n_questions, **{k: v for k, v in q.items() if k != 'addr'})
            rtype = (q.get('pack') or '').split('_')[-1]
            if rtype in per_round:
                per_round[rtype] += 1
            if q.get('pack') != last_pack:
                last_pack = q.get('pack')
                log(fh, event='round', pack=last_pack, coverage=per_round)
                if a.save_on_round and rtype == a.save_on_round:
                    pine.save_state(a.save_slot)
                    log(fh, event='saved_state', slot=a.save_slot, pack=last_pack)
                    break                    # state captured: hand over to retry_round.py
            if a.until_rounds and min(per_round.values()) >= a.until_rounds:
                log(fh, event='coverage_reached', coverage=per_round)
                break
            if q['res_type'] in (2, 3):     # picture / video: screenshots every 3 s for 15 s as proof
                pending_media = [time.time() + 3, f"media_q{n_questions}_db{q['db_id']}"
                                 f"_type{q['res_type']}_frame{q['res_frame']}", 0]
        if pending_media and time.time() >= pending_media[0]:
            p = ctl.screenshot()
            if p:
                shutil.move(p, os.path.join(run_dir, f'{pending_media[1]}_{pending_media[2]}.png'))
            pending_media[0] += 3
            pending_media[2] += 1
            if pending_media[2] >= 5:
                pending_media = None

        # --- screen
        if time.time() >= next_shot:
            path = ctl.screenshot()
            if path:
                sig = ctl.image_signature(path)
                if last_sig is None or ctl.image_diff(sig, last_sig) > 1.0:
                    still_since = time.time()
                last_sig = sig
                if a.keep_thumbs:
                    from PIL import Image
                    os.makedirs(os.path.join(run_dir, 'shots'), exist_ok=True)
                    with Image.open(path) as im:
                        im.convert('RGB').resize((320, 180)).save(
                            os.path.join(run_dir, 'shots', time.strftime('%H%M%S') + '.jpg'), quality=70)
                if last_shot_path and os.path.exists(last_shot_path):
                    os.remove(last_shot_path)          # keep snaps/ small: only the latest
                last_shot_path = path
            next_shot = time.time() + 4

        # --- freeze?
        frozen_for = time.time() - q_since
        if frozen_for >= a.freeze_seconds:
            log(fh, event='freeze_suspected', still_for=round(time.time() - still_since),
                question=q)
            samples = []
            for i in range(2):
                state, cpu = ctl.capture_pc(pine, slot=9)
                dst = os.path.join(run_dir, f'freeze{n_freezes}_{i}.p2s')
                shutil.copy(state, dst)
                ret = ctl.stack_return_candidates(dst, cpu['sp'])
                samples.append({'pc': hex(cpu['pc']), 'ra': hex(cpu['ra']), 'sp': hex(cpu['sp']),
                                'stack_returns': [hex(x) for x in ret[:16]], 'state': dst})
                time.sleep(3)
            if last_shot_path:
                shutil.copy(last_shot_path, os.path.join(run_dir, f'freeze_screen_{n_freezes}.png'))
            log(fh, event='freeze', n=n_freezes, screen_still_for=round(time.time() - still_since),
                samples=samples, question=q)
            n_freezes += 1
            if a.continue_slot is None:
                break
            pine.load_state(a.continue_slot)
            time.sleep(3)
            q_since = still_since = time.time()
            last_q = None
            continue

        # --- play: both players answer at random, sometimes buzz first
        if rnd.random() < 0.25:
            ctl.press('p1.red', after=0.2)
            ctl.press('p2.red', after=0.2)
        ctl.press('p1.' + rnd.choice(ctl.ANSWER_COLORS), after=0.3)
        ctl.press('p2.' + rnd.choice(ctl.ANSWER_COLORS), after=0.3)
        time.sleep(1.0)
    else:
        log(fh, event='timeout_no_freeze', questions=n_questions)
    log(fh, event='end', questions=n_questions, freezes=n_freezes, coverage=per_round)


if __name__ == '__main__':
    main()
