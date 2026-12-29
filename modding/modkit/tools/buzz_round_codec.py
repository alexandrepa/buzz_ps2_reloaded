#!/usr/bin/env python3
"""
buzz_round_codec.py — Lossless codec for Buzz! PS2 round packs (the <LANG>ROUND.PAK of an edition).

A round pack = 5 files: .qak (structure), .hdr+.hst (Huffman text), .str
(plain UTF-16 text), .adt (TSV dev export). This module converts between the
binary files and an editable representation (questions CSV + meta JSON), with
byte-perfect round-trip guaranteed for unmodified content.

Verified findings (Buzz! Le Plus Malin des Français, SCES-55386):
- HDR: 00FF + nblocks(>I) + total_syms(>I) + entries(sym <H, freq >I) sorted by
  (freq, symbol) + 00FE. Huffman tree: min-heap with insertion-order tiebreak.
- HST: per-block Huffman bits, EOB symbol 0xFEFE, byte-aligned after each block.
- STR: text blocks joined with \r\n, UTF-16LE, trailing \r\n.
- ADT: cp1252 TSV, header 'Id\tResource \tQuestion\t...' + one row per question,
  \r\n line endings, trailing \r\n.
- QAK: 11 sections; S1 entry starts with the DB id (not an HST offset);
  physical order S0,S1,S2,S3,S4,S5,S6,(align4),S8,S7,S9,S10.

Older engine (Buzz! Escuela de Talentos, SCES-55213), same codec:
- QAK: 9 sections, physical order S0,S1,S2,S3,S4,S5,(align4),S7,S6,S8; S6, S7 and S8 are
  sorted id indexes (resource ids, question ids, category ids) with the same layout as the
  French S7/S8; no u16 "language types" list, no S9/S10. S1 has no S6 run: its fields shift
  by one u16 (see docs/formats/questions.md). S1 language tag is 4 zero bytes.
- Header: the 160-byte "copyright" area is a 128-byte copyright + a 32-byte skin name
  ('SK_ESP'; empty on the French disc).
- ADT: UTF-8 (edition text.adt_encoding). factfiction packs have one flat ADT line
  (id, resource, statement triples, no trailing newline).
"""

import heapq
import json
import struct
from collections import Counter

END_OF_BLOCK = 0xFEFE


# ============================================================================
#  Huffman (game-exact)
# ============================================================================

class _Node:
    __slots__ = ('symbol', 'freq', 'left', 'right', 'seq')

    def __init__(self, symbol=None, freq=0, left=None, right=None, seq=0):
        self.symbol = symbol
        self.freq = freq
        self.left = left
        self.right = right
        self.seq = seq

    def __lt__(self, other):
        if self.freq != other.freq:
            return self.freq < other.freq
        return self.seq < other.seq


def build_tree(entries):
    """entries: list of (symbol, freq) in HDR order."""
    heap = []
    seq = 0
    for sym, frq in entries:
        heapq.heappush(heap, _Node(symbol=sym, freq=frq, seq=seq))
        seq += 1
    while len(heap) > 1:
        left = heapq.heappop(heap)
        right = heapq.heappop(heap)
        heapq.heappush(heap, _Node(freq=left.freq + right.freq,
                                   left=left, right=right, seq=seq))
        seq += 1
    return heap[0]


def gen_codes(node, prefix="", codes=None):
    if codes is None:
        codes = {}
    if node.symbol is not None:
        codes[node.symbol] = prefix if prefix else "0"
    else:
        gen_codes(node.left, prefix + "0", codes)
        gen_codes(node.right, prefix + "1", codes)
    return codes


def parse_hdr(data):
    """Return (nblocks, entries)."""
    if data[0:2] != b'\x00\xff':
        raise ValueError("bad HDR magic")
    nblocks = struct.unpack('>I', data[2:6])[0]
    total = struct.unpack('>I', data[6:10])[0]
    entries = []
    off = 10
    while data[off:off + 2] != b'\x00\xfe':
        sym, = struct.unpack_from('<H', data, off)
        frq, = struct.unpack_from('>I', data, off + 2)
        entries.append((sym, frq))
        off += 6
    if off + 2 != len(data):
        raise ValueError("trailing HDR bytes")
    if sum(f for _, f in entries) != total:
        raise ValueError("HDR total mismatch")
    return nblocks, entries


