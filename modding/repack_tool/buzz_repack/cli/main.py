"""Command-line interface for buzz_repack.

A thin wrapper around :mod:`buzz_repack.core`; all real work happens in the
Core so the CLI and GUI stay interchangeable front-ends.

    buzz-repack extract game.iso project/
    buzz-repack info    project/
    buzz-repack list    project/ p0001s1_stoptheclock
    buzz-repack set-text project/ p0001s1_stoptheclock 0 --question "..."
    buzz-repack set-media project/ p0001s1_pointbuilder 3 --video clip.mp4
    buzz-repack build   project/ modded.iso
    buzz-repack roundtrip game.iso /tmp/ws modded.iso     # self-test
"""
from __future__ import annotations

import argparse
import os
import shutil
import sys

from ..core import BuzzError, MediaType, Workspace
from ..core.model import MediaType as _MT


def _progress(msg: str) -> None:
    print(f"  {msg}")


def cmd_extract(a) -> int:
    print(f"Extracting {a.iso} -> {a.workspace} ...")
    ws = Workspace.create_from_iso(a.iso, a.workspace, name=a.name or "",
                                   quiet=not a.verbose)
    nq = sum(len(p.questions) for p in ws.iter_packs())
    print(f"OK: {len(ws.packs)} packs, {nq} questions.")
    if ws.project and ws.project.game_id:
        print(f"Game id: {ws.project.game_id}")
    return 0


def cmd_info(a) -> int:
    ws = Workspace.load(a.workspace)
    nq = sum(len(p.questions) for p in ws.iter_packs())
    print(f"Project : {ws.project.name}")
    print(f"Source  : {ws.project.source_iso}")
    print(f"SHA-256 : {ws.project.source_sha256}")
    print(f"Packs   : {len(ws.packs)}")
    print(f"Questions: {nq}")
    by_type: dict[str, int] = {}
    for p in ws.iter_packs():
        for q in p.questions:
            by_type[q.media.type.value] = by_type.get(q.media.type.value, 0) + 1
    print("Media   : " + ", ".join(f"{k}={v}" for k, v in sorted(by_type.items())))
    voiced = sum(1 for p in ws.iter_packs() for q in p.questions
                 if q.voice.recorded)
    has_slot = sum(1 for p in ws.iter_packs() for q in p.questions
                   if q.voice.vo_id is not None)
    print(f"Voiceover: {voiced} recorded / {has_slot} with a slot "
          f"({nq - has_slot} none)")
    return 0


def cmd_list(a) -> int:
    ws = Workspace.load(a.workspace)
    if not a.pack:
        from ..core.subjects import CHANNEL_ORDER, subject_number
        names = sorted(ws.packs, key=lambda n: (
            CHANNEL_ORDER.index(ws.get_pack(n).chain)
            if ws.get_pack(n).chain in CHANNEL_ORDER else 99,
            subject_number(n) or 99, ws.get_pack(n).round_type))
        for name in names:
            p = ws.get_pack(name)
            print(f"{p.chain:14s} {p.subject_name:28s} {p.round_type:14s} "
                  f"{len(p.questions):4d} q  {name}")
        return 0
    p = ws.get_pack(a.pack)
    print(f"# {p.chain} / {p.subject_name} / {p.round_type} "
          f"({p.pack_name}, bpq={p.bpq})")
    for q in p.questions:
        media = q.media.type.value
        extra = ""
        if q.answer_images:
            media = "imgx4"
            extra = " [pics002 #%s..%s]" % (q.answer_images[0].frame,
                                            q.answer_images[-1].frame)
        elif q.media.type == _MT.PICTURE:
            extra = f" [{q.media.atlas}#{q.media.frame}]"
        elif q.media.clip_id:
            extra = f" [{q.media.clip_id}]"
        vo = "VO" if q.voice.recorded else ("vo?" if q.voice.vo_id else "  -")
        print(f"{q.index:3d} (id {q.db_id}) {media:7s} {vo:3s}{extra}  {q.text}")
    return 0


