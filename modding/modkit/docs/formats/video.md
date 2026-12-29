# Video clips: `Videos/1xxxxxx.rsv`

Video questions (S0 type 2) play `VIDFRA.PAK/Videos/{1000000 + id2}.rsv` (`1%06d`, id2 = S0 +0x04). Same container as
the picture atlases ([images.md](images.md)) but every frame carries its own audio.
Tools: `tools/video_to_rsv.py` (encode any video), `tools/rsv_to_mp4.py` (decode with sound).

## Header audio fields

| Offset | Value in all 112 clips | Meaning |
|---|---|---|
| 0x14 | 24000 | audio sample rate (0 = no audio) |
| 0x18 | `0x000B` | audio flags (bit 3 = stereo) |
| 0x1A | `0x0010` | 16 bits / sample |
| 0x1C | 1 | flags (bit 0 read by the game) |

320×240, 25 fps, 15–20 s (376–507 frames) in the original clips.

## A frame

```
+0     u16      sample_count            960 = 24000 Hz / 25 fps
+2     s16[4]   ADPCM state             h1_L, h2_L, h1_R, h2_R before this frame (each frame decodes on its own)
+10    N x 32   SPU ADPCM blocks        N = ceil(count / 28), interleaved [L 16 bytes][R 16 bytes]
(16-aligned)
       u8       CTRL = 0x00             then the same IPU bitstream as a picture (see images.md)
       ...      00 00 01 B0             mandatory terminator, then zero padding to 16
```

Video offset: `(N*32 + 10 + 15) & ~15` (stereo), e.g. 1136 for 960 samples. Audio blocks are standard VAG/SPU ADPCM
(filters `(0,0) (60,0) (115,-52) (98,-55) (122,-60)`, see [audio.md](audio.md)).

The game finds the video offset itself (`FUN_002a60b0`: `ceil(count/28)` blocks). The player streams frames through a
512 KB buffer, in chunks of at most 0x7F000 bytes (`RSV_PlanChunk` / `RSV_ReadFrameChunk`); `num_frames * 4` must stay
under 0x7EFE1.

## Validated

`build_content.py` encodes `.mp4/.avi/.mkv/...` files of a CSV `media` column with `video_to_rsv.py`, cut to
`media_duration` seconds, into new ids from 1900000 (E10: test clips play on the studio screen, timer burnt in the clip
advancing 0:02 → 0:11).
