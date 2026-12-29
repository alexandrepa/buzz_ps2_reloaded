#!/usr/bin/env python3
"""
buzz_iso_tool.py — Unpack/repack all Buzz! PS2 question content (text, audio,
video) with byte-perfect round-trip, for any edition described in editions/.

The edition (PAK paths, round-pack folder, QAK variant, .adt encoding) is detected
from SYSTEM.CNF; --edition SERIAL forces one. Unpacks from the ISO the PAKs listed
in the edition's `unpack` (French disc SCES-55386 shown):
  - rounds   FRA/FRAROUND.PAK  → rounds/<pack>/questions.csv + meta.json (all
                                  packs fully decoded: Huffman text, QAK structure)
                                  + pak_files/FRAROUND/... (non-question files verbatim)
  - speech   FRA/FRASPEAK.PAK  → pak_files/FRASPEAK/...  (speech .vgp)
  - clips    SONGCLIP.PAK      → pak_files/SONGCLIP/...  (audio clip .vgp)
  - media    BOB/SK_FRA/VIDFRA.PAK → pak_files/VIDFRA/... (video/picture .rsv)
(Spanish SCES-55213: ESP/ESPROUND.PAK, ESP/ESPSPEAK.PAK, SONGCLIP.PAK, BCN/SK_ESP/VIDEOS.PAK.)

The .qak/.hdr/.hst/.str/.adt round files are NOT stored — they are fully
regenerated from questions.csv + meta.json at repack time.
VGP audio and RSV video are unpacked as individual files; edit them with
tools/audio_to_vgp.py and tools/video_to_rsv.py.

Repack rebuilds the PAK zip archives byte-perfectly and writes the ISO
(template ISO with the PAK extents replaced; sizes may change, the
ISO9660 directory records are patched and grown files relocated to the end).

A disc with several languages (SCES-55388: ESP/ESPROUND.PAK and PRT/PRTROUND.PAK...) is unpacked in
every language (rounds/es/<pack>/, rounds/pt/<pack>/, pak_files/ESPSPEAK, PRTSPEAK...), or in one with
--language; repack rebuilds every rounds PAK the manifest lists.

Usage:
    python3 tools/buzz_iso_tool.py unpack  original.iso  unpacked/  [--edition SCES-55213] [--language pt]
    python3 tools/buzz_iso_tool.py repack  unpacked/  original.iso  out.iso
    python3 tools/buzz_iso_tool.py verify  original.iso  out.iso   (identical, else PAK-level comparison)
"""

import argparse
import csv
import hashlib
import io
import json
import os
import shutil
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import buzz_round_codec as C
import editions as E

SECTOR = 2048
LEGACY_EDITION = 'SCES-55386'       # unpacked folders made before editions existed


# ============================================================================
#  ISO9660
# ============================================================================

def iso_read_dir(f, lba, size):
    f.seek(lba * SECTOR)
    data = f.read(size)
    pos = 0
    entries = []
    while pos < len(data):
        ln = data[pos]
        if ln == 0:
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        rec = data[pos:pos + ln]
        elba = struct.unpack('<I', rec[2:6])[0]
        esize = struct.unpack('<I', rec[10:14])[0]
        flags = rec[25]
        nlen = rec[32]
        name = rec[33:33 + nlen].decode('ascii', errors='replace').split(';')[0]
        if name not in ('\x00', '\x01'):
            entries.append((name, elba, esize, flags, lba * SECTOR + pos))
        pos += ln
    return entries


def iso_find(f, path):
    """Find a file in the ISO. Returns (lba, size, record_offset)."""
    f.seek(16 * SECTOR)
    pvd = f.read(SECTOR)
    assert pvd[0] == 1 and pvd[1:6] == b'CD001', "not an ISO9660 image"
    root_lba = struct.unpack('<I', pvd[156 + 2:156 + 6])[0]
    root_size = struct.unpack('<I', pvd[156 + 10:156 + 14])[0]
    lba, size = root_lba, root_size
    parts = path.split('/')
    for i, part in enumerate(parts):
        last = (i == len(parts) - 1)
        for name, elba, esize, flags, recoff in iso_read_dir(f, lba, size):
            if name == part:
                if last:
                    return elba, esize, recoff
                lba, size = elba, esize
                break
        else:
            raise FileNotFoundError(f"{path} (missing {part})")
    raise FileNotFoundError(path)