def cmd_names(a) -> int:
    """List category and theme display names (★ marks a renamed entry)."""
    ws = Workspace.load(a.workspace)
    from ..core.subjects import (CATEGORY_BLOCK, CHANNEL_ORDER, THEME_BLOCK,
                                 channel_index)
    ov = ws.project.loc_overrides if ws.project else {}
    print("Categories (channels):")
    for i, cat in enumerate(CHANNEL_ORDER, 1):
        renamed = "★ " if str(CATEGORY_BLOCK[cat]) in ov else "  "
        print(f"  {renamed}[{i}] {ws.category_name(cat)}")
    print("\nThemes (subjects):")
    for n in range(1, 21):
        renamed = "★ " if str(THEME_BLOCK[n]) in ov else "  "
        print(f"  {renamed}{n:>2}. {ws.theme_name(n):<32s} "
              f"[{CHANNEL_ORDER[channel_index(n)]}]")
    return 0


def cmd_set_theme(a) -> int:
    ws = Workspace.load(a.workspace)
    if not 1 <= a.subject <= 20:
        print("ERROR: subject must be 1..20 (see `names`)", file=sys.stderr)
        return 2
    ws.set_theme_name(a.subject, a.name)
    ws.save()
    print(f"Theme {a.subject} -> {ws.theme_name(a.subject)!r}")
    return 0


def cmd_set_category(a) -> int:
    ws = Workspace.load(a.workspace)
    from ..core.subjects import CATEGORY_BLOCK, CHANNEL_ORDER
    cat = a.category
    if cat not in CATEGORY_BLOCK:
        # accept a 1..5 index or a case-insensitive match too
        if cat.isdigit() and 1 <= int(cat) <= len(CHANNEL_ORDER):
            cat = CHANNEL_ORDER[int(cat) - 1]
        else:
            match = [c for c in CHANNEL_ORDER if c.lower() == cat.lower()]
            if not match:
                print(f"ERROR: unknown category '{a.category}'; one of "
                      f"{CHANNEL_ORDER} (or 1..5)", file=sys.stderr)
                return 2
            cat = match[0]
    ws.set_category_name(cat, a.name)
    ws.save()
    print(f"Category {cat!r} -> {ws.category_name(cat)!r}")
    return 0


def cmd_set_text(a) -> int:
    ws = Workspace.load(a.workspace)
    p = ws.get_pack(a.pack)
    q = p.questions[a.index]
    if a.question is not None:
        q.text = a.question
    if a.intro is not None:
        q.intro = a.intro
    if a.field:
        for fv in a.field:
            k, _, v = fv.partition("=")
            if k not in q.columns:
                print(f"ERROR: unknown field '{k}'; columns: {q.columns}",
                      file=sys.stderr)
                return 2
            q.values[k] = v
    ws.save()
    print(f"Updated {a.pack}#{a.index}: {q.text}")
    return 0


def cmd_set_media(a) -> int:
    ws = Workspace.load(a.workspace)
    p = ws.get_pack(a.pack)
    q = p.questions[a.index]
    kinds = [(a.image, _MT.PICTURE, "images"),
             (a.video, _MT.VIDEO, "video"),
             (a.audio, _MT.AUDIO, "audio")]
    chosen = [(src, mt, sub) for src, mt, sub in kinds if src]
    if len(chosen) != 1:
        print("ERROR: provide exactly one of --image/--video/--audio",
              file=sys.stderr)
        return 2
    src, mt, sub = chosen[0]
    if q.media.type != mt:
        print(f"WARNING: question media type is {q.media.type.value}, "
              f"linking a {mt.value} asset anyway.")
    if not os.path.isfile(src):
        print(f"ERROR: asset not found: {src}", file=sys.stderr)
        return 2
    # copy asset into the workspace and reference it relatively
    dst_dir = ws.asset_subdir(sub)
    os.makedirs(dst_dir, exist_ok=True)
    dst = os.path.join(dst_dir, f"{a.pack}_{a.index}{os.path.splitext(src)[1]}")
    shutil.copyfile(src, dst)
    q.media.type = mt
    q.media.source = os.path.relpath(dst, ws.path)
    ws.save()
    print(f"Linked {mt.value} asset for {a.pack}#{a.index}: {q.media.source}")
    return 0


