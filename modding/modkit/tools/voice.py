#!/usr/bin/env python3
"""
voice.py — Question voices for Buzz!: Piper TTS -> speech-PAK voice VGP (FRASPEAK.PAK on SCES-55386,
ESPSPEAK.PAK on SCES-55213: same format).

Every question has a voice line `<speech PAK>/Sound/6%09d.vgp` (the id is QAK S3 col0 | col1 << 16).
A voice VGP is Sony VAG ADPCM, 22050 Hz mono, in 2336-byte sectors. Unlike the song clips, each sector's
32-byte trailer stores the decoder state the game re-seeds from, so a zero trailer plays as garbled noise:

  [0:2304]     144 VAG ADPCM blocks (16 bytes = 28 samples each)
  [2304:2308]  hist1, hist2 (int16 LE) at the START of this sector
  [2308:2332]  zero
  [2332:2334]  valid sample count in the last sector (else 0)
  [2334:2336]  constant marker 16 01

Piper (https://github.com/rhasspy/piper) runs offline; a voice is `<voice>.onnx` + `<voice>.onnx.json`.

Library:  synthesize_batch([(text, wav)], voice, binary, voices_dir); encode_voice_vgp(wav_or_audio) -> bytes
CLI:      python3 voice.py "Bonjour !" out.vgp [--voice fr_FR-siwis-medium]
          (uses $PIPER and $PIPER_VOICES)
"""
import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import audio_to_vgp      # noqa: E402  (VAG filter table + ffmpeg PCM extraction)

AUDIO_PER_SECTOR = 2304
BLOCKS_PER_SECTOR = 144
SAMPLES_PER_BLOCK = 28
SECTOR_SAMPLES = BLOCKS_PER_SECTOR * SAMPLES_PER_BLOCK      # 4032
VOICE_MARKER = b'\x16\x01'
DEFAULT_VOICE = 'fr_FR-siwis-medium'


class VoiceError(Exception):
    pass


# ----------------------------------------------------------------------------- Piper

def find_piper(binary=None):
    for cand in (binary, os.environ.get('PIPER'), shutil.which('piper'), shutil.which('piper-tts')):
        if cand and os.path.isfile(cand):
            return cand
    raise VoiceError('piper executable not found (install piper, or set $PIPER / tts.binary)')


def voice_model(voice=None, voices_dir=None):
    voices_dir = voices_dir or os.environ.get('PIPER_VOICES', '')
    model = os.path.join(voices_dir, f'{voice or DEFAULT_VOICE}.onnx')
    if not os.path.isfile(model):
        raise VoiceError(f'Piper voice not found: {model} (set $PIPER_VOICES / tts.voices_dir)')
    return model


def synthesize_batch(items, voice=None, binary=None, voices_dir=None):
    """Render [(text, out_wav)] in one Piper process (--json-input: the model loads once)."""
    if not items:
        return []
    argv = [find_piper(binary), '--model', voice_model(voice, voices_dir), '--json-input']
    for _, wav in items:
        os.makedirs(os.path.dirname(os.path.abspath(wav)), exist_ok=True)
    payload = '\n'.join(json.dumps({'text': t, 'output_file': os.path.abspath(w)}) for t, w in items)
    proc = subprocess.run(argv, input=payload, text=True, capture_output=True)
    if proc.returncode:
        raise VoiceError(f'piper failed: {(proc.stderr or "")[-300:]}')
    missing = [w for _, w in items if not os.path.isfile(w)]
    if missing:
        raise VoiceError(f'piper did not write {missing[0]}')
    return [os.path.abspath(w) for _, w in items]


# ----------------------------------------------------------------------------- VGP encoding

def _c16(x):
    return max(-32768, min(32767, int(round(x))))


def _decode_block_state(block, h1, h2, coef):
    """Advance the ADPCM history over one 16-byte block (state only)."""
    shift = block[0] & 0x0F
    c1, c2 = coef[min((block[0] >> 4) & 0x0F, len(coef) - 1)]
    for i in range(2, 16):
        b = block[i]
        for n in range(2):
            nib = (b & 0xF) if n == 0 else ((b >> 4) & 0xF)
            if nib >= 8:
                nib -= 16
            s = float(nib << (12 - shift)) if shift <= 12 else float(nib >> (shift - 12))
            s = s + h1 * c1 + h2 * c2
            h2, h1 = h1, s
    return h1, h2


