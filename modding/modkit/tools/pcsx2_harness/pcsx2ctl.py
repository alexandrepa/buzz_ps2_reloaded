#!/usr/bin/env python3
"""
pcsx2ctl.py — Drive PCSX2 (flatpak) to play Buzz! and catch freezes.

Building blocks (used by an agent in an observe/act loop, or by autoplay.py):
  * PINE IPC client       read EE memory, save/load states, emulator status
  * X11 input (XTest)     Buzz! buzzers are bound to keyboard keys in PCSX2.ini
  * screenshots           PCSX2 hotkey F8 -> snaps/ (works whatever the window stacking)
  * savestate parsing     EE PC / RA / SP from "PCSX2 Internal Structures.dat"
  * game introspection    current question read from RAM (structures from
                          docs/engine/question-pipeline.md)

CLI:
  pcsx2ctl.py launch ISO        start PCSX2 on ISO (hard-linked into $BUZZ_PCSX2_GAMES)
  pcsx2ctl.py status            emulator status + game id
  pcsx2ctl.py shot              take a screenshot, print its path
  pcsx2ctl.py press KEY [...]   press keys (buzzer names p1.red/p1.blue/... or X11 key names)
  pcsx2ctl.py question          current question object read from RAM
  pcsx2ctl.py pc [SLOT]         save state to SLOT (default 9) and print EE PC/RA/SP
  pcsx2ctl.py ref LABEL         store current screen as refs/LABEL.png (for boot_to_game.py)
  pcsx2ctl.py match             distance of the current screen to every reference
  pcsx2ctl.py save SLOT | load SLOT
  pcsx2ctl.py quit
"""
import glob
import os
import socket
import struct
import subprocess
import sys
import time
import zipfile

# Defaults fit the PCSX2 flatpak (net.pcsx2.PCSX2); override with environment variables:
#   BUZZ_PCSX2_DIR    PCSX2 config dir (snaps/, sstates/)
#   BUZZ_PCSX2_GAMES  a directory PCSX2 can read; ISOs are hard-linked there (the flatpak sandbox)
#   BUZZ_PCSX2_CMD    launch command (default: "flatpak run net.pcsx2.PCSX2")
#   BUZZ_KEYMAP       JSON file {"p1.red": "r", ...}: X11 keys bound to the Buzz! buzzers in PCSX2
PCSX2_DIR = os.path.expanduser(os.environ.get('BUZZ_PCSX2_DIR', '~/.var/app/net.pcsx2.PCSX2/config/PCSX2'))
SNAP_DIR = os.path.join(PCSX2_DIR, 'snaps')
SSTATE_DIR = os.path.join(PCSX2_DIR, 'sstates')
SANDBOX_GAMES = os.path.expanduser(os.environ.get('BUZZ_PCSX2_GAMES', '~/Documents/pcsx2'))
PCSX2_CMD = os.environ.get('BUZZ_PCSX2_CMD', 'flatpak run net.pcsx2.PCSX2').split()
# savestate names use the serial; the RAM addresses of this harness were found on SCES-55386 only
SERIAL = os.environ.get('BUZZ_SERIAL', 'SCES-55386')


def pine_socket_candidates():
    """The flatpak creates pcsx2.sock in its *private* /run/user/<uid>: reach it via /proc/<pid>/root."""
    rel = 'run/user/%d/pcsx2.sock' % os.getuid()
    out = []
    for comm in glob.glob('/proc/[0-9]*/comm'):
        try:
            if open(comm).read().strip() == 'pcsx2-qt':
                out.append(os.path.join(os.path.dirname(comm), 'root', rel))
        except OSError:
            pass
    return out + ['/' + rel]