def cmd_set_answer_image(a) -> int:
    ws = Workspace.load(a.workspace)
    q = ws.get_pack(a.pack).questions[a.index]
    if not q.answer_images:
        print("ERROR: this question has no scrolling answer images "
              "(pointstealer only)", file=sys.stderr)
        return 2
    if not 0 <= a.slot < len(q.answer_images):
        print(f"ERROR: slot must be 0..{len(q.answer_images) - 1} "
              "(0 = correct answer)", file=sys.stderr)
        return 2
    if not os.path.isfile(a.image):
        print(f"ERROR: image not found: {a.image}", file=sys.stderr)
        return 2
    import shutil
    dst_dir = ws.asset_subdir("images")
    os.makedirs(dst_dir, exist_ok=True)
    dst = os.path.join(dst_dir,
                       f"{a.pack}_{a.index}_ans{a.slot}{os.path.splitext(a.image)[1]}")
    shutil.copyfile(a.image, dst)
    q.answer_images[a.slot].source = os.path.relpath(dst, ws.path)
    ws.save()
    frame = q.answer_images[a.slot].frame
    print(f"Linked answer image slot {a.slot} (pics002 #{frame}) for "
          f"{a.pack}#{a.index}")
    return 0


def cmd_set_voice(a) -> int:
    ws = Workspace.load(a.workspace)
    q = ws.get_pack(a.pack).questions[a.index]
    if q.voice.vo_id is None:
        print("ERROR: this question has no voiceover slot", file=sys.stderr)
        return 2
    if not os.path.isfile(a.audio):
        print(f"ERROR: audio not found: {a.audio}", file=sys.stderr)
        return 2
    import shutil
    dst_dir = ws.asset_subdir("speech")
    os.makedirs(dst_dir, exist_ok=True)
    dst = os.path.join(dst_dir, f"{a.pack}_{a.index}{os.path.splitext(a.audio)[1]}")
    shutil.copyfile(a.audio, dst)
    q.voice.source = os.path.relpath(dst, ws.path)
    q.voice.tts.enabled = False
    ws.save()
    print(f"Linked voiceover audio for {a.pack}#{a.index} -> {q.voice.filename}")
    return 0


def cmd_tts(a) -> int:
    ws = Workspace.load(a.workspace)
    pack = ws.get_pack(a.pack)
    targets = pack.questions if a.index is None else [pack.questions[a.index]]
    n = 0
    for q in targets:
        if q.voice.vo_id is None:
            continue
        q.voice.tts.enabled = not a.disable
        q.voice.source = "original"
        if a.voice:
            q.voice.tts.voice = a.voice
        if a.prompt and a.index is not None:
            q.voice.tts.prompt = a.prompt
        n += 1
    ws.save()
    verb = "Disabled" if a.disable else "Enabled"
    print(f"{verb} TTS voiceover for {n} question(s) in {a.pack}.")
    if not a.disable:
        print("Voiceover text defaults to the question text; run `build`.")
    return 0


def cmd_build(a) -> int:
    ws = Workspace.load(a.workspace)
    print(f"Building {a.out} from {a.workspace} ...")
    ws.build(a.out, apply_media=not a.no_media, quiet=not a.verbose,
             progress=_progress, add_new_voiceovers=a.add_new_voiceovers)
    print(f"Wrote {a.out} ({os.path.getsize(a.out):,} bytes)")
    if a.verify and ws.verify_roundtrip(a.out):
        print("Byte-identical to source ISO ✓")
    return 0


def cmd_verify(a) -> int:
    from ..core import native
    return native.iso.cmd_verify(a.iso_a, a.iso_b)