def decode_hst(hst, entries, nblocks):
    """Return list of blocks (each a list of symbols)."""
    tree = build_tree(entries)
    blocks, cur = [], []
    node = tree
    pos = 0
    bit = 7
    while len(blocks) < nblocks:
        b = hst[pos]
        node = node.left if ((b >> bit) & 1) == 0 else node.right
        if node.symbol is not None:
            if node.symbol == END_OF_BLOCK:
                blocks.append(cur)
                cur = []
                node = tree
                pos += 1
                bit = 7
                continue
            cur.append(node.symbol)
            node = tree
        bit -= 1
        if bit < 0:
            bit = 7
            pos += 1
    if pos != len(hst):
        raise ValueError(f"HST leftover bytes: {len(hst) - pos}")
    return blocks


def build_hdr(blocks):
    """Return (hdr bytes, entries)."""
    freq = Counter()
    total = 0
    for blk in blocks:
        for s in blk:
            freq[s] += 1
            total += 1
    freq[END_OF_BLOCK] = len(blocks)
    total += len(blocks)
    entries = sorted(freq.items(), key=lambda e: (e[1], e[0]))
    buf = bytearray(b'\x00\xff')
    buf += struct.pack('>I', len(blocks))
    buf += struct.pack('>I', total)
    for sym, frq in entries:
        buf += struct.pack('<H', sym) + struct.pack('>I', frq)
    buf += b'\x00\xfe'
    return bytes(buf), entries


def build_hst(blocks, entries):
    codes = gen_codes(build_tree(entries))
    buf = bytearray()
    cur = 0
    bit = 7
    for blk in blocks:
        for sym in blk:
            for ch in codes[sym]:
                cur |= (int(ch) << bit)
                bit -= 1
                if bit < 0:
                    buf.append(cur)
                    cur = 0
                    bit = 7
        for ch in codes[END_OF_BLOCK]:
            cur |= (int(ch) << bit)
            bit -= 1
            if bit < 0:
                buf.append(cur)
                cur = 0
                bit = 7
        if bit != 7:
            buf.append(cur)
            cur = 0
            bit = 7
    return bytes(buf)


# ============================================================================
#  QAK parse / build
# ============================================================================

def _cstr(data, off, size):
    raw = data[off:off + size]
    s = raw.split(b'\x00')[0].decode('ascii')
    if raw != s.encode('ascii') + b'\x00' * (size - len(s)):
        raise ValueError(f"non-zero padding in string field at 0x{off:x}")
    return s


def _pstr(s, size):
    b = s.encode('ascii')
    if len(b) > size:
        raise ValueError(f'string too long for a {size}-byte field: {s!r}')
    return b + b'\x00' * (size - len(b))


# QAK variants: number of sections -> physical order of the sections (None = 4-byte alignment)
LAYOUTS = {
    11: (0, 1, 2, 3, 4, 5, 6, None, 8, 7, 9, 10),     # Le Plus Malin des Français (SCES-55386)
    9: (0, 1, 2, 3, 4, 5, None, 7, 6, 8),             # Escuela de Talentos (SCES-55213)
}
LISTSECS = {11: (8, 7), 9: (7, 6, 8)}                  # id-index sections, in physical order
# S0 resource entry: 16 bytes [id, id2, u8, u8, frame, type, sub, aspect, flag] (11 sections);
# 20 bytes [id, id2, id3, u16, frame, type, sub, u8, u8] (9 sections: id = id2 = id3, frame in pics00x.rsv)
S0_FORMAT = {11: '<IIBBHBBBB', 9: '<IIIHHBBBB'}