# Buzz! buzzers as bound in PCSX2 (Settings > Controllers > USB: Buzz). Default = the bindings this harness
# was developed with (AZERTY keyboard: player 2 = & é " ' ( keys); override with BUZZ_KEYMAP.
BUZZER_KEYS = {
    'p1.red': 'r', 'p1.blue': 'b', 'p1.orange': 'o', 'p1.green': 'v', 'p1.yellow': 'j',
    'p2.red': 'ampersand', 'p2.blue': 'eacute', 'p2.orange': 'quotedbl',
    'p2.green': 'apostrophe', 'p2.yellow': 'parenleft',
}
if os.environ.get('BUZZ_KEYMAP'):
    import json
    BUZZER_KEYS = json.load(open(os.environ['BUZZ_KEYMAP']))
ANSWER_COLORS = ['blue', 'orange', 'green', 'yellow']   # top -> bottom answer

# RAM layout (verified in Ghidra, see ghidra/notes/symbols.tsv)
QUESTION_MGR_PTR = 0x003F5EA4      # DAT_003f5ea4: QuestionMgr singleton
# question = *(*(mgr + 0x70) + 8); fields set by Qak_BuildQuestion:
Q_FIELDS = {'db_id': (0x08, 4), 'lang': (0x0C, 4), 'type': (0x18, 1), 'res_type_pref': (0x19, 1),
            'flags': (0x1C, 2), 'intro_block': (0x20, 2), 'speech_id': (0x24, 4),
            'segue_block': (0x28, 2), 'segue_speech_id': (0x2C, 4), 'res_frame': (0x3A, 2),
            'res_type': (0x3C, 1), 'res_id2': (0x44, 4), 'file_index': (0x50, 4),
            'index_in_pack': (0x54, 4)}


# ----------------------------------------------------------------------------- PINE

class Pine:
    """Minimal PINE client (PCSX2 IPC). Protocol: u32 size | u8 opcode | args."""
    READ8, READ16, READ32, READ64 = 0, 1, 2, 3
    VERSION, SAVESTATE, LOADSTATE, TITLE, ID, UUID, GAMEVERSION, STATUS = 8, 9, 10, 11, 12, 13, 14, 15

    def __init__(self, timeout=5.0):
        self.path = next((p for p in pine_socket_candidates() if os.path.exists(p)), None)
        if not self.path:
            raise ConnectionError('PINE socket not found (is PCSX2 running with EnablePINE=true?)')
        self.timeout = timeout

    def _call(self, payload):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        s.connect(self.path)
        s.sendall(struct.pack('<I', len(payload) + 4) + payload)
        hdr = b''
        while len(hdr) < 4:
            chunk = s.recv(4 - len(hdr))
            if not chunk:
                raise ConnectionError('PINE closed')
            hdr += chunk
        size = struct.unpack('<I', hdr)[0]
        body = b''
        while len(body) < size - 4:
            chunk = s.recv(size - 4 - len(body))
            if not chunk:
                break
            body += chunk
        s.close()
        if not body or body[0] != 0:
            raise RuntimeError(f'PINE error for opcode {payload[0]}')
        return body[1:]

    def read(self, addr, size=4):
        op = {1: self.READ8, 2: self.READ16, 4: self.READ32, 8: self.READ64}[size]
        data = self._call(struct.pack('<BI', op, addr))
        return int.from_bytes(data[:size], 'little')

    def _string(self, op):
        data = self._call(bytes([op]))
        n = struct.unpack_from('<I', data)[0]
        return data[4:4 + n].rstrip(b'\0').decode('utf-8', 'replace')

    def status(self):
        return {0: 'running', 1: 'paused', 2: 'shutdown'}.get(
            struct.unpack('<I', self._call(bytes([self.STATUS]))[:4])[0], '?')

    def game_id(self):
        return self._string(self.ID)

    def save_state(self, slot):
        self._call(bytes([self.SAVESTATE, slot]))

    def load_state(self, slot):
        self._call(bytes([self.LOADSTATE, slot]))


def wait_pine(timeout=60):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            p = Pine()
            p.status()
            return p
        except Exception:
            time.sleep(1)
    raise TimeoutError('PINE not available')


# ----------------------------------------------------------------------------- process / window

