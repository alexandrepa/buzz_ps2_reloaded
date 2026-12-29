#!/usr/bin/env python3
"""
extract.py — every unique question of a disc (by db id) as JSON lines, for the 2026 refresh judge.

    python3 tools/refresh/extract.py game/original.iso WORK/ [--language fr] [--packs 'p0001s13_*']

Writes WORK/questions.jsonl, one line per db id:
  {"id", "packs": [...], "rounds": [...], "kind": "standard"|..., "editable": bool, "picture": bool,
   "question", "intro", "correct", "wrong": [3], "voice_ids": [...], "voice_seconds": float}
A question is `editable` when every pack holding it is a text-editable kind (edition `structure.pack_kinds`
with 6 blocks); picture questions stay editable (their picture is kept, see docs/content-builder.md).
WORK holds game text: keep it out of Git.
"""
import argparse
import fnmatch
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'content_builder'))
import pack_edit as PE                  # noqa: E402
from build_content import Paks, resolve_edition   # noqa: E402

MEDIA = {1: 'son', 2: 'vidéo', 3: 'image'}     # S0 +0x0C resource type (docs/formats/questions.md)
VOICE_SECTOR, SECTOR_SAMPLES, RATE = 2336, 4032, 22050


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('iso')
    ap.add_argument('work')
    ap.add_argument('--language')
    ap.add_argument('--packs', default='*', help='glob on pack names (default: all)')
    a = ap.parse_args()
    ed = resolve_edition(a.iso, {}, None, a.language)
    paks = Paks(a.iso, ed)
    prefix, enc = ed.rounds_prefix, ed.adt_encoding
    rounds = ed.structure.get('rounds') or {}
    kinds = ed.structure.get('pack_kinds') or {}
    names = sorted(n[len(prefix):-4] for n in paks.names('rounds') if n.startswith(prefix) and n.endswith('.qak'))
    speech = set(paks.names('speech')) if 'speech' in ed.data.get('paks', {}) else set()
    qs = {}
    for name in names:
        if not fnmatch.fnmatch(name, a.packs):
            continue
        rnd = next((r for r in rounds if name.endswith('_' + r)), name.rsplit('_', 1)[-1])
        kind = rounds.get(rnd, 'standard')
        files = {e: paks.get('rounds', f'{prefix}{name}.{e}') for e in ('qak', 'hdr', 'hst', 'str', 'adt')}
        pk = PE.Pack.load(files, enc, name)
        roles = (kinds.get(kind) or {}).get('roles') or []
        for e in pk.entries:
            q = qs.setdefault(e['db'], {'id': e['db'], 'packs': [], 'rounds': [], 'kinds': set(),
                                        'picture': False, 'media': set(), 'voice_ids': set()})
            q['packs'].append(name)
            q['rounds'].append(rnd)
            q['kinds'].add(kind)
            q['picture'] |= bool(e['s2'])
            q['media'] |= {MEDIA.get(r[5], 'autre') for r in e['s0'] if len(r) > 5}
            q['voice_ids'] |= {r[0] | r[1] << 16 for r in e['s3']}
            if kind == 'standard' and 'question' not in q:
                t = dict(zip(roles, e['texts']))
                q.update(question=t['question'], intro=t.get('intro', ''), correct=t['correct'],
                         wrong=[t['wrong1'], t['wrong2'], t['wrong3']])
            elif 'question' not in q and e['texts']:
                q['other_texts'] = e['texts']
    os.makedirs(a.work, exist_ok=True)
    n_edit = 0
    with open(os.path.join(a.work, 'questions.jsonl'), 'w', encoding='utf-8') as out:
        for db in sorted(qs):
            q = qs[db]
            q['editable'] = q['kinds'] == {'standard'} and 'question' in q
            n_edit += q['editable']
            q['kinds'] = sorted(q['kinds'])
            q['media'] = sorted(q['media'])
            q['voice_ids'] = sorted(q['voice_ids'])
            secs = 0.0
            for v in q['voice_ids']:
                hit = next((s for s in speech if s.endswith(f'6{v:09d}.vgp')), None)
                if hit:
                    secs = max(secs, len(paks.get('speech', hit)) / VOICE_SECTOR * SECTOR_SAMPLES / RATE)
            q['voice_seconds'] = round(secs, 1)
            out.write(json.dumps(q, ensure_ascii=False) + '\n')
    with open(os.path.join(a.work, 'meta.json'), 'w', encoding='utf-8') as fh:
        json.dump({'serial': ed.serial, 'language': ed.data.get('language'), 'encoding': enc,
                   'scope': a.packs}, fh, ensure_ascii=False, indent=1)
    print(f'{len(qs)} questions ({n_edit} editable) from {sum(fnmatch.fnmatch(n, a.packs) for n in names)} packs '
          f'-> {a.work}/questions.jsonl')


if __name__ == '__main__':
    main()
