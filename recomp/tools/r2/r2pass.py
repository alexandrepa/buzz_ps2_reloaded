#!/usr/bin/env python3
"""R2 pass: the recompiled game rewritten with its registers as local variables (port/r2_fns; batches and function
table repointed). See tools/r2/README.md.

Usage: r2pass.py [--jobs N] [--only NAME...] [--stats]"""
import collections
import multiprocessing
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
# BUZZ_GAME_DIR (tools/rebuild.sh, docs/NEW_GAME.md): game folder, defaults to this repo (the French game)
GAME = os.environ.get('BUZZ_GAME_DIR') or ROOT
if os.path.realpath(GAME) == os.path.realpath(ROOT):
    GAME = ROOT
SRC = os.path.join(GAME, 'port', 'src_fns')
DST = os.path.join(GAME, 'port', 'r2_fns')
BATCHES = os.path.join(GAME, 'port', 'output')
SELF_MTIME = os.path.getmtime(os.path.abspath(__file__))

INDEXED = {'f': 'float', 'vu0_vf': '__m128', 'vi': 'uint16_t'}
SCALARS = {'hi': 'uint64_t', 'lo': 'uint64_t', 'hi1': 'uint64_t', 'lo1': 'uint64_t', 'sa': 'uint32_t',
           'fcr31': 'uint32_t', 'vu0_acc': '__m128', 'vu0_r': '__m128', 'vu0_q': 'float', 'vu0_p': 'float',
           'vu0_i': 'float', 'vu0_status': 'uint16_t', 'vu0_mac_flags': 'uint32_t', 'vu0_clip_flags': 'uint32_t',
           'vu0_clip_flags2': 'uint32_t'}
CALLEE_SAVED = set(range(16, 24)) | {28, 29, 30}
FULL_RELOAD = os.environ.get('BUZZ_R2_ABI', '0') == '0'
FORBIDDEN = set(INDEXED) | set(SCALARS) | {'r', 'pc', 'in_delay_slot', 'branch_pc'}
DEF = re.compile(r'^void (\w+)\(uint8_t\* rdram, R5900Context\* ctx, PS2Runtime \*runtime\) \{\n', re.M)
# context hand-offs to the runtime that are accepted (after rewriting); any other "ctx" makes the function refused
ALLOWED_CTX = re.compile(r'runtime->(?:Store|Load)\d+\(rdram, ctx,|runtime->handleBreak\(rdram, ctx\)|'
                         r'runtime->SignalException\(ctx,|runtime->handleSyscall\(rdram, ctx,|'
                         r'runtime->clearLLBit\(ctx\)|FPU_SET_ACC\(ctx,|"\w+", ctx\);|ctx->(\w+)')


class Refused(Exception):
    pass


