#!/usr/bin/env python3
"""
VGP to MP3 Converter for Buzz! Quiz TV (PS2)

Converts .vgp audio files (Sony VAG ADPCM in CD-ROM Mode 2 sectors) to MP3.

Usage:
    python3 vgp_to_mp3.py <input.vgp> [output.mp3]
    python3 vgp_to_mp3.py <directory>  # Convert all .vgp files in directory

Format details:
    - VGP files use 2336-byte sectors (CD-ROM Mode 2 format)
    - Only first 2304 bytes per sector contain audio data
    - Last 32 bytes per sector are EDC/checksum (must be skipped)
    - Audio is Sony VAG ADPCM, 22050 Hz, mono
"""

import os
import sys
import struct
import wave
import subprocess
import tempfile
from pathlib import Path

# Sony VAG ADPCM filter coefficients
VAG_COEF = [
    (0.0, 0.0),
    (60/64, 0.0),
    (115/64, -52/64),
    (98/64, -55/64),
    (122/64, -60/64),
]

SECTOR_SIZE = 2336
AUDIO_PER_SECTOR = 2304  # Skip last 32 bytes (EDC/checksum)
BLOCK_SIZE = 16
SAMPLE_RATE = 22050


def decode_vag_block(block: bytes, hist1: float, hist2: float) -> tuple[list[int], float, float]:
    """Decode a single 16-byte VAG ADPCM block to PCM samples."""
    shift = block[0] & 0x0F
    predict = min((block[0] >> 4) & 0x0F, 4)
    c1, c2 = VAG_COEF[predict]
    
    samples = []
    for i in range(2, 16):
        byte = block[i]
        for n in range(2):
            # Low nibble first, then high nibble
            nibble = (byte & 0xF) if n == 0 else ((byte >> 4) & 0xF)
            
            # Sign extend
            if nibble >= 8:
                nibble -= 16
            
            # Apply shift and prediction filter
            if shift <= 12:
                s = float(nibble << (12 - shift))
            else:
                s = float(nibble >> (shift - 12))
            
            s = s + hist1 * c1 + hist2 * c2
            hist2, hist1 = hist1, s
            
            # Clamp to 16-bit signed
            samples.append(max(-32768, min(32767, int(s))))
    
    return samples, hist1, hist2


def decode_vgp(vgp_data: bytes) -> list[int]:
    """Decode VGP file data to PCM samples."""
    all_samples = []
    hist1, hist2 = 0.0, 0.0
    
    for sector_start in range(0, len(vgp_data), SECTOR_SIZE):
        # Only decode the first 2304 bytes of each sector
        sector_audio = vgp_data[sector_start:sector_start + AUDIO_PER_SECTOR]
        
        for block_start in range(0, len(sector_audio), BLOCK_SIZE):
            block = sector_audio[block_start:block_start + BLOCK_SIZE]
            if len(block) < BLOCK_SIZE:
                break
            
            # Skip silent blocks
            if block == b'\x00' * BLOCK_SIZE:
                continue
            
            samples, hist1, hist2 = decode_vag_block(block, hist1, hist2)
            all_samples.extend(samples)
    
    return all_samples


def samples_to_wav(samples: list[int], wav_path: str) -> None:
    """Write PCM samples to a WAV file."""
    with wave.open(wav_path, 'wb') as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SAMPLE_RATE)
        w.writeframes(b''.join(struct.pack('<h', s) for s in samples))


def wav_to_mp3(wav_path: str, mp3_path: str, quality: int = 5) -> bool:
    """Convert WAV to MP3 using ffmpeg."""
    try:
        subprocess.run(
            ['ffmpeg', '-y', '-i', wav_path, '-q:a', str(quality), mp3_path],
            capture_output=True,
            check=True
        )
        return True
    except subprocess.CalledProcessError as e:
        print(f"Error converting to MP3: {e.stderr.decode()}", file=sys.stderr)
        return False
    except FileNotFoundError:
        print("Error: ffmpeg not found. Please install ffmpeg.", file=sys.stderr)
        return False


def convert_vgp_to_mp3(vgp_path: str, mp3_path: str = None, keep_wav: bool = False) -> bool:
    """Convert a VGP file to MP3."""
    vgp_path = Path(vgp_path)
    
    if not vgp_path.exists():
        print(f"Error: File not found: {vgp_path}", file=sys.stderr)
        return False
    
    if mp3_path is None:
        mp3_path = vgp_path.with_suffix('.mp3')
    else:
        mp3_path = Path(mp3_path)
    
    # Read and decode VGP
    with open(vgp_path, 'rb') as f:
        vgp_data = f.read()
    
    samples = decode_vgp(vgp_data)
    
    if not samples:
        print(f"Warning: No audio data in {vgp_path}", file=sys.stderr)
        return False
    
    duration = len(samples) / SAMPLE_RATE
    
    # Convert to MP3 via temporary WAV
    if keep_wav:
        wav_path = vgp_path.with_suffix('.wav')
        samples_to_wav(samples, str(wav_path))
        success = wav_to_mp3(str(wav_path), str(mp3_path))
    else:
        with tempfile.NamedTemporaryFile(suffix='.wav', delete=False) as tmp:
            tmp_wav = tmp.name
        try:
            samples_to_wav(samples, tmp_wav)
            success = wav_to_mp3(tmp_wav, str(mp3_path))
        finally:
            os.unlink(tmp_wav)
    
    if success:
        print(f"✓ {vgp_path.name} -> {mp3_path.name} ({duration:.2f}s)")
    
    return success


def convert_directory(dir_path: str, output_dir: str = None) -> tuple[int, int]:
    """Convert all VGP files in a directory."""
    dir_path = Path(dir_path)
    
    if output_dir:
        output_dir = Path(output_dir)
        output_dir.mkdir(parents=True, exist_ok=True)
    
    vgp_files = list(dir_path.glob('*.vgp')) + list(dir_path.glob('*.VGP'))
    
    if not vgp_files:
        print(f"No .vgp files found in {dir_path}")
        return 0, 0
    
    print(f"Converting {len(vgp_files)} VGP files...")
    
    success_count = 0
    fail_count = 0
    
    for vgp_file in sorted(vgp_files):
        if output_dir:
            mp3_path = output_dir / vgp_file.with_suffix('.mp3').name
        else:
            mp3_path = None
        
        if convert_vgp_to_mp3(str(vgp_file), str(mp3_path) if mp3_path else None):
            success_count += 1
        else:
            fail_count += 1
    
    return success_count, fail_count


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        print("Examples:")
        print("  python3 vgp_to_mp3.py audio.vgp")
        print("  python3 vgp_to_mp3.py audio.vgp output.mp3")
        print("  python3 vgp_to_mp3.py ./audio_folder/")
        print("  python3 vgp_to_mp3.py ./audio_folder/ ./output_folder/")
        sys.exit(1)
    
    input_path = Path(sys.argv[1])
    
    if input_path.is_dir():
        output_dir = sys.argv[2] if len(sys.argv) > 2 else None
        success, fail = convert_directory(str(input_path), output_dir)
        print(f"\nDone: {success} converted, {fail} failed")
    else:
        output_path = sys.argv[2] if len(sys.argv) > 2 else None
        success = convert_vgp_to_mp3(str(input_path), output_path)
        sys.exit(0 if success else 1)


if __name__ == '__main__':
    main()
