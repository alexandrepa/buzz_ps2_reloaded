#!/usr/bin/env python3
"""Native versions of the hot guest functions of the GameThread (rw_cpu.cpp, PS2X_RWCPU=1).

The recompiled body of each function (port/src_fns) is taken as is, but run on a local context NCtx instead of the
runtime's R5900Context: registers that are read are copied in on entry, registers that are written are copied back
on exit, and the compiler keeps them in host registers (no more pc writes, inline memory access, -O2). Same
operations in the same order (same helpers ps2_fadd...): exact by construction, checked by PS2X_RWCPU_VERIFY=1.
Calls to other functions go through the runtime (see tools/rwcpu/README.md).

Usage: gen.py [--out FILE] (ADDRESS... | --list tools/rwcpu/functions.txt); tools/rebuild.sh runs it on every build
for port/output/rw_cpu_gen.inc (game code: kept out of Git, like port/output)."""
import sys, os, re, glob

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
# BUZZ_GAME_DIR (tools/rebuild.sh, docs/NEW_GAME.md): game folder, defaults to this repo (the French game)
GAME = os.environ.get('BUZZ_GAME_DIR') or ROOT
if os.path.realpath(GAME) == os.path.realpath(ROOT):
    GAME = ROOT
SRC = os.path.join(GAME, 'port', 'src_fns')

def body_of(addr):
    path = glob.glob(os.path.join(SRC, f'*_{addr:08x}_0x{addr:x}.cpp'))
    if not path:
        sys.exit(f'{addr:08x}: source not found')
    text = open(path[0]).read()
    m = re.search(r'\nvoid \w+_%08x_0x%x\(uint8_t\* rdram, R5900Context\* ctx, PS2Runtime \*runtime\) \{\n' % (addr, addr), text)
    if not m:
        sys.exit(f'{addr:08x}: definition not found')
    body = text[m.end():]
    body = body[:body.rindex('\n}')]
    body = re.sub(r'#ifdef PS2_FUNCTION_LOG_TRACKER\n.*?#endif\n', '', body, flags=re.S)
    # the pc writes stay: the one before an exit (scheduler checkpoint, interrupted call) is the resume point; the
    # others disappear with the local context
    return body