def encode_vag_blocks(samples, coef):
    """VAG ADPCM encoder: closed-loop search over the 5 filters x 13 shifts, vectorised with numpy."""
    import numpy as np
    rem = len(samples) % SAMPLES_PER_BLOCK
    if rem:
        samples = list(samples) + [0] * (SAMPLES_PER_BLOCK - rem)
    src = np.asarray(samples, dtype=np.float64).reshape(-1, SAMPLES_PER_BLOCK)
    nf, shifts = len(coef), np.arange(13)
    ns = len(shifts)
    cc1 = np.repeat([c[0] for c in coef], ns)
    cc2 = np.repeat([c[1] for c in coef], ns)
    fidx = np.repeat(np.arange(nf), ns)
    sidx = np.tile(shifts, nf)
    scale = (1 << (12 - sidx)).astype(np.float64)
    out, h1s, h2s = [], 0.0, 0.0
    for blk in src:
        h1 = np.full(nf * ns, h1s)
        h2 = np.full(nf * ns, h2s)
        nibbles = np.zeros((nf * ns, SAMPLES_PER_BLOCK), dtype=np.int64)
        err = np.zeros(nf * ns)
        for i in range(SAMPLES_PER_BLOCK):
            pred = h1 * cc1 + h2 * cc2
            nib = np.clip(np.round((blk[i] - pred) / scale), -8, 7)
            nibbles[:, i] = nib.astype(np.int64)
            recon = nib * scale + pred
            err += (blk[i] - recon) ** 2
            h2, h1 = h1, recon
        best = int(np.argmin(err))
        block = bytearray(16)
        block[0] = (int(fidx[best]) << 4) | int(sidx[best])
        nb = nibbles[best]
        for j in range(14):
            block[2 + j] = ((int(nb[2 * j + 1]) & 0xF) << 4) | (int(nb[2 * j]) & 0xF)
        out.append(bytes(block))
        h1s, h2s = float(h1[best]), float(h2[best])
    return out


def pack_voice_vgp(blocks, real_samples, coef):
    """Pack mono VAG blocks into speech-PAK sectors with the per-sector state trailer."""
    out = bytearray()
    h1 = h2 = 0.0
    nsec = (len(blocks) + BLOCKS_PER_SECTOR - 1) // BLOCKS_PER_SECTOR
    for s in range(nsec):
        sec = blocks[s * BLOCKS_PER_SECTOR:(s + 1) * BLOCKS_PER_SECTOR]
        audio = b''.join(sec).ljust(AUDIO_PER_SECTOR, b'\0')
        trailer = bytearray(32)
        struct.pack_into('<hh', trailer, 0, _c16(h1), _c16(h2))
        if s == nsec - 1:
            valid = max(0, min(SECTOR_SAMPLES, real_samples - (nsec - 1) * SECTOR_SAMPLES))
            struct.pack_into('<H', trailer, 28, valid)
        trailer[30:32] = VOICE_MARKER
        out += audio + bytes(trailer)
        for b in sec:
            h1, h2 = _decode_block_state(b, h1, h2, coef)
    return bytes(out)


def _read_wav_22050_mono(path):
    try:
        with wave.open(path, 'rb') as w:
            if w.getnchannels() == 1 and w.getframerate() == 22050 and w.getsampwidth() == 2:
                import numpy as np
                return np.frombuffer(w.readframes(w.getnframes()), '<i2').tolist()
    except (wave.Error, OSError, EOFError):
        return None
    return None


def encode_voice_vgp(audio_path, duration=None):
    """Any audio file -> speech-PAK voice VGP bytes (Piper WAVs are read directly, others via ffmpeg)."""
    samples = None if duration else _read_wav_22050_mono(audio_path)
    if samples is None:
        samples = audio_to_vgp.extract_pcm(audio_path, duration=duration)
    coef = audio_to_vgp.VAG_COEF
    return pack_voice_vgp(encode_vag_blocks(samples, coef), len(samples), coef)


def main():
    ap = argparse.ArgumentParser(description='Text -> Buzz! question voice VGP (Piper)')
    ap.add_argument('text')
    ap.add_argument('out')
    ap.add_argument('--voice', default=DEFAULT_VOICE)
    a = ap.parse_args()
    wav = a.out + '.wav'
    synthesize_batch([(a.text, wav)], a.voice)
    open(a.out, 'wb').write(encode_voice_vgp(wav))
    os.remove(wav)
    print('wrote', a.out)


if __name__ == '__main__':
    main()
