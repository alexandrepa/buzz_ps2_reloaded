# Pictures: `pics001.rsv`, `pics002.rsv`

Question pictures are not TIM2 textures: they are **frames of RSV "movies"** in `BOB/SK_FRA/VIDFRA.PAK`, decoded by the
PS2's IPU (MPEG-2 intra decoder). Tools: `tools/rsv_tool.py` (`RSVFile`, `encode_image_to_ipu`, `decode_frame_to_png`),
`tools/rsv_extract.py`.

| Atlas | Frames | Used by |
|---|---|---|
| `Videos/pics001.rsv` | 405 (1–399 used) | picture questions (S0 type 3, frame = S0 +0x0A) |
| `Videos/pics002.rsv` | 3676 | **pointstealer** answer pictures, in blocks of 5 |
| `Videos/pics003.rsv` | 6 | — |

## Container (shared with video clips)

```
0x00  "rsv1"
0x04  u32  data_size        bytes after the 32-byte header
0x08  u16  width (320)      0x0A u16 height (240)
0x0C  u32  num_frames       0x10 u32 fps
0x14  12 bytes              audio fields for clips (0 for atlases); 0x1C = flags, bit 0 read by the game, 1 in every file
0x20  u32[num_frames]       absolute frame offsets
```

**Alignment (the cause of the original freeze bug):** the game places the first frame at
`(num_frames*4 + 0x2F) & ~0xF` (`RSV_OnHeaderLoaded` 0x2A63A0) and the IPU DMA needs 16-byte aligned frames. With 405
frames, `0x20 + 405*4 = 1652` is not aligned: an older writer put the frames there, 12 bytes off, and **every picture
question froze** with the host in front of a black screen. `RSVFile.save` now pads the offset table to 16 bytes and
keeps the header bytes 0x14–0x1F; `tools/analysis/repair_rsv_iso.py` repairs an already built ISO.
The last frame ends at `data_size` (`RSV_FrameSize` 0x2A6178): zero padding after it is ignored.

## A frame

`CTRL` byte `0x00` (IDP = 0, linear quantiser, zig-zag scan), then an IPU intra bitstream: macroblocks in
**column-major** order with MBA codes, continuous DC prediction, terminated by the start code **`00 00 01 B0`** and zero
padding to 16 bytes. Without the terminator the hardware decoder stalls (software decoders do not care).

## Picture questions (validated E7/E8)

- S0 entry `[asset id, asset id - 1, 0, 0, frame, 3, 0x10, 0, 0]`, reached through S1 `resource_count` → S2 → S0.
- **Frames past 405 work**: new pictures are appended to `pics001.rsv` (`build_content.Pictures.add`, images
  letterboxed to 320×240); the studio screen shows them. Asset ids of new pictures are `20000 + frame`.
- Only rounds whose template already has picture questions show them (pointbuilder, fastestfinger, highstakes).

## Pointstealer answer pictures (validated E9)

The pointstealer round asks « LAQUELLE DE CES IMAGES … ? » and shows 4 pictures in turn. They do **not** come from the
S0 frame field but from `pics002.rsv` (`PointStealerRoundStart.clu`: `DoStandardMultiplayerRoundSetup('pics002')`):

- block number `N` = S1 u16 at offset **0x16** (614, 615… in the originals);
- `GetQuestionPicturesAsAnswerFrameNumber` (0x2017d8) = `(N-1) * (count+1) + 1`, `count` = number of answer pictures
  (`GetQuestionNumberOfAnswerPictures` 0x201770 counts S4/S0 answers whose id < 32000);
- block `N` = `[2x2 overview, picture 1, picture 2, picture 3, picture 4]` in S4 order; the S4 row of type **6** is the
  correct one (« LEQUEL DE CES ANIMAUX N'A PAS DE BEC ? » → the jellyfish).

`resize_pack.build_pointstealer_pack` + `build_content.Pictures.add_block` append new 5-frame blocks (N = 736…).