# ============================================================================
#  Raw zip (PAK) parse / build
# ============================================================================

def _skip_zero_pad(data, pos):
    start = pos
    while pos < len(data) and data[pos] == 0 and data[pos:pos + 4] not in \
            (b'PK\x03\x04', b'PK\x01\x02'):
        pos += 1
    if data[start:pos] != b'\x00' * (pos - start):
        raise ValueError(f"non-zero padding at {start}")
    return pos


def parse_pak(data):
    """Parse a PAK zip strictly. Returns (entries, contents, pad_before_cd).

    entries: ordered list of dicts with all metadata needed for byte-perfect
    reconstruction (including zero padding placed before each local header —
    FRASPEAK/SONGCLIP align each entry's data to 2048-byte boundaries).
    contents: name -> bytes (files only).
    """
    entries = []
    contents = {}
    pos = 0
    while True:
        npos = _skip_zero_pad(data, pos)
        pad = npos - pos
        pos = npos
        if data[pos:pos + 4] != b'PK\x03\x04':
            break
        ver, flags, method, mtime, mdate, crc, csize, usize, nlen, elen = \
            struct.unpack_from('<HHHHHIIIHH', data, pos + 4)
        if flags != 0 or method != 0 or elen != 0 or csize != usize:
            raise ValueError(f"unsupported zip entry at {pos}")
        name = data[pos + 30:pos + 30 + nlen].decode('ascii')
        body = bytes(data[pos + 30 + nlen:pos + 30 + nlen + csize])
        if zlib.crc32(body) != crc:
            raise ValueError(f"bad crc for {name}")
        entries.append({'name': name, 'ver': ver, 'time': mtime, 'date': mdate,
                        'is_dir': name.endswith('/'), 'pad_before': pad})
        if not name.endswith('/'):
            contents[name] = body
        elif csize != 0:
            raise ValueError(f"dir entry {name} with data")
        pos += 30 + nlen + csize
    pad_before_cd = pad   # zero padding consumed before the CD signature
    cd_off = pos
    i = 0
    lfh_offsets = []
    o = 0
    for e in entries:
        o += e['pad_before']
        lfh_offsets.append(o)
        o += 30 + len(e['name'])
        if not e['is_dir']:
            o += len(contents[e['name']])
    while data[pos:pos + 4] == b'PK\x01\x02':
        (vmade, vneed, flags, method, mtime, mdate, crc, csize, usize,
         nlen, elen, clen, dnum, iattr, eattr, lho) = \
            struct.unpack_from('<HHHHHHIIIHHHHHII', data, pos + 4)
        name = data[pos + 46:pos + 46 + nlen].decode('ascii')
        e = entries[i]
        if (name != e['name'] or flags != 0 or method != 0 or elen != 0
                or clen != 0 or dnum != 0 or lho != lfh_offsets[i]
                or mtime != e['time'] or mdate != e['date']):
            raise ValueError(f"central mismatch for {name}")
        e['vmade'] = vmade
        e['vneed'] = vneed
        e['iattr'] = iattr
        e['eattr'] = eattr
        pos += 46 + nlen
        i += 1
    if i != len(entries):
        raise ValueError("central count mismatch")
    sig, disk, cddisk, ndisk, ntotal, cdsize, cdoff2, comlen = \
        struct.unpack_from('<IHHHHIIH', data, pos)
    if (sig != 0x06054b50 or disk or cddisk or ndisk != len(entries)
            or ntotal != len(entries) or cdsize != pos - cd_off
            or cdoff2 != cd_off or comlen != 0 or pos + 22 != len(data)):
        raise ValueError("bad EOCD")
    return entries, contents, pad_before_cd


