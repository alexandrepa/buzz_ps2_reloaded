# examples/

Ready-to-build recipes. Each folder has a `content.yaml` reading your dump (`game/original.iso`, SCES-55386,
`game/escuela.iso`, SCES-55213, `game/quesabes.iso`, SCES-55388, or `game/brainworld.iso`, SCES-55423, see [../game/README.md](../game/README.md)) and
writing to `out/`:

```bash
python3 tools/content_builder/build_content.py examples/04_picture_questions/content.yaml
```

| Recipe | What it shows | Proven in |
|---|---|---|
| `01_quickstart_new_theme` | a 7th channel with a new 16-question theme and Piper voices | experiments log, "generated theme" |
| `02_best_of_channel` | a channel made of themes from other channels, a renamed theme | E4, E5 |
| `03_round_sizes` | game plan `[PointBuilder, FastestFingerFirst, BetIt, FinalCountdown]` with 3 / 10 / 2 questions | E6 |
| `04_picture_questions` | picture questions + automatic "which picture" pointstealer | E8, E9 |
| `05_pointstealer_first` | the pointstealer round played first | E9 |
| `06_sound_and_video` | sound and video questions (test media included) | E10 |
| `07_hidden_modes` | cheat menu, TEAM PLAY, PARTIE PERSO, QUICKFIRE QUIZ | E11–E16 |
| `08_no_voice` | a theme without voice files | "no voice" |
| `09_escuela_edit_questions` | *Escuela de Talentos* (SCES-55213): level 3º replaced/extended from CSVs (trivia 743 → 24, order 109 → 8, 4 new true/false statements), a picture question reworded by id | native port, full game |
| `10_espana_new_channel` | *¿Qué Sabes de tu País?* (SCES-55388) in Spanish: a channel « CANAL MODKIT » with a new 12-question theme, one picture question; mirrored into the Portuguese packs | native port, Q1 |
| `12_brain_world_channel_and_danish` | *Buzz! Brain of the World* (SCES-55423): `content.yaml` in English, a channel « MODKIT CHANNEL » with a 12-question theme (one picture), mirrored into Danish and Norwegian; then `content_da.yaml`, built from that ISO, replaces Danish stop-the-clock questions and rewords two by id (one language per content file: chain the builds) | native port, B1–B3 |
| `11_portugal_edit_questions` | the same disc in Portuguese (`language: pt`): stop-the-clock questions of the four Canal Conhecimento themes replaced, two questions reworded by id | native port, Q3 |

All the media in these folders were made for this project (drawn shapes, generated test clips, synthetic voice).