def _parse_listsec(data, p, end):
    """Sorted id index: head (first, max, nck, ptr_tail, count, ptr_list), ids, separator, checkpoints."""
    if data[p:end] == b'\x00' * (end - p):
        return {'empty': True, 'size': end - p}
    h = struct.unpack_from('<6I', data, p)
    first, val1, nck, ptr_tail, cnt, ptr_list = h
    if ptr_list != p + 24:
        raise ValueError(f"listsec ptr_list 0x{ptr_list:x} != 0x{p+24:x}")
    ids = []
    for i in range(cnt):
        a, b = struct.unpack_from('<II', data, ptr_list + i * 8)
        if b != 0:
            raise ValueError("listsec id pair second != 0")
        ids.append(a)
    if ptr_tail != ptr_list + cnt * 8:
        raise ValueError("listsec ptr_tail mismatch")
    sep = struct.unpack_from('<II', data, ptr_tail)
    if sep != (first, 0):
        raise ValueError(f"listsec separator {sep}")
    if first != ids[0]:
        raise ValueError("listsec first != ids[0]")
    npairs = nck - 1
    pairs = [list(struct.unpack_from('<II', data, ptr_tail + 8 + i * 8))
             for i in range(npairs)]
    if ptr_tail + 8 + npairs * 8 != end:
        raise ValueError(f"listsec end 0x{ptr_tail + 8 + npairs*8:x} != 0x{end:x}")
    return {'empty': False, 'val1': val1, 'ids': ids, 'checkpoints': pairs}


def _build_listsec(sec, base):
    if sec['empty']:
        return b'\x00' * sec['size']
    out = bytearray()
    ids = sec['ids']
    cnt = len(ids)
    nck = len(sec['checkpoints']) + 1
    ptr_list = base + 24
    ptr_tail = ptr_list + cnt * 8
    out += struct.pack('<6I', ids[0], sec['val1'], nck, ptr_tail, cnt, ptr_list)
    for a in ids:
        out += struct.pack('<II', a, 0)
    out += struct.pack('<II', ids[0], 0)
    for a, b in sec['checkpoints']:
        out += struct.pack('<II', a, b)
    return bytes(out)


def make_listsec(ids, stride=None):
    """Sorted id index for IDS. STRIDE = checkpoint spacing; default = the rule of the original packs of both
    editions (stride isqrt(n), count // stride - 1 checkpoints at stride, 2*stride...)."""
    import math
    ids = sorted(ids)
    if stride is None:
        stride = max(1, math.isqrt(len(ids)))
        n = len(ids) // stride - 1
        cps = [[ids[k * stride], k * stride] for k in range(1, n + 1)]
    else:
        cps = [[ids[i], i] for i in range(stride, len(ids), stride)]
    return {'empty': False, 'val1': ids[-1], 'ids': ids, 'checkpoints': cps}


