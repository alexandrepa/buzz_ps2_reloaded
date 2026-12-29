#!/usr/bin/env python3
"""
native_play.py — play Buzz! automatically in the native runner (PS2X_CONTROL socket) and catch problems.

Same method as the PCSX2 harness (modding/modkit/tools/pcsx2_harness): each boot step waits until the screen looks like
its reference image before pressing, then two players answer at random while every question the engine loads is read
from RAM. After --freeze-seconds without a question, inputs are retried for --freeze-grace-seconds before declaring a freeze.
Identical frames are monitored separately. Screenshots go to the run directory.
Uses a fresh scratch memory card ($BUZZ_WORK, default /tmp/buzz-dev): the real save in disc/mc0 is never touched.

Usage: native_play.py [--solo] [--minutes 20] [--freeze-seconds 180] [--refs DIR] [--channel-ups 2] [ENV=VALUE ...]
"""
import argparse
import hashlib
import json
import os
import random
import re
import shutil
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
HARNESS = os.path.join(os.environ.get('BUZZ_MODKIT') or os.path.join(ROOT, '..', 'modding', 'modkit'), 'tools', 'pcsx2_harness')
sys.path.insert(0, HARNESS)
import pcsx2ctl as ctl  # noqa: E402  (signatures, question layout)
from boot_to_game import STEPS as PCSX2_STEPS, SOLO_STEPS as PCSX2_SOLO_STEPS  # noqa: E402

# a fresh native memory card first shows "no Buzz! data" (RETRY / CONTINUE): continue
STEPS = [('00_native_no_data', ['p1.orange'])] + PCSX2_STEPS
SOLO_STEPS = [('00_native_no_data', ['p1.orange'])] + PCSX2_SOLO_STEPS

RUNNER = os.path.join(os.environ.get('BUZZ_BUILD') or os.path.join(ROOT, 'ext', 'PS2Recomp', 'out', 'build-rt'), 'ps2xRuntime', 'ps2EntryRunner')
ROUND_TYPES = ('fastestfinger', 'pointbuilder', 'highstakes', 'stoptheclock', 'finalcountdown',
               'passthebomb', 'piefight', 'pointstealer')


def runner_gpu_fault(kernel_log, pid):
    """Only attribute an AMDGPU timeout when the driver names this runner PID."""
    return ('ring gfx_' in kernel_log and 'timeout' in kernel_log and
            re.search(r'\bProcess ps2EntryRunner pid ' + str(int(pid)) + r'\b', kernel_log) is not None)


def kernel_log_since(timestamp):
    result = subprocess.run(
        ['journalctl', '-k', '--since', '@' + str(int(timestamp)), '--no-pager', '-n', '80', '-o', 'cat'],
        capture_output=True, text=True, timeout=5)
    return result.stdout


class ExistingProcess:
    """Observe an existing runner without owning or terminating it."""
    def __init__(self, pid):
        self.pid = int(pid)
        self.identity = self.state()[1]

    def state(self):
        with open(f'/proc/{self.pid}/stat') as f:
            fields = f.read().rsplit(')', 1)[1].split()
        return fields[0], fields[19]  # state and process start time

    def poll(self):
        try:
            state, identity = self.state()
            return 0 if state == 'Z' or identity != self.identity else None
        except FileNotFoundError:
            return 0

    def wait(self):
        while self.poll() is None:
            time.sleep(1)
        return 0


