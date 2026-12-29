# Native port of the PS2 *Buzz!* quiz games

A native PC build of the PS2 *Buzz!* quiz games (RenderWare engine, Relentless Software), produced by **static
recompilation** with [PS2Recomp](https://github.com/ran-j/PS2Recomp). The game's MIPS R5900 code is translated to C++ and
compiled for x86-64. The PS2 hardware is provided by the `ps2xRuntime` runtime (raylib/OpenGL, interpreted IOP, native
services), which this repository carries as patches on top of PS2Recomp.

The reference game is *Buzz! Le Plus Malin des Français* (SCES-55386). Other discs of the same engine run through a small
per-game address profile (see [`games/`](games/README.md) and [`docs/NEW_GAME.md`](docs/NEW_GAME.md)).

No game data is stored in this repository. You need your own disc: the ELF, the extracted files and everything generated
from them stay local.

## Features

- Complete games: menus, all round types, scores, save game, videos, sound, LED screens (IPU decoder).
- **60 Hz** (the game's NTSC mode; `PS2X_NTSC=0` selects PAL 50 Hz).
- **16:9** and borderless full screen by default (`PS2X_WIDESCREEN=0` for 4:3, `PS2X_FULLSCREEN=0` for a window, F11
  toggles).
- **4K output**: the GS is rendered at 4x internal resolution on the GPU and presented through a bounded bicubic filter
  (`PS2X_GS_SCALE`, `PS2X_PRESENT_SIZE=3840x2160`).
- **Up to 8 players**: a second set of buzzers on port 1, the game's "5-8 players" menu, and the seven rounds adapted to 8
  players ([`docs/EIGHT_PLAYER_ROUNDS.md`](docs/EIGHT_PLAYER_ROUNDS.md)).
- **Phone buzzers**: players scan a QR code and use their phone browser as a buzzer, no app needed
  ([`docs/PHONE_BUZZERS.md`](docs/PHONE_BUZZERS.md)). Keyboard, Android gamepads and remote controls work as well.
- Native replacement of the buzzer IOP module, memory card, SPU2 sound, MPEG video, IPU and RenderWare rendering.
- **Android TV** build (experimental, see [`tools/android/README.md`](tools/android/README.md)) and aarch64/armhf
  cross builds ([`tools/arm/README.md`](tools/arm/README.md)).
- Mod support: the runtime overlays files on the disc (`PS2X_MOD_DIR`), which the question modkit and the 8-player rounds
  use without modifying the disc.

Supported discs and their status: [`games/README.md`](games/README.md).

## Requirements

- Linux x86-64, a GPU with OpenGL 3.3 (a software rasterizer is available with `PS2X_GS_GPU=0`), GCC or Clang, CMake,
  Python 3, `7z` (p7zip), ccache (recommended). About 10 GB of free disk: the extracted disc (~2.5 GB), the runtime and its build trees
  (~3 GB) and the generated sources and objects (~2 GB).
- System packages: `libgl1-mesa-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libasound2-dev
  libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev`.
- **Your own copy of the game disc** (an ISO dump).
- Optional: Java and `modding/modkit/third_party/unluac.jar` for the
  [seven rounds at 8 players](docs/EIGHT_PLAYER_ROUNDS.md) (without them the game runs with its original 8-player rounds);
  Ghidra only if you want to regenerate the function map (it is already in `port/functions.csv`).

## Build and play

All commands run from `recomp/`.

```bash
# 1. the runtime: branch ps2recomp-buzz-port of this repository
git clone --branch ps2recomp-buzz-port https://github.com/alexandrepa/buzz_ps2_reloaded.git ext/PS2Recomp

# 2. your disc: its files in disc/, the game executable also in game/
mkdir -p disc game && (cd disc && 7z x /path/to/your/buzz.iso) && cp disc/SCES_553.86 game/

# 3. the recompiler (once, ~1 min)
cmake -S ext/PS2Recomp -B ext/PS2Recomp/out/build -DCMAKE_BUILD_TYPE=Release -DPS2X_BUILD_RUNTIME=OFF \
      -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF && cmake --build ext/PS2Recomp/out/build -j"$(nproc)"

# 4. recompile the game and build the native executable (first time ~8-12 min, then seconds to minutes)
tools/h build --recomp          # later, after a runtime change: tools/h build

# 5. play
cd disc && ../ext/PS2Recomp/out/build-rt/ps2xRuntime/ps2EntryRunner "$PWD/SCES_553.86"
```

`tools/h build` prints one line per step and keeps the full logs in `.h/logs/`. It also prepares what a fresh clone
lacks: the recompiler configuration `port/buzz_ghidra.toml.staging` and the links the runtime build expects
(`ps2xRuntime/include/ps2_recompiled_*.h` → `port/pch/`, `ps2xRuntime/src/runner` → `port/output`).

The steps above are for the reference game, *Le Plus Malin des Français* (SCES-55386). Its Spanish/Portuguese and
international discs and *Escuela de Talentos* use their own folder: see [`docs/NEW_GAME.md`](docs/NEW_GAME.md).

### Play your own questions

Build a quiz with the [modkit](../modding/modkit/README.md), then either:

- **extract the modded ISO** over the original files: `(cd disc && 7z x -aoa ../../modding/modkit/out/my_quiz.iso)`.
  The executable is the same, so no rebuild is needed. This is the simplest way. Do not empty `disc/` first: it also
  holds your memory cards (`mc0/`, `mc1/`) and the 8-player mod (`mods/`). To go back to the original questions,
  extract your original dump the same way.
- or keep the original disc and **overlay the changed files**: set `output_mod_dir:` in your content file, then start
  the runner with `PS2X_MOD_DIR=/path/to/my_quiz_mod`. `PS2X_MOD_DIR` is a list of folders separated by `:`, relative
  to `disc/` unless absolute; for a file present in several folders, **the first folder listed wins**. Setting it
  replaces the default (`mods/8p_all_rounds`); both mods change `SCRIPTS.PAK` when your quiz edits channels, so they
  cannot be combined.

### How the build works

`ext/PS2Recomp/` is the runtime branch `ps2recomp-buzz-port` of this repository (or upstream PS2Recomp plus
`patches/all-changes.patch`, see [`patches/README.md`](patches/README.md)).

`tools/h build --recomp` (`tools/rebuild.sh`) runs `ps2_recomp` into `port/staging`, then `tools/sync_output.py`
writes `port/src_fns/` (one declaration per file, rewritten only when changed) and `port/output/batch_XXXXX.cpp`
(stable batches: functions grouped by 4 KB address blocks). The build uses ccache, no CMake unity build, `-O1 -g1`. A
rebuild without change takes about 30 seconds, a runtime-only fix a few seconds. The runner's precompiled header points
to the stand-ins in `port/pch/`, so changing the function map or the stub list does not recompile every batch.
`BUZZ_BUILD_JOBS` sets the number of parallel jobs (default 8).

The function map `port/functions.csv` comes from a headless Ghidra export (`ExportPS2Functions.java`) completed by
`tools/find_functions.py game/SCES_553.86 port/functions.csv`; regenerate it only if you work on the recompiler itself.

Notes:

- GCC does not enable SSE4.1/AVX2 by default, hence `-march=native`.
- Link-time optimisation is off: the generated code is about 520 MB.
- The runtime logs to `std::cout` without flushing: run with `stdbuf -o0` to keep the log when it is killed.
- `gdb -p` is refused when `ptrace_scope=1`: start the runner under gdb (`gdb -batch -ex run ...`).

The binary also uses compiled VU1 blocks generated from locally recorded microprograms (`port/vu1/`,
`port/vu1_recomp/vu1_blocks.cpp`; `tools/vu1_regen.sh`). They are derived from game data and stay out of Git. `PS2X_VU1_JIT=0`
selects the VU1 interpreter instead.

## Run

The game starts in full screen. Keyboard buzzers: player *c* is column *c* of the keyboard (blue `1 2 3 4`, orange
`Q W E R`, green `A S D F`, yellow `Z X C V`, red `F1 F2 F3 F4`); players 5 to 8 use `5 6 7 8`, `T Y U I`, `G H J K`,
`B N M ,` and `F5`-`F8`. The phone-buzzer QR code is shown at startup in the top-right corner: `F9` shows or hides it,
and `PS2X_PHONE_QR=0` keeps it hidden until `F9`. `F11` toggles full screen, `F12` shows the debug panel.

### Environment variables for users

| Variable | Default | Effect |
|---|---|---|
| `PS2X_FULLSCREEN` | `1` | `0` opens a window |
| `PS2X_WIDESCREEN` | `1` | `0` selects the 4:3 display type |
| `PS2X_NTSC` | `1` | `0` selects PAL 50 Hz instead of the NTSC mode at 60 Hz |
| `PS2X_GS_SCALE` | `4` | internal resolution multiplier of the GPU renderer |
| `PS2X_PRESENT_SIZE` | window size | presentation size, e.g. `3840x2160` |
| `PS2X_PRESENT_FILTER`, `PS2X_PRESENT_SHARP` | `1`, `0.5` | presentation filter and sharpness |
| `PS2X_TARGET=low` | unset | low-end profile (scale 1, progressive off, hardware linear filtering, 32 MB texture budget) |
| `PS2X_GS_GPU` | `1` | `0` uses the software rasterizer |
| `PS2X_BUZZ_SETS` | `2` | `1` keeps a single set of buzzers (players 1-4) |
| `PS2X_PHONE_BUZZ`, `PS2X_PHONE_PORT` | `1`, `8282` | phone-buzzer server on/off and port |
| `PS2X_PHONE_QR` | `1` | `0`: QR code hidden at startup, `F9` shows it |
| `PS2X_MOD_DIR` | `mods/8p_all_rounds` | directory of files overlaid on the disc; `0` disables it |
| `PS2X_MC_ROOT` | unset | memory card folder to use instead of the default one (e.g. a fresh card for tests) |
| `PS2X_DEBUG_PANEL` | unset | `1` shows the debug panel at start |
| `PS2X_BUZZ_SCRIPT` | unset | scripted buzzer presses, e.g. `"70:p1.orange,80:p2.red"` |

The full list of runtime variables: `grep -rhoE 'getenv\("PS2X_[A-Z0-9_]+' ext/PS2Recomp/ps2xRuntime/src | sort -u`.
Phone-buzzer variables are described in [`docs/PHONE_BUZZERS.md`](docs/PHONE_BUZZERS.md).

## Debugging and diagnostics

- Debug panel (`F12` or `PS2X_DEBUG_PANEL=1`): threads (PC/RA and wait of each guest thread), RPC history and IOP/SIF,
  GS privileged registers, DMA/IO.
- gdb: the runtime is built with `-g1` (no locals), so read arguments from registers. `ctx->r[n]` is at `ctx + 16*n`.
- Control socket (`PS2X_CONTROL=<socket>`): button presses, screenshots, RAM reads, registers; client `tools/dev/ctl.py`.
- Traces: `PS2X_VSYNC_LOG=N` (periodic VBlank, VU and GPU load), `PS2X_WATCH=addr:value`, `PS2X_PC_TRACE=tick`,
  `PS2X_RING_AT=pc`, `PS2X_IPU_LOG=1`, `PS2X_GS_GPU_STATS=1`.
- Reference/verification switches: `PS2X_VU1_EXACT=1` (exact VU1 interpreter), `PS2X_VU1_VERIFY=N` and
  `PS2X_GS_BATCH_VERIFY=N` (compare fast paths against the reference path), `PS2X_GS_GPU_DIAG=<path>` (dump GPU targets on
  `touch <path>`).
- Capture of the window without touching it: `xwd -id <window> | ffmpeg -i - out.png`.

### Drive the game from a script

Start the runner with a control socket, then send buzzer presses and take screenshots from another terminal:

```bash
cd disc && PS2X_FULLSCREEN=0 PS2X_PHONE_QR=0 PS2X_CONTROL=/tmp/buzz.sock ../ext/PS2Recomp/out/build-rt/ps2xRuntime/ps2EntryRunner "$PWD/SCES_553.86" &
python3 ../tools/dev/ctl.py /tmp/buzz.sock "press p1.blue 200"        # p1..p8, red/blue/orange/green/yellow, ms held
python3 ../tools/dev/ctl.py /tmp/buzz.sock "pshot /tmp/screen.ppm"    # what the window shows
```

`PS2X_PHONE_QR=0` keeps the phone-buzzer QR code from covering the top right of the screenshots.

The menus show each choice in a buzzer colour: press that colour to pick it. Green goes back.

1. **New memory card** (first start, or `PS2X_MC_ROOT` pointing to an empty folder): "no Buzz! data" → `p1.orange`
   (CONTINUER), then the auto-save question → `p1.blue` (OUI).
2. **Intro video**, about 30 s: wait. While it plays, `pshot` answers "no frame captured"; try again a few seconds later.
3. **Menus**: `p1.blue` (JOUER À BUZZ!) → `p1.blue` (2-4 JOUEURS) → `p1.orange` (DÉMARRAGE RAPIDE) reaches the channel
   wheel, where blue and yellow move up and down and red confirms.
4. **Podiums**: each player takes a podium by pressing a **different** colour (`p1.blue`, `p2.orange`, …; red is not
   one of them). With fewer than four players, then press `p1.red`; the first round starts after about 15 s.
   DÉMARRAGE RAPIDE goes straight to the first round; CONFIGURER LA PARTIE first shows character, costume, sound and
   name screens, each confirmed with red by every player.

`PS2X_MC_ROOT=/tmp/mc` starts from an empty memory card. `tools/dev/native_play.py` plays whole games automatically,
but it needs reference screenshots of the menus, which you record yourself (`tools/dev/README.md`).

## Layout

| Path | Content |
|---|---|
| `ext/PS2Recomp/` | PS2Recomp clone, upstream base `e563698`, local branch `buzz-port` (`dee9f96`); runtime changes are also in `patches/all-changes.patch` |
| `game/SCES_553.86` | copy of the game ELF (local, not in Git) |
| `disc/` | the runner's `cdrom0:` root: the ELF plus links to the disc files; `mc0/`, `mc1/` are the memory cards |
| `games/<family>/<ELF>.profile` | address profiles of the other discs of the same engine, see [`games/README.md`](games/README.md) |
| `port/functions.csv` | function map (Ghidra export + `tools/find_functions.py`); `functions_ghidra.csv` is the raw export |
| `port/buzz_ghidra.toml` | PS2Recomp configuration |
| `port/stub_exclusions.txt`, `port/manual_stubs.toml`, `port/analyzer/` | SDK functions linked to the runtime: recognised by `ps2_analyzer`, minus exclusions, plus hand-named ones |
| `port/pch/` | stable headers behind the runner's precompiled header |
| `port/output/`, `port/src_fns/`, `port/r2_fns/` | generated C++ (about 1 GB, not in Git) |
| `patches/` | `all-changes.patch` and the apply notes, see [`patches/README.md`](patches/README.md) |
| `tools/h` | development harness: build, tests, measurements |
| `tools/rebuild.sh`, `tools/sync_output.py`, `tools/configure_stubs.sh`, `tools/merge_stubs.py` | incremental build and stub configuration |
| `tools/find_functions.py` | adds missed function entries (data pointers, `jal`, `lui/addiu`, `jr $ra` boundaries, prologues, vtables) |
| `tools/new_game.sh`, `tools/port/` | build another disc of the same engine, address-profile generator |
| `tools/vu1recomp.cpp`, `tools/vu1_regen.sh`, `tools/vudis.py` | VU1 microprogram recompiler and disassembler |
| `tools/r2/`, `tools/rwnative/`, `tools/rwcap/`, `tools/rwcpu/`, `tools/rwsig/` | generated-code rewriting and native RenderWare rendering, with offline capture/replay tools (see each README) |
| `tools/vu1bench.cpp`, `tools/gsbench.cpp`, `tools/gsgpubench.cpp` (+ `build_*.sh`) | offline benches that replay `PS2X_VU1_SNAP` / `PS2X_GS_SNAP` captures and compare results byte for byte |
| `tools/dev/` | scripted play (`native_play.py`), control socket client, measurement scripts, see [`tools/dev/README.md`](tools/dev/README.md) |
| `tools/mods/8p_all_rounds.py` | generates the 8-player round overlay (run by `h build`) |
| `tools/android/`, `tools/arm/` | Android/Android TV APK build, aarch64 and armhf cross builds |
| `docs/` | `NEW_GAME.md`, `PHONE_BUZZERS.md`, `EIGHT_PLAYER_ROUNDS.md`, `RW_LAYOUT.md`, `MAP.md` (generated source map) |
| `tests/` | offline tests (below) |

## Tests

`tools/h test [filter...]` runs `tests/run_*.sh`; `tools/h check` builds everything, runs the tests and replays the stored
captures. The tests cover:

- recompiler fixes: 128-bit MMI instructions (`run_test_mmi.sh`), FPU conversions;
- GS and GPU: palette cache, PATH3 scheduling, GIF IMAGE2, image uploads, GPU/software equivalence of targets sharing VRAM,
  GS synchronisation (`run_gs_sync.sh gpu` needs a display);
- VU1/VIF: classifiers, fast operands, UNPACK, MPG cache, XGKICK events;
- runtime services: buzzer RPC, game profiles, display aspect, video timing, EE invocation stacks, phone-buzzer core, IPU
  alpha;
- full play: `tests/test_native_play.py` (driver unit tests); `tools/dev/native_play.py` plays a complete game through
  the control socket.

## Known limitations

- Heavy 3D scenes depend on VU1 emulation speed; a modest CPU may not hold 60 Hz everywhere.
- The recompiled binary is large (about 570 MB) and a full build takes about 12 minutes.
- Some other 64-bit translations of PS2Recomp (shifts, `dadd`/`dsub`, MMI) are only tested where the game uses them.
- Blending precision and dithering of 16-bit GPU targets are approximate.
- Android TV is experimental: it reaches the first question on a low-end TV with `PS2X_TARGET=low`, but is not smooth.
- A GPU ring timeout was seen once on an AMD driver after a long session; its cause is not confirmed.
- Only the discs listed in [`games/README.md`](games/README.md) are known to work; each needs its own address profile.
