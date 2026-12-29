import gdb, collections, threading, time, os, signal, subprocess, sys
samples = collections.Counter()
count = [0]


def on_stop(ev):
    sys.stderr.write('STOP %s %s\n' % (type(ev).__name__, getattr(ev, 'stop_signal', None)))
    for th in gdb.selected_inferior().threads():
        if th.name == 'GameThread':
            th.switch()
            f = gdb.newest_frame()
            frames = []
            while f is not None and len(frames) < 9:
                frames.append(f.name() or hex(f.pc()))
                f = f.older()
            samples[' < '.join(frames)] += 1
    count[0] += 1
    if count[0] % 10 == 0:
        with open(os.environ['PROF_OUT'], 'w') as out:
            for k, v in samples.most_common(60):
                out.write('%4d %s\n' % (v, k))


gdb.events.stop.connect(on_stop)
gdb.execute('handle SIGUSR1 stop noprint nopass')
gdb.execute('handle SIGPIPE nostop noprint')


def ticker():
    time.sleep(int(os.environ.get('PROF_DELAY','30')))
    pid = int(subprocess.check_output(['pgrep', '-n', '-f', 'ps2EntryRunner /']).split()[0])
    for i in range(int(os.environ.get('PROF_N','64'))):
        try:
            os.kill(pid, signal.SIGUSR1)
        except Exception:
            pass
        time.sleep(0.25)
    time.sleep(2)
    os.kill(pid, signal.SIGKILL)


threading.Thread(target=ticker, daemon=True).start()
gdb.execute('run')
while True:
    try:
        gdb.execute('continue')
    except gdb.error:
        break