def _entry_pad(e, pos, nlen):
    """Padding before an entry's LFH: stored value if it keeps the data
    2048-aligned the way the original did, else recomputed minimally."""
    pad = e['pad_before']
    if pad and (pos + pad + 30 + nlen) % SECTOR != 0:
        pad = (-(pos + 30 + nlen)) % SECTOR
    return pad


def build_pak(entries, get_content, pad_before_cd=0):
    """Rebuild a PAK zip byte-perfectly. get_content(name) -> bytes."""
    out = io.BytesIO()
    locs = []
    for e in entries:
        body = b'' if e['is_dir'] else get_content(e['name'])
        crc = zlib.crc32(body)
        name = e['name'].encode('ascii')
        out.write(b'\x00' * _entry_pad(e, out.tell(), len(name)))
        locs.append((e, crc, len(body), out.tell()))
        out.write(struct.pack('<IHHHHHIIIHH', 0x04034b50, e['ver'], 0, 0,
                              e['time'], e['date'], crc, len(body), len(body),
                              len(name), 0))
        out.write(name)
        out.write(body)
    out.write(b'\x00' * pad_before_cd)
    cd_off = out.tell()
    for e, crc, size, lho in locs:
        name = e['name'].encode('ascii')
        out.write(struct.pack('<IHHHHHHIIIHHHHHII', 0x02014b50, e['vmade'],
                              e['vneed'], 0, 0, e['time'], e['date'], crc,
                              size, size, len(name), 0, 0, 0, e['iattr'],
                              e['eattr'], lho))
        out.write(name)
    cd_size = out.tell() - cd_off
    out.write(struct.pack('<IHHHHIIH', 0x06054b50, 0, 0, len(entries),
                          len(entries), cd_size, cd_off, 0))
    return out.getvalue()


# ============================================================================
#  Round pack <-> CSV + meta
# ============================================================================

CSV_COLS = {
    6: ['id', 'resource', 'question', 'intro', 'correct',
        'wrong1', 'wrong2', 'wrong3'],
    5: ['id', 'resource', 'question', 'answer1', 'answer2',
        'answer3', 'answer4'],
    2: ['id', 'resource', 'question', 'intro', 'adt_right',
        'adt_wrong1', 'adt_wrong2', 'adt_wrong3'],
}


