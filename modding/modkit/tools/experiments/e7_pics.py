#!/usr/bin/env python3
"""
E7 — Can pics001.rsv hold more than its 405 frames?

Appends N new frames (test cards "E7 TRAME <n>") to Videos/pics001.rsv and points every picture
resource (QAK S0 type 3, frame index at +0x0A) of the chosen packs at them, cycling. Texts are
unchanged: the harness screenshots show which test card ("E7" + frame number) is displayed.

Usage: python3 e7_pics.py BASE.iso OUT.iso [--count 6] [--packs p0001s9_,p0001s10_,p0001s11_,p0001s12_]
"""
import argparse
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'content_builder'))
sys.path.insert(0, os.path.join(HERE, '..'))
import build_content as B       # noqa: E402
import rsv_tool                 # noqa: E402  (tools/rsv_tool.py)
from PIL import Image, ImageDraw, ImageFont   # noqa: E402

PICS = 'Videos/pics001.rsv'
ROUNDS = ('fastestfinger', 'pointbuilder', 'highstakes')
COLORS = [(200, 30, 30), (30, 140, 40), (30, 60, 200), (200, 140, 0), (140, 30, 160), (0, 140, 150)]


def test_card(path, w, h, n):
    img = Image.new('RGB', (w, h), COLORS[n % len(COLORS)])
    d = ImageDraw.Draw(img)
    try:
        font = ImageFont.truetype('DejaVuSerif-Bold.ttf', h // 4)
    except OSError:
        font = ImageFont.load_default()
    for y, text in ((h // 8, 'E7'), (h // 2, str(n))):
        tw = d.textlength(text, font=font)
        d.text(((w - tw) / 2, y), text, fill=(255, 255, 255), font=font)
    d.rectangle([4, 4, w - 5, h - 5], outline=(255, 255, 255), width=6)
    img.save(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('base')
    ap.add_argument('out')
    ap.add_argument('--count', type=int, default=6)
    ap.add_argument('--packs', default='p0001s9_,p0001s10_,p0001s11_,p0001s12_')
    a = ap.parse_args()

    paks = B.Paks(a.base)
    tmp = tempfile.mkdtemp()
    src = os.path.join(tmp, 'pics001.rsv')
    open(src, 'wb').write(paks.get('media', PICS))
    rsv = rsv_tool.RSVFile(src)
    first = rsv.num_frames
    print(f'pics001.rsv: {first} frames {rsv.width}x{rsv.height}')
    for k in range(a.count):
        n = first + k
        png = os.path.join(tmp, f'{n}.png')
        test_card(png, rsv.width, rsv.height, n)
        rsv.frame_data.append(rsv_tool.encode_image_to_ipu(png, rsv.width, rsv.height, 4))
    rsv.num_frames = len(rsv.frame_data)
    out = os.path.join(tmp, 'pics001_new.rsv')
    rsv.save(out)
    paks.put('media', PICS, open(out, 'rb').read())
    print(f'pics001.rsv: {rsv.num_frames} frames (new {first}..{rsv.num_frames - 1})')

    k = 0
    for name in sorted(paks.names('rounds')):
        base = name.rsplit('/', 1)[-1]
        if not base.endswith('.qak') or not base.startswith(tuple(a.packs.split(','))) \
                or not base[:-4].endswith(ROUNDS):
            continue
        q = bytearray(paks.get('rounds', name))
        ptr, cnt, _ = struct.unpack_from('<IHH', q, 0x17C)      # section 0 index entry
        n = 0
        for i in range(cnt):
            off = ptr + i * 16
            if q[off + 0x0C] == 3:                               # picture resource
                struct.pack_into('<H', q, off + 0x0A, first + k % a.count)
                k += 1
                n += 1
        if n:
            paks.put('rounds', name, bytes(q))
            print(f'  {base}: {n} picture resources -> frames {first}..')
    paks.write(a.out)
    print('wrote', a.out)


if __name__ == '__main__':
    main()
