# File formats

Everything below was reverse-engineered on **Buzz! Le Plus Malin des Français** (PS2, PAL, SCES-55386) and checked
two ways (other editions: the paths are in `editions/<family>/<serial>.yaml`; *Escuela de Talentos*, SCES-55213, uses the same
formats with a [9-section QAK](questions.md#the-9-section-variant-buzz-escuela-de-talentos-sces-55213) and UTF-8 `.adt`): against the game's code (Ghidra, see [../engine/question-pipeline.md](../engine/question-pipeline.md)) and
in-game (the PCSX2 harness, see [../testing/autonomous-play.md](../testing/autonomous-play.md)).

| Page | What |
|---|---|
| [disc-and-archives.md](disc-and-archives.md) | ISO layout, the `.PAK` archives, how an ISO is rebuilt without re-mastering |
| [questions.md](questions.md) | `.qak` question packs: sections S0–S10, every field, every round type |
| [text.md](text.md) | `.hdr` / `.hst` Huffman text, `.str`, `.adt`, the `default` string table and its key hash |
| [images.md](images.md) | `pics001/002.rsv` picture atlases (IPU frames), picture questions, pointstealer answer pictures |
| [video.md](video.md) | `Videos/1xxxxxx.rsv` clips: per-frame SPU-ADPCM audio + IPU video |
| [audio.md](audio.md) | `.vgp` Sony VAG ADPCM: question voices (FRASPEAK) and song clips (SONGCLIP) |

## Where things live on the disc

| File | Content |
|---|---|
| `SCES_553.86` | the game ELF (MIPS R5900, stripped) |
| `SCRIPTS.PAK` | 406 compiled Lua 5.1 scripts (`Scripts/*.clu`) — they drive the whole game, see [../engine/lua-scripting.md](../engine/lua-scripting.md) |
| `FRA/FRAROUND.PAK` | question packs `BOB/SK_FRA/Rounds/FRA/p0001sNN_<round>.{qak,hdr,hst,str,adt}` + the `default.*` string table |
| `FRA/FRASPEAK.PAK` | voice lines `Sound/6%09d.vgp` (question read aloud), host lines `8xxxxxxxx` |
| `SONGCLIP.PAK` | music clips `Sound/1%06d.vgp` of sound questions |
| `BOB/SK_FRA/VIDFRA.PAK` | video clips `Videos/1%06d.rsv` + picture atlases `Videos/pics001.rsv` (questions), `pics002.rsv` (pointstealer answers), `pics003.rsv` |
| `MITEVIRW.PAK` | 3D sets, characters, cameras (`.rp2` RenderWare streams) |
| `TEXTURES.PAK`, `A2D.PAK`, … | textures, 2D animations, UI |

On SCES-55213: `ESP/ESPROUND.PAK` (packs `BCN/SK_ESP/Rounds/ESP/<level>_<round>.*`, levels `y3`…`y6`, rounds
`trivia_all`, `trivia_nonasset`, `trivia_picture`, `order`, `factfiction`), `ESP/ESPSPEAK.PAK`, `BCN/SK_ESP/VIDEOS.PAK`
(`pics001`…`pics004.rsv`), `BCN/SK_ESP/V_ESP.PAK` and `V_GLOBAL.PAK` (studio videos).

Themes are numbered `p0001s1` … `p0001s20` (4 per channel), each with 8 round files:
`stoptheclock`, `passthebomb`, `piefight`, `highstakes`, `pointstealer`, `finalcountdown`, `fastestfinger`, `pointbuilder`
(and `allthatapply`, which the PS2 game never plays).

| Round type (scripts) | Round file | French name on screen |
|---|---|---|
| PointBuilder | `pointbuilder` | ACCUMUL' POINTS |
| PassTheBomb | `passthebomb` | CHAUD DEVANT |
| FastestFingerFirst | `fastestfinger` | RÉFLEX-O-QUIZ |
| PieFight | `piefight` | ENTARTAGE |
| PointStealer | `pointstealer` | RAPID-O-BUZZER |
| BetIt | `highstakes` | BET IT |
| FinalCountdown | `finalcountdown` | SPRINT FINAL |
| TriggerFinger (1 player) | `stoptheclock` | — |
