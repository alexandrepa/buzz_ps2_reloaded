# editions/

One folder per **game family** (same game, same question structure) and in it one YAML file per supported disc
(regional version), named after its serial: `editions/<family>/<SERIAL>.yaml`. The families are the same as
`recomp/games/` of the native port. Every disc-specific fact the tools use lives here; the
code holds no language path. `tools/editions.py` loads them and detects the edition of an ISO from the ELF that
`SYSTEM.CNF` boots (`BOOT2 = cdrom0:\SCES_553.86;1` → `SCES-55386`); `--edition SERIAL` (or `edition:` in a content
file) forces one.

| Family | File | Disc | Language | Supported |
|---|---|---|---|---|
| `le-plus-malin/` — *Buzz! Le Plus Malin des…* (2009) | [SCES-55386.yaml](le-plus-malin/SCES-55386.yaml) | *Buzz! Le Plus Malin des Français* | fr | everything (wheel, themes, media, voices, hidden modes, pack editing) |
| | [SCES-55388.yaml](le-plus-malin/SCES-55388.yaml) | *¿Qué Sabes de tu País?* / *Quem é o Génio Português?* | es, pt (one disc) | everything but voices (same ELF and scripts as SCES-55386) |
| | [SCES-55423.yaml](le-plus-malin/SCES-55423.yaml) | *Buzz! Brain of the World* | en (international English), da, no (one disc) | everything but voices (same code and patched scripts as SCES-55386) |
| `schools-quiz/` — *Buzz! The Schools Quiz* (2008) | [SCES-55213.yaml](schools-quiz/SCES-55213.yaml) | *Buzz! Escuela de Talentos* | es | unpack/repack, pack editing (trivia, order, true/false) |

A new regional version of a known family goes into that family's folder and can usually start from its sibling's
file (same structure, other paths and language); a new family gets its own folder.

## Keys

| Key | Meaning |
|---|---|
| `serial`, `name`, `region`, `language`, `lang_code`, `volume_id` | identity (`lang_code` = the 3-letter code of the disc's paths) |
| `elf` | the boot ELF: the detection key |
| `paks` | role → path on the disc: `rounds` (question packs + `default` string table), `speech` (question voices `Sound/6%09d.vgp`), `clips` (sound-question clips), `media` (picture atlases `Videos/pics00x.rsv`, video questions), `scripts` (`SCRIPTS.PAK`) |
| `unpack` | roles `buzz_iso_tool.py unpack/repack` handle (the folder names are the PAK file stems) |
| `rounds_prefix` | folder of the packs inside the rounds PAK |
| `string_table` | the named-string table (menus, channel and theme names) |
| `text.qak_sections` | QAK variant: 11 or 9 ([docs/formats/questions.md](../docs/formats/questions.md)) |
| `text.adt_encoding` | encoding of the `.adt` files (`cp1252`, `utf-8`) |
| `structure.kind` | `channels` (a wheel of themes) or `levels`…: documentation for humans |
| `structure.pack_pattern` | how pack names are made |
| `structure.rounds` | round file → pack kind |
| `structure.pack_kinds` | kind → `blocks` per question and their `roles` (the CSV columns of `packs:` and of `unpack`) |
| `structure.derived` | packs made of other packs, rebuilt from them after an edit |
| `features` | what `build_content.py` may do with this disc; a key of a content file whose feature is false is refused with a message |
| `tts_voice` | default Piper voice (editions with `voices`) |
| `texts` | texts the content builder writes in the disc's language: `betit_intro` (`{theme}`), `pointstealer_auto` (`{answer}`), `other_modes` |
| `languages` | a disc with several languages: one block per language (ISO 639-1 key; the first is the default) |

## A disc with several languages

SCES-55388 holds Spanish and Portuguese; the player picks the country at start-up. Each language has its own rounds,
speech and media PAKs, folder of packs and string table; the scripts (`SCRIPTS.PAK`) and the clips (`SONGCLIP.PAK`)
are shared. The edition file keeps the shared keys at the top and puts the others under `languages:`:

```yaml
paks: {clips: SONGCLIP.PAK, scripts: SCRIPTS.PAK}     # shared
languages:                                             # the first is the default
  es:
    name: "Buzz! ¿Qué Sabes de tu País?"
    lang_code: ESP
    paks: {rounds: ESP/ESPROUND.PAK, speech: ESP/ESPSPEAK.PAK, media: BOB/SK_IBE/VIDESP.PAK}
    rounds_prefix: BOB/SK_IBE/Rounds/ESP/
    string_table: BOB/SK_IBE/Rounds/ESP/default
    tts_voice: es_ES-davefx-medium
    texts: {betit_intro: "ESTA VA DE {theme}. ¡HAGAN SUS APUESTAS!", ...}
  pt: {...}
```

Language keys are ISO 639-1 codes; quote the ones YAML reads as booleans (`"no"` for Norwegian, on SCES-55423).
Keys allowed in a language block: `name`, `lang_code`, `paks` (merged with the shared ones), `rounds_prefix`,
`string_table`, `tts_voice`, `texts`, `features` (merged). In code: `editions.get('SCES-55388', 'pt')`,
`ed.for_language('pt')`, `ed.languages`, `ed.all_languages()`. Detection is unchanged (`SYSTEM.CNF`); the language
comes from the content file (`language: pt`) or `--language`. `buzz_iso_tool.py unpack` takes every language
(`rounds/es/<pack>/`, `rounds/pt/<pack>/`) or one (`--language`); the audit checks each language.

Because the scripts are shared, a content file that adds themes or channels changes the wheel of **both** languages:
the builder also writes the new theme packs (same texts, no voice) and the new names into the other languages
(`other_languages: mirror`, the default; `ignore` to skip, at the risk of an endless loading screen in the other
language). Renames of existing themes and channels stay in the chosen language.

Adding a disc: [../CONTRIBUTING.md](../CONTRIBUTING.md).
