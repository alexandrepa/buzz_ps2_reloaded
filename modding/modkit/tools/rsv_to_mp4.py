#!/usr/bin/env python3
"""
RSV to MP4 Converter — Batch convert Buzz! PS2 RSV video files to MP4.

Extracts all video RSV files from a media PAK (VIDFRA.PAK on SCES-55386) and converts them to
playable MP4 files using the pure Python IPU decoder + ffmpeg.

For frames that fail to decode, the previous good frame is duplicated.

Usage:
    python3 rsv_to_mp4.py <MEDIA.PAK> <output_dir>
    python3 rsv_to_mp4.py <single_file.rsv> <output_dir>
    python3 rsv_to_mp4.py <MEDIA.PAK> <output_dir> --only 1000758,1000759
"""

import argparse
import os
import struct
import subprocess
import sys
import tempfile
import zipfile

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rsv_extract import decode_ipu_frame, yuv420_to_rgb


def parse_rsv(data):
    """Parse RSV header and return metadata + frame data list.

    Video-question RSVs (1000758.rsv etc.) embed audio in each frame:
      u16 LE  sample_count (e.g. 960 = sample_rate / fps)
      s16[2]  ADPCM history h1,h2 (mono) or s16[4] h1L,h2L,h1R,h2R (stereo)
      N×16B   SPU ADPCM blocks (28 samples each; stereo = interleaved L,R)
      pad     to 16-byte alignment
      ...     video bitstream (CTRL byte + IPU stream, same as pics001)

    Header 0x14 = audio sample rate (0 = no audio, pics00x),
    header 0x18 = audio flags (bit 3 = stereo).
    """
    magic = data[0:4]
    assert magic == b'rsv1', f"Not an RSV file: {magic}"
    width = struct.unpack_from('<H', data, 0x08)[0]
    height = struct.unpack_from('<H', data, 0x0A)[0]
    num_frames = struct.unpack_from('<I', data, 0x0C)[0]
    fps = struct.unpack_from('<I', data, 0x10)[0]
    sample_rate = struct.unpack_from('<I', data, 0x14)[0]
    audio_flags = struct.unpack_from('<H', data, 0x18)[0]
    stereo = bool((audio_flags >> 3) & 1)

    offsets = []
    for i in range(num_frames):
        offsets.append(struct.unpack_from('<I', data, 0x20 + i * 4)[0])

    frames = []
    for i in range(num_frames):
        start = offsets[i]
        end = offsets[i + 1] if i + 1 < num_frames else len(data)
        frames.append(data[start:end])

    return width, height, fps, frames, sample_rate, stereo


# SPU ADPCM filter coefficients (PS2 VAG)
ADPCM_FILTERS = [(0, 0), (60, 0), (115, -52), (98, -55), (122, -60)]


def decode_adpcm_block(block, h1, h2):
    """Decode one 16-byte SPU ADPCM block (28 samples)."""
    shift = block[0] & 0x0F
    filt = (block[0] >> 4) & 0x0F
    if filt > 4:
        filt = 0
    f0, f1 = ADPCM_FILTERS[filt]
    out = []
    for b in block[2:16]:
        for nib in (b & 0x0F, b >> 4):
            s = nib << 12
            if s & 0x8000:
                s -= 0x10000
            s >>= shift
            s += (h1 * f0 + h2 * f1) >> 6
            s = max(-32768, min(32767, s))
            out.append(s)
            h2, h1 = h1, s
    return out, h1, h2


def split_frame_audio(frame, stereo):
    """Split one frame into (audio_samples_L, audio_samples_R, video_data).

    Returns ([], [], frame) when the frame carries no audio header.
    """
    cnt = struct.unpack_from('<H', frame, 0)[0]
    nblk = (cnt + 27) // 28
    if stereo:
        h1L, h2L, h1R, h2R = struct.unpack_from('<4h', frame, 2)
        video_off = (nblk * 32 + 10 + 15) & ~15
        pos = 10
        L, R = [], []
        for _ in range(nblk):
            s, h1L, h2L = decode_adpcm_block(frame[pos:pos + 16], h1L, h2L)
            L += s
            pos += 16
            s, h1R, h2R = decode_adpcm_block(frame[pos:pos + 16], h1R, h2R)
            R += s
            pos += 16
        return L[:cnt], R[:cnt], frame[video_off:]
    else:
        h1, h2 = struct.unpack_from('<2h', frame, 2)
        video_off = (nblk * 16 + 6 + 15) & ~15
        pos = 6
        L = []
        for _ in range(nblk):
            s, h1, h2 = decode_adpcm_block(frame[pos:pos + 16], h1, h2)
            L += s
            pos += 16
        return L[:cnt], L[:cnt], frame[video_off:]


