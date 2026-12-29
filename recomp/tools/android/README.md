# Android build (`tools/android`)

Android and Android TV APK of the runner, without Gradle: the `NativeActivity` is entirely native. CMake and the NDK
build `libps2EntryRunner.so`, then `aapt2`, `zipalign` and `apksigner` assemble the APK.

```bash
tools/android/build.sh [x86_64|arm64-v8a|armeabi-v7a]   # -> $BUZZ_EXT/out/build-android-ABI/buzz.apk (about 12 min cold)
BUZZ_DEBUGGABLE=1 tools/android/build.sh armeabi-v7a     # debuggable APK (run-as, simpleperf --app)
tools/android/run.sh [ABI] [--push]          # installs, copies disc/ (1.5 GB, the first time) and launches
tools/android/play.py NAME [--scene game|channel] [--keys] [--screencap] [--seconds 30] [VAR=...]   # up to the first question + measurement
adb logcat -s ps2x raylib                    # runtime and raylib logs
~/Android/Sdk/emulator/emulator -avd quizzy_tv &   # Android TV 16 emulator, x86_64, 1080p
```

SDK prerequisites (`sdkmanager`): `ndk;28.2.13676358`, `cmake;3.22.1`, `platforms;android-36`, `build-tools;36.1.0`.
The manifest (`AndroidManifest.xml`, package `com.buzz.native`) declares the Android TV launcher (`LEANBACK_LAUNCHER`),
with no touch screen required. `minSdk` is 28 (Android 9). The ELF path is fixed at build time:
`/sdcard/Android/data/com.buzz.native/files/disc/SCES_553.86`.

Porting (runtime):
- `runtime/ps2_platform.h` provides what Bionic lacks: `backtrace` before API 33 (disabled) and
  `pthread_setaffinity_np` (through `sched_setaffinity`).
- **GS backend on GLES 3**: EGL context shared with raylib's, on a pbuffer, functions loaded through
  `eglGetProcAddress`; `300 es` shaders (common prefix with `330 core`). Dual-source blending goes through
  `GL_EXT_blend_func_extended`; without it (emulator), fallback: FIX through the constant colour (exact), As through the
  source alpha, which then stores As / 128 instead of As (wrong only if the image alpha is read back). Depth is read back
  through an RGBA8 copy (GLES cannot read a depth buffer). `-DPS2X_NO_GS_GPU=ON` selects the software rasterizer. On PC,
  `PS2X_GL_ES=1` gives the GsWorker its own GLES 3 context (Mesa, EGL): `gsreplay --gpu` and `h replay` validate this
  path (`PS2X_GL_ES_DUAL=0` forces the fallback).
- x86_64 (emulator) is built with `-march=x86-64-v3` (FMA of the recompiled VU1); arm64 uses sse2neon.

## Input

`ps2_android_runtime.cpp` wraps the `NativeActivity` input callback (raylib ignores `DPAD_CENTER`, the OK button of
remotes, and knows only one gamepad). Each device takes the next Buzz! controller on its first key press (remote or
first gamepad = player 1, up to 4):

| Buzzer | Remote / keyboard | Gamepad |
|---|---|---|
| red | OK (`DPAD_CENTER`), Enter | A, Start |
| blue | up | Y, d-pad up |
| orange | right | B, d-pad right |
| green | left | X, d-pad left |
| yellow | down | L1, R1, d-pad down |

A press stays visible for at least 200 ms: `adb shell input keyevent KEYCODE_DPAD_CENTER` (press and release in the same
millisecond) reaches the buzzer. BACK is swallowed (the game does not close). The PC keyboard keys (F1-F4, 1-4, Q-R,
A-F, Z-V) stay active.

## Environment and control

