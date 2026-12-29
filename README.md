<div align="center">

# Buzz! PS2 Reloaded

**Bring the PlayStation 2 *Buzz!* quiz nights back to life: play them natively on your PC, and fill them with your own questions.**

[![License: GPL-3.0](https://img.shields.io/badge/license-GPL--3.0-blue.svg)](LICENSE)
![Platform: Linux x86-64](https://img.shields.io/badge/platform-Linux%20x86--64-informational)
![Android TV: experimental](https://img.shields.io/badge/Android%20TV-experimental-orange)
![Fan project](https://img.shields.io/badge/fan-project-ff69b4)

</div>

---

<p align="center">
  <a href="docs/screenshots/question-euro-2026.webp"><img src="docs/screenshots/question-euro-2026.webp" alt="A 2026 question in the native port, four players have answered" width="100%"></a>
</p>

<table>
<tr>
<td width="50%"><a href="docs/screenshots/channel-wheel.webp"><img src="docs/screenshots/channel-wheel.webp" alt="The channel wheel with a custom channel, Reloaded 2026"></a></td>
<td width="50%"><a href="docs/screenshots/question-winter-games-2026.webp"><img src="docs/screenshots/question-winter-games-2026.webp" alt="A question about the 2026 Winter Games"></a></td>
</tr>
<tr>
<td width="50%"><a href="docs/screenshots/pass-the-bomb.webp"><img src="docs/screenshots/pass-the-bomb.webp" alt="The bomb round with a custom question"></a></td>
<td width="50%"><a href="docs/screenshots/round-intro.webp"><img src="docs/screenshots/round-intro.webp" alt="The host introduces a round"></a></td>
</tr>
</table>

<p align="center"><sub>The native port at 3840×2160, playing a "Reloaded 2026" channel written with the modkit. Click to enlarge.</sub></p>

Remember gathering friends around the TV, buzzers in hand, shouting answers at Buzz? This project keeps those games
alive and makes them yours. It has **two halves** that you can use together or on their own:

<table>
<tr>
<td width="50%" valign="top">

### Play: the native PC port

[`recomp/`](recomp/README.md)

The games' PS2 code is **recompiled into a real PC program**. It is not an emulator. You get:

- smooth **60 Hz**, **16:9** and up to **4K** output
- up to **8 players**, with every round adapted for 8 (optional mod)
- **your phone as a buzzer**: scan a QR code, no app to install
- keyboard, Android gamepads and TV remotes also work
- an experimental **Android TV** build

[How the port works and how to build it](recomp/README.md)

</td>
<td width="50%" valign="top">

### Create: the modkit

[`modding/modkit/`](modding/modkit/README.md)

**Write your own quiz in a YAML file and a CSV, and get a playable ISO.** You can:

- add, rename and reorder **channels** and **themes**
- write **any number of questions**
- add **picture, sound and video** questions
- give every question a **synthetic voice**, or none
- unlock the game's **hidden modes** (cheat menu, team play, quickfire…)

[Make your first quiz in 5 minutes](modding/modkit/docs/getting-started.md)

</td>
</tr>
</table>

The two halves fit together: a quiz built with the modkit plays in PCSX2 **and** in the native port. The port can also
load mods without touching your disc (`PS2X_MOD_DIR`).

## Bring your own disc

This repository contains **no game data**: no ISO, no game executable, no extracted files. The few screenshots above only
show the project at work. Everything starts from **your own copy** of the game. The tools read your disc and generate what they need on your machine, and
neither game files nor the code generated from them are ever committed.

## Supported games

| Game | Disc | Native port | Modkit |
|---|---|:---:|:---:|
| *Buzz! Le Plus Malin des Français* (FR) | SCES-55386 | ✅ reference game | ✅ everything |
| *Buzz! Brain of the World* (EN / DA / NO) | SCES-55423 | ✅ | ✅ everything but voices |
| *¿Qué Sabes de tu País?* (ES) / *Quem é o Génio Português?* (PT) | SCES-55388 | ✅ | ✅ everything but voices |
| *Buzz! Escuela de Talentos* (ES) | SCES-55213 | ✅ quick game, 4 players | ✅ question editing |

More details per game: [`recomp/games/`](recomp/games/README.md) for the port and
[`modding/modkit/editions/`](modding/modkit/editions/README.md) for the modkit.

> **Is your Buzz! disc missing?** Other countries and editions very likely run on the same engine. Adding one takes
> about 15 minutes with a dump, and it's the best way to contribute. See [CONTRIBUTING.md](CONTRIBUTING.md).

## Quick start

```bash
git clone https://github.com/alexandrepa/buzz_ps2_reloaded.git
cd buzz_ps2_reloaded
```

**To make a quiz** (Python 3.10+, `ffmpeg`):

```bash
cd modding/modkit
python3 -m venv .venv && . .venv/bin/activate   # recent Debian/Ubuntu refuse a system-wide pip install
pip install -r requirements.txt
cp /path/to/your/dump.iso game/original.iso    # or ln -s it, to save 4 GB
python3 tools/content_builder/build_content.py examples/08_no_voice/content.yaml
# → out/no_voice.iso: the original game plus a brand-new channel. Open it in PCSX2 or play it natively (below).
```

Then copy an example from the [examples](modding/modkit/examples) (8 for this disc, 4 for other editions) and make it yours. For spoken questions, install
[Piper](https://github.com/rhasspy/piper) and a French voice ([modkit getting started](modding/modkit/docs/getting-started.md)).

**To play natively on PC**, Linux x86-64 with OpenGL 3.3, CMake, a C++ compiler and `7z`, in short:

```bash
cd recomp
git clone --branch ps2recomp-buzz-port https://github.com/alexandrepa/buzz_ps2_reloaded.git ext/PS2Recomp
mkdir -p disc game && (cd disc && 7z x /path/to/your/dump.iso) && cp disc/SCES_553.86 game/
cmake -S ext/PS2Recomp -B ext/PS2Recomp/out/build -DCMAKE_BUILD_TYPE=Release -DPS2X_BUILD_RUNTIME=OFF \
      -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF && cmake --build ext/PS2Recomp/out/build -j"$(nproc)"
tools/h build --recomp
cd disc && ../ext/PS2Recomp/out/build-rt/ps2xRuntime/ps2EntryRunner "$PWD/SCES_553.86"
```

The 8-player rounds also need Java and `unluac.jar` (see [EIGHT_PLAYER_ROUNDS](recomp/docs/EIGHT_PLAYER_ROUNDS.md));
without them the build says "skipped" and the game keeps its original 8-player rounds.
The full steps, including how to play your own quiz, are in
[recomp/README.md → Build and play](recomp/README.md#build-and-play). The first build takes about 10 minutes, and
you need about 10 GB of free disk for the port, plus about 4 GB for each modded ISO you keep.

## What's where

```
buzz_ps2_reloaded/
├── recomp/                  native PC port
│   ├── games/               one address profile per supported disc
│   ├── docs/                adding a game, phone buzzers, 8-player rounds, internals
│   ├── tools/               build/test harness (tools/h), profile generator, Android & ARM builds
│   └── patches/             the runtime changes as one patch on top of upstream PS2Recomp
├── modding/
│   ├── modkit/              YAML → playable ISO: channels, themes, media, voices, hidden modes
│   └── repack_tool/         CLI + GUI to edit and rebuild question packs by hand
└── branch ps2recomp-buzz-port   the runtime (fork of PS2Recomp)
```

## Contributing

Contributions of every size are welcome:

- **a new disc**: generate its address profile and open a pull request ([CONTRIBUTING.md](CONTRIBUTING.md))
- **a new language** for the modkit ([modkit CONTRIBUTING](modding/modkit/CONTRIBUTING.md))
- **bug reports**: say which disc, which version of the port, and what you saw
- **quizzes you made**: share the YAML and CSV files, never the ISO

One rule above all: **never share game data**. That means no ISOs, no executables, no extracted files and no generated
code, in issues as well as in pull requests.

## Thanks

- [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and its contributors: the static recompiler and runtime this
  port is built on
- Relentless Software and Sony, for the original games that filled so many living rooms
- [PCSX2](https://pcsx2.net), [Ghidra](https://ghidra-sre.org), [Piper](https://github.com/rhasspy/piper),
  [unluac](https://sourceforge.net/projects/unluac/) and [raylib](https://www.raylib.com), which made the research and
  the tools possible

## License and legal notice

The code is released under **GPL-3.0** (see [LICENSE](LICENSE)), like PS2Recomp, from which the runtime derives.

*This is an independent fan project. It is not affiliated with or endorsed by Sony Interactive Entertainment or
Relentless Software. Buzz!, PlayStation and PS2 are trademarks of their respective owners. The game visuals in the
screenshots belong to their owners and are shown for illustration only. No game data is included:
you need your own legally obtained disc.*
