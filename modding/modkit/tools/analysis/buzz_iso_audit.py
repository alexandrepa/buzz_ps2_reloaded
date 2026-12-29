#!/usr/bin/env python3
"""
buzz_iso_audit.py — Check a modded Buzz! PS2 ISO against what the game engine expects.

Every check mirrors code verified in SCES_553.86 with Ghidra (see
docs/engine/question-pipeline.md and ghidra/notes/symbols.tsv). PAK paths come from the edition of the
ISO (editions/*.yaml, detected from SYSTEM.CNF, or --edition):

  pak      PAK archives: stored entries only (Pak_ParseCentralDirectory rejects
           compressed ones), added/removed/changed files.
  qak      Field-level diff of changed .qak files.
  text     HST block scan exactly as StrTable_LoadHst_ScanBlocks does it, compared
           with HDR nblocks (mismatch = heap overflow or uninitialised pointers).
           Text longer than any original text of the same role, and characters
           never used anywhere in the original game text (likely no glyph).
  voice    Every question voice id (QAK S3 type-1 row: col0 | col1<<16) must have
           speech PAK Sound/6%09d.vgp (allthatapply rounds never have one).
           VGP size must be a multiple of 2336.
  media    Changed .rsv files: first frame at (nframes*4+0x2F)&~0xF and every frame
           offset 16-byte aligned (else every picture question freezes), header
           flags byte 0x1C kept; per frame: CTRL byte, 16-byte size, 00 00 01 B0
           terminator, size within the largest original frame.

Usage:
  python3 buzz_iso_audit.py ORIGINAL.iso MODDED.iso [MODDED2.iso ...] [--only text,voice] [--edition SERIAL] [--language pt]
"""
import argparse
import collections
import io
import os
import struct
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..')))
import buzz_iso_tool as T          # noqa: E402
import buzz_round_codec as C       # noqa: E402
import editions as E               # noqa: E402

CHECKS = ('pak', 'qak', 'text', 'voice', 'media')
VGP_SECTOR = 2336
ROLES = {6: ['question', 'intro', 'correct', 'wrong1', 'wrong2', 'wrong3'],
         5: ['question', 'a1', 'a2', 'a3', 'a4'],
         2: ['question', 'intro']}
S1_FIELDS = ['vgp_id', 'res0a', 's6_index', 's2_index', 's3_index', 's5_index', 'res14',
             'marker', 's4_index', 'pad', 'rtype', 'rsub', 's6_count', 'n_res',
             'n_s3', 'n_s5', 'n_s4']


class Iso:
    """PAKs of an ISO by role (rounds, speech, clips, media, scripts), paths from its edition."""

    def __init__(self, path, edition=None):
        self.path = path
        self.edition = edition if isinstance(edition, E.Edition) else E.resolve(path, edition)
        self._cache = {}

    def raw(self, key):
        if key not in self._cache:
            with open(self.path, 'rb') as f:
                lba, size, _ = T.iso_find(f, self.edition.pak(key))
                f.seek(lba * T.SECTOR)
                self._cache[key] = f.read(size)
        return self._cache[key]

    def zip(self, key):
        return zipfile.ZipFile(io.BytesIO(self.raw(key)))

    def files(self, key):
        z = self.zip(key)
        return {i.filename: z.read(i) for i in z.infolist() if not i.is_dir()}


def hst_blocks(files, base):
    nb, ent = C.parse_hdr(files[base + '.hdr'])
    return nb, ent, C.decode_hst(files[base + '.hst'], ent, nb)


def game_scan(hst, entries):
    """Port of StrTable_LoadHst_ScanBlocks + Huff_ScanToNextBlock: block start offsets."""
    root = C.build_tree(entries)
    size, offs, pos = len(hst), [0], 0
    while True:
        node, sym, p = root, 0, pos
        while p < size:
            b = hst[p]
            p += 1
            for bit in range(8):
                node = node.right if (b >> (7 - bit)) & 1 else node.left
                if node.symbol is not None:
                    sym, node = node.symbol, root
                    if sym == C.END_OF_BLOCK:
                        break
            if sym == C.END_OF_BLOCK:
                break
        nxt = p if sym == C.END_OF_BLOCK else 0
        if nxt == 0 or nxt >= size:
            return offs
        offs.append(nxt)
        pos = nxt


def round_name(path):
    return path.split('/')[-1].rsplit('.', 1)[0]


def changed(o, m):
    """Files changed or added in M compared with O."""
    return sorted(n for n in m if n not in o or o[n] != m[n])


# ---------------------------------------------------------------------------- checks

