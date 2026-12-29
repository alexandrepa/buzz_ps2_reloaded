#!/usr/bin/env python3
"""
pack_edit.py — Change the questions of existing round packs, for any edition (QAK variant 9 or 11).

A pack is split into question entries (S1 entry + its runs in S0/S2/S3/S4/S5[/S6] + its text blocks + its
.adt row) and reassembled after editing: run starts and block references are recomputed, exactly as the
original packs are laid out. Splitting then assembling an unchanged pack gives the original bytes back
(checked by tests/test_offline.py on every pack of every edition).

S1 field positions (indices in the codec's S1 list: 8 u16 at 0x08..0x17, the u32 at 0x18, 8 bytes 0x1C..0x23):

  variant 11 (SCES-55386)            variant 9 (SCES-55213, no S6 u16 list: fields shift by one u16)
  0x0C S6 start   0x1F S6 count      -
  0x0E S2 start   0x20 S2 count      0x0C S2 start (0xFFFF = none)   0x20 S2 count
  0x10 S3 start   0x21 S3 count      0x0E S3 start                   0x21 S3 count
  0x12 S5 start   0x22 S5 count      0x10 S5 start                   0x22 S5 count
  0x18 S4 start   0x23 S4 count      0x16 S4 start (0xFFFF = none)   0x23 S4 count
                                     0x18 u16 flags, 0x1A question type (0 trivia, 3 order,
                                     5 fact, 6 fiction), 0x1B subject 1..6, 0x1C level (1 = y3)

S3 rows = [voice id low, voice id high, 1-based block, row type]; S4 rows = [1-based block, type]
(type 5 = correct answer, 1 = wrong). Block references are shifted with the question.
Variant 9 index sections: S7 = sorted question ids (a superset of the pack's ids: it lists the ids of
every level up to this one), S6 = resource ids, S8 = category ids (S5 values). New question ids are added
to S7 (checkpoints recomputed with the rule of the original packs, codec.make_listsec).

Library:
    pk = Pack.load(files, edition, name)          # files: ext -> bytes
    pk.replace([{'texts': [...], 'truth': True|None}, ...], new_id)   # count may change
    pk.edit({db_id: {'texts': [...], 'truth': ...}})
    files = pk.build()
"""
import copy
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import buzz_round_codec as C        # noqa: E402

FIELDS = {
    # name: (index of start in s1 list, index of count, kind) ; 'u16' start, 'lo' = low half of s1[8]
    11: {'s6': (2, 12, 'u16'), 's2': (3, 13, 'u16'), 's3': (4, 14, 'u16'), 's5': (5, 15, 'u16'),
         's4': (8, 16, 'lo')},
    9: {'s2': (2, 13, 'u16'), 's3': (3, 14, 'u16'), 's5': (4, 15, 'u16'), 's4': (7, 16, 'u16')},
}
QTYPE_FACT, QTYPE_FICTION = 5, 6
I9_TYPE_WORD = 8                    # s1[8] (u32 at 0x18): byte 0x1A = question type (variant 9)
NO_VOICE_BASE = 900000000           # dropped voice: S3 voice id = this + db id (Sound/69000xxxxx.vgp, never shipped)


class PackError(Exception):
    pass


def _get(s1, spec):
    i, n, kind = spec
    start = s1[i] & 0xFFFF if kind == 'lo' else s1[i]
    return start, s1[n]


def _set(s1, spec, start, count):
    i, n, kind = spec
    if count == 0 and kind == 'u16' and s1[i] == 0xFFFF:
        pass                         # "none" marker kept as in the original
    elif kind == 'lo':
        s1[i] = (s1[i] & 0xFFFF0000) | start
    else:
        s1[i] = start
    s1[n] = count


