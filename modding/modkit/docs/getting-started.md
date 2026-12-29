# Getting started

## 1. What you need

- **Your own dump** of *Buzz! Le Plus Malin des Français* (PS2, PAL, SCES-55386) → `game/original.iso` (a copy or a symlink)
  (or of *Buzz! Escuela de Talentos*, SCES-55213 → `game/escuela.iso`: question editing only, see
  [examples/09_escuela_edit_questions](../examples/09_escuela_edit_questions) and [../editions/README.md](../editions/README.md)).
  No game data is distributed with this project.
- Python 3.10+ and its dependencies (numpy, scipy, pillow, pyyaml), in a virtual environment because recent
  Debian/Ubuntu refuse a system-wide `pip install`:
  `python3 -m venv .venv && . .venv/bin/activate && pip install -r requirements.txt` (run `. .venv/bin/activate`
  again in each new terminal).
- `ffmpeg` (sound and video questions), optionally `luac5.1` (checks generated Lua).
- For question voices: [Piper](https://github.com/rhasspy/piper) and a French voice
  (`fr_FR-siwis-medium.onnx` + `.onnx.json`) → `PIPER=/path/to/piper PIPER_VOICES=/path/to/voices`, or put them in
  `third_party/` ([third_party/README.md](../third_party/README.md)). Without Piper, use `tts: none`.
- For `hidden_modes`: Java + `third_party/unluac.jar`.
- To play-test automatically: PCSX2 on Linux/X11 ([../tools/pcsx2_harness/README.md](../tools/pcsx2_harness/README.md)).

## 2. Build your first ISO

```bash
python3 tools/content_builder/build_content.py examples/01_quickstart_new_theme/content.yaml
```

No Piper yet? Build `examples/08_no_voice/content.yaml` instead: same channel, no voices.

You get `out/quickstart.iso`: the original game plus a 7th channel "CHAÎNE BEST OF" with a new theme "JEUX VIDÉO"
(16 questions with synthetic voices). The build ends with an audit of the ISO.

## 3. Play it

Play it natively on PC with the port in `recomp/` (extract the ISO into `recomp/disc/`, see
[recomp/README.md → Play your own questions](../../../recomp/README.md#play-your-own-questions)), or open
`out/quickstart.iso` in PCSX2 (or burn it — it is larger than a DVD-5 when PAKs had to be moved), choose
*Jouer à Buzz! → 2-4 joueurs*, turn the wheel to the last channel.

## 4. Make it yours

Copy an example, write your questions in a CSV, point the YAML at it: [content-builder.md](content-builder.md).

| Example | Shows |
|---|---|
| `01_quickstart_new_theme` | a new channel with a new theme |
| `02_best_of_channel` | a channel made of themes from other channels + a renamed theme |
| `03_round_sizes` | your own game plan and number of questions per round |
| `04_picture_questions` | picture questions + an automatic "which picture" pointstealer round |
| `05_pointstealer_first` | the pointstealer round played first |
| `06_sound_and_video` | sound and video questions |
| `07_hidden_modes` | cheat menu, TEAM PLAY, PARTIE PERSO, QUICKFIRE QUIZ |
| `08_no_voice` | a theme without voices |