def cmd_roundtrip(a) -> int:
    """Self-test: extract then rebuild and assert byte-identical."""
    ws = Workspace.create_from_iso(a.iso, a.workspace, quiet=True)
    ws.build(a.out, apply_media=False, quiet=True)
    ok = ws.verify_roundtrip(a.out)
    print("ROUND-TRIP " + ("IDENTICAL ✓" if ok else "DIFFERENT ✗"))
    return 0 if ok else 1


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="buzz-repack",
                                description="Mod Buzz! (PS2) ISOs.")
    p.add_argument("-v", "--verbose", action="store_true")
    sub = p.add_subparsers(dest="cmd", required=True)

    e = sub.add_parser("extract", help="extract an ISO into a workspace")
    e.add_argument("iso")
    e.add_argument("workspace")
    e.add_argument("--name", default="")
    e.set_defaults(func=cmd_extract)

    i = sub.add_parser("info", help="show workspace summary")
    i.add_argument("workspace")
    i.set_defaults(func=cmd_info)

    ls = sub.add_parser("list", help="list packs or questions")
    ls.add_argument("workspace")
    ls.add_argument("pack", nargs="?")
    ls.set_defaults(func=cmd_list)

    nm = sub.add_parser("names", help="list category/theme display names")
    nm.add_argument("workspace")
    nm.set_defaults(func=cmd_names)

    stn = sub.add_parser("set-theme", help="rename a theme (subject 1..20)")
    stn.add_argument("workspace")
    stn.add_argument("subject", type=int, help="subject number 1..20 (see names)")
    stn.add_argument("name", help='new theme name (empty "" reverts to original)')
    stn.set_defaults(func=cmd_set_theme)

    scn = sub.add_parser("set-category", help="rename a category (channel)")
    scn.add_argument("workspace")
    scn.add_argument("category", help="canonical category name or index 1..5")
    scn.add_argument("name", help='new category name (empty "" reverts)')
    scn.set_defaults(func=cmd_set_category)

    st = sub.add_parser("set-text", help="edit a question's text")
    st.add_argument("workspace")
    st.add_argument("pack")
    st.add_argument("index", type=int)
    st.add_argument("--question")
    st.add_argument("--intro")
    st.add_argument("--field", action="append",
                    help="raw COLUMN=VALUE (repeatable)")
    st.set_defaults(func=cmd_set_text)

    sm = sub.add_parser("set-media", help="link a media asset to a question")
    sm.add_argument("workspace")
    sm.add_argument("pack")
    sm.add_argument("index", type=int)
    sm.add_argument("--image")
    sm.add_argument("--video")
    sm.add_argument("--audio")
    sm.set_defaults(func=cmd_set_media)

    sai = sub.add_parser("set-answer-image",
                         help="set a pointstealer scrolling answer image")
    sai.add_argument("workspace")
    sai.add_argument("pack")
    sai.add_argument("index", type=int)
    sai.add_argument("slot", type=int, help="0=correct, 1-3=wrong")
    sai.add_argument("image")
    sai.set_defaults(func=cmd_set_answer_image)

    sv = sub.add_parser("set-voice", help="link audio as a question voiceover")
    sv.add_argument("workspace")
    sv.add_argument("pack")
    sv.add_argument("index", type=int)
    sv.add_argument("audio")
    sv.set_defaults(func=cmd_set_voice)

    tt = sub.add_parser("tts", help="enable TTS voiceover for a question/pack")
    tt.add_argument("workspace")
    tt.add_argument("pack")
    tt.add_argument("index", type=int, nargs="?",
                    help="omit to apply to the whole pack")
    tt.add_argument("--voice", help="Piper voice id")
    tt.add_argument("--prompt", help="custom text (single question only)")
    tt.add_argument("--disable", action="store_true")
    tt.set_defaults(func=cmd_tts)

    b = sub.add_parser("build", help="rebuild a modded ISO")
    b.add_argument("workspace")
    b.add_argument("out")
    b.add_argument("--no-media", action="store_true",
                   help="skip media re-encoding (text-only build)")
    b.add_argument("--verify", action="store_true",
                   help="report whether output is byte-identical to source")
    b.add_argument("--add-new-voiceovers", action="store_true",
                   help="also voice originally text-only questions: adds the "
                        "audio file and flips the QAK S3 voiced-flag so the "
                        "game plays it (grows/relocates FRASPEAK — harmless)")
    b.set_defaults(func=cmd_build)

    v = sub.add_parser("verify", help="compare two ISOs by SHA-256")
    v.add_argument("iso_a")
    v.add_argument("iso_b")
    v.set_defaults(func=cmd_verify)

    r = sub.add_parser("roundtrip", help="extract+rebuild self-test")
    r.add_argument("iso")
    r.add_argument("workspace")
    r.add_argument("out")
    r.set_defaults(func=cmd_roundtrip)
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        return args.func(args)
    except BrokenPipeError:
        # downstream pipe closed (e.g. `... | head`); exit quietly
        try:
            sys.stdout.close()
        except Exception:  # noqa: BLE001
            pass
        return 0
    except BuzzError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
