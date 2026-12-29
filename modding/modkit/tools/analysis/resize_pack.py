#!/usr/bin/env python3
"""
resize_pack.py — Build a round pack with an arbitrary number of questions from a template pack.

Questions are copied cyclically from the template (media questions stay before text-only
ones, as the engine expects) and every structure is rebuilt consistently, following the
layout verified in the ELF (docs/engine/question-pipeline.md, docs/formats/questions.md):

  S1   one 36-byte entry per question; run starts recomputed (S6/S2/S3/S5/S4 indices)
  S0/S2 resources of media questions (one S0 copy per question)
  S3/S4 block indices shifted to the new question position (S4 4th row keeps pointing
       to the next question's first block, as in the original packs)
  S5/S6 copied per question (S6 values are subject category ids)
  S8   sorted db-id index + checkpoint every 10 ids; S7 kept as in the template
  S9   kept (115 in every original pack)
  S10  per-category counts recomputed from the new S6
  HDR/HST/STR/ADT rebuilt from the new texts (Huffman identical to the game's)

Supported: standard 6-block rounds (stoptheclock, finalcountdown, passthebomb, piefight,
pointbuilder, fastestfinger, highstakes) and new pointstealer packs (build_pointstealer_pack:
2 blocks per question, 4 answer pictures). allthatapply (never played on PS2) is not.

Usage (library):  files = resize(template_files, n, id_base, tag=True)
                  files = build_text_pack(template_files, questions, id_base, pack_name)
CLI:  python3 resize_pack.py ISO PACK N ID_BASE OUT_DIR
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import buzz_iso_audit as A      # noqa: E402

C, T = A.C, A.T
STANDARD = ('stoptheclock', 'finalcountdown', 'passthebomb', 'piefight',
            'pointbuilder', 'fastestfinger', 'highstakes')

# indices into the codec's S1 list: 8 u16 (0x08..0x17), u32 0x18, 8 bytes 0x1C..0x23
I_S6, I_S2, I_S3, I_S5 = 2, 3, 4, 5
I_SEQ = 8                       # u32 at 0x18: low u16 = S4 index, high u16 = flags
I_S6N, I_NRES, I_S3N, I_S5N, I_S4N = 12, 13, 14, 15, 16


def split_template(files, bpq_expected=6):
    q = C.parse_qak(files['qak'])
    nb, ent = C.parse_hdr(files['hdr'])
    blocks = C.decode_hst(files['hst'], ent, nb)
    nq = len(q['s1'])
    bpq = nb // nq
    if bpq != bpq_expected:
        raise ValueError(f'{bpq} blocks/question, expected {bpq_expected}')
    _, adt_rows = C.parse_adt(files['adt'])
    out = []
    for i, s1 in enumerate(q['s1']):
        e = {'s1': list(s1), 'db': q['db_ids'][i], 'adt': list(adt_rows[i]),
             'texts': [''.join(map(chr, b)) for b in blocks[i * bpq:(i + 1) * bpq]]}
        e['s6'] = q['s6'][s1[I_S6]:s1[I_S6] + s1[I_S6N]]
        e['s3'] = [list(r) for r in q['s3'][s1[I_S3]:s1[I_S3] + s1[I_S3N]]]
        e['s5'] = q['s5'][s1[I_S5]:s1[I_S5] + s1[I_S5N]]
        s4i = s1[I_SEQ] & 0xFFFF
        e['s4'] = [list(r) for r in q['s4'][s4i:s4i + s1[I_S4N]]]
        e['s2'] = [list(q['s2'][s1[I_S2] + k]) for k in range(s1[I_NRES])] if s1[I_NRES] else []
        e['s0'] = [list(q['s0'][r[0]]) for r in e['s2']]
        e['blk0'] = i * bpq
        out.append(e)
    return q, out


def assemble(files, q, order, id_base, tag=False, pack_name=None):
    """Build pack files from ORDER (list of question entries as returned by split_template,
    possibly with replaced 'texts'/'s3'/'adt'). Media questions must come first."""
    new = dict(q)
    for key in ('s0', 's1', 's2', 's3', 's4', 's5', 's6', 'db_ids'):
        new[key] = []
    texts, adt_rows = [], []
    for k, e in enumerate(order):
        shift = k * 6 - e['blk0']
        s1 = list(e['s1'])
        s1[I_S6] = len(new['s6'])
        s1[I_S3] = len(new['s3'])
        s1[I_S5] = len(new['s5'])
        s1[I_SEQ] = (e['s1'][I_SEQ] & 0xFFFF0000) | len(new['s4'])
        if e['s2']:
            s1[I_S2] = len(new['s2'])
            for r, s0 in zip(e['s2'], e['s0']):
                new['s2'].append([len(new['s0'])] + r[1:])
                new['s0'].append(list(s0))
        new['s1'].append(s1)
        new['s6'] += e['s6']
        new['s5'] += e['s5']
        new['s3'] += [[r[0], r[1], r[2] + shift, r[3]] for r in e['s3']]
        new['s4'] += [[r[0] + shift, r[1]] for r in e['s4']]
        db = e.get('db', id_base + k)
        new['db_ids'].append(db)
        t = list(e['texts'])
        if tag:
            t[0] = f'Q{k + 1} {t[0]}'
        texts += t
        adt = list(e['adt'])
        adt[0] = str(db)
        if e.get('asset') is not None:
            adt[1] = f"{e['asset']}  "
        adt[2:7] = [t[0], t[2], t[3], t[4], t[5]]
        adt_rows.append(adt)
    return finish(files, q, new, texts, adt_rows, pack_name)


def finish(files, q, new, texts, adt_rows, pack_name=None):
    """S8 index, S10 counts, text files and ADT of a rebuilt pack."""
    if pack_name:
        new['pack_name'] = pack_name
    ids = sorted(new['db_ids'])
    if not q['s8'].get('empty'):
        new['s8'] = {'empty': False, 'val1': ids[-1], 'ids': ids,
                     'checkpoints': [[ids[i], i] for i in range(10, len(ids), 10)]}
    counts = {}
    for v in new['s6']:
        counts[v] = counts.get(v, 0) + 1
    new['s10_list_b'] = [[t_, counts.get(t_, 0)] for t_, _ in q['s10_list_b']]

    blocks = [[ord(c) for c in s_] for s_ in texts]
    hdr, ent = C.build_hdr(blocks)
    return {'qak': C.build_qak(new), 'hdr': hdr, 'hst': C.build_hst(blocks, ent),
            'str': C.build_str(texts),
            'adt': C.build_adt(C.parse_adt(files['adt'])[0], adt_rows)}


def resize(files, n, id_base, tag=True, pack_name=None):
    q, src = split_template(files)
    media = [e for e in src if e['s1'][I_NRES]]
    text = [e for e in src if not e['s1'][I_NRES]]
    n_media = round(n * len(media) / len(src)) if media else 0
    order = [media[k % len(media)] for k in range(n_media)] + \
            [text[k % len(text)] for k in range(n - n_media)]
    return assemble(files, q, order, id_base, tag, pack_name)


PICTURE_ID_BASE = 20000         # S0 id of a new picture = PICTURE_ID_BASE + frame (originals stay < 1000)
WAVE, VIDEO, PICTURE = 1, 2, 3  # S0 resource types


def media_proto(src, rtype=PICTURE):
    """First question of the template with one resource of type RTYPE (S0 +0x0C), or None."""
    return next((e for e in src if e['s1'][I_NRES] == 1 and e['s0'][0][5] == rtype), None)


def picture_proto(src):
    return media_proto(src, PICTURE)


def media_of(item):
    """(type, value) of a question item: 'frame' = pics001 picture, 'media' = (WAVE|VIDEO, id2)."""
    if item.get('frame') is not None:
        return PICTURE, item['frame']
    return item.get('media')


def build_text_pack(files, questions, id_base, pack_name=None):
    """New pack from QUESTIONS = [{'texts': [question, intro, correct, w1, w2, w3], 'voice': u32 voice id,
    optional 'frame': pics001 frame index | 'media': (WAVE or VIDEO, id2), optional 'db': db id}].
    Text questions use the first text-only question of the template as structure, media questions its
    first question of the same resource type (S0 ids/frame replaced: picture -> id 20000+frame,
    wave/video -> [id2+1, id2], file 1%06d of id2 in SONGCLIP Sound/ or media-PAK Videos/); media questions
    are placed first, as the engine expects. The voice id goes to both S3 rows (6%09d, 7%09d)."""
    q, src = split_template(files)
    text = [e for e in src if not e['s1'][I_NRES]]
    if not text:
        raise ValueError('template pack has no text-only question')
    media, plain = [], []
    for k, item in enumerate(questions):
        if len(item['texts']) != 6:
            raise ValueError('a question needs 6 texts: question, intro, correct, 3 wrong')
        v = item['voice']
        m = media_of(item)
        proto = media_proto(src, m[0]) if m else text[0]
        if proto is None:
            raise ValueError(f'template pack has no question of resource type {m[0]}')
        e = dict(proto)
        e['texts'] = list(item['texts'])
        e['s3'] = [[v & 0xFFFF, v >> 16, r[2], r[3]] for r in e['s3']]
        e['db'] = item.get('db', id_base + k)
        if m:
            s0 = list(proto['s0'][0])
            if m[0] == PICTURE:
                aid = PICTURE_ID_BASE + m[1]
                s0[0], s0[1], s0[4] = aid, aid - 1, m[1]
            else:
                aid = m[1] + 1
                s0[0], s0[1], s0[4] = aid, m[1], 0
            e['s0'] = [s0]
            e['asset'] = aid
        (media if m else plain).append(e)
    return assemble(files, q, media + plain, id_base, False, pack_name)


I_PS_BLOCK = 7                  # S1 u16 at 0x16: pointstealer picture block in pics002.rsv
PS_ASSET_ID_BASE = 25000        # S0 ids of new pointstealer pictures (the engine counts ids < 32000)


def pointstealer_block_frames(n, count=4):
    """pics002.rsv frames of pointstealer block N (Script_GetQuestionPicturesAsAnswerFrameNumber 0x2017d8):
    first = (N-1)*(count+1)+1 is the 2x2 overview, then the COUNT answer pictures in S4 order."""
    first = (n - 1) * (count + 1) + 1
    return list(range(first, first + count + 1))


def build_pointstealer_pack(files, questions, id_base, pack_name=None):
    """New pointstealer pack ("LAQUELLE DE CES IMAGES ... ?": 4 pictures shown in turn on the studio
    screen). QUESTIONS = [{'texts': [question, intro], 'voice': u32, 'block': pics002 block number N,
    optional 'db'}]; block N must hold [2x2 overview, correct, wrong1, wrong2, wrong3].
    Layout verified on the original packs and in the ELF: 2 blocks per question, S2 empty, S1 u16 0x16 = N,
    S0 = one resource per answer ([id < 32000, id-1, 0, 0, 0, 3, 0x10, 0, 0]: GetQuestionNumberOfAnswerPictures
    counts them), S4 = 4 rows [s0_index, 6 correct | 2 wrong] in picture order, ADT lists the 4 ids."""
    q, src = split_template(files, 2)
    proto = src[0]
    new = dict(q)
    for key in ('s0', 's1', 's2', 's3', 's4', 's5', 's6', 'db_ids'):
        new[key] = []
    texts, adt_rows = [], []
    for k, item in enumerate(questions):
        if len(item['texts']) != 2:
            raise ValueError('a pointstealer question needs 2 texts (question, intro)')
        n = item['block']
        s1 = list(proto['s1'])
        s1[I_S6], s1[I_S3], s1[I_S5] = len(new['s6']), len(new['s3']), len(new['s5'])
        s1[I_SEQ] = (proto['s1'][I_SEQ] & 0xFFFF0000) | len(new['s4'])
        s1[I_S4N] = 4
        s1[I_PS_BLOCK] = n
        new['s1'].append(s1)
        new['s6'] += proto['s6']
        new['s5'] += proto['s5']
        v, shift = item['voice'], k * 2 - proto['blk0']
        new['s3'] += [[v & 0xFFFF, v >> 16, r[2] + shift, r[3]] for r in proto['s3']]
        aids = []
        for j in range(4):
            aid = PS_ASSET_ID_BASE + (n * 4 + j) % 6000      # unique per block, always < 32000
            new['s4'].append([len(new['s0']), 6 if j == 0 else 2])
            new['s0'].append([aid, aid - 1, 0, 0, 0, 3, 16, 0, 0])
            aids.append(aid)
        db = item.get('db', id_base + k)
        new['db_ids'].append(db)
        texts += list(item['texts'])
        adt = list(proto['adt'])
        adt[0], adt[2] = str(db), item['texts'][0]
        adt[3:7] = [str(a) for a in aids]
        adt_rows.append(adt)
    return finish(files, q, new, texts, adt_rows, pack_name)


def check(files, bpq=6):
    """Self-consistency: parse back and verify every run stays in range."""
    q = C.parse_qak(files['qak'])
    nb, ent = C.parse_hdr(files['hdr'])
    blocks = C.decode_hst(files['hst'], ent, nb)
    nq = len(q['s1'])
    assert nb == nq * bpq
    for s1 in q['s1']:
        assert s1[I_S6] + s1[I_S6N] <= len(q['s6'])
        assert s1[I_S3] + s1[I_S3N] <= len(q['s3'])
        assert s1[I_S5] + s1[I_S5N] <= len(q['s5'])
        assert (s1[I_SEQ] & 0xFFFF) + s1[I_S4N] <= len(q['s4'])
        if s1[I_NRES]:
            assert s1[I_S2] + s1[I_NRES] <= len(q['s2'])
    for r in q['s3']:
        assert 1 <= r[2] <= nb
    if bpq == 2:                # pointstealer: S4 rows point to S0 pictures
        assert all(0 <= r[0] < len(q['s0']) and r[1] in (2, 6) for r in q['s4'])
    else:
        for r in q['s4'][:-1]:
            assert 0 <= r[0] <= nb
    return nq, len(blocks)


def main():
    iso, pack, n, id_base, out = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
    iso_ = A.Iso(iso)
    fr = iso_.files('rounds')
    base = iso_.edition.rounds_prefix + pack
    files = resize({e: fr[f'{base}.{e}'] for e in ('qak', 'hdr', 'hst', 'str', 'adt')}, n, id_base)
    print(pack, 'questions/blocks:', check(files))
    os.makedirs(out, exist_ok=True)
    for e, b in files.items():
        open(os.path.join(out, f'{pack}.{e}'), 'wb').write(b)


if __name__ == '__main__':
    main()
