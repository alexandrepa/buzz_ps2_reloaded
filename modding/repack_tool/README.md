# buzz_repack_tool

**An open-source modding toolkit for _Buzz!_ on the PlayStation 2.**
Extract a game ISO, edit the questions (text, images, audio, video) and the
category/theme names, then rebuild a fully bootable ISO for real hardware or an
emulator (PCSX2).

> Verified target: **_Buzz! Le Plus Malin des Français_** (SCES-55386).
> The archive/codec layer is byte-exact for that disc — an un-edited
> extract→build cycle reproduces the **identical** ISO (SHA-256 match).

---

## Why this tool is different

Generic PS2 wisdom says "images are TIM2, video is PSS, rebuild with mkisofs".
**None of that is true for this game**, and following it produces a disc that
doesn't boot or shows corrupt media. This toolkit is built on the *actual*,
reverse-engineered formats:

| Asset | Real format used by the game |
|-------|------------------------------|
| Question images | Frames inside `pics001/002/003.rsv` IPU atlases (not TIM2) |
| Question video | `.rsv` clips: per-frame SPU-ADPCM audio + IPU video bitstream, each frame terminated by `00 00 01 B0` |
| Question/clip audio | `.vgp` (Sony VAG ADPCM) |
| Question text & structure | `.qak` / `.hst` / `.hdr` / `.str` / `.adt` inside `.PAK` archives |
| ISO rebuild | In-place extent patching of the original disc (byte-exact), **not** a mkisofs re-master |

These were validated empirically (including in-game on PCSX2), most recently the
mandatory `00 00 01 B0` video-frame terminator without which the IPU player
stalls (frame-by-frame video + audio noise).

## Architecture

Strict separation of concerns (the Core has zero UI dependencies):

```
buzz_repack/
├── core/            # business logic — no UI imports
│   ├── workspace.py # extract ISO -> editable model -> rebuild ISO
│   ├── model.py     # JSON-serialisable data model (Project/RoundPack/Question)
│   ├── native.py    # loader for the vendored, validated codec engine
│   ├── codec/       # archive codec helpers (PAK/QAK/HST/...)
│   ├── media/       # image / audio / video backends (PNG/MP3/MP4 -> native)
│   ├── tts/         # pluggable TTS engines (Piper offline by default)
│   └── _native/     # vendored byte-perfect engine (do not edit by hand)
├── cli/             # command-line front-end (this file's examples)
├── gui/             # PyQt6 desktop dashboard
└── utils/           # external-tool wrappers (ffmpeg/piper), helpers
```

The `_native/` directory holds the reverse-engineered codecs, vendored
unmodified so their proven behaviour is preserved. Everything else is a clean
wrapper around them.

## Install

```bash
git clone <repo> buzz_repack_tool && cd buzz_repack_tool
python3 -m venv .venv && source .venv/bin/activate
pip install -e ".[gui,dev]"        # or: pip install -r requirements.txt
```

External runtime tools (installed separately, not via pip):

- **ffmpeg** — required for all media conversion.
- **piper** + a French voice (`*.onnx`) — optional, for TTS voiceover
  generation. Point the tool at your voices with `PIPER_VOICES=/path/to/voices`.

## Quick start (CLI)

```bash
# 1. Extract an original ISO into an editable workspace
buzz-repack extract "Buzz.iso" myproject/

# 2. Inspect
buzz-repack info myproject/
buzz-repack list myproject/                          # all packs
buzz-repack list myproject/ p0001s1_stoptheclock     # questions in a pack

# 3. Edit question text
buzz-repack set-text myproject/ p0001s1_stoptheclock 0 \
    --question "QUI EST LE PLUS BEAU ?" --intro "PARIEZ !"

# 4. Replace media (auto-converted to the native slot the question uses)
buzz-repack set-media myproject/ p0001s10_pointbuilder 0 --image cover.png
buzz-repack set-media myproject/ p0001s10_pointbuilder 5 --video clip.mp4
buzz-repack set-media myproject/ p0001s2_pointbuilder  3 --audio song.mp3

# 4b. Voiceover: supply your own audio, or synthesise it with Piper TTS
buzz-repack set-voice myproject/ p0001s1_pointbuilder 0 voice.wav
buzz-repack tts       myproject/ p0001s1_pointbuilder 0      # one question
buzz-repack tts       myproject/ p0001s1_pointbuilder        # whole pack
#   (needs piper + a French voice; set PIPER_VOICES=/path/to/voices)

# 4c. Rename a category (channel) or theme (subject) — shown in-game
buzz-repack names        myproject/                        # list current names
buzz-repack set-theme    myproject/ 1  "Légendes du Rock"  # subject 1..20
buzz-repack set-category myproject/ Sport "Sport 2026"     # or index 1..5
#   (empty "" reverts to the original; edits the FRAROUND name table only)

# 5. Rebuild a modded ISO
buzz-repack build myproject/ modded.iso

# Self-test: prove extract+rebuild is byte-identical on your disc
buzz-repack roundtrip "Buzz.iso" /tmp/ws /tmp/out.iso
```

## Quick start (GUI)

```bash
buzz-repack-gui          # or: python -m buzz_repack.gui.app
```

Explorer-style dashboard: a Category → Theme → Question tree on the left, an
editing form on the right (question text, answers, and media linking), plus
Extract / Build actions. Selecting a **Category** or **Theme** node in the tree
shows a Rename panel — the new name is written into the FRAROUND name table at
build and appears in-game.

## Editing model

Extraction produces a human-readable, diff-friendly **JSON workspace** plus an
`assets/` folder. See [docs/SCHEMA.md](docs/SCHEMA.md) for the full schema and
the rationale (why JSON over SQLite/YAML, how round-trip fidelity is
guaranteed, and how media slots are resolved).

## Status / roadmap

- [x] Core: byte-identical ISO extract/rebuild, QAK/HST/PAK codecs
- [x] Editable JSON model + CLI (text + image/audio/video replacement)
- [x] Media backends: image (atlas frame), audio (VGP), video (RSV)
- [x] PyQt6 GUI dashboard (questions, media, voiceover)
- [x] TTS voiceover (Piper) — FRASPEAK mapping solved: `6000{S3[0]:06d}.vgp`
      (0.90 text-length↔duration corr), correct per-sector VGP trailer
      (ADPCM state + `16 01` marker), and `--add-new-voiceovers` re-voices the
      ~20% questions whose voice id has a non-zero high half (QAK S3 col1, see
      docs/SCHEMA.md — they are recorded at the full u32 id) by zeroing col1. In-game ✓
- [x] Category/theme name editing (CLI + GUI) — rewrites the FRAROUND
      `default.str` name table and rebuilds its Huffman pair (`.hdr`/`.hst`)
      byte-exactly; `.ndx` and the ELF/Lua scripts are untouched (they key on a
      hash, not the display text)
- [ ] Pluggable backends for other Buzz! titles (TIM2/PSS)

## Legal

This tool ships **no game data**. You must supply your own legally-obtained
ISO. Modify only games you own. Licensed under **GPL-3.0-or-later** (see
[LICENSE](LICENSE)); PyQt6 is GPL, hence the project license.
