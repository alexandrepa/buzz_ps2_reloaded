#!/usr/bin/env python3
"""
boot_to_menu.py — Cold-boot an ISO and stop on the main menu (savestate in SLOT, default 5).
Used to explore menus by hand: then `pcsx2ctl.py press p1.yellow` / `pcsx2ctl.py shot`.

Usage: python3 boot_to_menu.py ISO [--slot 5]
"""
import argparse
import time

import pcsx2ctl as ctl
from boot_to_game import STEPS


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('iso')
    ap.add_argument('--slot', type=int, default=5)
    a = ap.parse_args()
    ctl.quit_pcsx2()
    time.sleep(3)
    ctl.launch(a.iso)
    pine = ctl.wait_pine(120)
    for label, keys in STEPS[:3]:
        ctl.wait_for_screen(label, timeout=180)
        for k in keys:
            ctl.press(k)
    try:                        # the patched menu (extra yellow entry) may not match the reference
        ctl.wait_for_screen('04_main_menu', timeout=60)
    except TimeoutError as e:
        print('warning:', e)
    time.sleep(2)
    pine.save_state(a.slot)
    print('main menu reached, state saved in slot', a.slot)
    print(ctl.thumbnail(ctl.screenshot()))


if __name__ == '__main__':
    main()
