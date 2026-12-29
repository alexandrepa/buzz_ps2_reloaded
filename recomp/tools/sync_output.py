#!/usr/bin/env python3
"""
sync_output.py — Make PS2Recomp output incremental-build friendly.

Problems with the raw output (~77 000 .cpp): every file includes <ps2_recompiled_functions.h> and
<ps2_recompiled_stubs.h> (all declarations, so adding one function or one stub rebuilds everything), ps2_recomp rewrites every file (new mtimes), and CMake's unity batches shift
as soon as a file is added; compiling the files one by one instead is ~8x slower (each re-parses the runtime headers).

Generated code calls other functions through runtime->dispatchGuestBranch(address), never by name, so:
  * each function file gets only the declarations it uses (into SRC/),
  * functions are grouped in STABLE batches by address block (address >> BLOCK_SHIFT): BATCHES/batch_XXXXX.cpp
    #includes its members; a batch changes only when one of its members changes or is added,
  * every file is written only when its content changed (unchanged files keep their mtime),
  * register_functions.cpp includes the two full headers by path; ps2xRuntime/include/ps2_recompiled_*.h point to
    stable stand-ins (port/pch/) because the runner's precompiled header includes them: a changed list would
    otherwise invalidate the PCH and rebuild every batch.

Usage: python3 sync_output.py STAGING SRC BATCHES
"""
import collections
import os
import re
import sys

INCLUDE = '#include <ps2_recompiled_functions.h>'
STUBS_INCLUDE = '#include <ps2_recompiled_stubs.h>'
DECL = re.compile(r'^void (\w+)\(uint8_t\* rdram, R5900Context\* ctx, PS2Runtime ?\*runtime\);$', re.M)
TOKEN = re.compile(r'\b\w+\b')
STUB_CALL = re.compile(r'^(\s*)ps2_(stubs|syscalls)::(\w+)\(rdram, ctx, runtime\);', re.M)
TRACE_DECL = 'void buzzStubHook(PS2Runtime *runtime, const char *name, uint32_t address, uint32_t ra);  // runtime patch 0008: cycle cost + PS2X_STUB_TRACE'
ADDR = re.compile(r'_0x([0-9a-f]+)\.cpp$')
BLOCK_SHIFT = 12            # 4 KB of guest code per batch (~100 functions)
COPY_AS_IS = ('register_functions.cpp', 'ps2_recompiled_functions.h', 'ps2_recompiled_stubs.h')


def write_if_changed(path, data, stats):
    if os.path.exists(path):
        with open(path, encoding='utf-8', errors='surrogateescape') as fh:
            if fh.read() == data:
                stats['same'] += 1
                return
    with open(path, 'w', encoding='utf-8', errors='surrogateescape') as fh:
        fh.write(data)
    stats['written'] += 1


def prune(directory, keep, stats):
    for name in os.listdir(directory):
        if name not in keep:
            os.remove(os.path.join(directory, name))
            stats['removed'] += 1


def main():
    staging, src, batches = sys.argv[1:4]
    header = open(os.path.join(staging, 'ps2_recompiled_functions.h')).read()
    decls = {m.group(1): m.group(0) for m in DECL.finditer(header)}
    stub_header = open(os.path.join(staging, 'ps2_recompiled_stubs.h')).read()
    stub_decls = {m.group(1): m.group(0) for m in DECL.finditer(stub_header)}
    os.makedirs(src, exist_ok=True)
    os.makedirs(batches, exist_ok=True)
    stats = collections.Counter()
    groups = collections.defaultdict(list)
    names = sorted(os.listdir(staging))
    for name in names:
        data = open(os.path.join(staging, name), encoding='utf-8', errors='surrogateescape').read()
        if name == 'register_functions.cpp':   # the only file that needs the full lists: include them by path
            for h in ('ps2_recompiled_functions.h', 'ps2_recompiled_stubs.h'):
                data = data.replace(f'#include <{h}>', f'#include "{os.path.join(os.path.abspath(src), h)}"')
        if name in COPY_AS_IS:
            write_if_changed(os.path.join(batches if name.endswith('.cpp') else src, name), data, stats)
            continue
        if name.endswith('.cpp') and INCLUDE in data:
            used = sorted(t for t in set(TOKEN.findall(data)) if t in decls)
            local = '\n'.join(['#include <cstdint>', 'struct R5900Context;', 'class PS2Runtime;']
                              + [decls[t] for t in used])
            data = data.replace(INCLUDE, local, 1)
        if name.endswith('.cpp') and STUBS_INCLUDE in data:     # same for the stub list (changes with [general].stubs)
            used = sorted(t for t in set(TOKEN.findall(data)) if t in stub_decls)
            data = data.replace(STUBS_INCLUDE, '\n'.join(['#include "ps2_syscalls.h"'] + [stub_decls[t] for t in used]), 1)
        m = ADDR.search(name)
        if m and len(data) < 1500 and 'dispatchGuestBranch' not in data and STUB_CALL.search(data):
            # wrapper of a function bound to a runtime stub: charge its EE cycle cost, trace it if PS2X_STUB_TRACE
            data = data.replace('#include "ps2_stubs.h"', '#include "ps2_stubs.h"\n' + TRACE_DECL, 1)
            data = STUB_CALL.sub(lambda c: f'{c.group(1)}buzzStubHook(runtime, "{c.group(3)}", 0x{m.group(1)}u, static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31])));\n{c.group(0)}',
                                 data, 1)
        write_if_changed(os.path.join(src, name), data, stats)
        if name.endswith('.cpp'):
            m = ADDR.search(name)
            groups[f'batch_{(int(m.group(1), 16) >> BLOCK_SHIFT):05x}' if m else 'batch_misc'].append(name)
    keep_batches = {'register_functions.cpp'}
    for key, members in groups.items():
        body = '// generated by tools/sync_output.py: one stable batch of recompiled functions\n' + \
               ''.join(f'#include "{os.path.join(os.path.abspath(src), n)}"\n' for n in sorted(members))
        write_if_changed(os.path.join(batches, key + '.cpp'), body, stats)
        keep_batches.add(key + '.cpp')
    prune(src, set(names), stats)
    prune(batches, keep_batches, stats)
    print(f"{stats['written']} written, {stats['same']} unchanged, {stats['removed']} removed; "
          f"{len(groups)} batches")


if __name__ == '__main__':
    main()