def transform(name, body, keep_switch):
    """Function body (between the opening and closing braces) -> rewritten body. Without keep_switch, the version
    called at the start address only: no switch entry, whose every target would be an entry point that keeps the
    compiler from holding values in registers (those of unresolved jr make every instruction a target); resume
    addresses go to the version with the switch (NAME__resume, table repointed)."""
    body = re.sub(r'[ \t]*#if defined\(PS2X_STRICT_RETURN_DIAGNOSTICS\).*?#else\n(.*?)[ \t]*#endif\n', r'\1', body,
                  flags=re.S)
    if 'PS2X_STRICT_RETURN_DIAGNOSTICS' in body:
        raise Refused('strict diagnostics')
    body = re.sub(r'[ \t]*ctx->(in_delay_slot|branch_pc) = [^;\n]*;\n', '', body)
    if not keep_switch:
        body = re.sub(r'    switch \(ctx->pc\) \{\n.*?\n    \}\n', '', body, count=1, flags=re.S)
    body = re.sub(r'\bctx->pc\b', 'pcv', body)
    # checkpoint: quick inline test; before the slow path (which reads pc, e.g. the RenderWare wait of rw_wait),
    # modified registers and pc are stored
    body = body.replace('runtime->eeCheckpointDue()', 'R2CKPT')
    # direct C call at the end of a function (function glued to another): context stored, then return without storing
    body = re.sub(r'\b(\w+)\(rdram, ctx, runtime\); return;', r'R2TAIL \1(rdram, R2CTX, runtime); R2RAWRETURN', body)
    # runtime helpers that receive the context: context stored before; reloaded after those that can change
    # the registers or pc
    body = re.sub(r'runtime->(Store\d+)\(rdram, ctx,', r'R2SYNC, runtime->\1(rdram, R2CTX,', body)
    body = re.sub(r'runtime->(Load\d+)\(rdram, ctx, ([^()]*)\)', r'(R2SYNC, runtime->\1(rdram, R2CTX, \2))', body)
    body = re.sub(r'runtime->(handleBreak|handleSyscall)\(rdram, ctx\b([^()]*)\)',
                  r'(R2SYNC, runtime->\1(rdram, R2CTX\2), R2RELOADX)', body)
    body = re.sub(r'runtime->SignalException\(ctx,([^()]*)\)', r'(R2SYNC, runtime->SignalException(R2CTX,\1), R2RELOADX)', body)
    body = re.sub(r'\bSET_GPR_(\w+)\(ctx,\s*(\d+),', lambda m: f'R2S_{m.group(1)}({"Z" if m.group(2) == "0" else m.group(2)},', body)
    body = re.sub(r'\bGPR_(\w+)\(ctx,\s*(\d+)\)', r'R2G_\1(\2)', body)
    body = re.sub(r'\bctx->(\w+)\[(\d+)\]', lambda m: f'x{m.group(1)}_{m.group(2)}' if m.group(1) in INDEXED else m.group(0), body)
    body = re.sub(r'\bctx->(\w+)\b(?!\[)', lambda m: f'x{m.group(1)}' if m.group(1) in SCALARS else m.group(0), body)

    def call(m):
        a = [x.strip() for x in m.group(1).split(',')]
        if a[3] == 'PS2Runtime::GuestBranchKind::DirectCall' and re.fullmatch(r'0x[0-9A-Fa-f]+u', a[0]):
            return f'R2DCALL(R2FLUSH, {a[0]}, {a[1]}, {a[2]})'
        return f'R2CALL(R2FLUSH, {m.group(1)})'
    body, calls = re.subn(r'runtime->dispatchGuestBranch\(rdram, ctx, ([^()]*)\)', call, body)
    # any other use of the context: refuse
    scrub = ALLOWED_CTX.sub(lambda m: m.group(0) if m.group(1) in FORBIDDEN else '', body)
    bad = re.search(r'\bctx\b', scrub)
    if bad:
        raise Refused('context: ' + scrub[max(0, bad.start() - 30):bad.end() + 20].replace('\n', ' '))
    body = re.sub(r'\breturn;', '{ R2FLUSH; ctx->pc = pcv; return; }', body)
    body = body.replace('R2RAWRETURN', 'return;')
    body = body.replace('R2TAIL ', '{ R2FLUSH; ctx->pc = pcv; } ')
    body = body.replace('R2SYNC', '({ R2FLUSH; ctx->pc = pcv; })').replace('R2CTX', 'ctx')
    body = body.replace('R2CKPT', '(!runtime->eeCheckpointQuiet() && ({ R2FLUSH; ctx->pc = pcv; runtime->eeCheckpointSlow(); }))')
    body = body.rstrip() + '\n    { R2FLUSH; ctx->pc = pcv; return; }\n'

    # variables
    gprs = sorted({int(n) for n in re.findall(r'R2[GS]_\w+\((\d+)', body)} - {0})
    vec = {int(n) for n in re.findall(r'R2[GS]_VEC\((\d+)', body)} - {0}
    idx = sorted({(m, int(n)) for m, n in re.findall(r'\bx(\w+?)_(\d+)\b', body) if m in INDEXED})
    sca = sorted({m for m in re.findall(r'\bx(\w+)\b', body) if m in SCALARS})
    var = [('g', n) for n in gprs] + [('i', m, n) for m, n in idx] + [('s', m) for m in sca]
    bit = {v: 1 << k for k, v in enumerate(var)}
    vname = lambda v: f'rg{v[1]}' if v[0] == 'g' else f'x{v[1]}_{v[2]}' if v[0] == 'i' else f'x{v[1]}'

    def load(v):
        if v[0] == 'g':
            return f'R2IV({v[1]})' if v[1] in vec else f'R2I({v[1]})'
        return f'{vname(v)} = ctx->{v[1]}[{v[2]}];' if v[0] == 'i' else f'{vname(v)} = ctx->{v[1]};'

    def store(v):
        if v[0] == 'g':
            return f'R2OV({v[1]})' if v[1] in vec else f'R2O({v[1]})'
        return f'ctx->{v[1]}[{v[2]}] = {vname(v)};' if v[0] == 'i' else f'ctx->{v[1]} = {vname(v)};'

    # variables that may have changed since the last store: forward line-by-line analysis; every goto counts as
    # conditional; only a call at the head of a line (unconditional store then reload) resets the set
    body = body.replace('R2RELOADX', '({ ' + ' '.join(load(v) for v in var) + ' pcv = ctx->pc; })')
    lines = body.split('\n')
    names = {vname(v): v for v in var}
    wre = re.compile(r'R2S_\w+\((\d+),|\b(x\w+?)\b\s*(?:=(?!=)|[|&^+\-*/]=|\+\+|--)|(?:&|\+\+|--)(x\w+?)\b')
    writes, label_at = [], {}
    for i, l in enumerate(lines):
        w = 0
        for g, a, b in wre.findall(l):
            v = ('g', int(g)) if g else names.get(a or b)
            if v in bit:
                w |= bit[v]
        writes.append(w)
        m = re.match(r'(label_\w+):', l)
        if m:
            label_at[m.group(1)] = i
    succ = [[i + 1] if i + 1 < len(lines) else [] for i in range(len(lines))]
    for i, l in enumerate(lines):
        succ[i] += [label_at[t] for t in re.findall(r'goto (label_\w+);', l) if t in label_at]
    kills = [bool(re.match(r'\s*if \(!R2D?CALL\(', l)) and not writes[i] for i, l in enumerate(lines)]
    din = [0] * len(lines)
    work = list(range(len(lines)))
    while work:
        i = work.pop()
        out = 0 if kills[i] else din[i] | writes[i]
        for j in succ[i]:
            if out & ~din[j]:
                din[j] |= out
                work.append(j)
    for i, l in enumerate(lines):
        if 'R2FLUSH' in l:
            d = din[i] | writes[i]
            lines[i] = l.replace('R2FLUSH', ' '.join(store(v) for v in var if d & bit[v]) or '(void)0')
    used_labels = set(re.findall(r'goto (label_\w+);', body))
    lines = [l for l in lines if not (re.fullmatch(r'label_\w+:', l) and l[:-1] not in used_labels)]
    decl = [f'    uint64_t rg{n}{f", rh{n}" if n in vec else ""};' for n in gprs] + \
           [f'    {INDEXED[m]} x{m}_{n};' for m, n in idx] + [f'    {SCALARS[m]} x{m};' for m in sca]
    head = [f'    uint32_t pcv = {"ctx->pc" if keep_switch else hex(int(name.rsplit("_0x", 1)[1], 16)) + "u"};', '    const uint64_t rg0 = 0, rh0 = 0;', '    uint64_t rgZ, rhZ;',
            '    (void)pcv, (void)rg0, (void)rh0, (void)rgZ, (void)rhZ;', *decl, *(f'    {load(v)}' for v in var)]
    # after a call: all registers (no assumption about the callee; BUZZ_R2_ABI=1: only those the MIPS ABI lets the
    # callee change, not s0-s7, gp, sp, fp; no measurable gain); also after a syscall, a break or an exception
    reload = ' '.join(load(v) for v in var if FULL_RELOAD or not (v[0] == 'g' and v[1] in CALLEE_SAVED))
    return head, reload, '\n'.join(lines), calls


