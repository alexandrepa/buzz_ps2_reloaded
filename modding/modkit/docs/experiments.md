# In-game experiments log

Every customisation the toolkit offers was first tried as an experiment: one hypothesis, one ISO, one automated play
session in PCSX2 ([testing/autonomous-play.md](testing/autonomous-play.md)), and a verdict read from the game's RAM
(question, pack, db id) and screenshots. Nothing below is "should work": each line was seen working in-game.

## Freeze hunt (before the customisation work)

| | Result |
|---|---|
| Root cause of the "stuck on an animation" freeze | every **picture question** froze because `pics001.rsv` frames were written 12 bytes off the 16-byte alignment the IPU needs ([engine/question-pipeline.md](engine/question-pipeline.md)). Repaired ISOs: 7–16 picture questions and the modified pictures played, no freeze |
| All 8 round types | 186 questions (2 players + solo) on a full custom ISO, no freeze |

## Customisation

| # | Experiment | Verdict |
|---|---|---|
| E1 | `GameSetup.clu` replaced by **plain-text Lua** with a modified plan | ✅ the game compiles and runs text scripts: piefight → pointstealer → finalcountdown played as written |
| E2 | Theme 10 resized to 50 questions, theme 12 to 400 (7 standard rounds, `resize_pack.py`) | ✅ questions played up to #385 (original packs ≤ 199), no freeze |
| E3 | Culture reduced to 2 themes, Sport raised to 6 (`AddRound` rows) | ✅ 2 themes → only 2 buttons on the choice screen; 6 → the game draws 4 of the 6 (added ones played) |
| E4 | New text keys `ChannelNameQuiz` (« CHAÎNE BEST OF »), `SUBJECT_QUIZROCK` (« ROCK DE LÉGENDE ») | ✅ shown on screen (`default.ndx` hash = CRC-32 ^ 0x05432108) |
| E5 | 7th channel "Best of" on the wheel with 4 themes from other channels | ✅ the wheel shows it; the choice screen offers exactly its 4 themes (all 4 wheel lists must be extended) |
| E6 | 4-player plan `[PointBuilder, FastestFingerFirst, BetIt, FinalCountdown]`, 3 / 10 / 2 questions | ✅ exactly 3, 10 and 2 questions, in the plan's order, normal end of game |
| E7 | 6 frames appended to `pics001.rsv` (405 → 411), Culture pictures pointed at them | ✅ test cards "E7 405/406" shown on the studio screen: no 405-frame cap |
| — | A whole theme with **no voice files** (`tts: none`) | ✅ 23 questions, same pace: a missing voice is skipped |
| — | Generated theme JEUX VIDÉO (16 questions, Piper voices) | ❌ first try: infinite loading screen → every round file must be declared in `PS3RoundPackages` → ✅ 39 questions, 6 rounds |
| E8 | Picture questions from a CSV (`media` column, theme « FORMES ET COULEURS ») | ✅ green square / yellow star shown with the right question and answer; 39 questions on 7 rounds; a 4-question pack loops without freezing |
| E9 | Generated **pointstealer** (« LAQUELLE DE CES IMAGES CORRESPOND À "UN CERCLE ROUGE" ? ») | ❌ first try showed the template's pictures (they come from `pics002` block N = S1 0x16, not from S0) → 5-frame blocks appended → ✅ our 4 shapes shown in turn |
| E10 | **Sound** (`.wav`) and **video** (`.mp4`) questions from the CSV | ✅ test clips play on the studio screen (burnt-in timer 0:02 → 0:11), the sound question shows the "MUSIC" screen; 21 questions, no freeze |
| E11 | Cheat menu re-enabled (`IsFinalBuild()` → false in `MenuDefinition`) | ✅ red buzzer → "CHEAT MENU"; single-round games then returned to the menu (see E13) |
| E12 | Hidden `otherModesMenu` attached to the yellow buzzer ("AUTRES MODES") | ✅ TEAM PLAY / PARTIE PERSO / QUICKFIRE QUIZ shown; the modes returned to the menu or had an empty list (see E13–E15) |
| E13 | Why hidden modes returned to the menu: **a game type only plays themes with `AddRound` rows in its name** → Zapping rows copied, `TeamGame` (with `Max4PlayersTeamplay`) declared | ✅ single-round game (12 questions), real team mode (colour, captain, team name; 10 questions) |
| E14 | PARTIE PERSO rewritten for the French rounds (list kept in Lua, `AddGamePlanRounds`, no `ClearGameRounds`) | ✅ ACCUMUL' POINTS + RÉFLEX-O-QUIZ + SPRINT FINAL ticked → exactly those 3 rounds, 14 questions |
| E15 | Real QUICKFIRE QUIZ (round type + package + one game type per count) | ❌ a Lua global lost the count (50+ questions) → game type per count → ✅ 20 chosen = exactly 20 questions, normal end |
| E16 | Retail bug: `StopTheClockOnly` reuses game id 1400 of `PointBuilderOnly` (plans mixed) → free id + own rows only | ✅ ACCUMUL' POINTS only → one round, winner celebration, end of game |