def parse_qak(data):
    """Parse a QAK file into a JSON-serializable dict (lossless). Keys added for the 9-section
    variant only ('nsec', 'skin', 's1_lang'), so French metadata stays as it was."""
    q = {}
    bom, ver, f04, z0, nsec, idxoff, flags = struct.unpack_from('<HHHHIII', data, 0)
    if bom != 0xFFFE or idxoff != 0x17C:
        raise ValueError("bad QAK header")
    if nsec not in LAYOUTS:
        raise ValueError(f"nsec={nsec} (known QAK variants: {sorted(LAYOUTS)})")
    if nsec != 11:
        q['nsec'] = nsec
    q['version'] = ver
    q['field_04'] = f04
    q['field_06'] = z0
    q['flags'] = flags
    q['pack_name'] = _cstr(data, 0x14, 192)
    q['copyright'] = _cstr(data, 0xD4, 128)
    skin = _cstr(data, 0x154, 32)
    if skin:
        q['skin'] = skin
    q['language'] = _cstr(data, 0x174, 4)
    q['field_178'] = struct.unpack_from('<I', data, 0x178)[0]

    secs = []
    for i in range(nsec):
        ptr, cnt, typ = struct.unpack_from('<IHH', data, 0x17C + i * 8)
        if typ != i:
            raise ValueError(f"index[{i}].type={typ}")
        secs.append((ptr, cnt))

    # --- physical order check ---------------------------------------------
    present = [(ptr, cnt, t) for t, (ptr, cnt) in enumerate(secs) if ptr > 0]
    order = [t for ptr, cnt, t in sorted(present)]
    expected_order = [t for t in LAYOUTS[nsec] if t is not None and secs[t][0] > 0]
    if order != expected_order:
        raise ValueError(f"unexpected physical order {order}")
    first_ptr = sorted(p for p, c, t in present)[0]
    if first_ptr != 0x17C + 8 * nsec:
        raise ValueError(f"first section at 0x{first_ptr:x}")

    # --- S0: categories (16 B) ---------------------------------------------
    p, n = secs[0]
    fmt = S0_FORMAT[nsec]
    size = struct.calcsize(fmt)
    q['s0'] = [list(struct.unpack_from(fmt, data, p + i * size)) for i in range(n)]

    # --- S1: questions (36 B) ----------------------------------------------
    p, n = secs[1]
    q['s1'] = []
    db_ids = []
    lang_tags = set()
    for i in range(n):
        o = p + i * 36
        dbid, = struct.unpack_from('<I', data, o)
        lang_tags.add(bytes(data[o + 4:o + 8]))
        fields = struct.unpack_from('<HHHHHHHH', data, o + 8)   # 8 u16: 0x08..0x17
        seqid, = struct.unpack_from('<I', data, o + 0x18)
        tail = list(data[o + 0x1C:o + 0x24])                    # 8 bytes
        db_ids.append(dbid)
        q['s1'].append(list(fields) + [seqid] + tail)
    q['db_ids'] = db_ids
    if len(lang_tags) > 1:
        raise ValueError(f"S1 language tags differ: {sorted(lang_tags)}")
    if lang_tags and lang_tags != {_pstr(q['language'], 4)}:
        q['s1_lang'] = _cstr(next(iter(lang_tags)), 0, 4)

    # --- S2 (4 B) -----------------------------------------------------------
    p, n = secs[2]
    q['s2'] = [list(struct.unpack_from('<HH', data, p + i * 4)) for i in range(n)]

    # --- S3 (8 B) -----------------------------------------------------------
    p, n = secs[3]
    q['s3'] = [list(struct.unpack_from('<HHHH', data, p + i * 8)) for i in range(n)]

    # --- S4 (4 B) -----------------------------------------------------------
    p, n = secs[4]
    q['s4'] = [list(struct.unpack_from('<HH', data, p + i * 4)) for i in range(n)]

    # --- S5 (2 B) -----------------------------------------------------------
    p, n = secs[5]
    q['s5'] = list(struct.unpack_from(f'<{n}H', data, p)) if n else []

    if nsec == 9:
        end5 = p + n * 2
        pad = (-end5) % 4
        if data[end5:end5 + pad] != b'\x00' * pad:
            raise ValueError("S5 padding not zero")
        p7, p6, p8 = secs[7][0], secs[6][0], secs[8][0]
        q['s7'] = _parse_listsec(data, p7, p6)
        q['s6'] = _parse_listsec(data, p6, p8)
        q['s8'] = _parse_listsec(data, p8, len(data))
        return q

    # --- S6 (2 B) -----------------------------------------------------------
    p, n = secs[6]
    q['s6'] = list(struct.unpack_from(f'<{n}H', data, p)) if n else []
    end6 = p + n * 2
    pad6 = (-end6) % 4
    if data[end6:end6 + pad6] != b'\x00' * pad6:
        raise ValueError("S6 padding not zero")

    # physical: ... S6 pad | S8 | S7 | S9 | S10
    p8, _ = secs[8]
    p7, _ = secs[7]
    p9, _ = secs[9]
    q['s8'] = _parse_listsec(data, p8, p7)
    q['s7'] = _parse_listsec(data, p7, p9)

    # --- S9 (40 B) -----------------------------------------------------------
    v = struct.unpack_from('<10I', data, p9)
    if v[2] != 1 or v[4] != 1 or v[3] != p9 + 32 or v[5] != p9 + 24:
        raise ValueError(f"S9 layout {v}")
    if not (v[0] == v[1] == v[6] == v[8]) or v[7] != 0 or v[9] != 0:
        raise ValueError(f"S9 values {v}")
    q['s9_count'] = v[0]

    # --- S10: head + list_b (id,value pairs) + list_a (id,value pairs) -------
    p10, _ = secs[10]
    h = struct.unpack_from('<6I', data, p10)
    v0, v1, n_a, ptr_a, n_b, ptr_b = h
    if ptr_b != p10 + 24:
        raise ValueError(f"S10 head {h}")
    list_b = [list(struct.unpack_from('<II', data, ptr_b + i * 8))
              for i in range(n_b)]
    if ptr_a != ptr_b + n_b * 8:
        raise ValueError("S10 ptr_a mismatch")
    list_a = [list(struct.unpack_from('<II', data, ptr_a + i * 8))
              for i in range(n_a)]
    end10 = ptr_a + n_a * 8
    if end10 != len(data):
        raise ValueError(f"S10 end 0x{end10:x} != file end 0x{len(data):x}")
    q['s10_v0'] = v0
    q['s10_v1'] = v1
    q['s10_list_b'] = list_b
    q['s10_list_a'] = list_a

    return q


