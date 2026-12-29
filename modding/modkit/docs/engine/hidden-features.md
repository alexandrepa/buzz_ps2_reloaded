# Hidden features, leftovers and modding ideas

Found by decompiling all 406 scripts and scanning the ELF. ✅ = unlocked and validated in-game
([../experiments.md](../experiments.md)), 🔎 = read in the code, not tried yet, 💡 = idea.

## Unlocked with `hidden_modes: true`

| Feature | What was in the way | Status |
|---|---|---|
| **Cheat menu** (red buzzer on the main menu): single-round games (ACCUMUL' POINTS only, …), test of the end-of-game prize sequence | bound only `if not IsFinalBuild()`; single-round games had no themes (`AddRound` rows) and `StopTheClockOnly` shares the game id of `PointBuilderOnly` | ✅ E11, E13, E16 |
| **"AUTRES MODES" menu** (yellow buzzer): TEAM PLAY, PARTIE PERSO, QUICKFIRE QUIZ | `otherModesMenu` is fully defined in `MenuDefinition` but attached to no menu; its title key was missing | ✅ E12 |
| **TEAM PLAY**: team colour, captain, team name | game type `TeamGame` missing; it must use the player mode `Max4PlayersTeamplay` (a string found in the ELF) | ✅ E13 |
| **PARTIE PERSO** (custom game): tick the rounds you want | menu written for Buzz! Music (WallOfSound, NameThatTune…, old 12-argument `AddRound`); the native round list resolves every entry to the first round type; `ClearGameRounds` breaks the game. Rewritten: round list kept in Lua, `AddGamePlanRounds` on an empty-plan `CustomGame` | ✅ E14 |
| **QUICKFIRE QUIZ**: one long Fastest-Finger round of 10–100 questions | the menu calls `AdvancedCapNumberOfRoundIterations` (does not exist on this disc), no `QuickFireQuiz` round type nor package; a Lua global does not survive until the game. Now: round type + package added, one game type per count (`QuickFireQuizMultiplayerGame20`…) selected by the menu | ✅ E15 |

Limits: a second custom game in the same session appends its rounds to the first one; the team, custom-game and
quickfire screens show English texts (`CHOOSE TEAM COLOUR`, `SETUP CUSTOM GAME`, `NUMBER OF QUESTIONS`).

## Present but not tried

| Thing | Notes |
|---|---|
| 🔎 Question browser (`QuestionBrowserGame1P/4P/8P`, `IsQuestionBrowserOn`) | game types exist; rounds skip the host voice in browser mode; no menu entry — handy to review a generated pack |
| 🔎 `PieFightLivesBased` | registered round type using the PieFight assets, never in a plan |
| 🔎 `TopRank` | registered round type with its scripts and text `TOP RANK`, but no asset package |
| 🔎 Debug settings (`ReferenceDebugSettings`) | `ShowRightAnswer`, `SkipFullIntro`, `SkipCharacterSelect`, FPS counter… never included by any script |
| 🔎 `BuzzerTest`, `QuizMasterPadCheckMenu` | buzzer test screens, reachable from the cheat menu code |
| 🔎 Game categories `4PUCQPLAYLIST`, `4PUCQSINGLEROUND`, `4PUCQMULTIROUND`, `4PNETWORK` | strings in the ELF (user-created quizzes / network in other Buzz! versions) |
| 🔎 EyeToy | `BaseStudio_EYETOY_CAMERA.rp2` and `Video.SetVideoTextureSourceToEyeToy` are on the disc |
| 🔎 HotSeat, TimeBuilder | their UI streams (`ui_gui_hotseat`, `ui_gui_timebuilder`) are loaded by the game |

## Leftovers of other Buzz! games (scripts only)

Globetrotter, PointPicker, PopPicker, HitMan, NameThatBand/Tune, HigherLower, QuizMaster, VideoStars, WalkOfFame,
WallOfSound, Snap, Eliminator, LookBeforeYouLeap/Steal, WinnerStaysOn, and the mini-games DuckShoot, WhackABuzz,
HorseRace, FactOrFiction, FindTheLady. Their sets/cameras (`.rp2`) are **not** in `MITEVIRW.PAK`: not playable without
new 3D assets. Character scripts without models: Cleopatra, Cowboy, Joan, Keiko, Layla, Monster, Neptune, Norma,
Pirate, ProfessorAl, Valkyrie, Golden, Gran, Chan.

## Ideas

| Idea | How | Effort |
|---|---|---|
| 💡 Themed formats: Sudden Death (FinalCountdown only), Marathon, Express | `game_plans` + `questions_per_round` in the builder | content only |
| 💡 Single-round games on the channel wheel | put `PointBuilderOnly`… in `RotaryWheelSetup` | small |
| 💡 Scripted quiz (questions in CSV order) | `RoundPlanSequential` instead of `RoundPlanNonAsset` in the `AddRound` rows | small |
| 💡 Fixed answer order (true/false, "all answers are right") | `AnswerOrderUNSHUFFLED` for a round type | small |
| 💡 Handicaps, 3-lives games | `SetGameStartPoints`, `SetContestantNumberOfLives`, `PieFightLivesBased` | small |
| 💡 Your own credits, prize names, menu texts | `Credits.htm` in FRAROUND, `default` string table | small |
| 💡 French texts for the hidden-mode screens | add the missing keys with `locstr_add.py` | small |
| 💡 New host lines | Piper voices for `8xxxxxxxx` ids (different timbre) | medium |
| 💡 TopRank round | package (copy of PointBuilder's) + round files | medium |
| 💡 Mini-games, Globetrotter | need 3D assets (`.rp2`, undocumented) | large |
