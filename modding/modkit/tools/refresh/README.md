# refresh — a "2026 edition" of a disc's questions

Bring the questions of an original disc up to date the way the studio would write them today, **without showing
them to the player**: an LLM judges every question, a stronger LLM judges again the kept questions most likely to
have aged, an independent LLM verifies every change, and the content builder applies the accepted ones
(`edit_questions:`). Nobody reads the questions: every tool prints counts only.

Done once on SCES-55386 (*Buzz! Le Plus Malin des Français*, whole disc): 4 668 unique questions, 3 625 editable,
509 changed (14 updated answers, 139 rejuvenated, 356 replaced), played in the native port without a freeze.

## Tools

```
extract.py ISO WORK [--packs GLOB]   every unique question (db id) -> WORK/questions.jsonl, meta.json
refresh.py batch WORK                WORK/judge/in_NN.json + prompt.md (prompts/judge.md filled for the disc)
refresh.py second WORK [--since Y]   WORK/judge2/in_NN.json: kept, text-only questions with a reference year >= Y
refresh.py verify WORK               WORK/verify/in_NN.json: every proposed change, for an independent verifier
refresh.py decide WORK               WORK/edits.csv, decisions.json, voice_todo.json
refresh.py report WORK               counts only: safe to show the player
focus_theme.py                       test helper: every theme plays one theme's packs
```

`refresh.py` holds per disc the prompt values (`GAMES`: title, country, language, year of the original, theme of
each pack prefix) and the date of the edition (`DEFAULTS`). A new disc needs its `GAMES` entry first.

## Procedure

WORK holds every question and answer: keep it outside every repository and never print its content.

1. **Extract.** `python3 tools/refresh/extract.py game/original.iso /path/to/WORK`
   (`--packs 'p0001s13_*'` for a one-theme pilot). Questions whose answers are pictures (`pointstealer`,
   `allthatapply`) are not editable.
2. **Judge.** `refresh.py batch WORK` writes batches of 45; smaller batches (≈ 23) judge better. Each
   `in_NN.json` is judged with `prompt.md` by an LLM **with web search** into `out_NN.json` (`claude -p`, or
   sub-agents of a Claude Code session: one batch per agent, 3 to 5 at a time). The judge must stop rather than
   answer without the web. Check every output is a JSON list with one of the five verdicts per question; redo
   the batches cut by a usage limit (missing or malformed `out_NN.json`): `batch` skips the judged ids.
3. **Second pass.** A first judge (Sonnet) keeps too much. `refresh.py second WORK` selects the kept,
   text-only questions with a reference year ≥ 1995 (362 then 391 on the French disc), judged again by a stronger
   model (Opus) with the same prompt into `judge2/out_NN.json`, which overrides `judge/` for these ids.
4. **Verify.** `refresh.py verify WORK`: every change and the kept time-sensitive questions, without the
   original nor the reason, for an independent verifier (Opus, web search, `prompts/verify.md`) into
   `verify/out_NN.json`. Doubt means refused.
5. **Decide.** `refresh.py decide WORK`: a change is applied only if the verifier accepts it, it passes the form
   checks (length, characters of the disc's encoding, four distinct answers) and it does not duplicate another
   question (same answer and most content words: several judges often pick the same recent reference).
   Otherwise the original stays. For an updated answer the question text is kept, so is its voice.
6. **Voices** (optional). `voice_todo.json` lists the questions whose text changed. Record them yourself, or read
   them with a synthetic voice, as `WORK/voices/<id>.wav`; see "Voices" below for the questions left without one.
7. **Report.** `refresh.py report WORK`: the only output shown to the player.
8. **Build.** `WORK/edition.yaml`:
   ```yaml
   edition: SCES-55386
   base_iso: /path/to/modding/modkit/game/original.iso
   output_mod_dir: /path/to/recomp/disc/mods/edition2026/    # native port overlay (or output_iso:)
   edit_questions: edits.csv
   voices: drop                 # edited questions are silent; keep: they play the old recording, right only if
                                # every question of voice_todo.json has its file in voice_files
   voice_files: voices/         # optional: <id>.wav -> new voice id 800000000 + id
   ```
   `python3 tools/content_builder/build_content.py WORK/edition.yaml`, then reread the written PAKs: every edited
   id with its new texts in every pack, the voice ids, no other question changed.
9. **Play.** Native port: `PS2X_MOD_DIR=mods/edition2026` (`recomp/README.md`, "Play your own questions").

## Rules the judge follows (prompts/judge.md)

- The question is "would the studio write it like this for the 2026 edition?", not only "is it still true".
- Every question is judged by the LLM: no keyword pre-filter (it misses questions).
- Three checks per question: still true today (present tense, records, revised facts), known to the 2026
  audience (20–40 years old), year of the reference. Verdicts: keep, update the answer (same question, original
  voice kept), rejuvenate (same mechanics, recent landmark), replace (new question, same theme and level),
  uncertain (kept).
- Picture and video questions keep their media: only a past tense with a dated landmark, never another subject.
  The judge and the verifier do not see the picture, so the verifier refuses these changes more often.
- Music questions keep their clip as long as the song is still known.

## Voices

The content builder gives an edited question with a file in `voice_files:` a new voice id (`800000000 + id`,
`Sound/68000xxxxx.vgp`), so voice files shared with other questions are never overwritten. Match the disc's voices:
22050 Hz mono, about -15 LUFS. Do not imitate the voice of the host or of any other real person without their consent.

## Limits

- Picture and video questions are judged and verified blind.
- The intro texts of the betting round (`highstakes`) are not judged.
- Only SCES-55386 has a `GAMES` entry; the other discs of the family share its code (see `editions/`).