def convert_rsv_to_mp4(rsv_data, output_path, name=""):
    """Convert RSV data to MP4 file (with embedded audio when present)."""
    width, height, fps, frames, sample_rate, stereo = parse_rsv(rsv_data)
    num_frames = len(frames)
    has_audio = sample_rate != 0

    # Decode all frames, handle failures
    decoded = []
    audio_L = []
    audio_R = []
    ok_count = 0
    fail_count = 0
    last_good = np.zeros((height, width, 3), dtype=np.uint8)

    for i in range(num_frames):
        frame = frames[i]
        if has_audio:
            try:
                L, R, frame = split_frame_audio(frame, stereo)
                audio_L += L
                audio_R += R
            except Exception:
                frame = frames[i]
        try:
            Y, Cb, Cr = decode_ipu_frame(frame, width, height)
            rgb = yuv420_to_rgb(Y, Cb, Cr)
            decoded.append(rgb)
            last_good = rgb
            ok_count += 1
        except Exception:
            decoded.append(last_good.copy())
            fail_count += 1

    # Write raw frames to temp file, then encode with ffmpeg
    with tempfile.NamedTemporaryFile(suffix='.raw', delete=False) as tmp:
        tmp_path = tmp.name
        for rgb in decoded:
            tmp.write(rgb.tobytes())

    wav_path = None
    if has_audio and audio_L:
        import wave
        wav_path = tmp_path + '.wav'
        w = wave.open(wav_path, 'wb')
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(sample_rate)
        inter = np.empty(len(audio_L) * 2, dtype=np.int16)
        inter[0::2] = np.asarray(audio_L, dtype=np.int16)
        inter[1::2] = np.asarray(audio_R, dtype=np.int16)
        w.writeframes(inter.tobytes())
        w.close()

    try:
        cmd = [
            'ffmpeg', '-y',
            '-f', 'rawvideo',
            '-pixel_format', 'rgb24',
            '-video_size', f'{width}x{height}',
            '-framerate', str(fps),
            '-i', tmp_path,
        ]
        if wav_path:
            cmd += ['-i', wav_path]
        cmd += [
            '-c:v', 'libx264',
            '-pix_fmt', 'yuv420p',
            '-crf', '18',
            '-preset', 'fast',
        ]
        if wav_path:
            cmd += ['-c:a', 'aac', '-b:a', '128k', '-shortest']
        cmd += [output_path]

        result = subprocess.run(cmd, capture_output=True)
        if result.returncode != 0:
            print(f"  ffmpeg error: {result.stderr.decode()[-200:]}")
            return False
    finally:
        os.unlink(tmp_path)
        if wav_path and os.path.exists(wav_path):
            os.unlink(wav_path)

    duration = num_frames / fps
    prefix = f"{name}: " if name else ""
    status = f"{ok_count}/{num_frames} frames OK"
    if fail_count:
        status += f" ({fail_count} duplicated)"
    if wav_path:
        status += f" + audio {sample_rate}Hz {'stereo' if stereo else 'mono'}"
    size_kb = os.path.getsize(output_path) / 1024
    print(f"  {prefix}{width}x{height} {duration:.1f}s {status} → {size_kb:.0f} KB")
    return True


def main():
    parser = argparse.ArgumentParser(description="Convert RSV video files to MP4")
    parser.add_argument("input", help="media PAK (e.g. VIDFRA.PAK) or single .rsv file")
    parser.add_argument("output_dir", help="Output directory for MP4 files")
    parser.add_argument("--only", help="Comma-separated list of video numbers (e.g. 1000758,1000759)")
    args = parser.parse_args()

    os.makedirs(args.output_dir, exist_ok=True)

    only_set = None
    if args.only:
        only_set = set(args.only.split(','))

    if args.input.lower().endswith('.rsv'):
        # Single RSV file
        with open(args.input, 'rb') as f:
            data = f.read()
        base = os.path.splitext(os.path.basename(args.input))[0]
        output = os.path.join(args.output_dir, f"{base}.mp4")
        print(f"Converting {args.input}...")
        convert_rsv_to_mp4(data, output, base)
    elif args.input.lower().endswith('.pak'):
        # PAK archive — extract all numbered video RSVs
        z = zipfile.ZipFile(args.input)
        video_entries = []
        for name in sorted(z.namelist()):
            if not name.endswith('.rsv'):
                continue
            base = name.split('/')[-1].replace('.rsv', '')
            if not base.isdigit():
                continue
            if only_set and base not in only_set:
                continue
            video_entries.append((name, base))

        print(f"Converting {len(video_entries)} video RSV files to MP4...")
        print(f"Output: {args.output_dir}/")
        print()

        ok = 0
        for idx, (name, base) in enumerate(video_entries):
            data = z.read(name)
            output = os.path.join(args.output_dir, f"{base}.mp4")
            print(f"[{idx + 1}/{len(video_entries)}] {name}")
            if convert_rsv_to_mp4(data, output, base):
                ok += 1

        z.close()
        print(f"\nDone: {ok}/{len(video_entries)} videos converted successfully.")
    else:
        print(f"Error: input must be .rsv or .pak file", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