def round_to_editable(files, encoding='cp1252', roles=None):
    """files: dict ext -> bytes (qak, hdr, hst, str, adt).

    ENCODING: of the .adt (edition text.adt_encoding). ROLES: names of the text blocks of one question
    (edition structure.pack_kinds), used as CSV header when the CSV holds exactly the blocks.
    Returns (csv_rows incl. header, meta dict).
    """
    qak = C.parse_qak(files['qak'])
    nblocks, entries = C.parse_hdr(files['hdr'])
    blocks = C.decode_hst(files['hst'], entries, nblocks)
    btxt = [''.join(chr(s) for s in b) for b in blocks]
    if C.build_str(btxt) != files['str']:
        raise ValueError("str does not match hst blocks")
    if C.build_hdr(blocks)[0] != files['hdr']:
        raise ValueError("hdr not canonical")
    if C.build_hst(blocks, entries) != files['hst']:
        raise ValueError("hst not canonical")
    flat = not files['adt'].endswith(b'\r\n')
    if flat:
        adt_header, adt_rows = C.parse_adt_flat(files['adt'], encoding)
    else:
        adt_header, adt_rows = C.parse_adt(files['adt'], encoding)

    nq = len(qak['s1'])
    short = C.no_intro_questions(qak, nblocks)
    if short:
        bpq = 6
    elif nblocks % nq:
        raise ValueError("blocks not divisible by questions")
    else:
        bpq = nblocks // nq
    if bpq not in CSV_COLS:
        raise ValueError(f"unsupported blocks/question: {bpq}")
    if len(adt_rows) != nq:
        raise ValueError("adt row count mismatch")

    header = CSV_COLS[bpq]
    pure = flat or bpq in (5, 6)            # the CSV holds the blocks exactly
    if roles and pure and len(roles) == bpq:
        header = ['id', 'resource'] + list(roles)
    elif flat:
        header = ['id', 'resource'] + [f'block{k + 1}' for k in range(bpq)]
    rows = [header]
    start = 0
    for i in range(nq):
        a = adt_rows[i]
        if len(a) != (3 if flat else 7):
            raise ValueError(f"adt row {i} has {len(a)} cols")
        if int(a[0]) != qak['db_ids'][i]:
            raise ValueError(f"adt id mismatch q{i}")
        if i in short:                       # no intro block: an empty intro cell in the CSV
            b = btxt[start:start + 5]
            b = [b[0], ''] + b[1:]
            start += 5
        else:
            b = btxt[start:start + bpq]
            start += bpq
        if flat:
            if a[2] != b[0]:
                raise ValueError(f"adt/block text mismatch q{i}")
            rows.append([a[0], a[1]] + b)
        elif bpq == 6:
            if a[2:7] != [b[0], b[2], b[3], b[4], b[5]]:
                raise ValueError(f"adt/block text mismatch q{i}")
            rows.append([a[0], a[1], b[0], b[1], b[2], b[3], b[4], b[5]])
        elif bpq == 5:
            if a[2:7] != b:
                raise ValueError(f"adt/block text mismatch q{i}")
            rows.append([a[0], a[1]] + b)
        else:  # bpq == 2
            if a[2] != b[0]:
                raise ValueError(f"adt/block text mismatch q{i}")
            rows.append([a[0], a[1], b[0], b[1], a[3], a[4], a[5], a[6]])

    meta = dict(qak)
    del meta['db_ids']
    meta['bpq'] = bpq
    meta['adt_header'] = adt_header
    if encoding != 'cp1252':
        meta['adt_encoding'] = encoding
    if flat:
        meta['adt_style'] = 'flat'
    if short:
        meta['no_intro'] = [qak['db_ids'][i] for i in sorted(short)]
    if header != CSV_COLS[bpq]:
        meta['csv_header'] = header
    return rows, meta


def editable_to_round(rows, meta):
    """Inverse of round_to_editable. Returns dict ext -> bytes."""
    bpq = meta['bpq']
    header = rows[0]
    if header != meta.get('csv_header', CSV_COLS[bpq]):
        raise ValueError(f"bad csv header {header}")
    qrows = rows[1:]
    flat = meta.get('adt_style') == 'flat'
    encoding = meta.get('adt_encoding', 'cp1252')

    btxt = []
    adt_rows = []
    db_ids = []
    no_intro = set(meta.get('no_intro', ()))
    for r in qrows:
        if len(r) != len(header):
            raise ValueError(f"csv row with {len(r)} cols")
        db_ids.append(int(r[0]))
        if flat:
            btxt += r[2:2 + bpq]
            adt_rows.append([r[0], r[1], r[2]])
        elif bpq == 6:
            if int(r[0]) in no_intro:
                if r[3]:
                    raise ValueError(f"question {r[0]} has no intro block (meta no_intro): leave its intro empty")
                btxt += [r[2], r[4], r[5], r[6], r[7]]
            else:
                btxt += [r[2], r[3], r[4], r[5], r[6], r[7]]
            adt_rows.append([r[0], r[1], r[2], r[4], r[5], r[6], r[7]])
        elif bpq == 5:
            btxt += r[2:7]
            adt_rows.append([r[0], r[1]] + r[2:7])
        else:
            btxt += [r[2], r[3]]
            adt_rows.append([r[0], r[1], r[2], r[4], r[5], r[6], r[7]])

    qak = {k: v for k, v in meta.items()
           if k not in ('bpq', 'adt_header', 'adt_encoding', 'adt_style', 'csv_header', 'no_intro')}
    qak['db_ids'] = db_ids
    if len(qak['s1']) != len(qrows):
        raise ValueError("meta s1 count != csv rows")

    blocks = [[ord(c) for c in t] for t in btxt]
    hdr, entries = C.build_hdr(blocks)
    adt = (C.build_adt_flat(meta['adt_header'], adt_rows, encoding) if flat
           else C.build_adt(meta['adt_header'], adt_rows, encoding))
    return {
        'qak': C.build_qak(qak),
        'hdr': hdr,
        'hst': C.build_hst(blocks, entries),
        'str': C.build_str(btxt),
        'adt': adt,
    }


