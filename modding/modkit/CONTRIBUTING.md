# Contributing

Thanks for helping! The most useful contribution is **another disc**: another language of a Buzz! quiz that already
works, or another Buzz! game built on the same engine. This page says how to add one, what to check and what to send.

Ground rules (see also [AGENTS.md](AGENTS.md)): never commit game data (ISO, PAK, ELF, scripts, screenshots of the
game, extracted text); every claim comes with its evidence (a byte-exact round trip, a test, an in-game check).

## Add an edition (a disc or a language)

An edition is **one YAML file** in [editions/](editions/README.md), named after the serial (`SLES-12345.yaml`). No code
holds a language path: once the file is right, `unpack`, `repack`, `verify`, the audit and the pack editing of the
content builder work on the new disc.

### 1. Probe the disc

```bash
python3 tools/editions.py probe /path/to/your_dump.iso --out /tmp/proposal.yaml
```

The probe reads `SYSTEM.CNF` (serial), lists the PAKs, finds the rounds PAK (`*ROUND.PAK`), the speech PAK
(`*SPEAK.PAK`), the media PAK (the one holding `Videos/pics001.rsv`), the folder of the packs, the QAK variant (9 or
11 sections), the `.adt` encoding, and tries a **byte-exact round trip of every pack** (decode the Huffman text, the
QAK structure and the `.adt` into CSV + metadata, rebuild, compare). It prints a proposed YAML.

- `byte-exact round trip: N/N packs`: the codecs understand this disc.
- Failures print the pack and the reason. Typical ones: a QAK with another number of sections or another physical
  order of the sections (`buzz_round_codec.LAYOUTS`), another S0 entry size (`S0_FORMAT`), another `.adt` encoding
  or layout (`parse_adt`, `parse_adt_flat`), a number of blocks per question not in `buzz_iso_tool.CSV_COLS`. Add
  the variant to the codec, keep every existing disc byte-exact (tests below), document it in
  [docs/formats/](docs/formats/README.md).

### 2. Write the edition file

Save the proposal as `editions/<family>/<SERIAL>.yaml` and complete it: `name`, `language`, the `structure` (how packs are
named, `rounds` → kind, `pack_kinds` with the role of each text block of a question — read a few questions of
`buzz_iso_tool.py unpack` to name them), `derived` packs if some packs are concatenations of others (check it with
`pack_edit.combine`, byte for byte), and `features`: start with `edit_packs: true` only. The French-only features
(channel wheel, themes, media, voices, hidden modes) rely on that disc's scripts; enable them for another disc only
after checking its scripts and testing in-game.

```bash
python3 tools/editions.py detect your_dump.iso          # finds the new file
python3 tools/buzz_iso_tool.py unpack your_dump.iso unpacked/
python3 tools/buzz_iso_tool.py repack unpacked/ your_dump.iso out/repacked.iso
python3 tools/buzz_iso_tool.py verify your_dump.iso out/repacked.iso       # IDENTICAL ✓
```

### A disc with several languages

If the probe finds several `*ROUND.PAK` (e.g. `ESP/ESPROUND.PAK` and `PRT/PRTROUND.PAK`), it proposes a `languages:`
block: one entry per language with its PAKs (rounds, speech, media), folder of packs and string table; shared PAKs
(scripts, clips) stay at the top ([editions/README.md](editions/README.md#a-disc-with-several-languages)). Give each
language its `texts` (the BetIt intro, the automatic pointstealer question, the "other modes" label: copy the style
of the disc's own intros, use only characters its text already uses) and a `tts_voice`. Check that the round trip
holds for every language and test at least one recipe per language in-game: a language is chosen with `language:` in
the content file or `--language`.

Compare the disc's scripts with those of a known sibling (`SCRIPTS.PAK`, file by file): when the scripts the builder
patches (`RoundSetup`, `GameSetup`, `RotaryWheelSetup`, `PS3RoundPackages`, `MenuDefinition`, `CustomGameMenu`,
`QuickfireQuizSetup`, `RoundPackages`, `RoundTypes`) are identical, the sibling's features can be tried on the new
disc. SCES-55388 differs from SCES-55386 only by `Initialisation.clu`, `Locales.clu` and the `<lang>SpeechInfo.clu`.

### 3. Test

```bash
BUZZ_ISO_SCES_55386=... BUZZ_ISO_SCES_55213=... BUZZ_ISO_SCES_55388=... BUZZ_ISO_SCES_55423=... python3 -m pytest -q tests
```

`tests/test_offline.py` round-trips every pack of every dump it is given (codec and `pack_edit`), checks the
detection, edits packs and reads them back. Add your serial to `ISOS` there (variable `BUZZ_ISO_<SERIAL>`; each
language of a multi-language disc in `LANGS`), and a test
of what is special about your disc. Tests skip cleanly when a dump is absent: the suite must pass without any game
data too. The French examples must still give **the same ISOs, byte for byte** (`build_content.py` on
`examples/0*/content.yaml` before and after your change, compare the SHA-256).

### 4. Check in-game

A change of text is only proven when it is seen in the game. Two ways:
- PCSX2 and the harness ([docs/testing/autonomous-play.md](docs/testing/autonomous-play.md)); its RAM addresses are
  those of SCES-55386.
- the native port of this repository (`recomp/`, see its `docs/NEW_GAME.md`): build the content with
  `output_mod_dir:` and run the port with `PS2X_MOD_DIR=<that folder>`: the changed PAKs replace the disc's files.

Put a recognizable marker in the edited questions (`MODKIT: …`), play until one shows, keep the screenshot for
yourself (not in git) and describe it in the pull request.

### 5. Send it

A pull request with the edition file, codec changes if any, tests, the docs (README table of editions, formats if
you found something new), and what you checked in-game. Commit messages explain *why*; no game data.

## Other contributions

- New features of the content builder: describe them as an edition `feature`, refuse them cleanly elsewhere.
- Reverse engineering: names in `ghidra/notes/symbols.tsv` with `[VERIFIED]`/`[INFERRED]` tags.
- Code style: small scripts, a docstring stating the format and the evidence, plain functions, `argparse`.
