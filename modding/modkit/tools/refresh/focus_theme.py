#!/usr/bin/env python3
"""
focus_theme.py — test helper: make every theme of a rounds PAK play the packs of one theme, so that a quick
automatic game meets the edited questions of that theme (the wheel and names are unchanged).

    python3 tools/refresh/focus_theme.py IN/FRAROUND.PAK OUT/FRAROUND.PAK p0001s13 [--prefix BOB/SK_FRA/Rounds/FRA/]

Every `<prefix>p0001sN_<round>.<ext>` is replaced by `<prefix>p0001s13_<round>.<ext>`. For testing only.
"""
import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..'))
import buzz_iso_tool as T       # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('theme')
    ap.add_argument('--prefix', default='BOB/SK_FRA/Rounds/FRA/')
    a = ap.parse_args()
    entries, contents, pad = T.parse_pak(open(a.src, 'rb').read())
    pat = re.compile(re.escape(a.prefix) + r'(p\d+s\d+)_(\w+)\.(\w+)$')
    n = 0
    for name in list(contents):
        m = pat.match(name)
        if m and m.group(1) != a.theme:
            src = f'{a.prefix}{a.theme}_{m.group(2)}.{m.group(3)}'
            if src in contents:
                contents[name] = contents[src]
                n += 1
    os.makedirs(os.path.dirname(os.path.abspath(a.dst)), exist_ok=True)
    with open(a.dst, 'wb') as fh:
        fh.write(T.build_pak(entries, lambda nm: contents[nm], pad))
    print(f'{n} pack files now play {a.theme} -> {a.dst}')


if __name__ == '__main__':
    main()
