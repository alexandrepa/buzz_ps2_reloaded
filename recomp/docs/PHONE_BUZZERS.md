# Phone buzzers

Players' phones act as buzzers in place of USB buzzers, with no app to install: the runner serves a web page on the
local network and receives presses over WebSocket. Keyboard, script, Android remote/gamepads and the control socket work
at the same time (OR of all sources in `ps2_pad.cpp`).

## Eight players (two buzzer sets)

Like the console with two buzzer sets, the runner reports **two sets** by default: USB port 0 (players 1 to 4) and port 1
(players 5 to 8). `PS2X_BUZZ_SETS=1` returns to a single set. The game detects this through the `status` command of
`BUZZER.IRX`: with two sets, the player menu offers **"5-8 PLAYERS"** (green); it is greyed out and inactive with one
set. Flow seen in game: 5-8 PLAYERS → SET UP GAME / QUICK START → channel → "FIRST FOUR PLAYERS" (eight slots, players 1
to 4 press their colour) → character, costume, sound and name for players 1 to 4 → "MORE PLAYERS?" (players 5 to 8,
20 s countdown) → character, costume, sound and name for players 5 to 8 → eight portraits, host, round choice by a
player (the buzzer of player 6, on a phone, lights up) → questions with eight podiums. The round plan for 8 players is
described in [EIGHT_PLAYER_ROUNDS.md](EIGHT_PLAYER_ROUNDS.md).

| Source | Players 5 to 8 |
|---|---|
| keyboard | blue `5 6 7 8`, orange `T Y U I`, green `G H J K`, yellow `B N M ,`, red `F5…F8` (same physical columns as 1 to 4; no key already used by the runner: F9, F11, F12 stay free) |
| script, socket | `PS2X_BUZZ_SCRIPT="…:p6.red"`, `press p6.red` (`p1` to `p8`) |
| Android | up to 8 gamepads or remotes, each takes the next player at its first press |
| phones | page: pick 1 to 8 (2 × 4 in portrait, 4 × 2 in landscape, taken seats greyed out), `?p=N` up to 8; panel: two columns (1-4, 5-8) |

Lights: command 4 of the IRX carries the port in its first byte; `g_buzzerLeds` maps player `4 × port + pad` to the bit of
the same rank, so the phone of player 6 lights up like that of player 1. Button mask: 40 bits (`5 × player + colour`),
`g_buzzerButtons` returns a `uint64_t`. Offline test: `tests/run_buzzer_rpc.sh` (`status`, `info`, `read` and light
replies, with one and two sets).

## Usage

1. Start the game as usual. At startup, a panel at the top right shows a QR code (`http://<local address>:8282/`), the
   plain address and the buzzer state (eight in two columns, or four).
2. Each player scans the QR code with the phone camera, opens the page and taps their number (1 to 8 with two buzzer
   sets, 1 to 4 with `PS2X_BUZZ_SETS=1`; seats already taken are greyed out).
3. The page shows the big red button and the four colour buttons (blue, orange, green, yellow, top to bottom, as on the
   controller). When the game lights the player's buzzer, the red button lights up and the screen background turns red.

The panel disappears six seconds after the first phone joins. **F9** shows or hides it at any time (on Android: the Menu,
Info, Guide or Select key of the remote or a gamepad). F1 to F4 are already the red buttons of players 1 to 4 on the
keyboard (F5 to F8 for players 5 to 8).

| Variable | Default | Effect |
|---|---|---|
| `PS2X_PHONE_BUZZ` | `1` | `0` disables the server (no page, no QR code) |
| `PS2X_PHONE_PORT` | `8282` | HTTP and WebSocket port; if taken, the next 9 are tried (`[phone]` log) |
| `PS2X_PHONE_HOST` | auto | address announced in the QR code, if the automatic choice is wrong |
| `PS2X_PHONE_QR` | `1` | `0`: no QR code at startup, only on F9 |
| `PS2X_PHONE_DIR` | — | serves `<dir>/index.html` instead of the embedded page (try a page without recompiling) |
| `PS2X_BUZZ_SETS` | `2` | `1`: a single buzzer set (players 1 to 4 everywhere: game, page, Android gamepads) |

The address is chosen by interface name, Wi-Fi first, then Ethernet; never `lo`, `docker*`, `br-*`, `veth*`,
hypervisors, tunnels and VPNs (`tun`, `wg`, `tailscale`, `CloudflareWARP`…), nor 169.254/16 or 100.64/10. Other
plausible addresses are written to the log.

Firewall: the server listens on all interfaces, TCP port 8282. On a PC whose firewall filters incoming traffic (ufw or
firewalld active), allow this port from the local network, for example
`sudo ufw allow from 192.168.1.0/24 to any port 8282 proto tcp`. On Android, the APK requests the `INTERNET` permission.

## Files

- `ext/PS2Recomp/ps2xRuntime/src/lib/phone/phone_server.cpp`: server (one `PhoneBuzz` thread, `poll`, non-blocking
  sockets, `TCP_NODELAY`), button state (atomic read by `buzz::phoneButtons()`), light feedback, QR code panel
  (`buzz::phoneOverlay`, called by `buzz_present::present` after the frame is drawn, so it appears in `pshot` but never
  in the GS image or in `shot`).
- `phone_core.cpp`: QR code (byte mode, level M, versions 1 to 6), SHA-1, base64, WebSocket frames.
  `tests/run_phone_core.sh` compares the 8 masks of 7 addresses with the Python `qrcode` library (identical up to the
  module) and checks the RFC 6455 handshake.