# ============================================================================
#  Unpack
# ============================================================================

def write_csv(path, rows):
    with open(path, 'w', encoding='utf-8-sig', newline='') as fh:
        w = csv.writer(fh, delimiter=';', lineterminator='\n')
        w.writerows(rows)


def read_csv_file(path):
    with open(path, 'r', encoding='utf-8-sig', newline='') as fh:
        return [row for row in csv.reader(fh, delimiter=';')]


def cmd_unpack(iso_path, out_dir, edition=None, language=None):
    """Every PAK of the edition's `unpack` roles. A disc with several languages (edition `languages:`) gets
    the PAKs of each language (or of LANGUAGE only), its packs in rounds/<language>/<pack>/; the shared PAKs
    (SONGCLIP...) are unpacked once."""
    ed0 = E.resolve(iso_path, edition)
    langs = [ed0.for_language(language)] if language else ed0.all_languages()
    print(f"Edition: {ed0.serial} {ed0.raw['name']}" + (f" (languages: {', '.join(e.language for e in langs)})"
                                                       if ed0.multilingual else ''))
    os.makedirs(out_dir, exist_ok=True)
    manifest = {'iso_files': {}, 'paks': {}}
    rounds_sets, done = [], set()

    with open(iso_path, 'rb') as f:
        for ed in langs:
            rounds_key = ed.key('rounds')
            for role in ed.unpack:
                iso_rel = ed.pak(role)
                pak = ed.pak_key(iso_rel)
                if pak in done:
                    continue
                done.add(pak)
                print(f"Extracting {iso_rel}...")
                lba, size, recoff = iso_find(f, iso_rel)
                manifest['iso_files'][pak] = {'path': iso_rel, 'lba': lba,
                                              'size': size, 'record_offset': recoff}
                f.seek(lba * SECTOR)
                data = f.read(size)
                entries, contents, pad_cd = parse_pak(data)
                assert build_pak(entries, contents.__getitem__, pad_cd) == data, \
                    f"{pak}: zip self-check failed"
                manifest['paks'][pak] = {'entries': entries, 'pad_before_cd': pad_cd}
                print(f"  {len(entries)} entries, zip structure verified")

                if pak == rounds_key:
                    sub = f'rounds/{ed.language}' if ed0.multilingual else 'rounds'
                    unpack_rounds(contents, out_dir, ed, sub)
                    rounds_sets.append({'pak': rounds_key, 'prefix': ed.rounds_prefix, 'dir': sub,
                                        'language': ed.language})
                else:
                    base = os.path.join(out_dir, 'pak_files', pak)
                    for name, body in contents.items():
                        p = os.path.join(base, name)
                        os.makedirs(os.path.dirname(p), exist_ok=True)
                        with open(p, 'wb') as o:
                            o.write(body)
                    print(f"  → pak_files/{pak}/ ({len(contents)} files)")

    manifest['edition'] = ed0.serial
    if ed0.multilingual:
        manifest['rounds'] = rounds_sets
    else:
        manifest['rounds'] = {'pak': rounds_sets[0]['pak'], 'prefix': rounds_sets[0]['prefix']}
    with open(os.path.join(out_dir, 'manifest.json'), 'w') as fh:
        json.dump(manifest, fh, indent=1)
    print(f"\nUnpacked to {out_dir}/")
    print(f"Edit: {'rounds/<language>' if ed0.multilingual else 'rounds'}/<pack>/questions.csv (text), "
          f"pak_files/{'|'.join(sorted({e.key('speech') for e in langs}))} & SONGCLIP (*.vgp audio), "
          f"pak_files/{'|'.join(sorted({e.key('media') for e in langs}))} (*.rsv video/pictures)")


