# Seven rounds for eight players

The original game offers only 4 rounds in 8-player games (two buzzer sets, see [PHONE_BUZZERS.md](PHONE_BUZZERS.md),
"Eight players"): **Point Builder, Trigger Finger, Bet It, Final Countdown**. 4-player games have 7. A mod, enabled by
default in the runner, gives 8-player games **the same 7 rounds as the 4-player game**, in the same order. Round names
below are the in-game French names (the game's `GameSetup` type is given alongside):

| # | Round (on screen) | Type (`GameSetup`) | At 8 players |
|---|---|---|---|
| 1 | Accumul' points | `PointBuilder` | original |
| 2 | Chaud devant | `PassTheBomb` | unchanged: the bomb goes to the next seat, then at random after an explosion (scripts already written for 8) |
| 3 | Réflex-o-quiz | `FastestFingerFirst` | unchanged (`AmDoing8PlayerGame` branches already present) |
| 4 | Entartage | `PieFight` | unchanged: the target rotates over the eight podiums, the winner stops it with the buzzer (already written for 8) |
| 5 | Rapid-o-buzzer (point stealing) | `PointStealer` | **adapted** (see below) |
| 6 | Faites vos jeux | `BetIt` | original |
| 7 | Sprint final | `FinalCountdown` | original (final, argument 8) |

`TriggerFinger` (Contre-la-montre) drops out of the 8-player plan, as it is absent from the 4-player plan.

## Method: file override, nothing is modified on disk

- **Runtime** (`ps2_mod_overlay.cpp`, `runtime/ps2_mod_overlay.h`): `PS2X_MOD_DIR` lists directories (separated by `:`
  or `;`, relative to the disc root `disc/`) whose files replace the disc files with the same path, case-insensitively,
  both when opened through `sceCdSearchFile` (LBN reads) and through fio's `cdrom0:`. Runner default (`main.cpp`):
  `mods/8p_all_rounds`; a missing directory is ignored (log `[mod] overlay … absent`), a replaced file is logged once
  (`[mod] SCRIPTS.PAK <- …`). The `disc/mods` directory is excluded from the CD file name index.
- **Generator** `tools/mods/8p_all_rounds.py`: reads `disc/SCRIPTS.PAK` (never modified) and writes a complete
  `SCRIPTS.PAK` in `disc/mods/8p_all_rounds/` (with `mod.json`: fingerprints of the source PAK and of the tool).
  `tools/h build` runs it and regenerates only if either changed. Manual command: `python3 tools/mods/8p_all_rounds.py`
  (`--force` to regenerate). Dependencies: the modkit (`../modding/modkit` or `$BUZZ_MODKIT`:
  `buzz_iso_tool.parse_pak/build_pak`, `clu_disasm.emit_lua`, `third_party/unluac.jar`, see `modding/modkit/third_party/README.md`), Java, optionally `luac5.1`
  (syntax check). No game data or script is in Git: only the tool, which makes targeted replacements and stops if the
  expected structure is missing.
- Replacements, in Lua text (the game accepts a text `.clu`, as for `build_content.py`):
  - `GameSetup` and `RoundSetup` (`P01PackGame8p`): the plan of each `X8p` (`Max8Players`) becomes that of `X4p`;
  - `RoundSetup`: a game type only plays themes that have `AddRound` lines under its name; the `X4p` lines of the 4
    missing rounds are copied under `X8p` (same question packs `p0001sNN_…`, numbers after the highest): 240 lines (60
    per round: Zapping 20, five channels 4 each, `P01Pack` 20);
  - `PointStealerRoundStart` (decompiled with unluac): see below.
- **Other discs of the family**: the mod only touches `SCRIPTS.PAK`, shared by the languages of a disc. The generator
  takes the disc directory as argument and checks, for each language found (`<LANG>/<LANG>ROUND.PAK`: `FRA`, or `ESP`
  and `PRT`, pack directory `BOB/SK_FRA/Rounds/FRA/`, `BOB/SK_IBE/Rounds/ESP/`…), that the 80 packs named by the copied
  lines exist; otherwise it writes nothing. `tools/h build` only runs it for the French game; for SCES-55388 (*¿Qué
  Sabes de tu País? / Quem é o Génio Português?*, same ELF), run by hand:
  `python3 tools/mods/8p_all_rounds.py ../games/SCES_553.88/disc` → `../games/SCES_553.88/disc/mods/8p_all_rounds/`
  (likewise for SCES-55423, *Brain of the World*: languages `INE`, `DNK`, `NOR`, directory `BOB/SK_SCA1/`), which the
  runner started from that disc reads by default (`PS2X_MOD_DIR` is relative to the disc directory). The generated
  scripts are identical to the French ones (only `Initialisation`, `Locales` and `<LANG>SpeechInfo` differ in the PAK,
  copied as they are).
- Disable the mod: `PS2X_MOD_DIR=0` (or another directory). Android: the directory is not pushed by `tools/android`
  (copy `disc/mods/` next to the device's disc to enable it); untested.

## Rapid-o-buzzer: point stealing at 8 players

The thief picks a victim with the colour buttons (native judgement `SingleContestantSelectingAContestant`). The game ties
the colour to seat 1 to 4 whatever the thief: **players 5 to 8 could never be stolen from**. This is probably why the
round was missing at 8 players (the other three work unchanged).

Adaptation (only if `AmDoing8PlayerGame()` and the round is `PointStealer`): at the start of the round, right after
`IncludeOtherQuizSupportFiles()`, `Mod8p_InstallPointStealer()` replaces two Lua functions:
- `ShowSelectButtonOnPips` no longer shows the colour buttons of seats 1 to 4;
- `AllowActiveContestantToSelectAnotherContestant` becomes a **rotating target**, like Entartage: the podium of each
  other player lowers in turn (0.4 s), and the thief stops it with the **red buzzer**; the victim becomes the active
  contestant, as after the native choice, and `DoPointStealingInterface` continues (transfer, commentary). Without a
  buzz within 24 s, the current target is taken.
Both functions are reinstalled at the start of each round (the includes redefine them) and call the originals outside
this case. The target icons (`target_4p`, `crosshair`) are not visible on the "score" face of the podiums; the call is
protected by `pcall` (an unprotected `target_4p` froze the script).

Generator test options (in another directory, `--out disc/mods/test`, then `PS2X_MOD_DIR=mods/test`):
`--plan PointStealer,PieFight` (forced 8-player plan), `--no-steal-patch` (original colour choice), `--debug` (20 steps
before accepting the buzzer, to see the rotation; the game's `print` does not reach the log), `--dump DIR`.

## Tested

- Full game on Zapping, 8 random players: the 7 rounds in order (≈ 36 min), rotating-target steals with non-zero scores,
  Final Countdown, winner, return to the menu, no freeze.
- SCES-55388 in Spanish (mod generated by `8p_all_rounds.py ../games/SCES_553.88/disc`, French runner started from that
  disc with `PS2X_MOD_DIR=mods/8p_all_rounds`): "5-8 JUGADORES", Zapping, 6 players, random players: 7 rounds in order in
  ≈ 31 min, winner and return to the menu, no freeze.
- SCES-55423 in English (`8p_all_rounds.py ../games/SCES_554.23/disc`): "5-8 PLAYERS", Quick Start, 6 random players,
  8 min: the bomb round is played with 6 players, no freeze.

## Limitations

- Stealing has only been judged with random players: the rotation covers seats 5 to 8 and the round ends, but the amount
  transferred from a victim in seats 5 to 8 was not read on the podiums.
- The length of 8-player rounds follows the 4-player `AddRound` lines (same number of questions).
- Android, and a game on a channel other than Zapping: untested (same copied lines).