- `phone_page.html.inc`: the page (HTML, CSS and JS in one file, C++ raw string), embedded in the binary.
- `ps2xIOP/src/modules/buzzer.cpp`: two ports, 40-bit `g_buzzerButtons`, atomic `g_buzzerLeds` (bit `4 × port + pad`,
  RPC function 4), `buzzerSets()` (`PS2X_BUZZ_SETS`).
- `tools/dev/phone_client.py`: a phone without a phone (standard library), for automated tests.

## Protocol

A single connection, on the page port: `GET /` serves the page, `GET /ws` opens the WebSocket. Text messages:

| Direction | Message | Meaning |
|---|---|---|
| phone → runner | `hello TOKEN` | on every connection; the token (random, `localStorage`) gives the phone its buzzer back |
| | `join N` / `leave` | take buzzer N (1 to 8, or 1 to 4 with one set) / release it |
| | `d B` / `u B` | button B down / up (0 red, 1 yellow, 2 green, 3 orange, 4 blue) |
| | `pong X` / `ping X` | reply to the runner's `ping` / phone-side measurement (`?diag`) |
| runner → phone | `state TAKEN MINE LIGHT N` | TAKEN: bit n−1 = buzzer n taken; MINE: 0 to 8; LIGHT: 0 or 1; N: 4 or 8 buzzers offered (absent: 4) |
| | `ping X` (every 2 s) / `pong X` | round trip measured by the runner (log, panel) |

Rules: a buzzer stays reserved for 60 s for its phone's token after the socket drops (sleep, tab switch), then is
released. A new connection with the same token replaces the old one (iOS sockets that stay apparently open). A press is
held for at least 120 ms so that the game's polling (once per frame) sees it; when a socket drops, its buzzer's buttons
are released. The runner closes a WebSocket that has been silent for 8 s.

## Browser behaviour

- **Sleep**: `navigator.wakeLock` requires a secure context (HTTPS or localhost); over plain HTTP on the local network it
  does not exist, on iPhone or Android. The page still tries `wakeLock` (harmless) and plays a tiny muted looping video,
  which may help on Android but does **not** prevent iOS auto-lock. Advice for iPhone players: lengthen auto-lock
  (Settings > Display & Brightness) for the evening.
- **Reconnection** is the real protection. On return (`visibilitychange` visible, `pageshow` restored from cache,
  `online`), the page closes and reopens the socket without trusting `readyState` (iOS leaves a suspended socket
  "open"), the first attempt is immediate, then every second. A watchdog also reopens the socket after 5 s without a
  message (the runner sends a `ping` every 2 s). The token returns the same buzzer without any player action.
- **Input**: `pointerdown` (not `click`, which waits for release), `setPointerCapture` to see the release even if the
  finger slides, `touch-action: none`, `touchstart` with no default action (no magnifier, selection or menu on iOS), body
  in `position: fixed` (no bounce or pull-to-refresh). Several fingers at once.
- **Vibration**: `navigator.vibrate(25)` on Android (Chrome, Firefox). iOS Safari has no `vibrate`: the page clicks the
  label of an `<input type="checkbox" switch>`, which gives a small haptic response from iOS 18; no effect before.
- **Fullscreen**: Chrome Android goes fullscreen and locks portrait when a buzzer is chosen; iPhone has no element
  fullscreen (only "Add to Home Screen", thanks to `apple-mobile-web-app-capable`). The page also adapts to landscape
  (red on the left, colours on the right).
- `?p=N` in the address takes buzzer N directly; `?diag` shows the state (secure context, wakeLock, video, socket, round
  trip, time from wake-up to usable buzzer).

## Latency and fairness

Chain of a press: touch screen and phone browser → Wi-Fi (one way) → `PhoneBuzz` thread (woken by `poll` on the socket)
→ atomic → next game poll (RPC 3 of `BUZZER.IRX`, once per frame).

- Measured in the runner: from frame reception to the poll that sees the bit, log
  `[phone] p1.red seen by the game X ms after reception (mean, max)`. Expected: uniform between 0 and one frame (16.7 ms
  at 60 Hz), as for the keyboard, which waits for the same poll.
- Network round trip: measured continuously by the runner (`ping` every 2 s, median shown in the panel and logged about
  once a minute). On loopback: 0.02 ms (`phone_client.py`). On a home Wi-Fi, expect 2 to 10 ms, with spikes of 50 to
  100 ms when the phone puts its radio in power-saving mode.
- Not measurable by the runner: the time between finger contact and `pointerdown` (commonly 10 to 40 ms depending on the
  phone and browser).

A phone player's offset relative to the keyboard is roughly one Wi-Fi one-way trip plus the phone's touch chain, i.e. 10
to 50 ms, and the same between two different phones. This is of the same order as the game's polling granularity
(16.7 ms) and well below human reaction differences (150 to 300 ms), but it can decide a tight "first to buzz" between two
players. There is no clock compensation.

## Limitations

- The page has been seen in headless Chrome (390 × 844); the protocol is exercised by `phone_client.py`. Real iPhone
  (Safari) and Android (Chrome) behaviour, including iOS haptics, is unverified.
- The server accepts connections from other devices on the network, but access from another device has not been tested.
- Android: the APK builds (arm64-v8a); eight Android gamepads are untested.
- Eight players: seen up to the first questions (podiums, round choice by player 6), not a full game with real phones;
  `native_play.py` only plays 1 or 2 players. The eight-player panel has only been seen at 640 × 480 (`pshot`).
