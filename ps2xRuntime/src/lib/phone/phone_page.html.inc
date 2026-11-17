// buzz-native: the phone buzzer page served by phone_server.cpp (GET /), a C++ raw string literal so that it is
// embedded in the runner. Edit the HTML between the delimiters; PS2X_PHONE_DIR=<dir> serves <dir>/index.html instead
// (try a change without rebuilding). Sleep and reconnection, and the silent video, come from quizzy (client/buzzer.js).
R"BUZZPAGE(<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover, user-scalable=no">
<meta name="theme-color" content="#101018">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="black">
<title>Buzz! — buzzer</title>
<style>
:root { --bg: #101018; --fg: #f2f2f7; --dim: #6f6f80; --ok: #3ddc84; --bad: #ff6b6b;
  --red: #c8141c; --red-lit: #ff2a2a; --blue: #1e6fe0; --orange: #ff8a00; --green: #27b33a; --yellow: #ffd400; }
* { box-sizing: border-box; }
[hidden] { display: none !important; }
html, body { margin: 0; height: 100%; background: var(--bg); color: var(--fg);
  font: 16px/1.3 system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
  -webkit-text-size-adjust: 100%; -webkit-tap-highlight-color: transparent; overscroll-behavior: none;
  -webkit-user-select: none; user-select: none; -webkit-touch-callout: none; }
/* fixed body: no rubber-band scroll or pull-to-refresh under a player's thumb */
body { position: fixed; inset: 0; overflow: hidden; transition: background-color .08s; }
body.lit { background: #4a0608; }
main { position: absolute; inset: 0; display: flex; flex-direction: column;
  padding: max(10px, env(safe-area-inset-top)) max(10px, env(safe-area-inset-right))
           max(10px, env(safe-area-inset-bottom)) max(10px, env(safe-area-inset-left)); gap: 10px; }
header { display: flex; align-items: center; gap: 10px; min-height: 36px; }
header h1 { margin: 0; font-size: 20px; flex: 1; }
.dot { width: 12px; height: 12px; border-radius: 50%; background: var(--dim); flex: none; }
.dot.open { background: var(--ok); }
.dot.lost { background: var(--bad); }
.small { background: transparent; color: var(--dim); border: 1px solid #333344; border-radius: 8px;
  font: inherit; font-size: 14px; padding: 6px 10px; touch-action: manipulation; }
/* choice of the buzzer */
#choose { flex: 1; display: flex; flex-direction: column; justify-content: center; gap: 14px; min-height: 0; }
#choose p { margin: 0 0 6px; text-align: center; color: var(--dim); }
/* 4 buzzers: 2 x 2 squares; 8 buzzers (two sets): 2 columns x 4 rows filling the height */
.slots { display: grid; grid-template-columns: 1fr 1fr; gap: 14px; }
.slots.eight { flex: 1; max-height: 640px; grid-auto-rows: 1fr; gap: 10px; min-height: 0; }
.slot { aspect-ratio: 1; border: 0; border-radius: 22px; background: #23233a; color: var(--fg);
  font: 700 22px/1.2 inherit; font-family: inherit; touch-action: manipulation; display: flex;
  flex-direction: column; align-items: center; justify-content: center; gap: 6px; }
.slot b { font-size: 64px; line-height: 1; }
.eight .slot { aspect-ratio: auto; min-height: 0; border-radius: 18px; gap: 2px; }
.eight .slot b { font-size: 46px; }
.eight .slot.set2 { background: #2a2340; }
.slot:disabled { opacity: .28; }
.slot small { font-size: 14px; font-weight: 400; color: var(--dim); }
/* the buzzer: the big red button, then blue, orange, green, yellow as on the real controller */
#pad { flex: 1; display: grid; grid-template-rows: 44fr 56fr; gap: 12px; min-height: 0; }
.big { justify-self: center; align-self: center; height: 100%; max-width: 100%; aspect-ratio: 1; border-radius: 50%;
  border: 6px solid #2a2a2a; background: radial-gradient(circle at 50% 38%, #e0242c, var(--red) 60%, #7a0a10);
  box-shadow: 0 6px 0 #500, 0 10px 24px rgba(0,0,0,.6); }
body.lit .big { background: radial-gradient(circle at 50% 40%, #fff6d0, #ff5a3a 35%, var(--red-lit) 70%);
  box-shadow: 0 0 40px 12px rgba(255,60,40,.85), 0 6px 0 #700; border-color: #ffb0a0; }
.colours { display: grid; grid-template-rows: repeat(4, 1fr); gap: 10px; min-height: 0; }
.btn { border: 0; border-radius: 16px; touch-action: none; box-shadow: 0 5px 0 rgba(0,0,0,.45); }
.btn, .big { touch-action: none; -webkit-user-select: none; user-select: none; }
.btn.blue { background: var(--blue); } .btn.orange { background: var(--orange); }
.btn.green { background: var(--green); } .btn.yellow { background: var(--yellow); }
.down { transform: translateY(4px) scale(.98); filter: brightness(1.35); box-shadow: 0 1px 0 rgba(0,0,0,.45) !important; }
.msg { color: var(--dim); text-align: center; margin: 0; font-size: 14px; min-height: 18px; }
@media (orientation: landscape) {
  #pad { grid-template-rows: 1fr; grid-template-columns: 45fr 55fr; }
  .big { height: auto; width: 100%; max-height: 100%; }
  .slots { grid-template-columns: repeat(4, 1fr); }
  .slot b { font-size: 44px; }
  .eight .slot b { font-size: 34px; }
}
#haptic { position: fixed; left: -100px; top: 0; width: 1px; height: 1px; opacity: 0; }
#diag { position: fixed; left: 0; right: 0; bottom: 0; margin: 0; padding: 6px; background: #000; color: #0f0;
  font: 11px/1.3 ui-monospace, monospace; white-space: pre-wrap; pointer-events: none; }
</style>
</head>
<body>
<main>
  <header>
    <span id="dot" class="dot"></span>
    <h1 id="title">Buzz!</h1>
    <button id="change" class="small" type="button" hidden>Changer</button>
  </header>
  <section id="choose">
    <p>Choisissez votre buzzer</p>
    <div class="slots">
      <button class="slot" data-slot="1" type="button"><b>1</b><small></small></button>
      <button class="slot" data-slot="2" type="button"><b>2</b><small></small></button>
      <button class="slot" data-slot="3" type="button"><b>3</b><small></small></button>
      <button class="slot" data-slot="4" type="button"><b>4</b><small></small></button>
      <button class="slot set2" data-slot="5" type="button" hidden><b>5</b><small></small></button>
      <button class="slot set2" data-slot="6" type="button" hidden><b>6</b><small></small></button>
      <button class="slot set2" data-slot="7" type="button" hidden><b>7</b><small></small></button>
      <button class="slot set2" data-slot="8" type="button" hidden><b>8</b><small></small></button>
    </div>
  </section>
  <section id="pad" hidden>
    <button class="big" data-b="0" type="button" aria-label="rouge"></button>
    <div class="colours">
      <button class="btn blue" data-b="4" type="button" aria-label="bleu"></button>
      <button class="btn orange" data-b="3" type="button" aria-label="orange"></button>
      <button class="btn green" data-b="2" type="button" aria-label="vert"></button>
      <button class="btn yellow" data-b="1" type="button" aria-label="jaune"></button>
    </div>
  </section>
  <p id="msg" class="msg"></p>
</main>
<!-- iOS has no navigator.vibrate: from iOS 18, clicking the label of a switch checkbox gives a light haptic tick -->
<label id="haptic-label" for="haptic"><input id="haptic" type="checkbox" switch></label>
<script>
// Buzz! phone buzzer (buzz-native, phone_server.cpp). Text protocol over one WebSocket on the page's own port:
//   phone -> runner: hello TOKEN | join N | leave | d B | u B (B: 0 red, 1 yellow, 2 green, 3 orange, 4 blue)
//                    | pong X (answer to ping) | ping X
//   runner -> phone: state TAKEN MINE LIT COUNT (TAKEN: bit n-1 = buzzer n held by someone; MINE 0..8; LIT 0|1;
//                    COUNT 4 or 8 buzzers offered, 8 with the second Buzz! set; absent = 4)
//                    | ping X | pong X
// Sleep and reconnection follow quizzy's client/buzzer.js: wakeLock needs a secure context and does not exist over
// plain HTTP, so the page keeps a silent looping video (helps on Android, not on iOS) and above all reconnects at
// once, without trusting readyState, whenever the page becomes visible again.
(function () {
  "use strict";
  const STORE = "buzz.phone";
  const WATCHDOG_MS = 5000;   // the runner pings every 2 s: silence for 5 s means a dead socket
  const $ = (id) => document.getElementById(id);
  const dot = $("dot"), title = $("title"), msg = $("msg"), choose = $("choose"), pad = $("pad"), change = $("change");
  let socket = null, retries = 0, lastRx = 0, mine = 0, taken = 0, lit = false, wantSlot = 0, rtt = -1, count = 4;
  let wakeLock = null, video = null, wokeAt = 0, wakeReadyMs = -1;
  let profile = { token: "", slot: 0 };
  try { profile = Object.assign(profile, JSON.parse(localStorage.getItem(STORE) || "{}")); } catch (e) { }
  if (!profile.token) {
    const a = new Uint8Array(12);
    if (window.crypto && crypto.getRandomValues) { crypto.getRandomValues(a); }
    else { for (let i = 0; i < a.length; i++) { a[i] = Math.random() * 256; } }
    profile.token = Array.from(a, (x) => x.toString(16).padStart(2, "0")).join("");
  }
  const hint = /[?&#]p=?([1-8])/.exec(location.search + location.hash);
  if (hint) { profile.slot = Number(hint[1]); }
  wantSlot = profile.slot || 0;
  function save() { try { localStorage.setItem(STORE, JSON.stringify(profile)); } catch (e) { } }
  save();

  function send(text) {
    if (socket && socket.readyState === WebSocket.OPEN) { socket.send(text); return true; }
    return false;
  }

  // ---- screen ----
  function render() {
    dot.className = "dot " + (socket && socket.readyState === WebSocket.OPEN ? "open" : "lost");
    document.body.classList.toggle("lit", lit && mine > 0);
    const playing = mine > 0;
    choose.hidden = playing;
    pad.hidden = !playing;
    change.hidden = !playing;
    title.textContent = playing ? "Buzzer " + mine : "Buzz!";
    document.querySelector(".slots").classList.toggle("eight", count > 4);
    for (const b of document.querySelectorAll(".slot")) {
      const n = Number(b.dataset.slot);
      b.hidden = n > count;
      const busy = (taken >> (n - 1)) & 1 && n !== mine;
      b.disabled = !!busy;
      b.querySelector("small").textContent = busy ? "pris" : (n === mine ? "le vôtre" : "libre");
    }
  }

  function onMessage(text) {
    lastRx = performance.now();
    const p = text.split(" ");
    if (p[0] === "ping") { send("pong " + p[1]); return; }
    if (p[0] === "pong") { rtt = performance.now() - Number(p[1]); return; }
    if (p[0] === "state") {
      taken = Number(p[1]) | 0; mine = Number(p[2]) | 0; lit = p[3] === "1"; count = Number(p[4]) === 8 ? 8 : 4;
      if (wokeAt > 0) { wakeReadyMs = Math.round(performance.now() - wokeAt); wokeAt = 0; }
      if (mine > 0) { wantSlot = mine; if (profile.slot !== mine) { profile.slot = mine; save(); } msg.textContent = ""; }
      else if (wantSlot > 0) {
        // the remembered buzzer: taken again silently after a long sleep, unless someone else has it now
        if (wantSlot > count) { msg.textContent = "Pas de buzzer " + wantSlot + " (un seul jeu de buzzers)."; wantSlot = 0; profile.slot = 0; save(); }
        else if ((taken >> (wantSlot - 1)) & 1) { msg.textContent = "Le buzzer " + wantSlot + " est pris."; wantSlot = 0; profile.slot = 0; save(); }
        else { send("join " + wantSlot); }
      }
      render();
    }
  }

  // ---- connection (quizzy: one connect path, immediate first retry, never trust readyState on resume) ----
  function isLive(ws) { return ws && (ws.readyState === WebSocket.CONNECTING || ws.readyState === WebSocket.OPEN); }
  function connect() {
    if (isLive(socket)) { return; }
    const ws = new WebSocket("ws://" + location.host + "/ws");
    socket = ws;
    ws.onopen = function () {
      if (socket !== ws) { return; }
      retries = 0; lastRx = performance.now();
      send("hello " + profile.token);
      startKeepAlive();
      render();
    };
    ws.onmessage = function (e) { if (socket === ws && typeof e.data === "string") { onMessage(e.data); } };
    ws.onclose = function () {
      if (socket !== ws) { return; }
      socket = null; render();
      releaseAll();
      setTimeout(connect, retries++ === 0 ? 0 : 1000);
    };
    ws.onerror = function () { };
    render();
  }
  function forceReconnect() {
    if (socket) { const dead = socket; socket = null; try { dead.close(); } catch (e) { } }
    retries = 0; connect();
  }
  setInterval(function () {
    if (socket && socket.readyState === WebSocket.OPEN && performance.now() - lastRx > WATCHDOG_MS) { forceReconnect(); }
    if (socket && socket.readyState === WebSocket.OPEN) { send("ping " + performance.now().toFixed(1)); }
  }, 2000);
  document.addEventListener("visibilitychange", function () {
    if (document.visibilityState === "visible") { wokeAt = performance.now(); forceReconnect(); startKeepAlive(); }
    else { releaseAll(); }
  });
  window.addEventListener("pageshow", function (e) { if (e.persisted) { forceReconnect(); } });
  window.addEventListener("online", forceReconnect);

  // ---- keeping the screen awake (quizzy) ----
  async function requestWakeLock() {
    if (!("wakeLock" in navigator) || document.visibilityState !== "visible" || wakeLock) { return; }
    try { wakeLock = await navigator.wakeLock.request("screen"); wakeLock.addEventListener("release", () => { wakeLock = null; }); }
    catch (e) { wakeLock = null; }
  }
  function startKeepAlive() {
    requestWakeLock();
    if (!video) {
      video = document.createElement("video");
      video.setAttribute("muted", ""); video.setAttribute("playsinline", ""); video.setAttribute("loop", "");
      video.muted = true; video.loop = true; video.playsInline = true;
      video.src = "data:video/mp4;base64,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";
      video.style.cssText = "position:fixed;top:0;left:0;width:1px;height:1px;opacity:0;pointer-events:none";
      document.body.appendChild(video);
    }
    const p = video.play();
    if (p && p.catch) { p.catch(function () { }); }
  }

  // ---- input: pointerdown, never click (no wait for the release), one pointer per button ----
  const hapticLabel = $("haptic-label");
  function haptic() {
    if (navigator.vibrate) { navigator.vibrate(25); }
    else if (hapticLabel) { hapticLabel.click(); }
  }
  const held = new Map(); // button element -> pointerId
  function press(el, id) {
    if (held.has(el)) { return; }
    held.set(el, id);
    el.classList.add("down");
    send("d " + el.dataset.b);
    haptic();
  }
  function release(el) {
    if (!held.has(el)) { return; }
    held.delete(el);
    el.classList.remove("down");
    send("u " + el.dataset.b);
  }
  function releaseAll() { for (const el of Array.from(held.keys())) { release(el); } }
  for (const el of document.querySelectorAll("[data-b]")) {
    el.addEventListener("pointerdown", function (e) {
      press(el, e.pointerId);
      try { el.setPointerCapture(e.pointerId); } catch (x) { }
      startKeepAlive();
    });
    for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) {
      el.addEventListener(t, function (e) { if (held.get(el) === e.pointerId) { release(el); } });
    }
    // iOS: no magnifier, selection or callout on a long press
    el.addEventListener("touchstart", function (e) { e.preventDefault(); }, { passive: false });
    el.addEventListener("contextmenu", function (e) { e.preventDefault(); });
  }
  document.addEventListener("contextmenu", function (e) { e.preventDefault(); });
  document.addEventListener("dblclick", function (e) { e.preventDefault(); }, { passive: false });

  for (const b of document.querySelectorAll(".slot")) {
    b.addEventListener("click", function () {
      const n = Number(b.dataset.slot);
      wantSlot = n; profile.slot = n; save();
      send("join " + n);
      haptic();
      startKeepAlive();
      // Android Chrome: full screen from this tap (iPhone Safari has no element full screen)
      const d = document.documentElement;
      if (!document.fullscreenElement && d.requestFullscreen) { d.requestFullscreen({ navigationUI: "hide" }).catch(function () { }); }
      if (screen.orientation && screen.orientation.lock) { screen.orientation.lock("portrait").catch(function () { }); }
    });
  }
  change.addEventListener("click", function () {
    releaseAll(); wantSlot = 0; profile.slot = 0; save(); send("leave"); mine = 0; render();
  });
  document.addEventListener("pointerdown", startKeepAlive, { passive: true });

  if (/[?&]diag/.test(location.search)) {
    const pre = document.createElement("pre"); pre.id = "diag"; document.body.appendChild(pre);
    setInterval(function () {
      pre.textContent = ["secureContext " + window.isSecureContext, "wakeLock api  " + ("wakeLock" in navigator),
        "wakeLock held " + (wakeLock !== null), "vibrate       " + ("vibrate" in navigator),
        "video playing " + (video ? !video.paused : false), "socket        " + (socket ? socket.readyState : "none"),
        "rtt           " + (rtt < 0 ? "-" : rtt.toFixed(1) + " ms"),
        "wake->ready   " + (wakeReadyMs < 0 ? "-" : wakeReadyMs + " ms"), "slot          " + mine + " lit " + lit].join("\n");
    }, 500);
  }
  render();
  connect();
})();
</script>
</body>
</html>
)BUZZPAGE"