def launch(iso, extra_args=()):
    """Start PCSX2 on ISO. The ISO is hard-linked into the sandbox-readable directory."""
    iso = os.path.abspath(iso)
    target = os.path.join(SANDBOX_GAMES, os.path.basename(iso))
    if not os.path.exists(target) or os.stat(target).st_ino != os.stat(iso).st_ino:
        if os.path.exists(target):
            os.remove(target)
        os.link(iso, target)
    cmd = [*PCSX2_CMD, *extra_args, '--', target]
    log = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pcsx2_stdout.log'), 'w')
    proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    return proc


def quit_pcsx2():
    if PCSX2_CMD[:2] == ['flatpak', 'run']:
        subprocess.run(['flatpak', 'kill', PCSX2_CMD[2]], capture_output=True)
    else:
        subprocess.run(['pkill', '-x', 'pcsx2-qt'], capture_output=True)


def find_window():
    out = subprocess.run(['wmctrl', '-l'], capture_output=True, text=True).stdout
    for line in out.splitlines():
        parts = line.split(None, 3)
        if len(parts) == 4 and ('malin' in parts[3].lower() or 'francais' in parts[3].lower()) \
                and 'claude' not in parts[3].lower():
            return parts[0]
    return None


def focus():
    wid = find_window()
    if wid:
        subprocess.run(['wmctrl', '-i', '-a', wid], capture_output=True)
        time.sleep(0.3)
    return wid


# ----------------------------------------------------------------------------- input / screen

_display = None


def _xdisplay():
    global _display
    if _display is None:
        from Xlib import display
        _display = display.Display()
    return _display


def press(key, hold=0.15, after=0.4):
    """Press a buzzer ('p1.blue') or an X11 key name ('F8', 'Return', 'b')."""
    from Xlib import X, XK
    import Xlib.ext.xtest as xtest
    d = _xdisplay()
    name = BUZZER_KEYS.get(key, key)
    code = d.keysym_to_keycode(XK.string_to_keysym(name))
    if not code:
        raise ValueError(f'unknown key {key!r}')
    focus()
    xtest.fake_input(d, X.KeyPress, code)
    d.sync()
    time.sleep(hold)
    xtest.fake_input(d, X.KeyRelease, code)
    d.sync()
    time.sleep(after)


def screenshot(timeout=5):
    """Trigger PCSX2's screenshot hotkey and return the new PNG path."""
    before = set(glob.glob(os.path.join(SNAP_DIR, '*.png')))
    press('F8', after=0.1)
    t0 = time.time()
    while time.time() - t0 < timeout:
        new = set(glob.glob(os.path.join(SNAP_DIR, '*.png'))) - before
        if new:
            path = max(new, key=os.path.getmtime)
            last = -1
            while time.time() - t0 < timeout + 5:      # wait until PCSX2 finished writing
                size = os.path.getsize(path)
                if size == last and size > 0:
                    return path
                last = size
                time.sleep(0.3)
            return path
        time.sleep(0.2)
    return None


def thumbnail(path, width=640):
    """Small JPEG copy of a screenshot (cheaper to look at), written next to this script."""
    from PIL import Image
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'last_shot.jpg')
    with Image.open(path) as im:
        im.convert('RGB').resize((width, int(im.height * width / im.width))).save(out, quality=80)
    return out


def image_signature(path, size=(64, 48)):
    """Small grayscale thumbnail used to detect a frozen screen."""
    from PIL import Image
    with Image.open(path) as im:
        return im.convert('L').resize(size).tobytes()


def image_diff(a, b):
    return sum(abs(x - y) for x, y in zip(a, b)) / len(a)


REF_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'refs')


def save_ref(label, path=None):
    """Store the current screen (or PATH) as reference image refs/LABEL.png."""
    from PIL import Image
    path = path or screenshot()
    os.makedirs(REF_DIR, exist_ok=True)
    with Image.open(path) as im:
        im.convert('RGB').resize((320, 180)).save(os.path.join(REF_DIR, label + '.png'))
    return path


# Character-creation screens show a random default character in the centre: match their title band.
TITLE_MATCH = {'09_character', '10_costume', '11_sound', '12_name',
               '21_solo_character', '22_solo_costume', '23_solo_sound', '24_solo_name'}