class Runner:
    def __init__(self, work, env_extra, log_path):
        self.owns_process = True
        self.sock_path = os.path.join(os.environ.get('XDG_RUNTIME_DIR', '/tmp'), 'buzz-control-%d.sock' % os.getpid())
        mc = os.path.join(work, 'mc_play')
        shutil.rmtree(mc, ignore_errors=True)
        os.makedirs(mc)
        # windowed (the runtime starts full screen by default): captures and window tests
        env = dict(os.environ, PS2X_MC_ROOT=mc, PS2X_CONTROL=self.sock_path, PS2X_VSYNC_LOG='600', PS2X_FULLSCREEN='0')
        env.update(env_extra)
        disc = os.path.join(ROOT, 'disc')
        self.log = open(log_path, 'w')
        self.proc = subprocess.Popen([RUNNER, os.path.join(disc, 'SCES_553.86')], cwd=disc, env=env,
                                     stdout=self.log, stderr=subprocess.STDOUT)
        for _ in range(100):
            if os.path.exists(self.sock_path):
                break
            time.sleep(0.2)
        self.connect()

    @classmethod
    def attach(cls, path, pid):
        run = cls.__new__(cls)
        run.owns_process = False
        run.sock_path = path
        run.proc = ExistingProcess(pid)
        if run.proc.poll() is not None:
            raise ProcessLookupError(f'runner {pid} is no longer running')
        run.connect()
        return run

    def connect(self):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(self.sock_path)
        self.file = self.sock.makefile('rw')

    def cmd(self, line):
        self.file.write(line + '\n')
        self.file.flush()
        return self.file.readline().strip()

    def alive(self):
        return self.proc.poll() is None

    def press(self, button, ms=300):
        self.cmd(f'press {button} {ms}')
        time.sleep(0.15)

    def shot(self, path):
        return self.cmd(f'shot {path}').startswith('ok')

    def read(self, addr, size=4):
        data = bytes.fromhex(self.cmd(f'read {addr:x} {size}'))
        return int.from_bytes(data, 'little') if size <= 8 else data

    def disconnect(self):
        # the makefile() object holds its own reference to the descriptor: closing the socket alone keeps the
        # connection open, and the runner serves one client at a time
        self.file.close()
        self.sock.close()

    def close(self):
        self.disconnect()
        if not self.owns_process:
            return
        self.proc.terminate()
        try:
            self.proc.wait(10)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def signature(path, mode):
    from PIL import Image
    with Image.open(path) as im:
        im = im.convert('L').resize((320, 256))  # native references (harness_refs_native): same framing
        w, h = im.size
        if mode == 'position_title':
            return im.crop((int(w * .25), int(h * .23), int(w * .95), int(h * .34))).resize((128, 24)).tobytes()
        if mode == 'title':
            return im.crop((int(w * .3), 0, int(w * .9), int(h * .16))).resize((128, 24)).tobytes()
        if mode == 'menu_top':
            # The front panel arrives before its buttons finish sliding in.
            return im.crop((int(w * .05), int(h * .03), int(w * .95), int(h * .40))).resize((128, 48)).tobytes()
        return im.crop((int(w * .25), int(h * .3), int(w * .75), int(h * .95))).resize((128, 96)).tobytes()


# Match the menu title while the LED wall and portraits animate.
TITLE_MATCH = set(ctl.TITLE_MATCH) | {'07_channel_list', '08_positions'}


def default_refs(env_extra):
    """The runtime shows 16:9 by default (PS2X_WIDESCREEN): the game then draws its screens anamorphic, matched by
    harness_refs_native_wide (the 4:3 references squeezed to 3/4 of their width around the centre)."""
    widescreen = env_extra.get('PS2X_WIDESCREEN', os.environ.get('PS2X_WIDESCREEN', '1')) != '0'
    base = os.environ.get('BUZZ_REFS') or os.path.join(ROOT, '.h', 'refs')   # screenshots of the game: never in Git
    return os.path.join(base, 'native_wide' if widescreen else 'native')


def available(refs, steps):
    return [(l, k) for l, k in steps if os.path.exists(os.path.join(refs, l + '.png'))]


def mode_of(label):
    if label == '08_positions':
        return 'position_title'
    return 'title' if label in TITLE_MATCH else 'centre'


