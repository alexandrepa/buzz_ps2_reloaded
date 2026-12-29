# Audio: `.vgp` (Sony VAG ADPCM)

VGP files are raw Sony VAG ADPCM, **22050 Hz mono**, packed in 2336-byte sectors (2304 bytes of audio = 144 blocks of
16 bytes = 4032 samples, then a 32-byte trailer). There is no file header.

| PAK | Name | Content |
|---|---|---|
| `FRA/FRASPEAK.PAK` | `Sound/6%09d.vgp` | question voice (id = QAK S3 `col0 | col1 << 16`) |
| `FRA/FRASPEAK.PAK` | `Sound/8xxxxxxxx.vgp` | host lines, used by scripts (`OpenFixedSpeechIntoSpecificSlot('Host', '802392900')`) |
| `FRA/FRASPEAK.PAK` | `Sound/7%09d.vgp` | segue voice — **none ships with the game**, missing files are tolerated |
| `SONGCLIP.PAK` | `Sound/1%06d.vgp` | sound-question clips (S0 type 1, id2 = S0 +0x04) |

## VAG block

```
byte 0     (filter << 4) | shift          filters: (0,0) (60,0) (115,-52) (98,-55) (122,-60)  (/64)
byte 1     flags
bytes 2-15 28 signed 4-bit samples, low nibble first
decode:    s = (nibble << 12) >> shift;  s += (h1*f0 + h2*f1) / 64;  h2, h1 = h1, clamp16(s)
```

Encoders try the 5 filters × 13 shifts per block and keep the smallest error (`tools/voice.py` vectorises it).

## Voice trailer (important)

FRASPEAK voices store the **decoder state** in each sector's trailer; the game re-seeds the ADPCM history from it per
sector. A zero trailer (fine for song clips) plays a voice as garbled, sped-up noise.

```
[2304:2306]  hist1 at the start of this sector (int16 LE)
[2306:2308]  hist2
[2308:2332]  zero
[2332:2334]  valid samples in the last sector (else 0)
[2334:2336]  16 01
```

`tools/voice.py` (`encode_voice_vgp`) writes this format; `tools/audio_to_vgp.py` writes song clips.

## Voice facts (from the ELF and the disc)

- `GetCurrentQuestionSpeechId` (0x200F10) → `sprintf("6%09d")`. Every standard-round question of the original disc has
  its file, including ids with `col1 = 1` or `2` (`6000065536 + n`…): `col1` is the high half of the id, not a
  "recorded" flag. If you change a question's text without giving it a new voice, the old recording still plays.
- **A missing voice file does not block the game** (validated: a whole theme with no voice files plays normally).
- New voices: Piper TTS → `tools/voice.py`, ids `6000300000 + theme * 2000 + n` in `build_content.py`.