def gen(addr, scalar=False):
    body = body_of(addr)
    if scalar and 'ctx->r[' in body:
        raise ValueError(f'{addr:08x}: 128-bit register read directly')
    calls = len(re.findall(r'runtime->dispatchGuestBranch\(rdram, ctx,', body))
    strict = len(re.findall(r'PS2X_STRICT_RETURN_DIAGNOSTICS', body))
    body = re.sub(r'#if defined\(PS2X_STRICT_RETURN_DIAGNOSTICS\).*?#else\n(.*?)#endif\n', r'\1', body, flags=re.S)
    calls = len(re.findall(r'runtime->dispatchGuestBranch\(rdram, ctx,', body))
    body = body.replace('runtime->dispatchGuestBranch(rdram, ctx,', 'NCALL(')
    body = re.sub(r'\breturn;', 'goto native_exit;', body)
    # I/O, exceptions: on the runtime context (rare; registers are not read from it)
    body = body.replace('(rdram, ctx,', '(rdram, rctx,').replace('(rdram, ctx)', '(rdram, rctx)')
    body = body.replace('SignalException(ctx,', 'SignalException(rctx,')
    body = body.replace(', ctx);', ', rctx);')  # ps2TraceGuestWrite of the writes to a known address
    gprs = sorted({int(n) for n in re.findall(r'GPR_\w+\(ctx, (\d+)', body)} - {0})
    fprs = sorted({int(n) for n in re.findall(r'ctx->f\[(\d+)\]', body)})
    indexed = sorted({(m, int(n)) for m, n in re.findall(r'ctx->(\w+)\[(\d+)\]', body)} - {('f', n) for n in fprs} - {('r', n) for n in range(32)})
    # in_delay_slot and branch_pc are only used for diagnostics: left to the local context
    other = sorted(set(re.findall(r'ctx->(\w+)(?!\w|\[)', body)) - {'f', 'r', 'pc', 'in_delay_slot', 'branch_pc'} - {m for m, _ in indexed})
    known = {'r', 'f', 'pc', 'fcr31', 'hi', 'lo', 'hi1', 'lo1', 'sa', 'f_acc', 'in_delay_slot', 'branch_pc', 'cop0_status',
             'vu0_vf', 'vu0_acc', 'vu0_r', 'vi', 'vu0_q', 'vu0_p', 'vu0_i', 'vu0_status', 'vu0_mac_flags',
             'vu0_clip_flags', 'vu0_clip_flags2'}
    unknown = set(re.findall(r'\bctx->(\w+)', body)) - known
    if unknown:
        raise ValueError(f'{addr:08x}: state outside the local context ({", ".join(sorted(unknown))})')
    leftover = re.findall(r'[^\w>](ctx)[,)]', re.sub(r'\b(SET_)?GPR_\w+\(ctx,', '', body))
    if leftover:
        raise ValueError(f'{addr:08x}: context passed elsewhere ({len(leftover)} times), handle by hand')
    # scalar variant: high half only for registers used as 128 bits
    vec = {int(n) for n in re.findall(r'GPR_VEC\(ctx, (\d+)', body)} if scalar else set()
    rin = lambda n: f'    regInV(L, rctx, {n});\n' if n in vec else f'    regIn(L, rctx, {n});\n'
    rout = lambda n: f'    regOutV(L, rctx, {n});\n' if n in vec else f'    regOut(L, rctx, {n});\n'
    copy_in = ''.join(rin(n) for n in gprs) + \
              ''.join(f'    L.f[{n}] = rctx->f[{n}];\n' for n in fprs) + \
              ''.join(f'    L.{m}[{n}] = rctx->{m}[{n}];\n' for m, n in indexed) + \
              ''.join(f'    L.{o} = rctx->{o};\n' for o in other)
    # around a call: on the way out, the registers the function writes (the others are still the runtime's); on
    # return, those the callee may change (MIPS ABI: not s0-s7, gp, sp, fp); all of them if the call did not return
    gw = sorted({int(n) for n in re.findall(r'SET_GPR_\w+\(ctx, (\d+)', body)} - {0})
    fw = sorted({int(n) for n in re.findall(r'ctx->f\[(\d+)\] *=(?!=)', body)} |
                {int(n) for n in re.findall(r'memcpy\(&ctx->f\[(\d+)\]', body)})
    callee_saved = set(range(16, 24)) | {28, 29, 30}
    flush_out = ''.join(rout(n) for n in gw) + \
                ''.join(f'    rctx->f[{n}] = L.f[{n}];\n' for n in fw) + \
                ''.join(f'    rctx->{m}[{n}] = L.{m}[{n}];\n' for m, n in indexed) + \
                ''.join(f'    rctx->{o} = L.{o};\n' for o in other)
    flush_ret = ''.join(rin(n) for n in gprs if n not in callee_saved) + \
                ''.join(f'    L.f[{n}] = rctx->f[{n}];\n' for n in fprs) + \
                ''.join(f'    L.{m}[{n}] = rctx->{m}[{n}];\n' for m, n in indexed) + \
                ''.join(f'    L.{o} = rctx->{o};\n' for o in other)
    copy_out = flush_out  # on exit too, only the registers that were written
    out = [f'// FUN_{addr:08x}: {len(gprs)} GPR, {len(fprs)} FPR, {calls} call(s)',
           f'template <class Mem> void {"scalar" if scalar else "native"}_{addr:08x}(uint8_t *rdram, R5900Context *rctx, PS2Runtime *runtime)', '{',
           f'    {"SCtx" if scalar else "NCtx"} L;', f'    {"SCtx" if scalar else "NCtx"} *ctx = &L;', '    L.pc = rctx->pc;', copy_in.rstrip('\n'),
           '#define NATIVE_FLUSH_OUT \\', *(f'    {l.strip()} \\' for l in flush_out.splitlines()), '',
           '#define NATIVE_FLUSH_RET \\', *(f'    {l.strip()} \\' for l in flush_ret.splitlines()), '',
           '#define NATIVE_FLUSH_IN \\', *(f'    {l.strip()} \\' for l in copy_in.splitlines()), '',
           body.rstrip(), 'native_exit:', copy_out.rstrip('\n'), '    rctx->pc = L.pc;',
           '#undef NATIVE_FLUSH_OUT', '#undef NATIVE_FLUSH_RET', '#undef NATIVE_FLUSH_IN', '}', '']
    return '\n'.join(out), calls

