# Buzz! modkit

**Make your own Buzz! quiz on the PlayStation 2** — your channels, your themes, your questions with pictures, sound and
video, synthetic voices, your game formats, and the game's hidden modes unlocked. One YAML file in, a bootable ISO out.

> Targets: ***Buzz! Le Plus Malin des Français*** (PS2, PAL, **SCES-55386**, everything below), its Spanish +
> Portuguese sibling ***¿Qué Sabes de tu País? / Quem é o Génio Português?*** (**SCES-55388**, one disc, two
> languages, everything but voices), ***Buzz! Brain of the World*** (**SCES-55423**, international English, Danish,
> Norwegian on one disc, everything but voices) and ***Buzz! Escuela de Talentos*** (PS2, PAL, Spain, **SCES-55213**, question
> editing). Bring your own dump; this repository contains no game data. Other discs: [CONTRIBUTING.md](CONTRIBUTING.md).

```yaml
channels:
  BestOf:
    name: "CHAÎNE BEST OF"
    themes: [p0001s1, retro_games]
themes:
  retro_games:
    name: "JEUX VIDÉO"
    template: p0001s18
    questions: retro_games.csv          # question;correct;wrong1;wrong2;wrong3;media(.png/.mp3/.mp4)
hidden_modes: true                       # cheat menu, TEAM PLAY, PARTIE PERSO, QUICKFIRE QUIZ
```

```bash
python3 tools/content_builder/build_content.py my_quiz.yaml   # ~30 s → out/my_quiz.iso, audited
```

## What you can do

