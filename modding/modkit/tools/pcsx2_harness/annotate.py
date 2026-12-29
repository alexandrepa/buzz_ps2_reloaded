#!/usr/bin/env python3
"""
annotate.py — Turn an autoplay run (events.jsonl) into a readable report.

Each question id read from RAM is matched with the packs of the tested ISO
(round, text, answers) and compared with the original disc (modified or not).
Freeze PCs are mapped to the named functions of ghidra/notes/symbols.tsv.

Usage: python3 annotate.py RUN_DIR TESTED.iso [ORIGINAL.iso]
"""
import bisect
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'analysis'))
import buzz_iso_audit as A      # noqa: E402

C = A.C


def question_index(iso):
    """db_id -> list of (pack, index, [texts]) for every round pack of the ISO."""
    fr = A.Iso(iso).files('rounds')
    out = {}
    for n, b in fr.items():
        if not n.endswith('.qak'):
            continue
        base = n[:-4]
        q = C.parse_qak(b)
        nb, _, blocks = A.hst_blocks(fr, base)
        nq = len(q['s1'])
        bpq = nb // nq if nq else 0
        for i, dbid in enumerate(q['db_ids']):
            texts = [''.join(map(chr, blk)) for blk in blocks[i * bpq:(i + 1) * bpq]]
            out.setdefault(dbid, []).append((A.round_name(n), i, texts))
    return out


def load_symbols():
    syms = []
    path = os.path.join(ROOT, 'ghidra', 'notes', 'symbols.tsv')
    for line in open(path, encoding='utf-8'):
        if line.startswith('#') or not line.strip():
            continue
        f = line.rstrip('\n').split('\t')
        syms.append((int(f[0], 16), f[1]))
    syms.sort()
    return syms


def nearest_symbol(syms, addr):
    i = bisect.bisect_right([a for a, _ in syms], addr) - 1
    if i < 0:
        return '?'
    a, name = syms[i]
    return f'{name}+0x{addr - a:x}' if addr - a < 0x4000 else f'? (nearest named {name}+0x{addr - a:x})'


def main():
    run_dir, iso = sys.argv[1], sys.argv[2]
    orig = sys.argv[3] if len(sys.argv) > 3 else os.path.join(ROOT, 'game', 'original.iso')
    tested, original = question_index(iso), question_index(orig)
    syms = load_symbols()
    lines = []
    for line in open(os.path.join(run_dir, 'events.jsonl'), encoding='utf-8'):
        e = json.loads(line)
        if e['event'] == 'question':
            hits = tested.get(e['db_id'], [])
            ram_pack = e.get('pack')            # read from RAM by pcsx2ctl (exact round pack)
            exact = [h for h in hits if h[1] == e.get('index_in_pack')
                     and (not ram_pack or h[0] == ram_pack)]
            cand = exact or hits
            pack, idx, texts = cand[0] if cand else ('?', -1, ['?'])
            if not ram_pack and len(exact) > 1:   # old logs: same index in several packs
                pack = '|'.join(sorted({h[0].split('_', 1)[1] for h in exact}))
            orig_texts = [t for (p, i, t) in original.get(e['db_id'], []) if p == pack and i == idx]
            mod = bool(orig_texts) and orig_texts[0] != texts
            flag = 'MODIFIED' if mod else 'original'
            lines.append(f"[{e['t']}] Q{e['n']:>3} db={e['db_id']:<5} {pack:28s} #{idx:<4} {flag:9s} "
                         f"voix=6{e['speech_id']:09d} res_type={e['res_type']} : {texts[0][:70]}")
        elif e['event'] == 'freeze':
            lines.append(f"[{e['t']}] *** GEL ***")
            for s in e['samples']:
                pc, ra = int(s['pc'], 16), int(s['ra'], 16)
                lines.append(f"    pc={s['pc']} -> {nearest_symbol(syms, pc)}   ra={s['ra']} -> {nearest_symbol(syms, ra)}")
                lines.append('    pile: ' + ', '.join(f"{x}->{nearest_symbol(syms, int(x, 16))}" for x in s['stack_returns'][:8]))
        elif e['event'] in ('start', 'end', 'timeout_no_freeze', 'freeze_suspected'):
            lines.append(f"[{e['t']}] {e['event']} " + json.dumps({k: v for k, v in e.items() if k not in ('event', 't', 'question')}, ensure_ascii=False))
    report = '\n'.join(lines)
    open(os.path.join(run_dir, 'report.txt'), 'w', encoding='utf-8').write(report + '\n')
    print(report)


if __name__ == '__main__':
    main()
