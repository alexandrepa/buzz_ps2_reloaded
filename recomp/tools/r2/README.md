# `tools/r2`: the recompiled game with registers as local variables (R2 pass)

`r2pass.py` rewrites each file of `port/src_fns` (the output of `ps2_recomp` after `tools/sync_output.py`) into
`port/r2_fns` under the same name, then makes the batches `port/output/batch_*.cpp` include those versions and
repoints the function table (`port/output/register_functions.cpp`). `tools/rebuild.sh` (so `tools/h build`) runs it on
every build; it is incremental (a file is rewritten only if its source or the script changed; about 10 to 20 s
otherwise for the whole game). It is game code: `port/r2_fns` stays out of Git.

In a rewritten function (macros of `ps2xRuntime/include/ps2_r2.h`):

- `pc` is a local variable, written to the context at exits, at calls, before a runtime helper that receives the
  context and before the slow path of a checkpoint (which reads `pc`: the RenderWare wait of `rw_wait`);
  `in_delay_slot` and `branch_pc` (diagnostics only) are no longer written;
- GPRs (low half on 64 bits; high half only for registers used as 128 bits), FPRs, `vu0_vf`, `vi`, ACC, hi/lo...
  are local variables loaded on entry; stored before a call, a helper that receives the context or an exit, only
  those that may have changed since the last store (forward analysis, line by line); all reloaded after a call (no
  assumption about the callee; `BUZZ_R2_ABI=1`: per the MIPS ABI, no measured gain), a syscall, a `break` or an
  exception;
- `jal` to a known address: call through the table slot (`buzz::r2Direct`, a hook installed there is still called),
  with the same checkpoint load and the same return test as `dispatchGuestBranch`; `jalr` and jumps go through the
  runtime as before;
- two versions for a function entered through `switch (ctx->pc)` (resume after a checkpoint, interrupted call return,
  targets of unresolved `jr`, which make every instruction a target): `NAME`, without the `switch`, at the start
  address (calls, hooks); `NAME__resume`, with it, at the other table addresses. Without this split, every target
  of the `switch` is an entry point that keeps the compiler from holding values in registers.

Refusals (function left as is): the context is passed to anything other than the known helpers (`Store*`, `Load*`,
`handleBreak`, `handleSyscall`, `SignalException`, `clearLLBit`, trace), in practice the 164 stub wrappers that read
`ctx->r`. `r2pass.py --stats` gives the causes.

| Setting | Effect |
|---|---|
| `BUZZ_R2=0 tools/h build` | the batches and the table use `port/src_fns` again (the game without R2) |
| `BUZZ_R2_ABI=1` (touch `r2pass.py` to rewrite everything) | reload after a call per the MIPS ABI |
| `PS2X_R2_DIRECT=0` (run time) | `jal` through `dispatchGuestBranch`; also disabled by `PS2X_RECOMP_STAT`, `PS2X_DISPATCH_HISTORY`, `PS2X_RWCPU_VERIFY` |
| `cmake ... -DPS2X_GAME_OPT=-O2` | game built with -O2 (experiment: -1% instructions, build 7 -> 15 min; not used) |

Verification: `RWCPU_LIST=$PWD/tools/rwcpu/r2.txt tools/h build`, then `PS2X_RWCPU=1 PS2X_RWCPU_VERIFY=1` compares the
RWCPU copy of every listed function (original code on a local context) with the R2 version installed in the table.