At startup the runner reads `/sdcard/Android/data/com.buzz.native/files/env` (one `VAR=value` per line, `#` for a
comment; visible in `adb logcat -s ps2x` as `[android] env ...`). The few debug variables read by a static initializer
(`PS2X_VIF_FAST_UNPACK`, `PS2X_DMA_POOL_OLD`) do not benefit from it. `PS2X_CONTROL` defaults to `@buzz-control`: the
`tools/dev` control socket in the abstract namespace (a name starting with `@`), reachable from the PC with
`adb forward localfilesystem:/tmp/x.sock localabstract:buzz-control`.

### Low-end profile: `PS2X_TARGET=low`

A `PS2X_TARGET=low` line in `files/env` (or in the environment on PC) sets `PS2X_GS_SCALE=1` and
`PS2X_GS_PROGRESSIVE=0`: rendering at the GS resolution (640 x 448 instead of 1280 x 1792), without the vertical
supersampling of the progressive presentation; fields are woven at display time as before progressive mode. An
explicitly set variable wins (`PS2X_TARGET=low` with `PS2X_GS_SCALE=2`, for example). The PC default does not change. On
a PC (Radeon 780M, round) GPU time per frame drops from 8.17 to 2.64 ms (3.1x) with unchanged instructions per frame.
Question and score text stays readable at 640 x 448. Neighbouring variables, not part of the profile:
`PS2X_GS_HWLINEAR=1` (bilinear through a `GL_LINEAR` sampler when the GS state allows it, 68 dB against the exact path;
no measurable effect at this resolution) and `PS2X_FPS30=1` (below).

### `PS2X_FPS30=1`: 30 frames per second

The game keeps its VBlank at 60 Hz and its 60 logic passes per second (sound, videos, loading and timers unchanged);
only rendering is skipped every other pass (`FUN_0023ab18` and `FUN_0023ac00` replaced in `applyBuzzOverrides`) and
RenderWare flips the image only every two VBlanks (`_rwDMAMinVsyncCnt` = 2). Also read from `files/env`. On a PC
(Radeon 780M, round) this takes the process from 53.2 to 33.4% CPU and GPU time from 9.2 to 4.8 ms per VBlank
(55 to 29% busy), with 18,800 -> 9,000 draws per second. Timing stays within 1.1% of 60 Hz and sound has the same
duration.

Limitations:
- the display is at 30 frames per second: animations and scrolling are less smooth, and the visible reaction to a
  buzzer comes up to 33 ms later (the logic still reads the inputs 60 times per second);
- `ps2EntryRunner` (about 6.5%) and the logic share of the GameThread do not drop, since the logic stays at 60 passes;
- no effect in PAL (`PS2X_NTSC=0`): the variable is read only in NTSC mode;
- the second caller of the two render functions (`0x1058f8`, outside the main loop) alternates too: not observed in play.