def screen_signature(path, mode='centre'):
    """Grayscale signature of the centre of the screen (where Buzz! menus put their buttons),
    or of the title band (mode='title')."""
    from PIL import Image
    with Image.open(path) as im:
        im = im.convert('L')
        w, h = im.size
        if mode == 'title':
            return im.crop((int(w * .3), 0, int(w * .9), int(h * .16))).resize((128, 24)).tobytes()
        return im.crop((int(w * .25), int(h * .3), int(w * .75), int(h * .95))).resize((128, 96)).tobytes()


def _mode(label):
    return 'title' if label in TITLE_MATCH else 'centre'


def ref_distance(path, label):
    m = _mode(label)
    return image_diff(screen_signature(path, m), screen_signature(os.path.join(REF_DIR, label + '.png'), m))


def ref_threshold(label, among=None):
    """0.6 x the distance to the closest other reference (screens differ by their buttons).
    AMONG restricts the comparison to the references of the current menu path."""
    m = _mode(label)
    me = screen_signature(os.path.join(REF_DIR, label + '.png'), m)
    files = [os.path.join(REF_DIR, n + '.png') for n in among] if among else \
        glob.glob(os.path.join(REF_DIR, '*.png'))
    others = [image_diff(me, screen_signature(f, m)) for f in files
              if os.path.basename(f) != label + '.png']
    return min(others) * 0.6 if others else 10.0


def wait_for_screen(label, timeout=90, poll=1.0, among=None):
    """Poll screenshots until the screen looks like refs/LABEL.png. Returns the distance."""
    t0, best, thr = time.time(), 1e9, ref_threshold(label, among)
    while time.time() - t0 < timeout:
        p = screenshot()
        if p:
            dist = ref_distance(p, label)
            os.remove(p)
            best = min(best, dist)
            if dist <= thr:
                return dist
        time.sleep(poll)
    raise TimeoutError(f'screen {label!r} not reached (best distance {best:.1f}, threshold {thr:.1f})')


# ----------------------------------------------------------------------------- savestate / CPU

def state_path(slot):
    paths = glob.glob(os.path.join(SSTATE_DIR, f'{SERIAL} (*).{slot:02d}.p2s'))
    return max(paths, key=os.path.getmtime) if paths else None


def _p2s_member(path, name):
    """Read a member of a .p2s (zip, zstd method 93 not supported by zipfile)."""
    z = zipfile.ZipFile(path)
    info = z.getinfo(name)
    with open(path, 'rb') as f:
        f.seek(info.header_offset)
        h = f.read(30)
        n, e = struct.unpack_from('<HH', h, 26)
        f.seek(info.header_offset + 30 + n + e)
        comp = f.read(info.compress_size)
    if info.compress_type == 0:
        return comp
    return subprocess.run(['zstd', '-d', '-c'], input=comp, capture_output=True, check=True).stdout


def cpu_from_state(path):
    """EE registers from a savestate: cpuRegs = GPR[32]x16, HI, LO, CP0[32]x4, sa, IsDelaySlot, pc."""
    d = _p2s_member(path, 'PCSX2 Internal Structures.dat')
    tag = d.find(b'cpuRegs\0')
    base = tag + 32                      # freeze tags are padded to 32 bytes
    gpr = [struct.unpack_from('<I', d, base + i * 16)[0] for i in range(32)]
    pc = struct.unpack_from('<I', d, base + 512 + 32 + 128 + 8)[0]
    return {'pc': pc, 'ra': gpr[31], 'sp': gpr[29], 'gpr': gpr}


def stack_return_candidates(path, sp, depth=0x400):
    """Words on the EE stack that look like return addresses into .text (rough backtrace)."""
    ram = _p2s_member(path, 'eeMemory.bin')
    out = []
    off = sp & 0x1FFFFFF
    for i in range(0, depth, 4):
        v = struct.unpack_from('<I', ram, off + i)[0]
        if 0x100000 <= v < 0x3F2098 and v % 4 == 0:
            prev = struct.unpack_from('<I', ram, v - 8)[0]     # instruction before the delay slot
            if (prev >> 26) == 3 or (prev & 0xFC00003F) == 0x00000009:   # jal / jalr
                out.append(v)
    return out