class Pack:
    def __init__(self, name, q, bpq, entries, adt_header, flat, encoding, files):
        self.name, self.q, self.bpq, self.entries = name, q, bpq, entries
        self.adt_header, self.flat, self.encoding, self.files = adt_header, flat, encoding, files
        self.nsec = q.get('nsec', 11)
        self.changed = False

    # ------------------------------------------------------------------ split
    @classmethod
    def load(cls, files, encoding='cp1252', name=''):
        q = C.parse_qak(files['qak'])
        nb, ent = C.parse_hdr(files['hdr'])
        blocks = C.decode_hst(files['hst'], ent, nb)
        nq = len(q['s1'])
        short = C.no_intro_questions(q, nb)         # 6-block questions stored without their intro block
        if not nq or (nb % nq and not short):
            raise PackError(f'{name}: {nb} blocks for {nq} questions')
        bpq = 6 if short else nb // nq
        flat = not files['adt'].endswith(b'\r\n')
        header, adt_rows = (C.parse_adt_flat if flat else C.parse_adt)(files['adt'], encoding)
        if len(adt_rows) != nq:
            raise PackError(f'{name}: {len(adt_rows)} adt rows for {nq} questions')
        fields = FIELDS[q.get('nsec', 11)]
        entries, blk = [], 0
        for i, s1 in enumerate(q['s1']):
            n = bpq - 1 if i in short else bpq
            texts = [''.join(map(chr, b)) for b in blocks[blk:blk + n]]
            e = {'s1': list(s1), 'db': q['db_ids'][i], 'adt': list(adt_rows[i]), 'blk0': blk,
                 'texts': [texts[0], ''] + texts[1:] if i in short else texts}
            if i in short:
                e['no_intro'] = True                # texts[1] = '' is not a block of the pack
            blk += n
            for sec, spec in fields.items():
                start, count = _get(s1, spec)
                e[sec] = copy.deepcopy(q[sec][start:start + count]) if count else []
            e['s0'] = [list(q['s0'][r[0]]) for r in e['s2']]
            e['s0_index'] = [r[0] for r in e['s2']]     # resources are shared between questions
            entries.append(e)
        return cls(name, q, bpq, entries, header, flat, encoding, files)

    # ------------------------------------------------------------------ assemble
    def build(self):
        """Files (ext -> bytes) of the pack from self.entries."""
        if not self.changed:
            return dict(self.files)
        q = self.q
        new = copy.deepcopy(q)
        fields = FIELDS[self.nsec]
        for key in ('s1', 's2', 's3', 's4', 's5', 'db_ids') + (('s6',) if self.nsec == 11 else ()):
            new[key] = []
        new['s0'] = [list(x) for x in q['s0']]          # kept: entries point into it (shared resources)
        texts, adt_rows = [], []
        blk = 0
        for k, e in enumerate(self.entries):
            shift = blk - e['blk0']
            own = [t for j, t in enumerate(e['texts']) if not (j == 1 and e.get('no_intro'))]
            blk += len(own)
            s1 = list(e['s1'])
            for sec, spec in fields.items():
                rows = e[sec]
                if sec == 's2':
                    idx = []
                    for j, s0 in enumerate(e['s0']):
                        old = e.get('s0_index', [None] * len(e['s0']))[j]
                        if old is None or new['s0'][old] != s0:
                            new['s0'].append(list(s0))
                            old = len(new['s0']) - 1
                        idx.append(old)
                    rows = [[i] + r[1:] for i, r in zip(idx, rows)]
                elif sec == 's3':
                    rows = [[r[0], r[1], r[2] + shift, r[3]] for r in rows]
                elif sec == 's4' and self.bpq != 2:
                    rows = [[r[0] + shift, r[1]] for r in rows]
                _set(s1, spec, len(new[sec]), len(rows))
                new[sec] += [list(r) if isinstance(r, list) else r for r in rows]
            new['s1'].append(s1)
            new['db_ids'].append(e['db'])
            texts += own
            adt_rows.append(e['adt'])
        self._indexes(new)
        blocks = [[ord(c) for c in t] for t in texts]
        hdr, ent = C.build_hdr(blocks)
        build_adt = C.build_adt_flat if self.flat else C.build_adt
        return {'qak': C.build_qak(new), 'hdr': hdr, 'hst': C.build_hst(blocks, ent), 'str': C.build_str(texts),
                'adt': build_adt(self.adt_header, adt_rows, self.encoding)}

    def _indexes(self, new):
        ids = set(new['db_ids'])
        if self.nsec == 9:
            known = set(self.q['s7']['ids']) if not self.q['s7']['empty'] else set()
            if not ids <= known:                     # new questions: add their ids to the question index
                new['s7'] = C.make_listsec(known | ids)
            return
        # variant 11 (French): S8 = exactly the pack's ids, S10 = S6 category counts
        if not self.q['s8'].get('empty') and sorted(ids) != self.q['s8']['ids']:
            new['s8'] = C.make_listsec(ids)
        if new['s6'] != self.q['s6']:               # the originals hold template counts: kept when unchanged
            counts = {}
            for v in new['s6']:
                counts[v] = counts.get(v, 0) + 1
            new['s10_list_b'] = [[t, counts.get(t, 0)] for t, _ in self.q['s10_list_b']]

    # ------------------------------------------------------------------ edits
    def _apply(self, e, item, voice):
        texts = item['texts']
        if len(texts) != self.bpq:
            raise PackError(f'{self.name}: a question needs {self.bpq} texts, got {len(texts)}: {texts}')
        texts = [old if t is None else t for t, old in zip(texts, e['texts'])]     # None = keep
        if e.get('no_intro') and texts[1]:
            raise PackError(f'{self.name}: question {e["db"]} has no intro block (leave the intro empty)')
        e['texts'] = list(texts)
        if self.flat:
            e['adt'] = [str(e['db']), e['adt'][1], texts[0]]
        elif self.bpq == 5:
            e['adt'] = [str(e['db']), e['adt'][1]] + list(texts)
        elif self.bpq == 6:
            e['adt'] = [str(e['db']), e['adt'][1], texts[0], texts[2], texts[3], texts[4], texts[5]]
        else:
            raise PackError(f'{self.name}: packs with {self.bpq} blocks per question cannot be edited')
        truth = item.get('truth')
        if truth is not None:
            if self.nsec != 9 or self.bpq != 2:
                raise PackError(f'{self.name}: true/false only applies to factfiction packs')
            w = e['s1'][I9_TYPE_WORD]
            e['s1'][I9_TYPE_WORD] = (w & ~0xFF0000) | ((QTYPE_FACT if truth else QTYPE_FICTION) << 16)
        if voice == 'drop':
            v = NO_VOICE_BASE + e['db']
            e['s3'] = [[v & 0xFFFF, v >> 16, r[2], r[3]] for r in e['s3']]
        self.changed = True

    def text_entries(self):
        """Questions without a media resource (the only ones a CSV can describe)."""
        return [e for e in self.entries if not e['s2']]

    def replace(self, items, next_id, voice='drop'):
        """Replace the text questions of the pack by ITEMS (media questions are kept, first, as the engine
        expects). Each new question takes the structure and the id of an original text question (subject,
        category, level...), picked evenly over the pack so every subject keeps questions; questions beyond
        the original count reuse the models in turn with new ids from NEXT_ID()."""
        media = [e for e in self.entries if e['s2']]
        protos = self.text_entries()
        if not protos:
            raise PackError(f'{self.name}: no text question to use as a model')
        n, m = len(items), len(protos)
        picks = [protos[k * m // n] for k in range(n)] if n <= m else [protos[k % m] for k in range(n)]
        out = []
        for k, (item, proto) in enumerate(zip(items, picks)):
            e = copy.deepcopy(proto)
            if k >= m:
                e['db'] = next_id()
            self._apply(e, item, voice)
            out.append(e)
        self.entries = media + out
        self.changed = True

    def append(self, items, next_id, voice='drop'):
        """Add ITEMS after the existing questions (structure of the original text questions in turn)."""
        protos = self.text_entries()
        if not protos:
            raise PackError(f'{self.name}: no text question to use as a model')
        for k, item in enumerate(items):
            e = copy.deepcopy(protos[k % len(protos)])
            e['db'] = next_id()
            self._apply(e, item, voice)
            self.entries.append(e)
        self.changed = True

    def edit(self, by_id, voice='drop'):
        """Change the questions whose db id is in BY_ID ({id: item}); returns the ids found."""
        found = set()
        for e in self.entries:
            if e['db'] in by_id:
                self._apply(e, by_id[e['db']], voice)
                found.add(e['db'])
        return found


def combine(base, parts):
    """Rebuild BASE (a pack made of other packs, e.g. trivia_all = trivia_picture + trivia_nonasset on
    SCES-55213, edition structure.derived) from the current entries of PARTS, keeping BASE's header and
    question order (questions kept in place, new ones appended, removed ones dropped)."""
    for p in parts:
        if p.bpq != base.bpq:
            raise PackError(f'{base.name}: {p.name} has {p.bpq} blocks per question, not {base.bpq}')
    src = [e for p in parts for e in p.entries]
    by_id = {e['db']: e for e in src}
    if len(by_id) != len(src):
        raise PackError(f'{base.name}: the same question id is in two of its parts')
    order = [e['db'] for e in base.entries if e['db'] in by_id]
    seen = set(order)
    order += [e['db'] for e in src if e['db'] not in seen]
    base.entries = [copy.deepcopy(by_id[i]) for i in order]
    base.changed = True
    return base