def unpack_rounds(contents, out_dir, ed, sub='rounds'):
    prefix = ed.rounds_prefix
    rounds_key = ed.key('rounds')
    packs = sorted(set(n[len(prefix):-4] for n in contents
                       if n.startswith(prefix) and n.endswith('.qak')))
    consumed = set()
    nq_total = 0
    for p in packs:
        files = {}
        for ext in ('qak', 'hdr', 'hst', 'str', 'adt'):
            name = f'{prefix}{p}.{ext}'
            files[ext] = contents[name]
            consumed.add(name)
        roles = (ed.pack_kind(p)[1] or {}).get('roles')
        rows, meta = round_to_editable(files, ed.adt_encoding, roles)
        # self-check: regeneration must be byte-perfect
        rebuilt = editable_to_round(rows, meta)
        for ext in files:
            assert rebuilt[ext] == files[ext], f"{p}.{ext}: round-trip failed"
        d = os.path.join(out_dir, *sub.split('/'), p)
        os.makedirs(d, exist_ok=True)
        write_csv(os.path.join(d, 'questions.csv'), rows)
        with open(os.path.join(d, 'meta.json'), 'w') as fh:
            json.dump(meta, fh, indent=1)
        nq_total += len(rows) - 1
    print(f"  → {sub}/: {len(packs)} packs, {nq_total} questions "
          f"(round-trip verified)")

    base = os.path.join(out_dir, 'pak_files', rounds_key)
    other = 0
    for name, body in contents.items():
        if name in consumed:
            continue
        p = os.path.join(base, name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, 'wb') as o:
            o.write(body)
        other += 1
    print(f"  → pak_files/{rounds_key}/ ({other} non-question files)")


# ============================================================================
#  Repack
# ============================================================================

def cmd_repack(unpack_dir, template_iso, out_iso):
    with open(os.path.join(unpack_dir, 'manifest.json')) as fh:
        manifest = json.load(fh)
    sets = manifest.get('rounds')
    if isinstance(sets, dict):
        sets = [dict(sets, dir='rounds')]
    elif sets is None:
        ed = E.get(manifest.get('edition', LEGACY_EDITION))
        sets = [{'pak': ed.key('rounds'), 'prefix': ed.rounds_prefix, 'dir': 'rounds'}]

    # rebuild round files (one rounds PAK per language)
    round_files = {}
    for st in sets:
        rounds_dir = os.path.join(unpack_dir, *st['dir'].split('/'))
        files_of = round_files.setdefault(st['pak'], {})
        packs = sorted(os.listdir(rounds_dir))
        for p in packs:
            rows = read_csv_file(os.path.join(rounds_dir, p, 'questions.csv'))
            with open(os.path.join(rounds_dir, p, 'meta.json')) as fh:
                meta = json.load(fh)
            files = editable_to_round(rows, meta)
            for ext, body in files.items():
                files_of[f"{st['prefix']}{p}.{ext}"] = body
        print(f"Rebuilt {len(files_of)} round files from {len(packs)} packs ({st['dir']})")

    pak_blobs = {}
    for pak, pinfo in manifest['paks'].items():
        base = os.path.join(unpack_dir, 'pak_files', pak)

        def get_content(name, base=base, pak=pak):
            if name in round_files.get(pak, ()):
                return round_files[pak][name]
            with open(os.path.join(base, name), 'rb') as fh:
                return fh.read()

        pak_blobs[pak] = build_pak(pinfo['entries'], get_content,
                                   pinfo['pad_before_cd'])
        print(f"Rebuilt {pak}.PAK: {len(pak_blobs[pak]):,} bytes")

    # write ISO
    print(f"Writing {out_iso} (template: {template_iso})...")
    shutil.copyfile(template_iso, out_iso)
    with open(out_iso, 'r+b') as f:
        append_lba = (os.path.getsize(out_iso) + SECTOR - 1) // SECTOR
        for pak, blob in pak_blobs.items():
            info = manifest['iso_files'][pak]
            old_size, lba, recoff = info['size'], info['lba'], info['record_offset']
            old_sectors = (old_size + SECTOR - 1) // SECTOR
            new_sectors = (len(blob) + SECTOR - 1) // SECTOR
            if new_sectors <= old_sectors:
                f.seek(lba * SECTOR)
                f.write(blob)
                if len(blob) != old_size:
                    # zero-fill the rest of the old extent
                    f.write(b'\x00' * (old_sectors * SECTOR - len(blob)))
                new_lba = lba
            else:
                print(f"  {pak}: grew ({len(blob):,} > {old_size:,}), "
                      f"relocating to end of ISO (LBA {append_lba})")
                print("  WARNING: only the ISO9660 record is updated, not UDF.")
                f.seek(append_lba * SECTOR)
                f.write(blob)
                pad = (-len(blob)) % SECTOR
                f.write(b'\x00' * pad)
                new_lba = append_lba
                append_lba += new_sectors
            # patch directory record (both-endian LBA + size)
            f.seek(recoff + 2)
            f.write(struct.pack('<I', new_lba) + struct.pack('>I', new_lba))
            f.seek(recoff + 10)
            f.write(struct.pack('<I', len(blob)) + struct.pack('>I', len(blob)))
    print("Done.")