# --- R2 prototype: whole function, guest registers as local variables (PS2X_RWCPU=3) ---
# Types of the context states other than GPRs; any other member makes the function refused.
R2_INDEXED = {'f': 'float', 'vu0_vf': '__m128', 'vi': 'uint16_t'}
R2_SCALARS = {'hi': 'uint64_t', 'lo': 'uint64_t', 'hi1': 'uint64_t', 'lo1': 'uint64_t', 'sa': 'uint32_t', 'fcr31': 'uint32_t',
              'vu0_acc': '__m128', 'vu0_r': '__m128', 'vu0_q': 'float', 'vu0_p': 'float', 'vu0_i': 'float',
              'vu0_status': 'uint16_t', 'vu0_mac_flags': 'uint32_t', 'vu0_clip_flags': 'uint32_t', 'vu0_clip_flags2': 'uint32_t'}
R2_DIRECT = {'cop0_status', 'vu0_vpu_stat'}  # read and written in the runtime context (visible at checkpoints)
R2_CALLEE_SAVED = set(range(16, 24)) | {28, 29, 30}

def gen_r2(addr, targets):
    """Rewritten recompiled body: no switch (ctx->pc) entry, labels only at jump targets, pc as a local variable
    (written to the context at exits and calls), registers as local variables loaded on entry and stored at exits and
    calls (only those that may have changed since the last store), jal to a known address as a call through the
    function table without dispatchGuestBranch."""
    body = body_of(addr)
    body = re.sub(r'[ \t]*#if defined\(PS2X_STRICT_RETURN_DIAGNOSTICS\).*?#else\n(.*?)[ \t]*#endif\n', r'\1', body, flags=re.S)
    body = re.sub(r'    switch \(ctx->pc\) \{\n.*?\n    \}\n', '', body, count=1, flags=re.S)
    body = re.sub(r'[ \t]*ctx->(in_delay_slot|branch_pc) = [^;\n]*;\n', '', body)
    used_labels = set(re.findall(r'goto (label_\w+);', body))
    body = re.sub(r'^(label_\w+):\n', lambda m: m.group(0) if m.group(1) in used_labels else '', body, flags=re.M)
    body = re.sub(r'\bctx->pc\b', 'pcv', body)
    for m in R2_DIRECT:
        body = body.replace(f'ctx->{m}', f'rctx->{m}')
    # context hand-offs to the runtime: state stored before (R2SYNC), nothing is re-read from it
    body = re.sub(r'runtime->(SignalException)\(ctx,', r'R2SYNC, runtime->\1(rctx,', body)
    body = re.sub(r'runtime->(handleBreak|Store\d+)\(rdram, ctx\b', r'R2SYNC, runtime->\1(rdram, rctx', body)
    body = re.sub(r'runtime->(Load\d+)\(rdram, ctx, ([^()]*)\)', r'(R2SYNC, runtime->\1(rdram, rctx, \2))', body)
    body = body.replace(', ctx);', ', rctx);')  # ps2TraceGuestWrite of the writes to a known address (trace only)
    body = re.sub(r'\bSET_GPR_(\w+)\(ctx,\s*(\d+),', lambda m: f'R2S_{m.group(1)}({"Z" if m.group(2) == "0" else m.group(2)},', body)
    body = re.sub(r'\bGPR_(\w+)\(ctx,\s*(\d+)\)', r'R2G_\1(\2)', body)
    body = re.sub(r'\bctx->(\w+)\[(\d+)\]', lambda m: f'x{m.group(1)}_{m.group(2)}' if m.group(1) in R2_INDEXED else m.group(0), body)
    body = re.sub(r'\bctx->(\w+)\b(?!\[)', lambda m: f'x{m.group(1)}' if m.group(1) in R2_SCALARS else m.group(0), body)
    # calls: per-site store (R2F<k>, defined below), known jal through the table
    def call(m):
        a = [x.strip() for x in m.group(1).split(',')]
        if a[3] == 'PS2Runtime::GuestBranchKind::DirectCall' and re.fullmatch(r'0x[0-9A-Fa-f]+u', a[0]):
            t = int(a[0][:-1], 16)
            targets.setdefault(t, len(targets))
            return f'R2DCALL(R2FLUSH, {targets[t]}, {a[0]}, {a[1]}, {a[2]})'
        return f'R2CALL(R2FLUSH, {m.group(1)})'
    body, calls = re.subn(r'runtime->dispatchGuestBranch\(rdram, ctx, ([^()]*)\)', call, body)
    body = re.sub(r'\breturn;', '{ R2FLUSH; rctx->pc = pcv; return; }', body)
    body = body.replace('R2SYNC', '({ R2FLUSH; rctx->pc = pcv; })')
    if re.search(r'\bctx\b', body):
        bad = [l.strip()[:90] for l in body.split('\n') if re.search(r'\bctx\b', l)]
        raise ValueError(f'{addr:08x}: context still used ({len(bad)} lines, e.g. "{bad[0]}")')
    body = body.rstrip() + '\n    { R2FLUSH; rctx->pc = pcv; return; }\n'
    # variables: GPRs (low half; high half for those used as 128 bits), other states
    gprs = sorted({int(n) for n in re.findall(r'R2[GS]_\w+\((\d+)', body)} - {0})
    vec = {int(n) for n in re.findall(r'R2[GS]_VEC\((\d+)', body)}
    idx = sorted({(m, int(n)) for m, n in re.findall(r'\bx(\w+?)_(\d+)\b', body) if m in R2_INDEXED})
    sca = sorted({m for m in re.findall(r'\bx(\w+)\b', body) if m in R2_SCALARS})
    var = [('g', n) for n in gprs] + [('i', m, n) for m, n in idx] + [('s', m) for m in sca]
    bit = {v: 1 << k for k, v in enumerate(var)}
    name = lambda v: f'rg{v[1]}' if v[0] == 'g' else f'x{v[1]}_{v[2]}' if v[0] == 'i' else f'x{v[1]}'
    def load(v):
        if v[0] == 'g':
            return f'R2IV({v[1]})' if v[1] in vec else f'R2I({v[1]})'
        return f'{name(v)} = rctx->{v[1]}[{v[2]}];' if v[0] == 'i' else f'{name(v)} = rctx->{v[1]};'
    def store(v):
        if v[0] == 'g':
            return f'R2OV({v[1]})' if v[1] in vec else f'R2O({v[1]})'
        return f'rctx->{v[1]}[{v[2]}] = {name(v)};' if v[0] == 'i' else f'rctx->{v[1]} = {name(v)};'
    # variables that may have changed since the last store: forward line-by-line analysis (every goto is taken as
    # conditional, a line that stores and writes keeps its writes: never less than necessary)
    lines = body.split('\n')
    wre = re.compile(r'R2S_\w+\((\d+),|\b(x\w+?)\b\s*(?:=(?!=)|[|&^+\-*]=)|&(x\w+?)\b')
    writes, label_at = [], {}
    names = {name(v): v for v in var}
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
        succ[i] += [label_at[t] for t in re.findall(r'goto (label_\w+);', l)]
    flush = ['R2FLUSH' in l for l in lines]
    # only calls reset the set (unconditional store, then reload on return); an exit or a runtime helper may be
    # conditional: the path that continues keeps its modified registers
    kills = [('R2DCALL(' in l or 'R2CALL(' in l) for l in lines]
    din = [0] * len(lines)
    work = list(range(len(lines)))
    while work:
        i = work.pop()
        out = 0 if kills[i] and not writes[i] else din[i] | writes[i]
        for j in succ[i]:
            if out & ~din[j]:
                din[j] |= out
                work.append(j)
    for i, l in enumerate(lines):
        if flush[i]:
            d = din[i] | writes[i]
            lines[i] = l.replace('R2FLUSH', ' '.join(store(v) for v in var if d & bit[v]) or '(void)0')
    body = '\n'.join(lines)
    reload_ret = [load(v) for v in var if not (v[0] == 'g' and v[1] in R2_CALLEE_SAVED)]
    decl = [f'    uint64_t rg{n}{f", rh{n}" if n in vec else ""};' for n in gprs] + \
           [f'    {R2_INDEXED[m]} x{m}_{n};' for m, n in idx] + [f'    {R2_SCALARS[m]} x{m};' for m in sca]
    out = [f'// FUN_{addr:08x} (R2): {len(gprs)} GPR of which {len(vec)} as 128 bits, {len(idx) + len(sca)} other states, {calls} call(s)',
           f'template <class Mem> void r2_{addr:08x}(uint8_t *rdram, R5900Context *rctx, PS2Runtime *runtime)', '{',
           '    constexpr SCtx *ctx = nullptr; // the inline memory accesses of the scalar variant', '    (void)ctx;',
           f'    uint32_t pcv = 0x{addr:x}u;', '    const uint64_t rg0 = 0, rh0 = 0;', '    uint64_t rgZ, rhZ;',
           '    (void)rg0, (void)rh0, (void)rgZ, (void)rhZ;', *decl,
           *(f'    {load(v)}' for v in var),
           '#define R2_RET \\', *(f'    {l} \\' for l in reload_ret), '',
           body.rstrip(), '#undef R2_RET', '}', '']
    return '\n'.join(out), calls