def no_intro_questions(qak, nblocks):
    """Indexes of the questions of a 6-block pack (question, intro, 4 answers) stored with 5 blocks: no intro.
    Seen on SCES-55388 (PRT p0001s2_pointbuilder / _fastestfinger, 3 questions each): their S3 holds one row
    (question block, type 1) instead of two, and their 4 answers follow the question block. Empty set when
    the pack is regular (or not of that shape)."""
    nq = len(qak['s1'])
    if qak.get('nsec', 11) != 11 or not nq or nblocks >= 6 * nq or nblocks < 5 * nq:
        return set()
    short, blk = set(), 1
    for i, s1 in enumerate(qak['s1']):
        s3 = qak['s3'][s1[4]:s1[4] + s1[14]]
        s4 = qak['s4'][s1[8] & 0xFFFF:(s1[8] & 0xFFFF) + s1[16]]
        refs = [r[2] for r in s3] + [r[0] for r in s4]
        if len(refs) == 6 and refs == list(range(blk, blk + 6)):
            blk += 6
        elif len(refs) == 5 and [r[3] for r in s3] == [1] and refs == list(range(blk, blk + 5)):
            short.add(i)
            blk += 5
        else:
            return set()
    return short if blk - 1 == nblocks else set()


def build_qak(q):
    """Rebuild QAK bytes from a parse_qak() dict."""
    nsec = q.get('nsec', 11)
    buf = bytearray()
    buf += struct.pack('<HHHHIII', 0xFFFE, q['version'], q['field_04'],
                       q['field_06'], nsec, 0x17C, q['flags'])
    buf += _pstr(q['pack_name'], 192)
    buf += _pstr(q['copyright'], 128)
    buf += _pstr(q.get('skin', ''), 32)
    buf += _pstr(q['language'], 4)
    buf += struct.pack('<I', q['field_178'])
    idx_off = len(buf)
    buf += b'\x00' * (8 * nsec)
    assert len(buf) == 0x17C + 8 * nsec

    ptrs = {}

    # S0
    ptrs[0] = (len(buf) if q['s0'] else 0, len(q['s0']))
    for e in q['s0']:
        buf += struct.pack(S0_FORMAT[nsec], *e)

    # S1
    nq = len(q['s1'])
    ptrs[1] = (len(buf), nq)
    lang4 = _pstr(q.get('s1_lang', q['language']), 4)
    for dbid, f in zip(q['db_ids'], q['s1']):
        buf += struct.pack('<I', dbid)
        buf += lang4
        buf += struct.pack('<HHHHHHHH', *f[0:8])
        buf += struct.pack('<I', f[8])
        buf += bytes(f[9:17])

    # S2
    ptrs[2] = (len(buf) if q['s2'] else 0, len(q['s2']))
    for e in q['s2']:
        buf += struct.pack('<HH', *e)

    # S3
    ptrs[3] = (len(buf) if q['s3'] or nsec == 11 else 0, len(q['s3']))
    for e in q['s3']:
        buf += struct.pack('<HHHH', *e)

    # S4
    ptrs[4] = (len(buf) if q['s4'] or nsec == 11 else 0, len(q['s4']))
    for e in q['s4']:
        buf += struct.pack('<HH', *e)

    # S5
    ptrs[5] = (len(buf), len(q['s5']))
    buf += struct.pack(f'<{len(q["s5"])}H', *q['s5'])

    if nsec == 9:
        buf += b'\x00' * ((-len(buf)) % 4)
        for t in (7, 6, 8):
            ptrs[t] = (len(buf), 1)
            buf += _build_listsec(q[f's{t}'], len(buf))
        for t in range(nsec):
            ptr, cnt = ptrs[t]
            struct.pack_into('<IHH', buf, idx_off + t * 8, ptr, cnt, t)
        return bytes(buf)

    # S6 + align
    ptrs[6] = (len(buf), len(q['s6']))
    buf += struct.pack(f'<{len(q["s6"])}H', *q['s6'])
    buf += b'\x00' * ((-len(buf)) % 4)

    # S8 then S7
    s8 = _build_listsec(q['s8'], len(buf))
    ptrs[8] = (len(buf), 1)
    buf += s8
    s7 = _build_listsec(q['s7'], len(buf))
    ptrs[7] = (len(buf), 1)
    buf += s7

    # S9
    p9 = len(buf)
    ptrs[9] = (p9, 1)
    c = q['s9_count']
    buf += struct.pack('<10I', c, c, 1, p9 + 32, 1, p9 + 24, c, 0, c, 0)

    # S10
    p10 = len(buf)
    ptrs[10] = (p10, 1)
    list_b = q['s10_list_b']
    list_a = q['s10_list_a']
    ptr_b = p10 + 24
    ptr_a = ptr_b + len(list_b) * 8
    buf += struct.pack('<6I', q['s10_v0'], q['s10_v1'], len(list_a), ptr_a,
                       len(list_b), ptr_b)
    for t, c in list_b:
        buf += struct.pack('<II', t, c)
    for t, o in list_a:
        buf += struct.pack('<II', t, o)

    for t in range(11):
        ptr, cnt = ptrs[t]
        struct.pack_into('<IHH', buf, idx_off + t * 8, ptr, cnt, t)

    return bytes(buf)


