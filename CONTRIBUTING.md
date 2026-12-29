# Adding a Buzz! disc

Do you have a dump of a PS2 Buzz! game that is not in the table of the [README](README.md) (another country, another
edition)? It will most likely run with the same runtime: you only need to generate its configuration and its **address
profile**, then submit the profile in a pull request. **Never send game data** (ISO, ELF, extracted files, generated
code, game screenshots): only the profile and any tool fixes go into the repository.

## Prerequisites

- Linux x86-64, the packages listed in [`recomp/README.md`](recomp/README.md#requirements) ("Requirements"), `7z`, Python 3 with `numpy`.
- Ghidra 12 with the `ghidra-emotionengine-reloaded` extension (variable `GHIDRA`, default `~/ghidra_12.1.4_PUBLIC`).
- The recompiler and the analyzer built once ([`recomp/README.md`](recomp/README.md#build-and-play), "Build and play", steps 1 to 3).
- **The French game executable** (`recomp/disc/SCES_553.86`) and its map `recomp/port/functions.csv`: this is the
  reference whose addresses are carried over to your disc. Without it the tool cannot generate the profile: open an
  issue with your disc number, and someone who has it will do the transfer.

## Steps (about 15 minutes, 10 of them compiling)

```bash
cd recomp
G=../../games/SCES_XXX.XX                     # a folder outside the repository
mkdir -p $G/disc && (cd $G/disc && 7z x /path/to/GAME.iso)

# 1. Headless Ghidra, function map, stubs (carried over from the French game)
tools/new_game.sh $G
# 2. address profile: 87 names, exit code 1 if a required name is missing; writes games/FAMILY/SCES_XXX.XX.profile
tools/port/profile.py $G/disc/SCES_XXX.XX --family FAMILY --report   # FAMILY: le-plus-malin, schools-quiz or a new one
#    optional, if you hold a licensed RenderWare SDK (not provided, not needed to play): RenderWare names of your ELF through tools/rwsig
#    (see tools/rwsig/README.md) into $G/port, then cross-check:
#    tools/port/profile.py $G/disc/SCES_XXX.XX --symbols $G/port
# 3. native game binary (separate build tree)
BUZZ_GAME_DIR=$G tools/h build --recomp
# 4. run
cd $G/disc && ../../../buzz_ps2_reloaded/recomp/ext/PS2Recomp/out/build-rt-SCES_XXX.XX/ps2xRuntime/ps2EntryRunner "$PWD/SCES_XXX.XX"
```

Each step in detail, the variables, and what remains specific to the French game are in
[`recomp/docs/NEW_GAME.md`](recomp/docs/NEW_GAME.md).

## What to check before the pull request

- `tools/port/profile.py`: all `required` names resolved (the output lists the others); with `--symbols`, no mismatch
  with `rwsig`.
- The game reaches the main menu, then a match: note how far it gets, and what does not work (sound, videos, picture).
- `tools/h test game_profile` passes.

## What the pull request contains

- `recomp/games/<family>/<ELF>.profile` (generated, do not edit by hand);
- one line in the family README (`recomp/games/<family>/README.md`) and in the family table of the root README: name,
  disc, observed state;
- if a tool had to be fixed for your disc: the fix, without breaking the games already supported (`tools/h check` for
  the French game).

If a name does not resolve, or the game stops partway, open an issue instead with the output of
`profile.py --report` and the runner log: that is the interesting case, which shows where editions diverge.
