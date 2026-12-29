# The Lua scripts that drive the game

Almost everything you see — menus, the channel wheel, game types, round order, which theme is offered, round intros,
scoring screens — is written in **Lua 5.1** in `SCRIPTS.PAK/Scripts/*.clu` (406 files). The C++ engine only provides
native functions (questions, rendering, sound, IPU…).

## The bytecode, and the good news

- `.clu` = standard Lua 5.1 bytecode with **4-byte float numbers** and **stripped debug info** (no local names).
- The ELF embeds the Lua **compiler**: a `.clu` may contain **plain-text Lua** and the game runs it
  (validated, E1). So editing a script = decompile it, edit the text, put the text back in `SCRIPTS.PAK`.

Tools:

| Tool | Use |
|---|---|
| `tools/analysis/clu_disasm.py` | disassembler; `--calls` lists every call with constant arguments; `--emit-lua` gives back the source of "call list" scripts (GameSetup, RoundSetup, RoundTypes, PS3RoundPackages…); a bytecode writer (`dump_bytes`, `splice_code`/`insert_code` with jump relocation, `set_list_constructor`) for surgical patches — round-trip identical on all 406 scripts |
| [unluac](https://sourceforge.net/projects/unluac/) | full decompiler (functions, loops, conditions); works on the game's files as they are. A few scripts come out with `goto` (Lua 5.2 syntax): readable, not recompilable as is |
| `tools/analysis/elf_script_bindings.py` | lists every native function: 1 165 global (`FUN_002ab7a8(ctx, "Name", handler)`) + 15 `luaL_Reg` tables (`Video` 65, `Icon` 39, `Text` 39, `PackageData`, `CreditSystem`…) |
| `tools/analysis/lua_scripts_index.py` | joins both: per script, functions defined / called, includes, follow-on scripts; per native, its handler and users → JSON |

`luac5.1 -p` checks the syntax of a text script before it goes in the ISO (`build_content.lua_check`).

## How the game chains its scripts

```
FrontEnd1 (init, fonts, packages; IncludeScript('PS3RoundPackages'))
  └─► MainMenuAnimationSetup / MainMenu (menus from MenuDefinition)
        └─ Play ─► ChannelRotarySetup (channel wheel = RotaryWheelSetup)
                     └─► ChoosePositionsAndCharacterSelect
                           └─► game type (GameSetup) → plan of rounds
                                 for each round: RoundTypes → <Round>RoundStart → <Round>Round → PrintRoundScores
                           └─► GameWinSequence (prizes) → EndGame → menu
```

A script hands over with `SetFollowOnScript('Next')`; the Lua state does not keep globals across that boundary
(a value chosen in a menu must travel through the engine, e.g. the game type name — learnt on Quickfire, E15).

## Data scripts (all editable)

| Script | Content | Validated edit |
|---|---|---|
| `GameSetup` | 30 game types (`AddGame`) + plans (`AddGamePlanRounds`) | plans, new channels' games (E1, E5, E6) |
| `RoundSetup` | 720 `AddRound` rows: game type × theme × round, pack file, question plan, number of questions | themes per channel, sizes (E3, E6) |
| `RoundTypes` | 11 round types (`AddRoundType(name, id, start script, answer order, PointsBased/LivesBased, …)`) | new `QuickFireQuiz` type (E15) |
| `RoundPackages` / `PS3RoundPackages` | 3D assets per round type / declaration of every round file | `QuickFireQuiz` package; new themes' files |
| `RoundPlan*` (22) | question order: `RoundPlanNonAsset` (random), `RoundPlanSequential` (pack order), `RoundPlanFirstVideo`… | — |
| `RoundEvents` | events in a round (score display at half-time, comments) | — |
| `ChannelData`, `RotaryWheelSetup` | channels, the wheel (4 parallel lists) | new 7th channel (E5) |
| `MenuDefinition`, `SimpleMenu`, `ToggleMenu` | every menu | hidden menus (E11/E12) |
| `CustomGameMenu`, `QuickfireQuizSetup`, `TeamSelect` | hidden modes | made playable (E13–E15) |
| `CharacterList` + one script per character | 16 characters have models on the disc | — |
| `GameWinSequence`, `Main_Prz*` | end of game, 8 prize models (`pz_*`) | — |
| `ReferenceDebugSettings` | debug switches (`ShowRightAnswer`, `SkipFullIntro`…), never included | — |

## Native functions

1 390 natives, 997 actually called by the scripts. Full list by category with ELF addresses and users:
[lua-functions-reference.md](lua-functions-reference.md). Some that matter for modding:

| Native | Does |
|---|---|
| `AddGame`, `AddGamePlanRounds`, `ClearGameRounds` | game types and plans (`ClearGameRounds` breaks a game on this disc) |
| `AddRound`, `AddRoundType`, `AddRoundTypeForCustomGame` | themes / round types |
| `SetGameTypeName`, `GetGameTypeName`, `AmDoingTeamPlay` | current game |
| `CapNumberOfRoundIterations`, `SetNumberOfRoundIterations` | questions in the current round |
| `IsCurrentRound(name)` | round-specific behaviour in shared scripts |
| `Text.GetTextFromNamedString(key)` | UI strings (`default.ndx`) |
| `Video.RSVStreamOpenMovie/ShowFrame`, `DoStandardMultiplayerRoundSetup('pics002')` | pictures and clips |
| `OpenFixedSpeechIntoSpecificSlot('Host', id)` | host voice lines |
| `IsFinalBuild()` | false in debug builds: gates the cheat menu |

What can be unlocked or built with all this: [hidden-features.md](hidden-features.md).
