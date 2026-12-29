# Linux aarch64 / armhf cross build (`tools/arm`)

The full runner (recompiled game included) builds for aarch64 and armhf, and the tests and captures are replayed under
qemu. No performance measurement is possible under qemu: that needs real ARM hardware.

```bash
tools/arm/build.sh                 # runner -> ext/PS2Recomp/out/build-arm64/ps2xRuntime/ps2EntryRunner (about 10 min cold)
tools/arm/build.sh ps2_runtime     # runtime library only (about 1 min)
tools/arm/test.sh [filter...]      # tests/run_*.sh then gsreplay of the .h/caps captures, under qemu (about 5 min)
BUZZ_ARM=armhf tools/arm/build.sh ps2_runtime ps2_iop imgui rlImGui raylib   # AArch32 (out/build-armhf)
BUZZ_ARM=armhf tools/arm/test.sh   # under qemu-arm, logs in .h/armhf
```

**armhf (AArch32):** `Dockerfile.armhf` (image `buzz-armhf`) and `toolchain-armhf.cmake`, same options as the
`armeabi-v7a` APK (`-mcpu=cortex-a73 -mfpu=neon-fp-armv8`). 17 of 18 tests pass under qemu-arm.
`vu_fast_operands` fails by 1 ulp: in AArch32, NEON ignores the FPSCR rounding mode (always round to nearest) and
flushes denormals to zero, while the test's scalar path rounds toward zero like the VU. The VU1 and the native
RenderWare path are therefore not bit-exact on armv7. The `.h/caps` captures cannot be replayed in 32-bit: the
serialized GS state is the raw memory of the structures, whose layout changes ("state does not match this runtime
build").

- `Dockerfile`: Ubuntu 24.04, `crossbuild-essential-arm64`, arm64 libraries (FFmpeg, X11, GL, ALSA), `qemu-user`. The
  `buzz-arm64` image is built on first use. The repo is mounted at the same path, because
  `ps2xRuntime/src/runner` is an absolute link to `port/output`.
- `toolchain-aarch64.cmake`: the PS2Recomp configuration detects ARM and enables sse2neon (`USE_SSE2NEON`). The raylib,
  imgui and rlImGui sources come from `out/build-rt/_deps` (no new download). ccache lives in `.ccache-arm64`.
- `test.sh` rewrites the test scripts on the fly: cross compiler, sse2neon, `build-arm64`, run through
  `qemu-aarch64`, `-lGL`. If `DISPLAY` is set, it forwards the X11 display (Mesa llvmpipe arm64) and the replays use
  the OpenGL backend (`--gpu`). Logs in `.h/arm/`.

Source porting (runtime): `runtime/ps2_simd.h` selects `immintrin.h` or sse2neon. It adds
`_mm_fmadd_ps`/`_mm_fnmadd_ps` (FMA3, absent from sse2neon) with `vfmaq_f32`/`vfmsq_f32`, fused as on x86.
`_mm_pause` replaces `__builtin_ia32_pause` and gives `yield` on ARM. The `PS2X_PROFILE` profiler reads `pc`, `sp` and
`x30`.

## Status

- aarch64 runner: builds without errors, `.text` of 152 MB (142 MB on x86).
- 17 of 17 tests pass under qemu, including `vu_fast_operands`, `vu_classifiers`, `vif_unpack` and `gpu_alias` (OpenGL
  llvmpipe).
- Captures q2 and q3: **VU1 packets identical** to the game's (1,619/1,619 and 1,541/1,541). The recompiled VU1 and the
  native RenderWare path give the same results with NEON as with SSE4.1/FMA.
- Image: the same PSNR as on x86 on the same rasterizer (software 27.6 dB; OpenGL llvmpipe, x86 and ARM alike).

The OpenGL backend depends on the driver: the same capture gives 99 dB on radeonsi but 61.4 dB on llvmpipe (reproducible
on a PC with `LIBGL_ALWAYS_SOFTWARE=1 gsreplay q2.gs --vu q2.vu --gpu`), with about 10% of pixels off by +/-1. The
sub-pixel of the supersampled targets is picked by a shader because a `GL_NEAREST` 2:1 x 4:1 blit puts every pixel
exactly between two source pixels, which each driver resolves differently. Mobile drivers (Adreno, Mali, Tegra) may
still diverge; llvmpipe reproduces this class of difference on the PC. At scale 1 (`PS2X_TARGET=low`) there is no
downscale, so no such difference.

Points to check on ARM hardware:
- Busy waits count iterations of `_mm_pause` (`PS2X_VUW_SPIN`, `PS2X_FEEDER_SPIN`). On ARM, `yield` is much shorter than
  `pause` on Zen 4: the thresholds need recalibrating in time.
- `-march=armv8-a+crc+crypto` is generic: pick the target core (`-mcpu=cortex-a57` for Switch, `cortex-a78`/`cortex-x3`
  for a recent Android device).
- Android: the PS2Recomp configuration has a `PS2X_IS_ANDROID` path (Android raylib); see `tools/android`.
