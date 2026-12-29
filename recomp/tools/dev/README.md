# Measurement and debugging tools (`tools/dev`)

Working directory: `$BUZZ_WORK` (default `/tmp/buzz-dev`) holds logs and the throwaway memory card.
`native_play.py` starts every new test with a blank memory card (`PS2X_MC_ROOT`); `--attach` keeps the card of the
process it takes over. The real save in `disc/mc0` is never touched.

| File | Purpose |
|---|---|
| `run_menu.sh log seconds [VAR=...]` | Runs the runner (`out/build-rt`) with a buzzer script up to the 3D menu and prints the last vsync lines |
| `run_menu2.sh` | Same, with `BIN=` (another executable) and `MCN=` (memory card name, to run two instances in parallel) |
| `bench.sh name seconds [VAR=...]` | Average frames/s during the heavy phase of the menu animation (vu1-pairs/frame > 700k) |
| `threadcpu.sh t0 dt [VAR=...]` | CPU % per runner thread between t0 and t0+dt |
| `perf_menu.py name [--scene channel\|game] [--seconds 35] [--runner PATH] [--hold] [VAR=...]` | Frame-driven navigation, then per-thread CPU, memory/swap and VBlank intervals on the menu or the first question. Temporary memory card; JSON results and a screenshot go to `$BUZZ_WORK/name` (default `/tmp/buzz-dev/performance`). The runner it starts is closed at the end, including on error; `--hold` keeps it after a successful measurement and frees the socket for `native_play.py --attach` (coordinates in `hold.json`). Interrupting the owner closes its runner. |
| `lineprof*.py`, `profres*.py`, `stackres.py` | Resolve `--profile` outputs of vu1bench/gsbench and `PS2X_PROFILE_WALL` profiles (addr2line, nm) |
| `prof.py` | Runs a runner under GDB, samples stacks and terminates the process at the end; it is not a plain profile reader |
| `vu1snaps/` | Real VU1 programs of the 3D menu: `tools/vu1bench vu1snaps/*.bin` |
| `native_play.py` | Automatic full game through the `PS2X_CONTROL` socket (see below) |
| `ctl.py socket cmd...` | Socket commands: `press p1.red 300` (`p1` to `p8`), `shot f.ppm` (native 640 x 448 readback), `pshot /absolute/path.ppm` (composited image, at `PS2X_PRESENT_SIZE` if set), `pfilter F S [A]` (presentation filter, sharpness, FXAA, live), `read ADDR N`, `tick`, `regs`, `trace`, `str ADDR`, `words ADDR N` |
| `phone_client.py [--url http://127.0.0.1:8282/] [--player N] [--token T] [--press red[:ms]]... [--watch S]` | Simulated phone buzzer (the page's protocol, see `docs/PHONE_BUZZERS.md`): takes buzzer N (1 to 8: two buzzer sets by default, `PS2X_BUZZ_SETS=1` for 4; a buzzer stays reserved for 60 s for the token of a client that left, so reuse `--token`), measures the round trip, presses, prints `state` messages (lights). The runner logs `[phone] ... seen by the game X ms after receipt` |
| `fps30_compare.py` | Pacing comparison between two settings (see below) |
| `spu2_compare.py a.raw b.raw` | Compares two `PS2X_SPU2_DUMP` dumps: duration, silent gaps, envelope offset and correlation per 10 s window, levels |
| `spu2_stalls.py runner.log` | For a runner started with `PS2X_SPU2_STALL_LOG=1`, summarizes the AutoDMA guard waits (audio gaps) per PSS video: count, total silence, stale blocks played |
| `ipu/idec.py stream.bin out.png` | Python prototype of the IDEC (tables extracted from `mpeg12data.c`, FFmpeg, LGPL); `ipu_in_*.bin` are captured IPU streams (`PS2X_IPU_LOG=1`) |
| `extract_pcsx2_state.py state.p2s GS.bin` | Extracts the GS block of a PCSX2 ZIP/Zstd save state for `tools/gsinspect.cpp`; does not modify the save |
| `../build_gsinspect.sh`, `../gsinspect.cpp` | Decode textures from native BGD captures and PCSX2 GS states; outputs are game data and stay out of Git |
| `../build_gsstreambench.sh`, `../gsstreambench.cpp` | Measure palette transfers and draws that reuse the same VRAM pages |

## `native_play.py`

```
native_play.py [--solo] [--minutes M] [--freeze-seconds S] [--step-timeout S] [--visual-freeze-seconds S]
               [--freeze-grace-seconds S] [--hold] [--hold-after-game] [--abort-gpu-hang]
               [--stop-at LABEL] [--observe-media-seconds S] [--attach SOCKET PID] [--runner-log PATH] [VAR=...]
```

- Boots to the name entry screens (references: `--refs DIR`, default `$BUZZ_REFS` or `.h/refs/native_wide` (16:9) and
  `.h/refs/native` (4:3); they are screenshots of the game, so you record your own and never commit them. A missing
  reference stops the run and saves the screen as `candidate_<step>.ppm`: check it, convert it to `<step>.png` in the
  references folder and run again), then plays two players, or one with `--solo`, with random answers. Active players are
  validated in red every 4 s (target choice in particular).
- Writes `play_*/events.jsonl` and a screenshot every 5 s. Retries inputs for 120 s before declaring a freeze when no new
  question shows up, records a diagnostic (`hang_pcs`, `hang_walker`), and detects an unchanged image for 180 s.
- `--hold` keeps the game open on a freeze or a boot timeout.
- `--stop-at LABEL` (for example `07_channel_list`) stops at a boot step and keeps the game open.
- `--solo` selects the one-player path of the PCSX2 harness: menus 21-24, no position choice, no player 2 buttons. It
  includes the time-trial rounds that the two-player path does not have. The native references of these screens must be
  checked before the first automated run. `--attach SOCKET PID --solo` also takes over an open solo game.
- `--abort-gpu-hang`: after boot, watches the kernel log and stops only the runner it started if an AMDGPU timeout cites
  exactly its PID, after saving the screenshot, EE RAM and log. This overrides `--hold` in that case only. A failure to
  read the log never triggers a stop. Not usable with `--attach`.
- `--hold-after-game`: recognizes the main menu on three consecutive captures after `finalcountdown` (or `stoptheclock`
  with `--solo`), logs `game_completed`, stops sending input and keeps the process. Early matches pause the buttons so
  that no other game starts. Useful to test attract-mode videos and callback stack reuse afterwards.
- `--observe-media-seconds 25` pauses inputs so images and videos are not skipped by the random buttons; captures and
  question reading continue.
- The top of the menu panel is recognized as soon as it appears, before the button animation ends, so inputs pause at
  once. `menu_candidate` keeps both comparison distances; holding waits for three matching captures.

Resuming a runner whose owner entered `hold` and released the socket:

```bash
BUZZ_WORK=/tmp/buzz-resume python3 tools/dev/native_play.py --attach SOCKET PID \
  --runner-log /path/to/runner.log --minutes 30 --hold
```

Attached mode skips the boot, keeps the memory card and leaves the runner open at the end. The log restarts at question 1.
Interrupting a driver that owns its runner can close the runner too; do not interrupt it just to free the socket.

Navigation to the position screen (stop at `113:p2.orange`), then to character selection (full version):
`PS2X_BUZZ_SCRIPT="14:p1.orange,20:p1.orange,26:p1.blue,74:p1.blue,82:p1.blue,90:p1.blue,98:p1.blue,100:p1.blue,102:p1.red,112:p1.blue,113:p2.orange,122:p1.red,123:p2.red,132:p1.red,133:p2.red,142:p1.red,143:p2.red,152:p1.red,153:p2.red"`.

`gs_snap.bin` (~700 MB) is not kept: regenerate it with `PS2X_GS_SNAP=<tick>` (it depends on the size of the GS structures of the build).

## Pacing comparison

`python3 tools/dev/fps30_compare.py --minutes 15 --n 2 [--a "VAR=..."] [--b "PS2X_FPS30=1"]` plays `native_play.py` in turn
under each setting (folders `$BUZZ_WORK/fps30/{a,b}N`) and prints the time of each screen, the first question and the
median between two questions per round, with the difference; `--dirs A B` rereads games already played. Drawn questions
differ between games: per-round medians vary by +-20 % with identical settings.

## Driver regressions

`python3 tests/test_native_play.py` checks the driver without running the game: frozen image, stuck boot hold, target,
recovery from a late theme choice, bounded recovery and resume without restart.

## Performance notes

Compare binaries with `--runner`, on the same scene and with no build or other game running in parallel. VBlank samples
do not directly measure GPU scanout. `PS2X_VIF_MPG_STATS=1` counts avoided reloads of identical VU1 microprograms. The
overlay panel toggles with F12; F1 remains player 1's red button. The build is limited to eight jobs by default
(`BUZZ_BUILD_JOBS=4 tools/rebuild.sh --no-recomp` lowers it further during a test).
