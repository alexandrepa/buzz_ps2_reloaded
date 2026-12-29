#!/usr/bin/env python3
"""
spu2_compare.py A.raw B.raw — compare two PS2X_SPU2_DUMP recordings of the same sequence (raw s16, 6 channels,
48 kHz: voices L/R, AutoDMA L/R, output L/R), for instance 60 Hz against PS2X_FPS30=1.

Per window of 10 s of A: the lag of B that best matches the loudness envelope (10 ms steps) of the output and of
the AutoDMA stream (music, speech), the correlation at that lag, and the level ratio. A slowed or chopped sound
shows as a drifting lag, a low correlation or more silent holes (runs of digital silence of 20 to 500 ms inside sound).
"""
import sys
import numpy as np

RATE, STEP = 48000, 480


def load(path):
    data = np.fromfile(path, dtype='<i2')
    return data[:len(data) // 6 * 6].reshape(-1, 6).astype(np.float32)


def envelope(x):
    n = len(x) // STEP
    return np.sqrt((x[:n * STEP].reshape(n, STEP) ** 2).mean(axis=1))


def holes(x):
    """runs of exact silence of 20 to 500 ms between two sounds"""
    quiet = envelope(x) == 0
    count, run, seen = 0, 0, False
    for q in quiet:
        if q:
            run += 1
        else:
            if seen and 2 <= run <= 50:
                count += 1
            run, seen = 0, True
    return count


def main():
    a, b = load(sys.argv[1]), load(sys.argv[2])
    print('duration: %.1f s / %.1f s' % (len(a) / RATE, len(b) / RATE))
    for name, cols in (('output', (4, 5)), ('autodma', (2, 3))):
        ea, eb = envelope(a[:, cols].mean(axis=1)), envelope(b[:, cols].mean(axis=1))
        print('%s: holes %d / %d, mean level %.0f / %.0f' % (name, holes(a[:, cols].mean(axis=1)),
                                                           holes(b[:, cols].mean(axis=1)), ea.mean(), eb.mean()))
        win, span = 1000, 300  # 10 s windows, lags within ±3 s of the previous one
        lag0 = 0
        for start in range(0, len(ea) - win, win):
            wa = ea[start:start + win]
            if wa.std() < 1:
                continue
            best = (-2, 0)
            for lag in range(lag0 - span, lag0 + span + 1):
                s = start + lag
                if s < 0 or s + win > len(eb):
                    continue
                wb = eb[s:s + win]
                if wb.std() < 1:
                    continue
                c = float(np.corrcoef(wa, wb)[0, 1])
                if c > best[0]:
                    best = (c, lag)
            if best[0] > -2:
                lag0 = best[1]
                wb = eb[start + lag0:start + lag0 + win]
                print('  %4d s: lag %+6.2f s, correlation %.3f, level ratio %.2f' %
                      (start // 100, lag0 / 100, best[0], wb.mean() / max(wa.mean(), 1e-6)))


if __name__ == '__main__':
    main()
