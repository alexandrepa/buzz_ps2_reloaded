# game/

Put **your own dumps** of the supported discs here. Nothing in this folder is tracked by git, and this repository
never ships game data.

| File the examples read | Disc | Serial |
|---|---|---|
| `game/original.iso` | *Buzz! Le Plus Malin des Français* (PS2, PAL) | SCES-55386 |
| `game/escuela.iso` | *Buzz! Escuela de Talentos* (PS2, PAL, Spain) | SCES-55213 |
| `game/brainworld.iso` | *Buzz! Brain of the World* (PS2, PAL, Europe: English, Danish, Norwegian) | SCES-55423 |
| `game/quesabes.iso` | *Buzz! ¿Qué Sabes de tu País? / Quem é o Génio Português?* (PS2, PAL, Spain + Portugal) | SCES-55388 |

Any file name works: the tools detect the edition from the disc itself (`python3 tools/editions.py detect ISO`).
The examples read these names and write to `out/`; the tests read `BUZZ_ISO_SCES_55386`, `BUZZ_ISO_SCES_55213` and
`BUZZ_ISO_SCES_55388`, `BUZZ_ISO_SCES_55423` (environment variables) and fall back to the files above.