# ============================================================================
#  STR / ADT
# ============================================================================

def build_str(block_texts):
    return ('\r\n'.join(block_texts) + '\r\n').encode('utf-16-le')


def parse_str(data):
    lines = data.decode('utf-16-le').split('\r\n')
    if lines[-1] != '':
        raise ValueError("str missing trailing newline")
    return lines[:-1]


ADT_HEADER = 'Id\tResource \tQuestion\tRight Answer\tWrong Answer\tWrong Answer\tWrong Answer'


def adt_decode(data, encoding='cp1252'):
    text = data.decode(encoding)
    if text.encode(encoding) != data:
        raise ValueError(f"adt not {encoding} round-trippable")
    return text


def parse_adt(data, encoding='cp1252'):
    """Return (header, rows) where rows = list of column lists."""
    text = adt_decode(data, encoding)
    lines = text.split('\r\n')
    if lines[-1] != '':
        raise ValueError("adt missing trailing newline")
    return lines[0], [l.split('\t') for l in lines[1:-1]]


def build_adt(header, rows, encoding='cp1252'):
    lines = [header] + ['\t'.join(r) for r in rows]
    return ('\r\n'.join(lines) + '\r\n').encode(encoding)


def parse_adt_flat(data, encoding='cp1252'):
    """Flat ADT (factfiction packs of SCES-55213): header line, then ONE line of 'id\tresource\ttext\t'
    triples and no trailing newline. Return (header, [[id, resource, text], ...])."""
    text = adt_decode(data, encoding)
    header, sep, rest = text.partition('\r\n')
    if not sep or '\r\n' in rest or (rest and not rest.endswith('\t')):
        raise ValueError("not a flat adt")
    tok = rest[:-1].split('\t') if rest else []
    if len(tok) % 3:
        raise ValueError("flat adt: not id/resource/text triples")
    return header, [tok[i:i + 3] for i in range(0, len(tok), 3)]


def build_adt_flat(header, rows, encoding='cp1252'):
    return (header + '\r\n' + ''.join('\t'.join(r) + '\t' for r in rows)).encode(encoding)
