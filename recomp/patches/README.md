# Patches for PS2Recomp

Runtime: branch `ps2recomp-buzz-port` (local `buzz-port`), commit **`e6f1ecc`**, upstream PS2Recomp base `d21b8ac`.

`all-changes.patch` is the complete diff of the runtime against that base. Apply it alone; the numbered patches
`0001`-`0007` are the first, smaller fixes and are kept for reference only (they are already part of the cumulative patch).

## Apply to upstream

```bash
git clone https://github.com/ran-j/PS2Recomp ext/PS2Recomp
cd ext/PS2Recomp && git checkout d21b8ac && git apply ../../patches/all-changes.patch
```

Or use the branch `ps2recomp-buzz-port` of this repository directly.

## What the runtime changes do

**Recompiler fixes**
- Eight MMI instructions translated wrongly (PEXEW, PEXCW, PROT3W, PEXEH, PEXCH, PREVH, PINTH, PINTEH); the HI/LO MMI family
  used by the sound decoder; `BLEZ/BGTZ/BLTZ/BGEZ` test the full 64-bit register; `SQRT.S` reads `ft`; `cvt.w.s` truncates.
- Branch dispatch fix for recursive calls that yield to the scheduler at a checkpoint.

**Game services (replacing IOP modules and SDK calls)**
- Native buzzer service replacing `BUZZER.IRX`: keyboard, scripts, Android gamepads, a second set of buzzers (8 players),
  phone buzzers over HTTP/WebSocket with a QR code overlay and light feedback.
- Memory card (`sceMcGetInfo` reports a new card first, files opened read/write), SPU2 sound, MPEG video with fixed
  end-of-stream handling and audio callbacks, IPU decoder (IDEC/FDEC, used by the LED screens).
- Game address profiles (`games/<family>/<ELF>.profile`) so that other discs of the same engine run on the same runtime.
- Disc file overlay (`PS2X_MOD_DIR`), used for modded questions and the 8-player rounds.

**Graphics**
- GS rendered on the GPU (OpenGL, GLES 3 on Android) with a software rasterizer as fallback; render targets sharing VRAM kept
  coherent; DATE/DATM, TEXA, CLUT, PATH3 and GIF IMAGE2 handling; correct interlaced FRAME presentation.
- RenderWare objects drawn natively (meshes, skinning, MatFX, Gem, Uva, G3xd tokens) instead of going through VIF/VU1/GIF.
- 16:9 and 4:3 presentation from the game's OSD setting, borderless full screen, scaled internal resolution up to 4K and a
  bounded bicubic presentation filter.

**Performance**
- Compiled VU1 microprogram blocks, fast VU1 interpreter, event-driven XGKICK, VU1 and GIF transport on its own thread.
- Batched multithreaded software GS, GS front end on its own thread, GPU work grouped per draw.
- Faster EE scheduler (no per-call locking), checkpoints and memory accesses inlined in the generated code, rewritten
  generated code (`tools/r2`), idle-loop skipping, NTSC mode at 60 Hz.

**Android / ARM**
- aarch64 and armhf builds (NEON division and square root, no `malloc_trim`), APK without Gradle, TV remote and gamepad
  input, asynchronous presentation, GLES 3 backend.

**Debugging aids** (environment variables, off by default)
- Hidden debug panel (`F12`), control socket (`PS2X_CONTROL`), VU1/GS capture for offline benches, stub, IOP, VIF, DMA and XGKICK
  traces, RAM watch, PC trace, per-thread CPU profile, VBlank log.
