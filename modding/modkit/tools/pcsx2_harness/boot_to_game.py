#!/usr/bin/env python3
"""
boot_to_game.py — Cold-boot an ISO in PCSX2 and navigate the menus to a 2-player game.

Each step waits until the screen matches its reference image (refs/NN_*.png, recorded on
SCES-55386 on 2026-10-22 with `pcsx2ctl.py ref`) before pressing, so loading times do not
matter. Ends by saving a savestate (default slot 2) once the game has started; use it
with autoplay.py --continue-slot.

Never reuse a savestate made with another ISO to test a fix: RAM keeps data already read
from the old disc (e.g. an RSV offset table).

Usage: python3 boot_to_game.py ISO [--solo] [--channel-ups 2] [--slot N]
"""
import argparse
import os
import time

import pcsx2ctl as ctl

# (reference screen, keys to press once it is shown)
STEPS = [
    ('01_autosave_question', ['p1.orange']),    # NON: keep the memory card untouched
    ('02_autosave_confirm', ['p1.blue']),       # OUI, continue without autosave
    ('03_relentless', ['p1.red']),
    ('04_main_menu', ['p1.blue']),              # JOUER A BUZZ!
    ('05_players_menu', ['p1.blue']),           # 2-4 JOUEURS
    ('06_configure_menu', ['p1.blue']),         # CONFIGURER LA PARTIE
    ('07_channel_list', None),                  # filled from --channel-ups, then red
    ('08_positions', ['p1.blue', 'p2.orange']),
    ('09_character', ['p1.red', 'p2.red']),
    ('10_costume', ['p1.red', 'p2.red']),
    ('11_sound', ['p1.red', 'p2.red']),
    ('12_name', ['p1.red', 'p2.red']),
]
# Solo (1 player): the only game plan that contains stoptheclock ("TriggerFinger", GameSetup.clu)
SOLO_STEPS = STEPS[:4] + [
    ('05_players_menu', ['p1.orange']),         # SOLO
    ('06_configure_menu', ['p1.blue']),
    ('07_channel_list', None),
    ('21_solo_character', ['p1.red']),
    ('22_solo_costume', ['p1.red']),
    ('23_solo_sound', ['p1.red']),
    ('24_solo_name', ['p1.red']),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('iso')
    ap.add_argument('--channel-ups', type=int, default=2,
                    help='blue presses from the default channel (Zapping): 2 = Internet/Culture')
    ap.add_argument('--slot', type=int, default=None, help='default: 2, or 3 with --solo')
    ap.add_argument('--solo', action='store_true', help='1-player game (stoptheclock rounds)')
    ap.add_argument('--snap-steps', action='store_true',
                    help='keep a screenshot of every recognised menu screen in runs/boot_<time>/')
    a = ap.parse_args()
    if a.slot is None:
        a.slot = 3 if a.solo else 2

    t_start = time.strftime('%Y%m%d_%H%M%S')
    ctl.quit_pcsx2()
    time.sleep(4)
    ctl.launch(a.iso)
    pine = ctl.wait_pine(90)
    steps = SOLO_STEPS if a.solo else STEPS
    labels = [l for l, _ in steps]
    for label, keys in steps:
        if keys is None:
            keys = ['p1.blue'] * a.channel_ups + ['p1.red']
        dist = ctl.wait_for_screen(label, timeout=120, among=labels)
        time.sleep(1.0)                 # let the menu finish animating in
        if a.snap_steps:
            p = ctl.screenshot()
            if p:
                d = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'runs', 'boot_' + t_start)
                os.makedirs(d, exist_ok=True)
                os.replace(p, os.path.join(d, label + '.png'))
        print(f'{label}: matched ({dist:.1f}) -> {" ".join(keys)}', flush=True)
        for k in keys:
            ctl.press(k, after=1.0)
    time.sleep(30)                      # loading + host intro
    pine.save_state(a.slot)
    time.sleep(3)
    print('game started, saved slot', a.slot)


if __name__ == '__main__':
    main()