| | Feature | Validated in-game |
|---|---|---|
| 📺 | Add, remove, reorder and rename **channels** on the wheel | ✅ |
| 🗂️ | Any number of **themes** per channel; rename the original ones | ✅ |
| ❓ | New themes with **any number of questions** (4 … 400) from a CSV | ✅ |
| 🖼️ | **Picture questions** (new frames appended to the game's picture atlas) | ✅ |
| 🔊 | **Sound questions** and 🎬 **video questions** from `.mp3` / `.mp4` | ✅ |
| 🧩 | The **"which of these pictures" round** (pointstealer) generated from your pictures | ✅ |
| 🗣️ | **Voices** for every question with Piper TTS (or none: the game skips missing voices) | ✅ |
| 🎛️ | Your own **game formats**: rounds and number of questions per round | ✅ |
| 🔓 | **Hidden modes**: cheat menu, real team mode, custom game, quickfire quiz (10–100 questions) | ✅ |

Every line was proven by **playing the ISO automatically in PCSX2** and reading what the game did from its RAM — see
the [experiments log](docs/experiments.md).

## Editions

Each supported disc is described by one data file, [`editions/<family>/<serial>.yaml`](editions/README.md) (PAK paths, QAK
variant, `.adt` encoding, game structure, what the content builder may do). The tools detect the disc from its
`SYSTEM.CNF`; `--edition SERIAL` forces one. A disc may hold several languages (SCES-55388: Spanish and Portuguese,
chosen by the player at start-up): its edition file lists them under `languages:`, a content file picks one with
`language: pt` (or `--language pt`; default: the first). A content file asking for something the edition does not
support is refused with a clear message.

| Edition | Language | Unpack / repack byte-exact | Edit questions of existing packs | Channels, themes, media, voices, hidden modes |
|---|---|---|---|---|
| SCES-55386 *Buzz! Le Plus Malin des Français* | French | ✅ 180 packs | ✅ | ✅ |
| SCES-55388 *¿Qué Sabes de tu País?* / *Quem é o Génio Português?* | Spanish + Portuguese | ✅ 2 × 180 packs | ✅ (native port, in-game, pt) | ✅ but voices (no Spanish/Portuguese Piper voice tested); native port, in-game |
| SCES-55423 *Buzz! Brain of the World* | English (international) + Danish + Norwegian | ✅ 3 × 180 packs | ✅ (native port, in-game, da) | ✅ but voices; native port, in-game (en) |
| SCES-55213 *Buzz! Escuela de Talentos* | Spanish | ✅ 20 packs | ✅ trivia, order, true/false; any count (native port, in-game) | — (no wheel or themes on this disc) |

```yaml
# Escuela de Talentos: replace the 3º Primaria "order" questions, reword one picture question
base_iso: ../../game/escuela.iso
output_iso: ../../out/escuela.iso
packs:
  y3_order: {questions: order.csv}        # question;item1;item2;item3;item4 (right order)
edit_questions: edits.csv                 # id;question;correct;wrong1;wrong2;wrong3 (empty = unchanged)
```

```bash
python3 tools/editions.py list                         # editions and what each supports
python3 tools/editions.py probe unknown_dump.iso       # a new disc: paths, QAK variant, encoding, round trip, YAML
python3 tools/buzz_iso_tool.py unpack dump.iso unpacked/   # every question as CSV (any edition)
```

## What's inside

```
editions/                one YAML per supported disc (paths, variants, structure, features)
tools/content_builder/   the YAML → ISO builder
tools/refresh/           a "2026 edition" of a disc: LLM judge and verifier (tools/refresh/README.md)
tools/analysis/          question packs (resize_pack), UI strings (locstr_add), Lua bytecode (clu_disasm),
                         ISO audit, ELF native-function scanner, script index
tools/*.py               codecs: PAK/ISO, QAK/HST text, RSV pictures & video (PS2 IPU), VGP audio, voices;
                         editions.py (detection, probe), pack_edit.py (questions of existing packs)
tools/pcsx2_harness/     the game plays itself: PCSX2 via PINE + XTest, RAM introspection, freeze detection
ghidra/                  what we know about the stripped ELF (~220 named functions) + headless Ghidra wrapper
examples/                12 ready-to-build recipes (8 French, 2 Spanish, 1 Portuguese, 1 English + Danish)
docs/                    formats, engine internals, hidden features, method
```

## The story, in short

It started with a bug: custom ISOs sometimes **froze forever on an animation**. The ELF was stripped, so the question
pipeline was rebuilt in Ghidra from scratch; then a harness was written so the game could **play itself** in PCSX2 and
catch the freeze. Three sessions later: every picture question froze because picture frames were written 12 bytes off
the alignment the PS2's image decoder requires. Fixed.

Then the question became "how far can this go?". The game turned out to be driven by **406 Lua scripts**, and the ELF
even embeds the Lua compiler — so plain-text scripts run. From there: new channels and themes, packs of any size,
picture/sound/video questions, the picture-answer round (whose images hide in a second atlas, indexed by a field of
the question header), and finally the **hidden menus** left in the retail game: a cheat menu, a team mode, a custom
game and a quickfire quiz that only needed their missing pieces — plus a game-id clash present on the retail disc.

## Documentation

- [Getting started](docs/getting-started.md) · [Content builder reference](docs/content-builder.md) · [Examples](examples)
- [Editions](editions/README.md) · [Contributing a disc or a language](CONTRIBUTING.md)
- [Experiments log (E1–E16, Q1–Q3, B1–B3)](docs/experiments.md) · [Hidden features & ideas](docs/engine/hidden-features.md)
- File formats: [disc & archives](docs/formats/disc-and-archives.md), [questions](docs/formats/questions.md),
  [text](docs/formats/text.md), [pictures](docs/formats/images.md), [video](docs/formats/video.md), [audio](docs/formats/audio.md)
- Engine: [question pipeline & bugs](docs/engine/question-pipeline.md), [Lua scripting](docs/engine/lua-scripting.md),
  [1 390 native functions](docs/engine/lua-functions-reference.md)
- Method: [autonomous play-testing](docs/testing/autonomous-play.md), [reverse engineering](docs/reverse-engineering.md),
  [AGENTS.md](AGENTS.md)

## Requirements

Python 3.10+ (`pip install -r requirements.txt`, in a venv: [getting started](docs/getting-started.md)), ffmpeg; optional: Piper (voices), Java + unluac (hidden modes),
PCSX2 on Linux/X11 (play-testing), Ghidra 12.1 + ghidra-emotionengine-reloaded (reverse engineering).
See [third_party/README.md](third_party/README.md).

## Legal

This repository ships no game files (code, data or media). You need your own legally obtained copy.
*Buzz!* is a trademark of Sony Interactive Entertainment; this project is not affiliated with or endorsed by Sony
or Relentless Software. Licensed under the GNU GPL v3 ([LICENSE](LICENSE)).