def wait_for_screen(run, refs, label, labels, shot_path, timeout=150, limit=15.0):
    """Wait until LABEL is the closest native reference of the path and closer than LIMIT."""
    cache = {}
    def ref(l, m):
        if (l, m) not in cache:
            cache[(l, m)] = signature(os.path.join(refs, l + '.png'), m)
        return cache[(l, m)]
    t0, best = time.time(), 1e9
    while time.time() - t0 < timeout and run.alive():
        if run.shot(shot_path):
            m = mode_of(label)
            sig = signature(shot_path, m)
            d = ctl.image_diff(sig, ref(label, m))
            best = min(best, d)
            nearest = min(labels, key=lambda l: ctl.image_diff(signature(shot_path, mode_of(l)), ref(l, mode_of(l))))
            if nearest == label and d < limit:
                return d
        time.sleep(0.7)
    raise TimeoutError(f'screen {label} not reached (best {best:.1f})')


class RamPine:
    """The subset of the PINE reader pcsx2ctl.current_question uses."""
    def __init__(self, run):
        self.run = run

    def read(self, addr, size=4):
        return self.run.read(addr, size)


def regs(run):
    """pc and the 32 GPRs of the running guest thread (racy sample)."""
    parts = run.cmd('regs').split()
    if not parts or not parts[0].startswith('pc='):
        return None
    return int(parts[0][3:], 16), [int(x, 16) for x in parts[1:33]]


def walk_list(run, head, limit=200):
    """Follow a RenderWare circular link list (next at +0) from its sentinel: the nodes, and where it loops."""
    seen, node = [], run.read(head)
    while node != head and len(seen) < limit:
        if node in seen:
            return seen, f'cycle back to node #{seen.index(node)} (0x{node:x}) without reaching the sentinel'
        seen.append(node)
        node = run.read(node)
    return seen, 'ok' if node == head else 'too long'


def diagnose(run, fh):
    """Where the game hangs: sampled pcs; inside the RW list walker FUN_00315c60 (RpClumpForAllAtomics: sentinel
    at clump+8, callback on node-0x40) the clump, the list shape and the guest return addresses on the stack."""
    run.cmd('trace')  # the runner logs its next dispatches ([pc]) to runner.log
    pcs = set()
    for _ in range(400):
        sample = regs(run)
        if not sample:
            continue
        pc, gpr = sample
        pcs.add('%x' % pc)
        if pc in (0x315c98, 0x315c9c, 0x315ca4, 0x315ca8, 0x315cac):
            sp = gpr[29]
            stack = run.read(sp, 0x400)
            words = [int.from_bytes(stack[i:i + 4], 'little') for i in range(0, len(stack), 4)]
            returns = ['+%x=%x' % (i * 4, w) for i, w in enumerate(words) if 0x100000 <= w < 0x400000 and not w & 3]
            nodes, verdict = walk_list(run, gpr[18], limit=20)
            log(fh, event='hang_walker', clump='%x' % gpr[17], sentinel='%x' % gpr[18], callback='%x' % gpr[20],
                data='%x' % gpr[19], sp='%x' % sp, list=verdict, nodes=['%x' % n for n in nodes], stack=returns)
            break
    log(fh, event='hang_pcs', pcs=sorted(pcs))