def rewrite_file(text):
    """-> (rewritten text, True if a __resume version exists)"""
    m = DEF.search(text)
    if not m or len(DEF.findall(text)) != 1:
        raise Refused('not exactly one definition')
    if not re.search(r'_0x[0-9a-f]+$', m.group(1)):
        raise Refused('name without address')
    end = text.rindex('\n}')
    pre, body, post = text[:m.start()], text[m.end():end], text[end + 2:].lstrip('\n')
    if '#include "ps2_runtime.h"' not in pre:
        raise Refused('unexpected header')
    pre = pre.replace('#include "ps2_runtime.h"', '#include "ps2_runtime.h"\n#include "ps2_r2.h"', 1)
    resume = 'switch (ctx->pc) {' in body
    out = [pre]
    for keep in ([False, True] if resume else [False]):
        head, reload, new, _ = transform(m.group(1), body, keep)
        sig = m.group(0) if not keep else m.group(0).replace(m.group(1) + '(', m.group(1) + '__resume(', 1)
        out.append(f'#define R2_RELOAD {reload}\n' + sig + '\n'.join(head) + '\n' + new.rstrip('\n') + '\n}\n#undef R2_RELOAD\n')
    return '\n'.join(out) + post, resume


def work(job):
    name, force = job
    src, dst = os.path.join(SRC, name), os.path.join(DST, name)
    try:
        # if the script is unchanged (stamp), a file newer than its source is up to date; otherwise it is rewritten,
        # but written only if its content changes (a changed date would recompile its batch)
        if not force and os.path.exists(dst) and os.path.getmtime(dst) >= os.path.getmtime(src):
            return name, 'same', ''
        text = open(src, encoding='utf-8', errors='surrogateescape').read()
        out, _ = rewrite_file(text)
    except Refused as e:
        if os.path.exists(dst):
            os.remove(dst)
        return name, 'refused', str(e)[:100]
    if not os.path.exists(dst) or open(dst, encoding='utf-8', errors='surrogateescape').read() != out:
        with open(dst, 'w', encoding='utf-8', errors='surrogateescape') as fh:
            fh.write(out)
        return name, 'written', ''
    return name, 'same', ''


