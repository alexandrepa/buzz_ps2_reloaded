# Recompiling another Buzz! disc (same engine)

Procedure to produce the native binary of another Relentless Buzz! game (same RenderWare engine), without touching the
build of the French game: that one keeps its paths (`port/`, `disc/`, `game/` of the repository) and its build tree
`ext/PS2Recomp/out/build-rt`. Worked example: **Buzz! Escuela de Talentos (Spain), SCES-55213**.

Status for SCES-55213: the address profile (87 names) loads, the game passes the save screens, reaches the main menu (3D
scenery and character correct), then a 4-player quick game (level, themes, characters, board) and plays a 5-minute round
with a bot without freezes or errors. It runs without compiled VU1 blocks (interpreter) and without the 8-player mod
(`PS2X_MOD_DIR=0`). Not verified: sound, question videos, a full game, Android.

## Layout: one directory per game

Outside the repositories (game data never goes in Git), for example `../games/SCES_552.13/`:

| Path | Content |
|---|---|
| `disc/` | `cdrom0:` root of the runner: files extracted from the ISO (`7z x GAME.iso`), including `SYSTEM.CNF` and the ELF |
| `ghidra/` | headless Ghidra project (regenerable) |
| `port/functions_ghidra.csv`, `port/functions.csv` | raw Ghidra export, then completed by `tools/find_functions.py --all-boundaries` |
| `port/buzz_ghidra.toml.bak_ghidra_only` | PS2Recomp configuration as the Ghidra export writes it (49 syscall stubs) |
| `port/analyzer/analyzer.toml` | SDK functions recognised by `ps2_analyzer` (SCE signature database) |
| `port/manual_stubs.toml` | SDK functions named by hand (those of the French game carried over to the game's addresses) |
| `port/stub_exclusions.txt` | optional: otherwise the repository's (names, valid for all games) |
| `port/buzz_ghidra.toml`, `.staging` | final configurations (`tools/configure_stubs.sh`) |
| `port/staging`, `src_fns`, `output`, `r2_fns` | generated C++, as for the French game (`tools/rebuild.sh`) |

## Variables

- `BUZZ_GAME_DIR`: the game directory. Default: the repository, i.e. the French game, paths and behaviour unchanged.
  Read by `tools/h build`, `tools/rebuild.sh`, `tools/configure_stubs.sh`, `tools/r2/r2pass.py`, `tools/rwcpu/gen.py`.
- Build tree: `ext/PS2Recomp/out/build-rt-<game directory name>` (`BUZZ_BUILD` overrides it); `h build` logs go to
  `.h/logs/<directory name>/`.
- Runtime CMake: `-DPS2X_RUNNER_DIR=<game>/port/output` (set by `rebuild.sh` for another game; default
  `ps2xRuntime/src/runner`, the link to the repository's `port/output`).
- Compiled VU1 blocks: `<game>/port/vu1_recomp/vu1_blocks.cpp` if present (`BUZZ_VU1_BLOCKS` overrides it), otherwise the
  empty table `ps2_vu1_blocks_none.cpp`: the VU1 interpreter runs everything. Blocks are indexed by address and
  microcode fingerprint: those of the French game can serve another game, and a block whose fingerprint differs falls
  back to the interpreter (untested).
- What applies only to the French game: the 8-player mod (`tools/mods`, skipped by `h build`) and `tools/rwcpu` (list at
  French addresses: no `rw_cpu_gen.inc` for another game, except with `RWCPU_LIST`).

## Steps

```bash
# 0. recompiler and analyzer (once, see README.md "Build and play", steps 1 to 3)
R=$PWD                              # recomp/ directory of the repository
G=$HOME/buzz-games/SCES_552.13      # working directory of the game, outside the repository (absolute path)
mkdir -p $G/disc && (cd $G/disc && 7z x "/path/GAME.iso")
# 1. headless Ghidra export (≈ 1 min 15), function map, ps2_analyzer, stubs
tools/new_game.sh $G            # --skip-ghidra to keep the existing export
# 2. carry over manual stubs and compare with the French game's list (see below), then
BUZZ_GAME_DIR=$G tools/configure_stubs.sh
# 3. generated C++ and binary (first full build: dependency download, then the whole runtime)
BUZZ_GAME_DIR=$G tools/h build --recomp     # afterwards: BUZZ_GAME_DIR=$G tools/h build
# 4. run (from disc/, like the French game)
cd $G/disc && $R/ext/PS2Recomp/out/build-rt-SCES_552.13/ps2xRuntime/ps2EntryRunner "$PWD/SCES_552.13"
```

`tools/new_game.sh` reads the ELF name from `SYSTEM.CNF`, imports the ELF into Ghidra with language
`r5900:LE:32:default` (extension `ghidra-emotionengine-reloaded`), runs `ExportPS2Functions.java`, fixes `ghidra_output`
(the recompiler reads `functions.csv`, the completed map), then chains `find_functions.py`, `ps2_analyzer` and
`configure_stubs.sh`. The French game reproduces identically this way (same `functions.csv` up to function ends, same 164
stubs).

## Stubs: carrying over and checking

Names set by hand for the French game (`port/manual_stubs.toml`) are carried over by masked fingerprint matching:
`tools/port/profile.py ELF --stubs <game>/port/manual_stubs.toml`, run by `tools/new_game.sh` if the file does not exist.
Then compare the final list with the French game's, carried over the same way: every difference must be explainable.

For SCES-55213 (180 stubs against 164):
- the 152 stubs that `xmatch.txt` carries over are all in the game's list, with the same name and the expected address;
- tiny identical syscall wrappers (`SetGsCrt`, `AddIntcHandler`…`DisableDmac`, ambiguous for fingerprints) are found by the
  Ghidra export itself, at the same offset (`0x3cf3e0` → `0x37ad60`, −`0x54680`);
- `sceWrite` does not exist in the Spanish ELF (after `sceRead`, the code goes straight to the next function of
  `fioGetstat`): nothing to carry over;
- 17 extra `scePad*` functions: the Spanish game links a `libpad` version that the signature database recognises (absent
  from the French ELF); they go to the runtime's native implementations (`Kernel/Stubs/Pad.cpp`). To keep them as guest
  code, add them to `<game>/port/stub_exclusions.txt` (copy of the repository's) and rerun `configure_stubs.sh`.

## What the build does not handle

- Guest addresses that the runtime hooks or reads: the game's address profile (`games/<family>/<ELF>.profile` of the
  repository, next section), to generate with `tools/port/profile.py` before the first run; it does not depend on the
  build.
- `rw_cpu.cpp` includes `src/runner/rw_cpu_gen.inc` by a relative path: another game's binary contains the French game's
  native functions; do not enable `PS2X_RWCPU` for it.
- `PS2X_MOD_DIR` defaults to `mods/8p_all_rounds` (relative to `disc/`): absent from another game's directory.

## Address profile

The runtime has no hard-coded French-game address: every guest address it hooks or reads (Buzz overrides, RenderWare entry
points and variables) has a stable symbolic name, resolved per game.

- **Module**: `ps2xRuntime/src/lib/game_profile.h` (header only: no CMake, included by a few `.cpp` files, never by the
  generated code's headers). `gameprofile::addr("rw.RwCameraShowRaster")` returns the loaded game's address, 0 if it has
  none; `gameprofile::require("PS2X_RWRASTER", {…})` disables a feature with a single message
  (`[profile] PS2X_RWRASTER disabled: rw.X missing from the address profile of SCES_552.13`); `gpOffset(name)` returns the offset
  of a variable read through `$gp`; `OnSelect` rereads variables at each ELF load (scheduler).
- **Reference game** (`SCES_553.86`, entry point `0x100008`): the header's `kDefaults`, no file. Behaviour and
  performance unchanged (same addresses, read once at installation; scheduler hot-path comparisons are against
  variables).
- **Another game**: a text file `name,0xaddress` (`#` comments), chosen at ELF load (`gameprofile::select`, in
  `PS2Runtime::loadELF`, before the overrides): `PS2X_GAME_PROFILE=path`, otherwise `games/<family>/<ELF>.profile` (or
  `<ELF>.profile`) next to the ELF, in the current directory, the executable's, or one of their parents: the runner
  `ext/PS2Recomp/out/build-rt-<game>/ps2xRuntime/ps2EntryRunner` finds `games/`. If the profile has a `game.entry`
  different from the ELF's entry point, it is rejected.
- **Missing name**: 0, and the feature depending on it is disabled (never a hook at a French-game address). **Game without
  a profile**: no addresses; the Buzz overrides (`applyBuzzOverrides`, registered for every ELF) do not apply.
- At launch: `[profile] SCES_553.86: 87 addresses (runtime defaults)` or
  `[profile] SCES_552.13: 87 addresses (…/games/schools-quiz/SCES_552.13.profile)`.

### Names and tool

`tools/port/profile_names.csv` holds the name → French address table, with its use (`requis`: default features or
settings; `debug`: measurements and logs); it must stay identical to `kDefaults` (`tools/port/profile.py
--check-runtime`, run by `tests/run_game_profile.sh`). Families: `game.entry`, `game.gp`; `buzz.*` (video ring, NTSC
display type, render start and end for `PS2X_FPS30`); `rw.*` (names from `port/rw_symbols.csv` and `port/rw_data.csv`
when they exist: PS2All callbacks, bridges, rasters, DMA queue, variables read through `$gp`; otherwise a descriptive
name: `rw.G3xGenericBridgeCallBack`, `rw.G3xSkinAtomicSetup`, `rw.skinGeometryExtOffset`, `rw.gemEnvConstants`,
`rw.g3xColourScales`, `rw.g3xGemColourScales`, `rw._rwDMAForceBufferSwap.loop` and `.loopBranch`).

```bash
tools/port/profile.py ../games/escuela/elf/SCES_552.13 --symbols ../games/escuela/port   # -> games/schools-quiz/SCES_552.13.profile
tools/port/profile.py ELF --report      # one line per name (French address -> game address, reason)
```

Method: reference `disc/SCES_553.86` + `port/functions.csv`.
- Code: masked fingerprint of the reference function containing the address (immediates and `j`/`jal` targets masked,
  `$sp` offsets kept; extended to the following code until unique in the reference), searched in the target ELF; the
  address keeps its offset within the function (a 16-instruction prefix is only accepted for a function start).
- Data: the instructions that build it in the reference (`lui` + immediate pair, or `$gp`-relative access), reread at the
  same place in the target function; all values read must agree. `game.gp` comes from crt0's `lui`/`addiu` pair.
- `--symbols`: every `rw.X` present in the target's `rw_symbols.csv` / `rw_data.csv` (`tools/rwsig`) is compared; a
  mismatch leaves the name unresolved.
- An unresolved name is written as a comment (`# non résolu : …`); exit code 1 if a `requis` name is missing.

**SCES_552.13**: 87 of 87 names resolved, 52 of them confirmed by `rwsig` without mismatch; entry point `0x2078c0`, `$gp`
`0x4b9570`. No feature disabled. The French game's profile regenerated by the tool gives exactly the defaults (tested).

To add a name: one line in `profile_names.csv` and in `kDefaults` (same address), the read in the code (`gameprofile::addr`
or `require` at installation, never in a hot path), then regenerate the profiles (`games/*.profile`) and run
`tools/h test game_profile`.

### What still holds French addresses

- `rw_trace_format.h` (`kHooks`, `kNodeDef*`): table of the offline readers (`tools/rwcap`) for French-game captures; the
  runtime hooks the profile's addresses (`rw.` + name). On another game, the text trace names these functions
  `fn_xxxxxx`.
- `SIF.cpp` (`PS2X_SIFDMA_LOG`, `0x161480`–`0x164480`): IOP destination addresses, not EE code.
- `MPEG.cpp`, `IPU.cpp`, `Font.cpp`: addresses of the upstream PS2Recomp code, left as they are for another game.
- `rw_cpu_gen.inc` (`PS2X_RWCPU`, off by default): generated for one game (see above); the `toml` addresses belong to the
  game's build.

## Identical executable: SCES-55388

*Buzz! ¿Qué Sabes de tu País?* (Spain and Portugal, one disc, two languages: `ESP/`, `PRT/`, `BOB/SK_IBE/`) has an ELF
`SCES_553.88` byte-identical to `SCES_553.86` (same build date, 5 February 2009). Nothing to recompile: the French game's
binary (`out/build-rt`) runs it from the disc directory; only the profile is required, because the runtime selects the
profile by ELF name (`games/le-plus-malin/SCES_553.88.profile`, identical to the defaults, generated by
`tools/port/profile.py ELF --family le-plus-malin`). The game asks for the country at startup (blue: España, orange:
Portugal; the console language is not used). Verified: menus, a 4-player quick game in Spanish played 4 minutes with a bot
without freezes, main menu in Portuguese. To compare a new ELF with the French one: `cmp ELF disc/SCES_553.86`.

## Same code, a few bytes different: SCES-55423

*Buzz! Brain of the World* (Denmark, Norway and the international English version: `INE/`, `DNK/`, `NOR/`,
`BOB/SK_SCA1/`, 9 March 2009) has an ELF `SCES_554.23` that differs from `SCES_553.86` by only 30 bytes, all in C++ type
names generated at compile time (`Q278_GLOBAL_$N$d__…Sraaaa` against `…yhbaaa`, same length): identical code and
addresses, and the French game's binary runs it. `cmp -l ELF disc/SCES_553.86 | wc -l` gives that number; `profile.py`
confirms it (87 of 87 names, profile identical to the defaults).

**The profile is required even when the addresses are the French ones**: without a file, the runtime does not install the
engine-specific overrides (`game_overrides.h`). Started without a profile, this disc ran in PAL 50 Hz (the game sets NTSC
640 × 448 display through `buzz.setDisplayType`) and hung after the first video (`VIDEOS/SO/SOINEW.PSS`): without
`buzz.videoRingAdvance`, the player's video ring fills up, because the `sceMpegCbNodata` callback that empties it on PS2
is never called by the native decoder, and the player waits for 4 free bytes to write its end code. With
`games/le-plus-malin/SCES_554.23.profile`: language selection, menus, a 4-player quick game in English played 7 minutes
with a bot without freezes, 7-round 8-player mod (6 players in the bomb round).