def log(fh, **event):
    event['t'] = time.strftime('%H:%M:%S')
    event['ts'] = round(time.time(), 2)
    line = json.dumps(event, ensure_ascii=False)
    print(line, flush=True)
    fh.write(line + '\n')
    fh.flush()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--minutes', type=float, default=20)
    ap.add_argument('--solo', action='store_true', help='one player, including Stop the Clock rounds')
    ap.add_argument('--stop-at', choices=sorted({label for label, _ in STEPS + SOLO_STEPS}),
                    help='hold on this boot screen before pressing its buttons')
    ap.add_argument('--freeze-seconds', type=float, default=180)
    ap.add_argument('--freeze-grace-seconds', type=float, default=120,
                    help='continue input retries this long after the no-question threshold')
    ap.add_argument('--attach', nargs=2, metavar=('SOCKET', 'PID'),
                    help='resume control of an existing runner without booting or closing it')
    ap.add_argument('--runner-log', help='existing runner log to link when attaching')
    ap.add_argument('--refs', default=None, help='reference screens (default: the 16:9 set, or the 4:3 one with PS2X_WIDESCREEN=0)')
    ap.add_argument('--channel-ups', type=int, default=2)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--shot-every', type=float, default=5.0)
    ap.add_argument('--observe-media-seconds', type=float, default=0,
                    help='pause automatic buttons for this long when a picture or video question loads')
    ap.add_argument('--abort-gpu-hang', action='store_true',
                    help='save diagnostics and stop this owned runner if AMDGPU reports its PID in a timeout')
    ap.add_argument('--hold-after-game', action='store_true',
                    help='after the final round, detect the main menu and leave the runner open without input')
    ap.add_argument('--step-timeout', type=float, default=150, help='seconds to reach each boot screen')
    ap.add_argument('--hold', action='store_true', help='on a freeze or boot timeout, keep the runner alive (socket in hold.txt)')
    ap.add_argument('--visual-freeze-seconds', type=float, default=180,
                    help='freeze if captured pixels stay identical this long; 0 disables')
    ap.add_argument('env', nargs='*', help='extra runner environment, VAR=VALUE')
    a = ap.parse_args()
    if a.stop_at:
        if a.attach:
            ap.error('--stop-at cannot be used with --attach')
        a.hold = True
    if a.hold_after_game:
        a.hold = True
    if a.attach and a.env:
        ap.error('runner environment cannot be changed when attaching')
    if a.attach and a.abort_gpu_hang:
        ap.error('--abort-gpu-hang requires a runner launched by this harness')
    rnd = random.Random(a.seed)
    players = ['p1'] if a.solo else ['p1', 'p2']
    work = os.environ.get('BUZZ_WORK', '/tmp/buzz-dev')
    run_dir = os.path.join(work, 'play_' + time.strftime('%Y%m%d_%H%M%S'))
    os.makedirs(os.path.join(run_dir, 'shots'))
    fh = open(os.path.join(run_dir, 'events.jsonl'), 'w')
    env_extra = dict(e.split('=', 1) for e in a.env)
    if a.refs is None:
        a.refs = default_refs(env_extra)
    if a.attach:
        run = Runner.attach(*a.attach)
        if a.runner_log:
            os.symlink(os.path.abspath(a.runner_log), os.path.join(run_dir, 'runner.log'))
    else:
        run = Runner(work, env_extra, os.path.join(run_dir, 'runner.log'))
    shot_path = os.path.join(run_dir, 'current.ppm')
    log(fh, event='start', run_dir=run_dir, env=env_extra, attached=bool(a.attach), pid=run.proc.pid,
        players=players)
    t_start = time.time()

    def hold():
        if not a.hold:
            return
        run.disconnect()
        with open(os.path.join(run_dir, 'hold.txt'), 'w') as f:
            f.write(f'{run.sock_path} {run.proc.pid}\n')
        log(fh, event='hold', socket=run.sock_path, pid=run.proc.pid)
        if not a.abort_gpu_hang:
            run.proc.wait()
            return
        # A held menu/attract-mode test must not leave a GPU offender running.
        while run.alive():
            try:
                kernel_text = kernel_log_since(t_start)
            except (OSError, subprocess.TimeoutExpired) as error:
                log(fh, event='gpu_watch_error', error=str(error))
                kernel_text = ''
            if runner_gpu_fault(kernel_text, run.proc.pid):
                with open(os.path.join(run_dir, 'gpu-fault-kernel.log'), 'w') as kernel:
                    kernel.write(kernel_text)
                log(fh, event='gpu_fault_abort', pid=run.proc.pid, reason='AMDGPU timeout while held')
                run.proc.terminate()
                return
            try:
                run.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                pass

    try:
        steps = [] if a.attach else (SOLO_STEPS if a.solo else STEPS)
        labels = [l for l, _ in steps]
        steps_done = []
        for label, keys in steps:
            if keys is None:
                keys = ['p1.blue'] * a.channel_ups + ['p1.red']
            if not os.path.exists(os.path.join(a.refs, label + '.png')):
                # no native reference yet: keep the next stable screen as a candidate and stop (to be checked)
                prev = None
                before = steps_done[-1] if steps_done else None
                for _ in range(80):
                    time.sleep(1.5)
                    if run.shot(shot_path):
                        sig = signature(shot_path, 'centre')
                        moved_on = before is None or ctl.image_diff(
                            signature(shot_path, mode_of(before)),
                            signature(os.path.join(a.refs, before + '.png'), mode_of(before))) > 8.0
                        if moved_on and prev is not None and ctl.image_diff(sig, prev) < 1.5:
                            break
                        prev = sig
                cand = os.path.join(run_dir, f'candidate_{label}.ppm')
                shutil.copy(shot_path, cand)
                log(fh, event='need_ref', label=label, candidate=cand)
                return
            labels = [l for l, _ in steps if os.path.exists(os.path.join(a.refs, l + '.png'))]
            d = wait_for_screen(run, a.refs, label, labels, shot_path, timeout=a.step_timeout)
            time.sleep(1.0)
            run.shot(os.path.join(run_dir, 'shots', f'boot_{label}.ppm'))
            log(fh, event='step', label=label, distance=round(d, 1), keys=keys, at=round(time.time() - t_start, 1))
            if label == a.stop_at:
                log(fh, event='screen_hold', label=label)
                hold()
                return
            for k in keys:
                run.press(k)
                time.sleep(1.0)
            steps_done.append(label)

        # --- the game: random answers, with regular red confirmations for both players
        pine = RamPine(run)
        t_end = time.time() + a.minutes * 60
        last_q, q_since, n_q, next_shot, last_pack = None, time.time(), 0, 0, None
        per_round = {r: 0 for r in ROUND_TYPES}
        last_image, image_since = None, time.time()
        next_confirm = time.time()
        next_retry = 0
        observe_media_until = 0
        next_gpu_check = 0
        menu_matches = 0
        while time.time() < t_end and run.alive():
            if a.abort_gpu_hang and time.time() >= next_gpu_check:
                try:
                    kernel_text = kernel_log_since(t_start)
                except (OSError, subprocess.TimeoutExpired) as error:
                    log(fh, event='gpu_watch_error', error=str(error))
                    kernel_text = ''
                if runner_gpu_fault(kernel_text, run.proc.pid):
                    with open(os.path.join(run_dir, 'gpu-fault-kernel.log'), 'w') as kernel:
                        kernel.write(kernel_text)
                    run.shot(os.path.join(run_dir, 'gpu-fault.ppm'))
                    run.cmd('ramdump ' + os.path.join(run_dir, 'gpu-fault-ee.bin'))
                    log(fh, event='gpu_fault_abort', pid=run.proc.pid,
                        reason='AMDGPU ring timeout attributed to this runner')
                    break  # finally closes the owned process; --hold is intentionally bypassed
                next_gpu_check = time.time() + 3
            try:
                q = ctl.current_question(pine)
            except Exception as e:
                q = None
                log(fh, event='read_error', error=str(e))
            key = (q['db_id'], q['speech_id']) if q else None
            if q and q['db_id'] and key != last_q:
                n_q += 1
                last_q, q_since = key, time.time()
                next_retry = 0
                log(fh, event='question', n=n_q, **{k: v for k, v in q.items() if k != 'addr'})
                if a.observe_media_seconds > 0 and q.get('res_type') in (2, 3):
                    observe_media_until = time.time() + a.observe_media_seconds
                    log(fh, event='observe_media', seconds=a.observe_media_seconds,
                        db_id=q['db_id'], res_type=q['res_type'])
                rtype = (q.get('pack') or '').split('_')[-1]
                if rtype in per_round:
                    per_round[rtype] += 1
                if q.get('pack') != last_pack:
                    last_pack = q.get('pack')
                    log(fh, event='round', pack=last_pack, coverage=per_round)
                    run.shot(os.path.join(run_dir, 'shots', f'q{n_q:03d}_round_{rtype}.ppm'))
            if time.time() >= next_shot:
                frame_path = os.path.join(run_dir, 'shots', f'{int(time.time() - t_start):05d}s.ppm')
                if run.shot(frame_path):
                    with open(frame_path, 'rb') as frame:
                        image_key = hashlib.blake2s(frame.read()).digest()
                    if image_key != last_image:
                        last_image, image_since = image_key, time.time()
                    menu_ref = os.path.join(a.refs, '04_main_menu.png')
                    final_round_seen = per_round['finalcountdown'] or (a.solo and per_round['stoptheclock'])
                    if a.hold_after_game and final_round_seen and os.path.exists(menu_ref):
                        distance = ctl.image_diff(signature(frame_path, 'centre'), signature(menu_ref, 'centre'))
                        top_distance = ctl.image_diff(signature(frame_path, 'menu_top'), signature(menu_ref, 'menu_top'))
                        menu_matches = menu_matches + 1 if distance < 8 or top_distance < 18 else 0
                        if menu_matches == 1:
                            log(fh, event='menu_candidate', menu_distance=round(distance, 1),
                                menu_top_distance=round(top_distance, 1))
                        if menu_matches >= 3:
                            shutil.copy2(frame_path, os.path.join(run_dir, 'completed-menu.ppm'))
                            log(fh, event='game_completed', questions=n_q, coverage=per_round,
                                menu_distance=round(distance, 1), menu_top_distance=round(top_distance, 1))
                            hold()
                            break
                next_shot = time.time() + a.shot_every
            if menu_matches:
                # Do not start another game while confirming the return screen.
                time.sleep(0.5)
                continue
            visual_freeze = (a.visual_freeze_seconds > 0 and last_image is not None and
                             time.time() - image_since > a.visual_freeze_seconds)
            question_idle = time.time() - q_since
            if time.time() < observe_media_until:
                time.sleep(0.5)
                continue
            if (not visual_freeze and question_idle > a.freeze_seconds and
                    question_idle <= a.freeze_seconds + a.freeze_grace_seconds and
                    time.time() >= next_retry):
                # A long round introduction can reach its category prompt just
                # after the timeout. Keep operating that prompt before holding.
                for p in players:
                    run.press(f'{p}.blue', 200)
                    run.press(f'{p}.red', 200)
                log(fh, event='input_retry', since=round(question_idle), pack=last_pack)
                next_retry = time.time() + 10
            if question_idle > a.freeze_seconds + a.freeze_grace_seconds or visual_freeze:
                run.shot(os.path.join(run_dir, f'freeze_{n_q}.ppm'))
                log(fh, event='freeze', questions=n_q, since=round(time.time() - q_since),
                    reason='unchanged_frame' if visual_freeze else 'no_question',
                    image_since=round(time.time() - image_since))
                diagnose(run, fh)
                time.sleep(5)
                hold()
                break
            # Target selection (Pie Fight, Point Stealer) waits for the winner's
            # red button. Random red presses could miss that player for minutes,
            # then the freeze detector stopped input altogether. Confirm both
            # players regularly, independently of answer colours and RNG.
            if time.time() >= next_confirm:
                for p in players:
                    run.press(f'{p}.red', 200)
                log(fh, event='confirm', players=players, pack=last_pack)
                next_confirm = time.time() + 4.0
            player = rnd.choice(players)
            colour = rnd.choice(['blue', 'orange', 'green', 'yellow'])
            run.press(f'{player}.{colour}', 200)
            time.sleep(rnd.uniform(0.6, 1.6))
        log(fh, event='end', questions=n_q, coverage=per_round, alive=run.alive(),
            minutes=round((time.time() - t_start) / 60, 1))
    except TimeoutError as e:
        run.shot(os.path.join(run_dir, 'stuck.ppm'))
        log(fh, event='stuck', error=str(e))
        diagnose(run, fh)
        hold()
    finally:
        run.close()
        fh.close()


if __name__ == '__main__':
    main()