def check_pak(orig, mod):
    for key in ('rounds', 'speech', 'media'):
        oz, mz = orig.zip(key), mod.zip(key)
        on = {i.filename for i in oz.infolist()}
        mn = {i.filename for i in mz.infolist()}
        bad = [i.filename for i in mz.infolist() if i.compress_type != 0]
        o, m = orig.files(key), mod.files(key)
        print(f'  {mod.edition.key(key)}: {len(on)} -> {len(mn)} entries, added {len(mn - on)}, '
              f'removed {len(on - mn)}, changed {len([n for n in changed(o, m) if n in o])}, compressed {len(bad)}'
              + ('  <-- ERROR: game only reads stored entries' if bad else ''))


def check_qak(orig, mod):
    o, m = orig.files('rounds'), mod.files('rounds')
    for n in changed(o, m):
        if not n.endswith('.qak'):
            continue
        if n not in o:
            print(f'  {round_name(n)}: new pack ({len(C.parse_qak(m[n])["s1"])} questions)')
            continue
        a, b = C.parse_qak(o[n]), C.parse_qak(m[n])
        print(f'  {round_name(n)}')
        for k in a:
            if a[k] == b.get(k):
                continue
            if k == 's1':
                for i, (x, y) in enumerate(zip(a[k], b[k])):
                    if x != y:
                        d = {S1_FIELDS[j]: (x[j], y[j]) for j in range(len(x)) if x[j] != y[j]}
                        print(f'    s1[{i}] id={a["db_ids"][i]} {d}')
            elif isinstance(a[k], list) and len(a[k]) == len(b[k]):
                d = [(i, x, y) for i, (x, y) in enumerate(zip(a[k], b[k])) if x != y]
                print(f'    {k}: {len(d)} rows changed, e.g. {d[:4]}')
            else:
                print(f'    {k}: {str(a[k])[:80]} -> {str(b[k])[:80]}')


