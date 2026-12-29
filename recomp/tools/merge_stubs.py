#!/usr/bin/env python3
"""
merge_stubs.py — Add the SDK functions identified by ps2_analyzer (embedded SCE signature database) to the
[general].stubs of the PS2Recomp configs, so calls to them go to the runtime's native implementations instead of
running Sony's low-level library code (SIF/DMA register polling that never completes without real hardware).

Usage: python3 merge_stubs.py ANALYZER_TOML CONFIG_TOML [CONFIG_TOML...] [--exclude name,name]
Existing entries win on address conflicts; the script is idempotent.
"""
import argparse
import re

ENTRY = re.compile(r'"(\w+)@0x([0-9A-Fa-f]+)"')


def stub_block(text):
    m = re.search(r'^stubs = \[\n(.*?)^\]', text, re.S | re.M)
    return m, {int(a, 16): n for n, a in ENTRY.findall(m.group(1))}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('analyzer')
    ap.add_argument('configs', nargs='+')
    ap.add_argument('--exclude', default='')
    a = ap.parse_args()
    excluded = set(filter(None, a.exclude.split(',')))
    _, found = stub_block(open(a.analyzer).read())
    for path in a.configs:
        text = open(path).read()
        m, cur = stub_block(text)
        added = {addr: n for addr, n in found.items() if addr not in cur and n not in excluded}
        merged = {**cur, **added}
        body = ''.join(f'  "{merged[k]}@0x{k:08X}",\n' for k in sorted(merged))
        open(path, 'w').write(text[:m.start(1)] + body + text[m.end(1):])
        print(f'{path}: {len(cur)} existing + {len(added)} added')


if __name__ == '__main__':
    main()
