# Content builder — reference

`tools/content_builder/build_content.py` turns **one YAML file + CSV files + your media** into a bootable ISO, then
audits it. Every feature below was validated in-game ([experiments.md](experiments.md)).

```bash
python3 tools/content_builder/build_content.py examples/01_quickstart_new_theme/content.yaml --dry-run   # plan only
python3 tools/content_builder/build_content.py examples/01_quickstart_new_theme/content.yaml             # build
```

A build takes 10–40 s (voices, pictures and clips are encoded once and cached in `tools/content_builder/.cache/`).

**Editions.** The builder detects which disc `base_iso` is (SYSTEM.CNF, see [../editions/README.md](../editions/README.md))
and refuses, with a clear message, the keys that edition does not support. The channel wheel, themes, media, voices,
game plans and hidden modes are features of *Buzz! Le Plus Malin des Français* (SCES-55386); editing the questions of
existing packs ([below](#editing-the-questions-of-existing-packs-any-edition)) works on every edition, including
*Buzz! Escuela de Talentos* (SCES-55213). `python3 tools/editions.py list` prints what each edition supports.

## The YAML file

Paths are relative to the YAML file.

```yaml
edition: SCES-55386                        # optional: checked against the disc (auto-detected when omitted)
language: es                               # a disc with several languages (SCES-55388: es, pt): which one;
                                           # default the first; --language on the command line wins
base_iso: ../../game/original.iso          # your dump of SCES-55386 (never modified)
output_iso: ../../out/my_quiz.iso
output_mod_dir: ../../out/my_quiz_mod/     # optional: the changed PAKs as files (disc overlay, e.g. PS2X_MOD_DIR
                                           # of the native port); output_iso may then be left out

tts:                                       # question voices (Piper). "tts: none" = no voice files
  voice: fr_FR-siwis-medium                # optional: binary, voices_dir (default $PIPER, $PIPER_VOICES)
uppercase: true                            # question/answer texts are upper-cased like the originals
media_duration: 15                         # seconds kept from each sound / video file

channels:                                  # the wheel, in this order (Zapping is always first)
  Music:     {themes: [p0001s1, p0001s2, p0001s3, p0001s4]}
  Knowledge: {name: "CHAÎNE CULTURE", themes: [p0001s9, p0001s10, bretagne]}
  BestOf:                                  # any other key = a new channel
    name: "CHAÎNE BEST OF"
    themes: [p0001s1, p0001s5, bretagne]

themes:
  p0001s1: {name: "ROCK DE LÉGENDE"}       # existing theme: rename only
  bretagne:                                # new theme
    name: "HISTOIRE DE BRETAGNE"
    template: p0001s9                      # existing theme whose round packs give the structure
    questions: themes/bretagne.csv
    pointstealer: themes/bretagne_ps.csv   # optional

game_plans:                                # optional: rounds of every channel game, per player count
  4p: [PointBuilder, FastestFingerFirst, BetIt, FinalCountdown]
questions_per_round:                       # optional
  PointBuilder: 8
hidden_modes: true                         # optional: cheat menu + TEAM PLAY / PARTIE PERSO / QUICKFIRE QUIZ
```

| Key | What it does | How |
|---|---|---|
| `channels` | order of the wheel; a channel left out disappears; 1 to 6+ themes per channel (one theme works, as in `examples/08_no_voice`; with more, the choice screen draws 4) | `RotaryWheelSetup.clu` bytecode (4 parallel lists), `AddRound` rows |
| `channels.<Id>.name` | channel name | key `ChannelName<Id>` in the `default` string table |
| new channel key | e.g. `BestOf` | game types `<Id>Game1p/4p/8p` cloned from Knowledge |
| `themes.<pNNNN>.name` | rename an existing theme | its `SUBJECT_*` key |
| `themes.<new>` | a new theme with any number of questions | 8 round packs `p0001s21…` (`resize_pack`), declared in `PS3RoundPackages`, key `SUBJECT_<ID>` |
| `game_plans` | rounds of the channel games (`1p`, `4p`, `8p`) | `AddGamePlanRounds` in `GameSetup.clu` |
| `questions_per_round` | questions of a round type | `nb` of the `AddRound` rows |
| `hidden_modes` | unlock the hidden modes ([engine/hidden-features.md](engine/hidden-features.md)) | bytecode patch of `MenuDefinition`, rewritten `CustomGameMenu`, `QuickfireQuizSetup`, `RoundPackages`, `RoundTypes` (needs `unluac.jar`) |
| `other_modes_name` | label of the yellow "AUTRES MODES" button | string key `MenuOtherModes` |
| `channels.<Id>.icon` | wheel icon of a new channel (an existing one, e.g. `BM2_RULES_ICONS_PP`) | `ChannelMenuIcons` list |

Round names: `PointBuilder`, `FastestFingerFirst`, `BetIt`, `TriggerFinger` (1 player), `FinalCountdown`,
`PassTheBomb`, `PieFight`, `PointStealer`.

| `edition` | expected edition (serial); `--edition SERIAL` on the command line forces one | `editions/<family>/<serial>.yaml` |
| `language` | language of a multi-language disc (`--language` forces one) | edition `languages:` |
| `other_languages` | `mirror` (default): new themes and names also written into the disc's other languages (shared scripts); `ignore` | |
| `output_mod_dir` | also write every changed PAK under this folder at its disc path (`ESP/ESPROUND.PAK`…) | |
| `packs`, `edit_questions`, `voices`, `voice_files` | change the questions of existing packs (every edition), see below | `tools/pack_edit.py` |

## Question CSV

```
question;correct;wrong1;wrong2;wrong3;media
Quel hérisson bleu est la mascotte de Sega ?;Sonic;Knuckles;Tails;Shadow;
Quelle forme est affichée à l'écran ?;Un cercle rouge;Un carré vert;Un triangle bleu;Une étoile jaune;img/cercle.png
Quel groupe joue ce morceau ?;Nirvana;Oasis;Blur;Muse;sounds/teen_spirit.mp3
De quel film est tiré cet extrait ?;Titanic;Avatar;Alien;Rocky;videos/titanic.mp4
```

UTF-8, `;` separator, optional header line, `#` for comments. The optional `media` column (relative to the CSV) is
typed by its extension:

| Media | Extensions | Goes to |
|---|---|---|
| picture | `.png .jpg .jpeg .bmp .gif .webp` | a new frame of `pics001.rsv` (letterboxed 320×240) |
| sound | `.mp3 .wav .ogg .flac .m4a .aac .opus` | `SONGCLIP.PAK/Sound/1900000.vgp…` |
| video | `.mp4 .avi .mkv .mov .webm .mpg .mpeg` | `VIDFRA.PAK/Videos/1900001.rsv…` (320×240, 25 fps, stereo sound inside) |

- A question with media only goes to rounds whose template has a question of the same media type (pointbuilder,
  fastestfinger, highstakes). Templates: `p0001s1` (Rock) and `p0001s7` have sound + video + pictures; the Culture and
  Sport themes have pictures + video. The other rounds get the text questions (a theme needs at least one).
- The BetIt intro is generated: « CETTE QUESTION PORTE SUR <THEME>. PRÊTS, ALORS MISEZ ! » (edition `texts.betit_intro`:
  « ESTA VA DE <THEME>. ¡HAGAN SUS APUESTAS! » in Spanish, « A PERGUNTA SEGUINTE É SOBRE <THEME>. QUANTO QUERES
  ARRISCAR? » in Portuguese).
- A question keeps the same db id in all its rounds; ids start at 100000, voices at `6000300000`.
- Short themes are fine: the game loops a pack (a 4-question passthebomb played 16 questions).
- Use only characters the original text uses (the audit warns); prefer `"` to `« »`.

## Pointstealer CSV ("which of these pictures…")

```
question;correct_image;wrong1;wrong2;wrong3
LAQUELLE DE CES IMAGES MONTRE UN VOLCAN ?;img/volcan.jpg;img/lac.jpg;img/foret.jpg;img/plage.jpg
```

Without this file, a theme with at least 4 picture questions gets an automatic pointstealer
(« LAQUELLE DE CES IMAGES CORRESPOND À "<correct answer>" ? », wrong pictures taken from the other questions);
otherwise the template's pointstealer is reused.

## A disc with several languages (SCES-55388, SCES-55423)

The content is built for one language (`language:`). The scripts are shared by the languages of the disc, so the new
channels and themes appear in every language: the builder writes the theme packs (pictures, clips) into each
language's PAKs, with the given texts, and voices only in the chosen one; new names (channel, theme, "other modes")
are added to every string table, renames only to the chosen one. Validated in-game with the native port
([experiments.md](experiments.md), Q1–Q3); `voices` is off on this disc until a Spanish or Portuguese Piper voice is
tested. A content file edits one language: to change several, chain the builds (the second content file's
`base_iso` is the first one's output ISO, see [examples/12_brain_world_channel_and_danish](../examples/12_brain_world_channel_and_danish)).

## Original themes (templates and ids)

| Id | Channel | Name |
|---|---|---|
| `p0001s1` | Music | CLASSIQUES DU ROCK |
| `p0001s2` | Music | POT-POURRI MUSIQUE |
| `p0001s3` | Music | TUBES DU GRENIER |
| `p0001s4` | Music | DANCEFLOOR |
| `p0001s5` | TVCinema | JEUNESSE |
| `p0001s6` | TVCinema | POT-POURRI CINÉ & TÉLÉ |
| `p0001s7` | TVCinema | SÉRIES TÉLÉ |
| `p0001s8` | TVCinema | CINÉMA FRANÇAIS |
| `p0001s9` | Knowledge | POT-POURRI CULTURE |
| `p0001s10` | Knowledge | PERSONNALITÉS & ÉVÈNEMENTS |
| `p0001s11` | Knowledge | AUTOUR DE LA FRANCE |
| `p0001s12` | Knowledge | ART & CULTURE |
| `p0001s13` | Sport | STARS DU SPORT |
| `p0001s14` | Sport | SPORTS D'ÉQUIPE |
| `p0001s15` | Sport | POT-POURRI SPORT |
| `p0001s16` | Sport | SPORTS MÉCANIQUES |
| `p0001s17` | Lifestyle | MODE & DESIGN |
| `p0001s18` | Lifestyle | JEUX & JOUETS |
| `p0001s19` | Lifestyle | POT-POURRI MODE DE VIE |
| `p0001s20` | Lifestyle | ALIMENTATION & GASTRONOMIE |

## Editing the questions of existing packs (any edition)

```yaml
packs:                                     # pack name = file name in the rounds PAK, without extension
  y3_trivia_nonasset: {questions: trivia.csv}               # replace the text questions (count may change)
  y3_factfiction: {questions: facts.csv, mode: append}      # keep the originals, add these
  p0001s9_stoptheclock: {questions: culture.csv}            # works on the French disc too
edit_questions: edits.csv                  # change single questions by id, in every pack that holds them
voices: drop                               # drop (default): edited questions point to a voice file that does
                                           # not exist, the game skips it; keep: the old recording stays
uppercase: true
voice_files: voices/                       # a recorded voice per question id: voices/<id>.wav (any audio ffmpeg
                                           # reads) -> new voice id 800000000 + id, the other questions untouched
```

The CSV columns follow the kind of pack (edition file, `structure.pack_kinds`); `;` separator, UTF-8, `#` comments,
optional header line:

| Edition | Pack kind (round files) | `packs` CSV | `edit_questions` CSV |
|---|---|---|---|
| SCES-55213 | trivia (`trivia_nonasset`, `trivia_picture`) | `question;correct;wrong1;wrong2;wrong3` | `id;question;correct;wrong1;wrong2;wrong3` |
| SCES-55213 | order (`order`) | `question;item1;item2;item3;item4` (items in the right order) | `id;…` |
| SCES-55213 | factfiction | `statement;explanation;true\|false` | `id;statement;explanation;true\|false` |
| SCES-55386 | standard (7 rounds) | `question;correct;wrong1;wrong2;wrong3` (the intro is kept) | `id;question;correct;wrong1;wrong2;wrong3` |

- **replace**: media questions (pictures) are kept; each new text question takes the structure *and the id* of an
  original text question picked evenly over the pack (so every subject, category and level keeps questions). More
  questions than the original get new ids (≥ 100000), added to the pack's question index (QAK S7 on SCES-55213).
- **append**: the originals stay, the new questions follow (new ids).
- **edit_questions**: ids come from `buzz_iso_tool.py unpack` (`rounds/<pack>/questions.csv`); an empty cell keeps
  the original text, so a picture question can get a new wording and keep its picture.
- **Derived packs** (edition `structure.derived`): on SCES-55213 `<level>_trivia_all` is exactly
  `trivia_picture` + `trivia_nonasset` (verified byte for byte); it is rebuilt from them after an edit and cannot be
  edited directly.
- On SCES-55213 the true/false answer of a factfiction statement is the S1 question type (5 = fact, 6 = fiction).
- `pointstealer` and `allthatapply` packs (pictures as answers) cannot be edited from a CSV.

Validated on SCES-55213 with the native port (overlay of the disc): `y3_order` reduced from 109 to 8 questions played
in a full *Partida rápida* (3º Primaria), questions shown with their new text and no voice, the picture question
10718 shown with its new wording, the game went on to the end ([examples/09_escuela_edit_questions](../examples/09_escuela_edit_questions)).
On SCES-55386 the same code builds and re-reads the packs (tests); not played in-game yet. On SCES-55388 (Portuguese)
the stop-the-clock packs of the four Canal Conhecimento themes, replaced, were played
([examples/11_portugal_edit_questions](../examples/11_portugal_edit_questions)). Two Portuguese packs
(`p0001s2_pointbuilder`, `p0001s2_fastestfinger`) hold 3 questions without an intro block: their CSV intro cell is
empty (`meta.json` `no_intro`) and must stay empty.

## Limits

- A custom game (PARTIE PERSO) twice in one session appends the second one's rounds.
- The hidden-mode screens keep some English texts.
- New channels reuse an existing wheel icon and set (no new textures: the `.tex` / `.rp2` formats are not documented).