def repoint(enabled):
    """Batches: the rewritten version when it exists (BUZZ_R2 other than 0), else the original."""
    have = set(os.listdir(DST)) if enabled else set()
    changed = 0
    for b in os.listdir(BATCHES):
        if not b.startswith('batch_'):
            continue
        path = os.path.join(BATCHES, b)
        text = open(path).read()

        def sub(m):
            return f'#include "{DST if m.group(2) in have else SRC}/{m.group(2)}"'
        new = re.sub(r'#include "(.*?/port/(?:src_fns|r2_fns))/([^"/]+)"', sub, text)
        if new != text:
            open(path, 'w').write(new)
            changed += 1
    return changed


def repoint_table(enabled):
    """register_functions.cpp: the resume addresses of a two-version function go to NAME__resume; its start
    address stays at NAME (calls, hooks). Without R2, everything goes back to NAME."""
    path = os.path.join(BATCHES, 'register_functions.cpp')
    text = open(path).read()
    resume = set()
    if enabled:
        for n in os.listdir(DST):
            if not n.endswith('.cpp'):
                continue
            with open(os.path.join(DST, n), encoding='utf-8', errors='surrogateescape') as fh:
                data = fh.read()
            resume.update(re.findall(r'^void (\w+)__resume\(uint8_t\* rdram', data, re.M))
    begin, end = '// r2pass : versions de reprise\n', '// r2pass : fin\n'
    if begin in text:
        text = text[:text.index(begin)] + text[text.index(end) + len(end):]

    def sub(m):
        name = m.group(2)
        start = int(name.rsplit('_0x', 1)[1], 16) if '_0x' in name else None
        if name in resume and int(m.group(3), 16) != start:
            name += '__resume'
        return f'{m.group(1)}{name}; // 0x{m.group(3)}'
    new = re.sub(r'^(\s*g_ps2RecompiledFunctionTable\[\d+\] = )(\w+?)(?:__resume)?; // 0x([0-9a-f]+)$', sub, text, flags=re.M)
    decls = ''.join(f'void {n}__resume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);\n' for n in sorted(resume))
    if decls:
        i = new.index('\nextern const uint32_t g_ps2RecompiledFunctionTableBase')
        new = new[:i + 1] + begin + decls + end + new[i + 1:]
    if new != open(path).read():
        open(path, 'w').write(new)
        return len(resume)
    return 0


def main():
    args = sys.argv[1:]
    jobs = os.cpu_count()
    only = None
    if '--jobs' in args:
        jobs = int(args[args.index('--jobs') + 1])
    if '--only' in args:
        only = args[args.index('--only') + 1:]
    enabled = os.environ.get('BUZZ_R2', '1') != '0'
    os.makedirs(DST, exist_ok=True)
    names = only or sorted(n for n in os.listdir(SRC) if n.endswith('.cpp'))
    stats, why = collections.Counter(), collections.Counter()
    if enabled:
        stamp = os.path.join(DST, '.stamp')
        version = f'{SELF_MTIME} {FULL_RELOAD}'
        force = not os.path.exists(stamp) or open(stamp).read() != version
        with multiprocessing.Pool(jobs) as pool:
            for name, what, reason in pool.imap_unordered(work, [(n, force) for n in names], chunksize=64):
                stats[what] += 1
                if reason:
                    why[re.sub(r'0x[0-9A-Fa-f]+u?|\d+', 'N', reason)[:60]] += 1
        if only is None:
            open(stamp, 'w').write(version)
        if only is None:  # sources that disappeared
            keep = set(names)
            for n in os.listdir(DST):
                if n not in keep and n != '.stamp':
                    os.remove(os.path.join(DST, n))
    changed = repoint(enabled)
    resumed = repoint_table(enabled)
    print(f"r2: {stats['written']} rewritten, {stats['same']} unchanged, {stats['refused']} refused; "
          f"{changed} batches repointed, table rewritten ({resumed} resume versions){'' if enabled else ' (BUZZ_R2=0: originals)'}")
    if '--stats' in args:
        for k, v in why.most_common(15):
            print(f'  {v:6d} {k}')


if __name__ == '__main__':
    main()