def original_text_profile(o):
    longest, chars = collections.defaultdict(int), set()
    for n in o:
        if not n.endswith('.hst'):
            continue
        base = n[:-4]
        nb, _, blocks = hst_blocks(o, base)
        roles = None
        if base + '.qak' in o:
            nq = len(C.parse_qak(o[base + '.qak'])['s1'])
            roles = ROLES.get(nb // nq) if nq else None
        rt = base.split('_')[-1]
        for i, blk in enumerate(blocks):
            t = ''.join(map(chr, blk))
            chars |= set(t)
            if roles:
                k = (rt, roles[i % len(roles)])
                longest[k] = max(longest[k], len(t))
    return longest, chars


def check_text(orig, mod, profile):
    o, m = orig.files('rounds'), mod.files('rounds')
    longest, ochars = profile
    for n in changed(o, m):
        if not n.endswith('.hst'):
            continue
        base = n[:-4]
        nb, ent, blocks = hst_blocks(m, base)
        found = len(game_scan(m[n], ent))
        status = 'OK' if found == nb else (
            'ERROR heap overflow in StrTable_LoadHst_ScanBlocks' if found > nb
            else 'ERROR uninitialised block pointers')
        print(f'  {round_name(n):28s} HDR nblocks={nb:5d} game scan={found:5d}  {status}')
        strs = m[base + '.str'].decode('utf-16-le').lstrip('\ufeff').split('\r\n')[:-1]
        if strs != [''.join(map(chr, b)) for b in blocks]:
            print('    WARNING .str differs from .hst (dev file, not read by the game)')
        if base + '.qak' not in m:
            continue
        nq = len(C.parse_qak(m[base + '.qak'])['s1'])
        roles = ROLES.get(nb // nq) if nq else None
        if not roles:
            continue
        rt = base.split('_')[-1]
        for i, blk in enumerate(blocks):
            t = ''.join(map(chr, blk))
            k = (rt, roles[i % len(roles)])
            if len(t) > longest[k]:
                print(f'    LONG q{i // len(roles)} {k[1]}: {len(t)} > original max {longest[k]}: {t[:60]!r}')
            new = sorted(set(t) - ochars)
            if new:
                print(f'    GLYPH? q{i // len(roles)} {k[1]} uses {new} never used in original text: {t[:60]!r}')


def check_voice(orig, mod):
    fr, sp = mod.files('rounds'), mod.files('speech')
    names = {n.lower() for n in sp}
    missing = collections.defaultdict(list)
    for n, b in fr.items():
        if not n.endswith('.qak') or n.endswith('allthatapply.qak'):
            continue
        for e in C.parse_qak(b)['s3']:
            if e[3] == 1:
                vid = e[0] | (e[1] << 16)
                if f'sound/6{vid:09d}.vgp' not in names:
                    missing[round_name(n)].append(vid)
    print(f'  questions whose voice file is missing: {sum(map(len, missing.values()))}')
    for k, v in sorted(missing.items()):
        print(f'    {k}: {v[:10]}')
    osp = orig.files('speech')
    for n in changed(osp, sp):
        if n.endswith('.vgp') and len(sp[n]) % VGP_SECTOR:
            print(f'    ERROR {n}: size {len(sp[n])} not a multiple of {VGP_SECTOR}')


def rsv_frames(b):
    """Frames bounded by the header data_size; bytes after it are reported as padding."""
    _, ds, w, h, n, fps = struct.unpack_from('<4sIHHII', b, 0)
    offs = struct.unpack_from(f'<{n}I', b, 0x20)
    end = min(ds + 0x20, len(b))
    frames = [b[offs[i]:(offs[i + 1] if i + 1 < n else end)] for i in range(n)]
    tail = b[end:]
    return dict(w=w, h=h, n=n, fps=fps, padding=len(tail),
                padding_zero=not tail.strip(b'\0')), frames


def check_media(orig, mod):
    oz, mz = orig.zip('media'), mod.zip('media')
    onames = set(oz.namelist())
    # Largest frame shipped anywhere in the game: the safe upper bound for the IPU frame buffer.
    omax = max(len(fr) for n in onames if n.lower().endswith('.rsv') for fr in rsv_frames(oz.read(n))[1])
    for n in mz.namelist():
        if not n.lower().endswith('.rsv'):
            continue
        mb = mz.read(n)
        ob = oz.read(n) if n in onames else None
        if ob == mb:
            continue
        mh, mf = rsv_frames(mb)
        nf = struct.unpack_from('<I', mb, 12)[0]
        offs = struct.unpack_from(f'<{nf}I', mb, 0x20)
        expected_first = (nf * 4 + 0x2F) & ~0xF          # RSV_OnHeaderLoaded
        misaligned = sum(1 for x in offs if x % 16)
        if offs[0] != expected_first or misaligned:
            print(f'  ERROR {n}: first frame at {offs[0]} (game expects {expected_first}), '
                  f'{misaligned}/{nf} frames not 16-byte aligned -> picture/video never shows (freeze). '
                  f'Fix: tools/analysis/repair_rsv_iso.py')
        if ob is not None and mb[0x1C] != ob[0x1C]:
            print(f'  ERROR {n}: header flags byte 0x1C = {mb[0x1C]} (original {ob[0x1C]})')
        if ob is None:
            print(f'  NEW {n} {mh}')
            continue
        oh, of = rsv_frames(ob)
        idx = [i for i in range(min(len(of), len(mf))) if of[i] != mf[i]]
        bad = []
        for i in idx:
            fr = mf[i]
            probs = []
            if fr[0] != of[i][0]:
                probs.append(f'ctrl {fr[0]:#x}!={of[i][0]:#x}')
            if len(fr) % 16:
                probs.append('not 16-aligned')
            if not fr.rstrip(b'\0').endswith(b'\x00\x00\x01\xb0'):
                probs.append('no 00 00 01 B0 terminator')
            if len(fr) > omax:
                probs.append(f'size {len(fr)} > largest original frame {omax}')
            if probs:
                bad.append((i, probs))
        hdr = '' if (oh['w'], oh['h'], oh['n']) == (mh['w'], mh['h'], mh['n']) \
            else f"  frames {oh['n']} -> {mh['n']}"
        if mh['padding']:
            hdr += (f"  PADDING {mh['padding']} bytes after data_size"
                    f"{' (zeros)' if mh['padding_zero'] else ' (NON-ZERO)'} (ignored by the game: RSV_FrameSize uses data_size)")
        print(f'  {n}: {len(idx)} frames changed, {len(bad)} with problems{hdr}')
        for i, p in bad[:10]:
            print(f'    frame {i}: {", ".join(p)}')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('original')
    ap.add_argument('modded', nargs='+')
    ap.add_argument('--only', default=','.join(CHECKS), help='comma list of: ' + ','.join(CHECKS))
    ap.add_argument('--edition', help='force an edition (serial) instead of detecting it')
    ap.add_argument('--language', help='a disc with several languages: check this one (default: every language)')
    a = ap.parse_args()
    only = set(a.only.split(','))
    ed = E.resolve(a.original, a.edition, a.language)
    for lang in ([ed] if a.language or not ed.multilingual else ed.all_languages()):
        orig = Iso(a.original, lang)
        profile = original_text_profile(orig.files('rounds')) if 'text' in only else None
        for path in a.modded:
            mod = Iso(path, lang)
            print(f'===== {path}' + (f'  (language {lang.language})' if ed.multilingual else ''))
            for name in CHECKS:
                if name in only:
                    print(f'[{name}]')
                    globals()['check_' + name](orig, mod, profile) if name == 'text' \
                        else globals()['check_' + name](orig, mod)


if __name__ == '__main__':
    main()
