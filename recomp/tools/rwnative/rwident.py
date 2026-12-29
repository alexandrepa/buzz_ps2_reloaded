#!/usr/bin/env python3
"""Names the RenderWare PDS pipeline whose microcode a VU1 code dump holds.

Usage: rwident.py PDS_DIR DUMP...   PDS_DIR: the *_dt.obj files extracted from librppds.a (ar x, not in the repo);
DUMP: rwleft_<pc>_<hash>.bin (PS2X_RWLEFT_DUMP=1) or any dump of the 16 KiB of VU1 code.
Votes on 16-byte fragments aligned on 8 (one instruction pair): for each dump, the three objects sharing the most
fragments with the code following the entry point (2 KiB), then with all non-zero code.
"""
import os
import sys
from collections import Counter, defaultdict


def fragments(b, step=8):
    return {b[i:i + 16] for i in range(0, len(b) - 15, step) if any(b[i:i + 16])}


def main():
    pds, dumps = sys.argv[1], sys.argv[2:]
    index = defaultdict(set)
    for name in sorted(os.listdir(pds)):
        if name.endswith('_dt.obj'):
            data = open(os.path.join(pds, name), 'rb').read()
            for f in fragments(data, 4):
                index[f].add(name[:-7])
    for path in dumps:
        code = open(path, 'rb').read()
        base = os.path.basename(path)
        pc = int(base.split('_')[1].lstrip('c'), 16)
        out = []
        for label, region in (('entry', code[pc:pc + 2048]), ('all', code)):
            votes = Counter()
            frags = fragments(region)
            for f in frags:
                owners = index.get(f, ())
                for o in owners:
                    votes[o] += 1.0 / len(owners)
            top = ', '.join(f'{o} {v / max(1, len(frags)):.0%}' for o, v in votes.most_common(3))
            out.append(f'{label}: {top}')
        print(f'{base}: ' + ' | '.join(out))


if __name__ == '__main__':
    main()
