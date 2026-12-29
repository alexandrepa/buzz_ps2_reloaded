# Testing the game autonomously

Everything in this toolkit was validated by **playing the game automatically in PCSX2**: no human pressed a buzzer.
An agent (or you) builds an ISO, boots it, plays it, reads what the game is doing from its RAM, and decides from
evidence. This page explains the harness and the method.

```
build_content.py ─► ISO ─► boot_to_game.py ─► savestate "game started"
                                  │
                          autoplay.py (plays, logs every question from RAM, detects freezes)
                                  │
                runs/<date>/events.jsonl + screenshots + freeze savestates ─► verdict
```

## Building blocks (`tools/pcsx2_harness/pcsx2ctl.py`)

| Block | How |
|---|---|
| Control PCSX2 | **PINE** IPC (enable it in PCSX2: Settings > Advanced > PINE, slot 28011): read EE memory, save/load states, status. The flatpak creates its socket in its private `/run`: it is reached through `/proc/<pcsx2 pid>/root/run/user/<uid>/pcsx2.sock` |
| Press buzzers | the Buzz! controllers are bound to keyboard keys in PCSX2; key presses are injected with **XTest** (`python-xlib`) into the PCSX2 window (focused with `wmctrl`). Mapping: `BUZZER_KEYS` / `$BUZZ_KEYMAP` |
| See the screen | the PCSX2 screenshot hotkey (**F8**) writes `snaps/`; the harness waits for the file size to settle before reading it |
| Know where we are | each menu screen is compared to a reference thumbnail (`refs/NN_*.png`, 320×180); character screens are matched on their title band (the default character is random). Record yours once with `record_refs.py` |
| Know what is played | the current question is read from RAM: `question = *(*(*(0x3F5EA4) + 0x70) + 8)`, fields `db_id` +0x08, type +0x18, voice id +0x24, picture frame +0x3A, resource type +0x3C (2 video, 3 picture), id2 +0x44, file index +0x50, index in pack +0x54; the pack name comes from the open round file |
| Where is the CPU | save a state, unzip it (zstd), read `cpuRegs` (PC at +512+32+128+8, RA, SP) and scan the stack for return addresses → map them with Ghidra |

## Scripts

| Script | Does |
|---|---|
| `boot_to_game.py ISO [--channel-ups N] [--solo]` | cold boot → memory-card prompts → main menu → players → channel (N presses from Zapping) → positions → characters → game; saves slot 2 (slot 3 solo) when the game has started |
| `boot_to_menu.py ISO` | cold boot to the main menu, state in slot 5 (to explore menus by hand: `pcsx2ctl.py press p1.yellow`, `pcsx2ctl.py shot`) |
| `autoplay.py --minutes M [--continue-slot 2] [--keep-thumbs]` | plays (random answers, presses red when a screen waits), logs `question`/`round`/`freeze` events, takes 5 screenshots of every picture/video question, on a freeze saves 2 states + registers and reloads the slot |
| `annotate.py RUN ISO` | readable report: question text, round, modified or original, Ghidra names of the sampled PCs |
| `retry_round.py`, `make_round_test_iso.py`, `make_image_test_iso.py`, `patch_pak_iso.py` | force a pack / pictures everywhere to hit a rare case on purpose |
| `record_refs.py` | record the reference screens (the repository ships none) |
| `pcsx2ctl.py` CLI | `launch`, `status`, `shot`, `press`, `question`, `pc`, `save/load`, `ref`, `match`, `quit` |

```bash
cd tools/pcsx2_harness
python3 boot_to_game.py ../../out/quickstart.iso --channel-ups 1      # 1 = last channel of the wheel
python3 autoplay.py --minutes 15 --continue-slot 2 --keep-thumbs       # results in runs/<date>/
python3 annotate.py runs/<date> ../../out/quickstart.iso
```

## The method

1. **One hypothesis, one ISO.** E.g. "a game type only plays themes with `AddRound` rows in its name". Build the
   smallest ISO that tests it (the `examples/` recipes are exactly that).
2. **Choose what proves it** before playing: a db id range (generated questions start at 100000), a pack name, a
   picture frame number, the number of questions in a round, a test card with a number written on it.
3. **Play and watch events as they come** (`events.jsonl`): round changes with their question counts, picture frames,
   freezes. An agent follows the file with a monitor and only reacts to those lines.
4. **Look at the screenshots** of the interesting moments (picture/video questions, the screen at a freeze).
5. **Decide from evidence**, write it down ([../experiments.md](../experiments.md)), and move to the next hypothesis.

Several findings came only from this loop: the unaligned picture atlas (every picture question froze), the missing
package declaration of new round files (infinite loading), pointstealer pictures coming from `pics002`, a Lua global
not surviving from menu to game, the retail game-id clash.

## Reading a freeze

`autoplay.py` reports a freeze when no new question appears for `--freeze-seconds` and the screen does not change.

- PC in the main loop (`0x33A9FC`) = a "logical" freeze: scripts are waiting for something (a package, a file). The
  **last question / pack logged** points to the culprit.
- PC elsewhere: map it (`ghidra/ghidra.sh out.txt dec 0x<pc>`), see [../engine/question-pipeline.md](../engine/question-pipeline.md).
- **False positives:** the end of a game (back to the menus), the winner sequence, a high-score table. Check the screen.

## Rules learnt the hard way

- **Never test a fix from a savestate made with another ISO**: RAM still holds what was read from the old disc.
- **Never rebuild an ISO while PCSX2 has it open** (the file is rewritten in place under the emulator).
- **One harness at a time**: two queued sessions both drive the same window. Wait on a process id, not on a process
  name (`pgrep -f pattern` also matches the shell running it).
- After a game ends, `autoplay.py` keeps pressing buttons in the menus: it may **load data from the memory card** or
  toggle options. Check the memory card files' modification time after a session if you care about your saves, or play
  with a dedicated card.
- The harness types into the PCSX2 window and takes the focus: don't use the keyboard during a session (X11 only).
