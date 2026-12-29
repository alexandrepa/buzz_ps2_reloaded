#!/usr/bin/env python3
"""
record_refs.py — Record the reference screens boot_to_game.py waits for (refs/NN_*.png).

The repository does not ship screenshots of the game. Run this once: start PCSX2 on your original ISO,
walk through the menus with the buzzers as the prompts say, press Enter when each screen is displayed.
Each reference is a 320x180 thumbnail; boot_to_game.py compares the live screen to it before pressing.

Usage: python3 record_refs.py [--solo] [--only 04_main_menu,07_channel_list]
"""
import argparse

import pcsx2ctl as ctl

SCREENS = [
    ('01_autosave_question', 'the memory-card question "activate auto-save?" (answer it AFTER recording)'),
    ('02_autosave_confirm', 'the confirmation shown after answering NON (continue without auto-save)'),
    ('03_relentless', 'the studio / logo screen that waits for the red buzzer'),
    ('04_main_menu', 'the main menu (JOUER A BUZZ! / BONUS / OPTIONS)'),
    ('05_players_menu', 'the players menu (2-4 JOUEURS / SOLO / ...)'),
    ('06_configure_menu', 'CONFIGURER LA PARTIE / DEMARRAGE RAPIDE'),
    ('07_channel_list', 'the channel wheel'),
    ('08_positions', 'CHOIX DE LA POSITION (nobody has pressed yet)'),
    ('09_character', 'CHOISIR PERSONNAGE'),
    ('10_costume', 'CHOISIR COSTUME'),
    ('11_sound', 'CHOIX DU SON'),
    ('12_name', 'SAISIR NOM'),
]
SOLO_SCREENS = [
    ('21_solo_character', 'solo game: CHOISIR PERSONNAGE'),
    ('22_solo_costume', 'solo game: CHOISIR COSTUME'),
    ('23_solo_sound', 'solo game: CHOIX DU SON'),
    ('24_solo_name', 'solo game: SAISIR NOM'),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--solo', action='store_true', help='record the 1-player character screens too')
    ap.add_argument('--only', help='comma-separated labels to (re)record')
    a = ap.parse_args()
    screens = SCREENS + (SOLO_SCREENS if a.solo else [])
    if a.only:
        keep = set(a.only.split(','))
        screens = [s for s in screens if s[0] in keep]
    print('PCSX2 must be running the game. For each screen: get there with the buzzers, then press Enter.')
    for label, what in screens:
        input(f'\n[{label}] show {what} ... then press Enter ')
        ctl.save_ref(label)
        print('  saved', label)
    print('\ndone: refs/ is ready for boot_to_game.py')


if __name__ == '__main__':
    main()