## Another disc: SCES-55388 (Spanish + Portuguese, native port)

Same ELF as SCES-55386, so the native port of this repository plays it (`output_mod_dir:` + `PS2X_MOD_DIR`). Recipes
in `examples/10_espana_new_channel`, `examples/11_portugal_edit_questions`, plus a test content with media and hidden
modes; screenshots kept outside git.

| | Experiment | Result |
|---|---|---|
| Q1 | es: new channel « CANAL MODKIT » + 12-question theme « ESPAÑA MODKIT » (1 picture) | ✅ channel on the « TIPO DE PARTIDA » wheel; 1 player: stop-the-clock round of « MODKIT: » questions; 4 players: five rounds of them, theme name on the studio banner |
| Q2 | es: theme of 4 pictures, 2 sounds, 2 videos, 2 text; plan `[PointStealer, PointBuilder, FastestFingerFirst]`; hidden modes | ✅ automatic « ¿CUÁL DE ESTAS IMÁGENES CORRESPONDE A "UN TRIÁNGULO AZUL"? » with our 4 shapes, then picture, sound and video questions (video clip on the studio screen) in the plan's order; « OTROS MODOS » on the main menu |
| Q3 | pt: stop-the-clock packs of the 4 Canal Conhecimento themes replaced (`packs:`), 2 Sport questions edited by id; hidden modes | ✅ « MODKIT: QUAL É O RIO QUE PASSA EM LISBOA? »… played (Início rápido, Canal Conhecimento); « OUTROS MODOS »; QUICKFIRE QUIZ of 10 questions played to the end, JOGO PERSONALIZADO lists the Portuguese round names |

## Another disc: SCES-55423 (international English, Danish, Norwegian, native port)

Same code as SCES-55386; `examples/12_brain_world_channel_and_danish` (+ `hidden_modes: true` for the test).

| | Experiment | Result |
|---|---|---|
| B1 | en: channel « MODKIT CHANNEL » + 12-question theme « WORLD MODKIT » (1 picture), 4 players | ✅ channel on « SELECT GAME TYPE »; « MODKIT: » questions in Point Builder, Pass the Bomb, Fastest Finger (the picture question with its picture), Pie Fight; « OTHER MODES » on the main menu |
| B2 | da, built from the en ISO: stop-the-clock of the 4 Kundskabskanalen themes replaced, 2 questions edited by id | ✅ mirrored « MODKIT CHANNEL » on the Danish wheel; « MODKIT: HVILKEN Ø ER DANMARKS STØRSTE? »… played (1 player, Kundskabskanalen); « ANDRE SPILTYPER » |
| B3 | no: hidden modes | ✅ « ANDRE SPILLTYPER » → TEAM PLAY / EGENDEFINERT SPILL / QUICKFIRE QUIZ; QUICKFIRE QUIZ of 10 questions to the end, back to the menu |

Reproduce any of them with the matching recipe in [`examples/`](../examples) and the harness.