`play.py` writes `env` (blank memory card `files/mc_play`, plus the `VAR=...` given), launches the activity, opens the
socket with `adb forward` and follows the steps of `native_play.py` (same screen references, `shot` captures copied with
`adb exec-out cat`) up to the first question; then for `--seconds` it measures the CPU of each thread
(`/proc/PID/task`, readable by the shell user), the RSS and the VBlank rate, and keeps `top -H`. `--keys` drives the
startup with `adb shell input keyevent` (the remote's path) instead of the socket's `press`. Results go to
`$BUZZ_WORK/android/NAME/` (default `/tmp/buzz-dev`, outside Git): `result.json`, `top.txt`, `measured-screen.png`.

## TCL TV in armeabi-v7a

The TV (TCL Smart TV Pro, MT5896, 4 x Cortex-A73 at 1.39 GHz, Mali-G52, 2.4 GB) has a 32-bit kernel and user space:
only an `armeabi-v7a` APK installs. `build.sh armeabi-v7a` builds for the AArch32 of an ARMv8 core
(`-mcpu=cortex-a73 -mfpu=neon-fp-armv8`, `BUZZ_MCPU` for another core): NEON with FMA, Thumb-2, `.text` of 174 MB,
APK of 209 MB. In 32-bit, `runtime/ps2_simd.h` replaces sse2neon's division and square root (estimates) with exact
per-lane computations; NEON always rounds to nearest, so a 1 ulp difference with the VU is possible (see `tools/arm`).

- Data: `run.sh ... --push`. On this TV, rewriting a file that is already present sometimes fails ("remote fchown
  failed"): `run.sh` deletes it and copies it again.
- `play.py --screencap`: the socket's `shot` capture is a CPU render taking 47 to 84 s on the TV; `--screencap` judges
  the screens on `adb exec-out screencap` (GS frame box in the 1920 x 1080 screen calibrated on the TV, 4:3
  `harness_refs_native` references because a blank memory card leaves the game in 4:3).
- At the default (GS 1280 x 1792): Android kills the game after about 45 s, "GPU hang" (display barrier never
  signalled). `PS2X_TARGET=low` alone runs out of memory (RSS up to 620 MB, swap full), then ANR. ANR stacks can be read
  with `adb shell dumpsys dropbox --print data_app_anr`: the main loop waits for the GsGpu in `GSGpuBackend::Sync`
  (`GS::latchHostPresentationFrame`), the GsGpu waits in `libGLES_mali`, and meanwhile neither key presses ("Input
  dispatching timed out") nor the activity pause are handled.
- `PS2X_PRESENT_ASYNC` (default on Android, `=0` to remove): the main loop waits for the GsGpu frame at most
  `PS2X_PRESENT_WAIT_MS` (4) and shows the previous one again if it is late. No more ANR. The Mali driver is the limit.
- Profile a thread: `BUZZ_DEBUGGABLE=1` then `adb shell simpleperf record --app com.buzz.native -t TID -g
  --duration 15 -o /data/local/tmp/x.data`, symbols through the NDK's `binary_cache_builder.py -lib
  out/build-android-armeabi-v7a/ps2xRuntime`.
- GL calls: `PS2X_GL_COUNT=1` (per function and per second, `[gl-count]` in logcat with the GsGpu statistics), `=2` (also
  the percentage of GsGpu time spent in each function: where the driver waits).
- `PS2X_GL_MAP_UNSYNC` (default on Android): vertices written through an unsynchronized `glMapBufferRange` instead of
  `glBufferSubData`, which the Mali driver paid for with a buffer copy (+38% draws at the menu). `PS2X_GL_FBO_CACHE=0`
  makes redundant framebuffer bindings happen (the cache is on everywhere by default).
- `PS2X_GS_GPU_TINY=N` (measurement, wrong image): from N seconds on, every draw is cut to 16 x 16 pixels. At the menu
  this raises the logic from 12 to 30 frames/s and drops GsGpu busy time from 100 to 48%, so fragments are the cost. Set
  N beyond the screen targeted by `play.py` (about 170 s for the main menu), since the driver judges the image.
- `PS2X_GS_GPU_TRIVIAL=N` (measurement, black image): from N seconds on, a minimal fragment shader for all programs.
- `PS2X_GS_GPU_TIMER=1`: GPU time per draw kind (`EXT_disjoint_timer_query` queries); on this Mali every query covers
  the whole pass, so the values only mean something on a desktop GPU.
- Recommended TV profile: **`PS2X_TARGET=low PS2X_FPS30=1`** (nothing else in `files/env`; the low profile also sets
  `PS2X_GS_HWLINEAR=1` and `PS2X_GS_TEX_BUDGET_MB=32`). GPU headroom (about 45% in a round) does not help: the GsGpu CPU
  (about 83% of a core) caps rendering at 17 to 22 frames per second. Reaching the first question takes about 9 min:
  `tools/android/play.py NAME --screencap PS2X_TARGET=low PS2X_FPS30=1`. In a round: guest VBlank 40 Hz, GsGpu 74%,
  VuWorker 51%, GameThread 46%, RSS 523 MB.
  - Without `PS2X_FPS30` the guest VBlank is 18 to 20.5 Hz against 39 to 40 Hz: every logic pass waits for its frame, so
    the game runs at a third of its speed.
  - `PS2X_GS_SCALE=2` (1280 x 896) with FPS30 gives a finer image but 1 to 2 frames per second from the studio on
    (598 render passes per frame instead of 10, GPU saturated); the question is not reached.
  - `PS2X_FPS30_AB=N` (measurement) alternates 30 and 60 frames per second every N s; `mali_summary.py` separates the
    states (column `fps30`) and gives the CPU of the GsGpu, VuWorker, GameThread and GsFeeder threads per state
    (`cpu_*` columns of the CSV).

### Mali hardware counters (`PS2X_MALI_COUNTERS=1`) and specialized shaders (`PS2X_GS_SPEC`)

`build.sh` fetches [libGPUCounters](https://github.com/ARM-software/libGPUCounters) (ARM, formerly HWCPipe, MIT license)
at the pinned commit `847a04a` into `ext/libGPUCounters` (outside Git, never copied into the repos) and links it into the
Android runner (`PS2X_MALI_COUNTERS_DIR` in CMake; `BUZZ_MALI=0` to skip it; no effect on PC). With
`PS2X_MALI_COUNTERS=1` in `files/env`, a `MaliCounters` thread reads the GPU counters (those of the whole GPU, the system
included) once per second: one `[mali]` line per second and one per logic frame in logcat (GPU cycles, fragment and
vertex queue cycles, render passes, tiles written and killed, external memory bytes, ALU, texture and varying cycles,
quads tested and killed by early and late depth, fragment queue waits), and all the counters (240 on the Mali-G52) in
`files/mali.csv`. This GPU has no counter for `discard` or tile reloads: the quads tested by late depth (`discard`
forces it) and the render passes stand in for them. USB or wireless debugging is enough, no root.

```bash
tools/android/play.py NAME --scene channel --screencap PS2X_TARGET=low PS2X_FPS30=1 PS2X_MALI_COUNTERS=1
tools/android/mali_summary.py --seconds 40 --out /tmp/x.csv   # medians per second and per frame, ratios
```

`PS2X_GS_SPEC_AB=N` alternates the specialization every N seconds (A/B in a single scene: `mali_summary.py` then
separates the seconds by state). On the TV there is a single shader core (Mali-G52 MC1) at about 552 MHz (the cap on
active cycles per second). The fragment cost was that of the general GS shader (about 2 ALU cycles per fragment thread,
two thirds of the core), not bandwidth (about 0.5 GB/s) nor render passes. **`PS2X_GS_SPEC`** (default on Android, `=0`
to remove; off by default on PC): GS batches are drawn with a program compiled for their state (state uniforms as
constants, `discard` removed when unused; about ten variants, compiled on first use). In a round, same scene: guest
VBlank 36 -> 44 Hz, GPU cycles per frame -26%. **`PS2X_GS_SPEC=2`** (default on Android, `=1` for GS batches only):
RenderWare objects too, through variants of `rw_render.cpp`; GPU cycles per frame another -31% in a round, same rate (the
CPU is the limit). `PS2X_GS_SPEC_AB_FROM=1`: A/B between 1 and 2.

## Emulator

The `quizzy_tv` emulator (x86_64, GLES 3.1 without dual source) runs the game up to the first question, with a correct
image (question, answers, skinned presenter). Starting through the remote (`--keys`) reaches the channel list in about
2 minutes. GsGpu saturates in a round: it is the emulator's translated GPU (gfxstream to the host), not a measurement of
the TV. The `arm64-v8a` APK installs on the emulator (ARM translation `libndk_translation`) and starts, but must not
be measured under translation. An x86_64 build and an arm64 build in parallel with a running game starve the emulator
(2.5 frames/s).
