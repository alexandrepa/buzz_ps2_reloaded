# pcsx2_harness — play Buzz! automatically and catch problems

Drives PCSX2 with no human: boots an ISO, walks the menus, plays with two players, logs every question the game loads
(read from RAM) and detects freezes. Full explanation and method: [docs/testing/autonomous-play.md](../../docs/testing/autonomous-play.md).

## Setup (Linux, X11)

1. PCSX2 (the flatpak `net.pcsx2.PCSX2` by default) with **PINE enabled** (Settings > Advanced, slot 28011).
2. Bind the two Buzz! controllers (Settings > Controllers > USB 1: Buzz) to keyboard keys and write them in a JSON file
   for `$BUZZ_KEYMAP`, e.g. `{"p1.red": "r", "p1.blue": "b", "p1.orange": "o", "p1.green": "v", "p1.yellow": "j",
   "p2.red": "1", ...}` (X11 key names). Without it the developer's AZERTY bindings are used.
3. `pip install python-xlib pillow`; `wmctrl` and `zstd` installed.
4. Paths, if not the flatpak defaults: `BUZZ_PCSX2_DIR` (config dir with `snaps/` and `sstates/`), `BUZZ_PCSX2_GAMES`
   (a directory PCSX2 can read; ISOs are hard-linked there), `BUZZ_PCSX2_CMD` (launch command).
5. Record the reference screens once: start the game in PCSX2, then `python3 record_refs.py` and follow the prompts.

## Use

```bash
python3 boot_to_game.py ../../out/quickstart.iso --channel-ups 1   # ~2 min, saves slot 2
python3 autoplay.py --minutes 15 --continue-slot 2 --keep-thumbs    # runs/<date>/events.jsonl, shots/, media_*.png
python3 annotate.py runs/<date> ../../out/quickstart.iso            # runs/<date>/report.txt
```

`python3 pcsx2ctl.py match` shows how far the current screen is from each reference when a boot step is not recognised.
Don't touch the keyboard during a session; never reuse a savestate made with another ISO.