def capture_pc(pine, slot=9, wait=8):
    """Save a state through PINE and return the EE registers."""
    before = state_path(slot)
    mtime = os.path.getmtime(before) if before else 0
    pine.save_state(slot)
    t0 = time.time()
    while time.time() - t0 < wait:
        p = state_path(slot)
        if p and os.path.getmtime(p) > mtime:
            time.sleep(1.0)
            return p, cpu_from_state(p)
        time.sleep(0.3)
    raise TimeoutError('savestate not written')


# ----------------------------------------------------------------------------- game state

def current_question(pine):
    mgr = pine.read(QUESTION_MGR_PTR)
    if not mgr:
        return None
    src = pine.read(mgr + 0x70)
    q = pine.read(src + 8) if src else 0
    if not q or not (0x100000 <= q < 0x2000000):
        return None
    out = {'addr': q}
    for k, (off, size) in Q_FIELDS.items():
        out[k] = pine.read(q + off, size)
    out['lang'] = out['lang'].to_bytes(4, 'little').rstrip(b'\0').decode('latin1', 'replace')
    out['pack'] = current_pack(pine, src, out['file_index'])
    return out


def read_cstr(pine, addr, maxlen=64):
    out = bytearray()
    for i in range(0, maxlen, 4):
        out += pine.read(addr + i, 4).to_bytes(4, 'little')
        if 0 in out:
            break
    return out.split(b'\0')[0].decode('latin1', 'replace')


def current_pack(pine, src, file_index):
    """Round pack name of the current question: src+0x38 = vector of QAK objects,
    QAK object +0x1C = file buffer, pack name at buffer+0x14 (e.g. 'p0001s10_fastestfinger')."""
    try:
        vec, end = pine.read(src + 0x38), pine.read(src + 0x3C)
        if not vec or file_index >= (end - vec) // 4:
            return None
        qak = pine.read(vec + 4 * file_index)
        buf = pine.read(qak + 0x1C) if qak else 0
        return read_cstr(pine, buf + 0x14) if buf else None
    except Exception:
        return None


# ----------------------------------------------------------------------------- CLI

def main(argv):
    if not argv:
        print(__doc__)
        return
    cmd, args = argv[0], argv[1:]
    if cmd == 'launch':
        launch(args[0])
        p = wait_pine(90)
        print('PINE up, status', p.status())
    elif cmd == 'status':
        p = Pine()
        print(p.status(), p.game_id())
    elif cmd == 'shot':
        path = screenshot()
        print(thumbnail(path) if path else None)
    elif cmd == 'press':
        for k in args:
            press(k)
    elif cmd == 'question':
        print(current_question(Pine()))
    elif cmd == 'pc':
        slot = int(args[0]) if args else 9
        path, cpu = capture_pc(Pine(), slot)
        print(f"pc=0x{cpu['pc']:08x} ra=0x{cpu['ra']:08x} sp=0x{cpu['sp']:08x}  state={path}")
        print('stack return candidates:', ' '.join(f'0x{a:x}' for a in stack_return_candidates(path, cpu['sp'])[:12]))
    elif cmd == 'ref':
        save_ref(args[0])
        print('saved ref', args[0])
    elif cmd == 'match':
        p = screenshot()
        for f in sorted(glob.glob(os.path.join(REF_DIR, '*.png'))):
            print(f'{ref_distance(p, os.path.basename(f)[:-4]):6.1f}  {os.path.basename(f)[:-4]}')
        os.remove(p)
    elif cmd == 'save':
        Pine().save_state(int(args[0]))
    elif cmd == 'load':
        Pine().load_state(int(args[0]))
    elif cmd == 'quit':
        quit_pcsx2()
    else:
        print(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:])