if __name__ == '__main__':
    args = sys.argv[1:]
    out = None
    r2 = []
    if args[:1] == ['--out']:
        out, args = args[1], args[2:]
    read_list = lambda path: [l.split()[0] for l in open(path) if l.strip() and not l.startswith('#')]
    if args[:1] == ['--r2']:  # list of the R2 prototype functions (PS2X_RWCPU=3): only the r2_ variant
        r2, args = [int(x, 16) for x in read_list(args[1])], args[2:]
    if args[:1] == ['--list']:  # file: one address at the start of a line, # for comments
        args = read_list(args[1])
    text = ['// Generated by tools/rwcpu/gen.py from port/src_fns: game code, kept out of Git.']
    table = {}
    for a in (int(x, 16) for x in args):
        try:
            code, calls = gen(a)
        except ValueError as e:  # function refused: the others stay
            print(f'rwcpu: {e}', file=sys.stderr)
            continue
        text.append(code)
        entry = dict(fast=f'&native_{a:08x}<FastMem>', logged=f'&native_{a:08x}<LogMem>', leaf=calls == 0,
                     orig=os.path.basename(glob.glob(os.path.join(SRC, f'*_{a:08x}_0x{a:x}.cpp'))[0])[:-4])
        try:
            text.append(gen(a, scalar=True)[0])
            entry.update(sfast=f'&scalar_{a:08x}<FastMem>', slogged=f'&scalar_{a:08x}<LogMem>')
        except ValueError as e:
            print(f'rwcpu (scalar): {e}', file=sys.stderr)
        table[a] = entry
    targets, bodies = {}, []
    for a in r2:
        try:
            code, calls = gen_r2(a, targets)
        except ValueError as e:
            print(f'rwcpu (R2): {e}', file=sys.stderr)
            continue
        bodies.append(code)
        orig = os.path.basename(glob.glob(os.path.join(SRC, f'*_{a:08x}_0x{a:x}.cpp'))[0])[:-4]
        table.setdefault(a, dict(leaf=calls == 0)).update(r2fast=f'&r2_{a:08x}<FastMem>', r2logged=f'&r2_{a:08x}<LogMem>', orig=orig)
    text += [f'template <class Mem> void r2_{a:08x}(uint8_t *, R5900Context *, PS2Runtime *);' for a in r2 if 'r2fast' in table.get(a, {})]
    # weak references: the runtime tests link without the game code
    text += [f'}} __attribute__((weak)) void {e["orig"]}(uint8_t *, R5900Context *, PS2Runtime *); namespace {{' for e in table.values() if 'orig' in e]
    text += ['const uint32_t kR2Targets[] = {' + ', '.join(f'0x{t:08x}u' for t in sorted(targets, key=targets.get)) + ('' if targets else '0u') + '};',
             'PS2Runtime::RecompiledFunction *g_r2Slots[sizeof(kR2Targets) / sizeof(kR2Targets[0])];', *bodies]
    row = lambda a, e: (f'    {{0x{a:08x}u, {e.get("fast", "nullptr")}, {e.get("logged", "nullptr")}, {"true" if e["leaf"] else "false"}, '
                        f'{e.get("sfast", "nullptr")}, {e.get("slogged", "nullptr")}, {e.get("r2fast", "nullptr")}, {e.get("r2logged", "nullptr")}, {("&" + e["orig"]) if "orig" in e else "nullptr"}}},')
    text += ['const NativeEntry kNatives[] = {', *(row(a, e) for a, e in table.items()), '};', '']
    text = '\n'.join(text)
    if out is None:
        sys.stdout.write(text)
    elif not os.path.exists(out) or open(out).read() != text:  # rewritten only if it changes (no recompilation)
        open(out, 'w').write(text)
