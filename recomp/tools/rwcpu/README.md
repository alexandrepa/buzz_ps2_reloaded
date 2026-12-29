# `tools/rwcpu`: guest functions of the GameThread run natively

`gen.py` takes the recompiled body of each function (`port/src_fns`) and writes it to `port/output/rw_cpu_gen.inc`,
included by `rw/rw_cpu.cpp` (built with -O2), which runs it on a local context `NCtx`:

- registers that are read are copied in on entry, registers that are written are copied back on exit; the compiler
  keeps them in host registers (no more `pc` or `ctx` writes to memory);
- inline memory access (RAM, and aligned scratchpad reads); I/O stays with the runtime;
- around a call (`dispatchGuestBranch`): on the way out the registers written, on return those the callee may change
  (MIPS ABI: not s0-s7, gp, sp, fp), all of them if the call did not return (scheduler checkpoint);
- same operations in the same order (same helpers `ps2_fadd`...): bit-identical results.

Refused: a function that touches state outside the local context (e.g. `vu0_vpu_stat`) or passes `ctx` to anything else.

Variables:

| Variable | Effect |
|---|---|
| `PS2X_RWCPU=1` | installs the functions of `rw_cpu_gen.inc` |
| `PS2X_RWCPU_VERIFY=1` | leaf functions: each native call is logged, undone, then replayed with the recompiled code and compared (registers, memory written); functions with calls: the first 8 calls, then 16, 32, 64..., at most `PS2X_RWCPU_RATE` per second (4): calls of the native version are recorded, memory restored, the recompiled version runs with the calls replayed, registers and all memory are compared. Report every `PS2X_RWCPU_REPORT` verifications (200,000) |
| `PS2X_RWCPU_TIME=1` / `2` | cycles per call of each function, native / recompiled, not counting the listed functions it calls (report about every 20 s) |
| `PS2X_RWCPU_ONLY=a,b` | only these addresses (bisection) |

Choosing functions (`h ab NAME "PS2X_RWCPU=1 PS2X_RWCPU_TIME=2" "PS2X_RWCPU=1 PS2X_RWCPU_TIME=1" --game --n 1`, then
compare the `[rwcpu] temps` lines): keep only those that gain at least 3% per call. Of the 128 hottest functions of the
profile, only 8 qualify.

The list is `tools/rwcpu/functions.txt`. `tools/rebuild.sh` (so `h build`) regenerates `port/output/rw_cpu_gen.inc` on
every build, rewriting it only if it changes: it is game code, kept out of Git like `port/output`. Without this file,
`rw_cpu.cpp` compiles an empty table. By hand:

```bash
python3 tools/rwcpu/gen.py --out port/output/rw_cpu_gen.inc --list tools/rwcpu/functions.txt
```

## Scalar variant: `PS2X_RWCPU=2`

`gen.py` also writes `scalar_ADDRESS` for each function: guest registers as 64-bit integers (`SCtx`, high half only
for registers used as 128 bits), RAM below 32 MiB with one comparison and one load, the rest through an out-of-line
cold call. `PS2X_RWCPU=2` installs them; `PS2X_RWCPU_TIME` and `PS2X_RWCPU_VERIFY` apply to it.
`proto_r.txt` lists the 150 hottest functions of the profile: `RWCPU_LIST=$PWD/tools/rwcpu/proto_r.txt tools/h build`
(about 7 min for `rw_cpu.cpp`).

## Whole-function variant: `PS2X_RWCPU=3`

`gen.py --r2 tools/rwcpu/r2.txt` (run by `tools/rebuild.sh` when `RWCPU_R2_LIST` is set) rewrites the recompiled body of
each listed function (`gen_r2`) as `r2_ADDRESS`:

- no `switch (ctx->pc)` entry: a resume in the middle (scheduler checkpoint) goes through the table's resume entry,
  which stays the recompiled function; labels are kept only at `goto` targets;
- `pc` is a local variable, written to the context at exits, at calls and before a runtime helper that receives the
  context (`Store32`, `SignalException`...); `in_delay_slot` and `branch_pc` are removed (diagnostics only);
- guest registers (low half on 64 bits, high half only for registers used as 128 bits), FPRs, `vu0_vf`, ACC, hi/lo...
  are local variables loaded on entry; stored at calls and exits, only those that may have changed since the last
  store (forward line-by-line analysis of the generated body); reloaded after a call except s0-s7, gp, sp, fp;
- `jal` to a known address: call through the function table slot (a hook installed there is still called), without
  `dispatchGuestBranch`, with the same checkpoint load and return test; `jalr` goes through the runtime;
- inline memory access of the scalar variant (one comparison for RAM); `rw_cpu.cpp` is built with `-O2`.

An address already taken by a RenderWare hook (`rw_hooks`, `rw_raster`...) stays with the hook.
`PS2X_RWCPU_VERIFY=1`, `PS2X_RWCPU_TIME` and `PS2X_RWCPU_ONLY` apply as for the other variants.
Since the generalization (`tools/r2`), `rebuild.sh` generates these variants only with
`RWCPU_R2_LIST=$PWD/tools/rwcpu/r2.txt`; `r2.txt` also serves as the verification list of the R2 pass
(`RWCPU_LIST=...`, see `tools/r2/README.md`). It holds the 150 hottest functions of the profile by GameThread
instructions during a round, without the `entry_` fragments (147).