def _sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        while True:
            chunk = f.read(1 << 22)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def pak_digests(iso_path, ed):
    """{pak key: sha256 of the PAK file} as the ISO9660 directory sees it."""
    out = {}
    paths = sorted({p for e in ed.all_languages() for p in e.roles().values()})
    with open(iso_path, 'rb') as f:
        for path in paths:
            lba, size, _ = iso_find(f, path)
            f.seek(lba * SECTOR)
            out[ed.pak_key(path)] = hashlib.sha256(f.read(size)).hexdigest()
    return out


def cmd_verify(iso_a, iso_b, edition=None):
    """Identical ISOs, or (when a PAK was relocated) the same PAK contents and the same game files."""
    ha, hb = _sha(iso_a), _sha(iso_b)
    print(f"{ha}  {iso_a}")
    print(f"{hb}  {iso_b}")
    if ha == hb:
        print("IDENTICAL ✓")
        return 0
    ed = E.resolve(iso_a, edition)
    da, db = pak_digests(iso_a, ed), pak_digests(iso_b, ed)
    same = True
    for k in da:
        ok = da[k] == db[k]
        same &= ok
        print(f"  {k:10s} {'same' if ok else 'DIFFERENT'}")
    with open(iso_a, 'rb') as fa, open(iso_b, 'rb') as fb:
        wa = {p: (l, s) for p, l, s in E.iso_walk(fa)}
        wb = {p: (l, s) for p, l, s in E.iso_walk(fb)}
    if set(wa) != set(wb):
        print(f"  file lists differ: {sorted(set(wa) ^ set(wb))[:10]}")
        same = False
    print("EQUIVALENT ✓ (same PAK contents)" if same else "DIFFERENT ✗")
    return 0 if same else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    u = sub.add_parser('unpack')
    u.add_argument('iso')
    u.add_argument('out_dir')
    u.add_argument('--edition', help='force an edition (serial, e.g. SCES-55213) instead of detecting it')
    u.add_argument('--language', help='a disc with several languages: unpack this one only (default: all)')
    r = sub.add_parser('repack')
    r.add_argument('unpack_dir')
    r.add_argument('template_iso')
    r.add_argument('out_iso')
    v = sub.add_parser('verify')
    v.add_argument('iso_a')
    v.add_argument('iso_b')
    v.add_argument('--edition')
    a = ap.parse_args()
    try:
        if a.cmd == 'unpack':
            cmd_unpack(a.iso, a.out_dir, a.edition, a.language)
        elif a.cmd == 'repack':
            cmd_repack(a.unpack_dir, a.template_iso, a.out_iso)
        else:
            sys.exit(cmd_verify(a.iso_a, a.iso_b, a.edition))
    except E.EditionError as e:
        sys.exit(f'error: {e}')


if __name__ == '__main__':
    main()
