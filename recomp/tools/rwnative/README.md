# Native RenderWare rendering: study tools

Goal: replace the RenderWare (PDS sky2) VU1 microprograms with native GPU rendering. No RenderWare SDK
file is part of the repository, and none is needed to build or play.

| File | Role |
|---|---|
| `rwsnap.py` | Reads a VU1 snapshot (`vu1_snap_*.bin`) of a RenderWare batch: inputs (xyz, uv, rgba, normal at TOP), constants (q3c3-q3ff), GIF packet written as output |
| `generic_ref.py` | Reference model of `G3_GenericPER` (projection, ST/Q, point lighting), checked on unclipped batches |
| `vu1kick.cpp`, `build.sh` | Replays a snapshot and records the packets sent by XGKICK (`PS2X_RWNATIVE=1`: those of the native pipeline, clipped batches included) |
| `rwverify.cpp` | Replays snapshots with `PS2X_RWNATIVE=2` (native and VU1 compared batch by batch) |
| `rwclipcmp.py` | Compares the VU1 and native packets as images (common rasterizer: coverage, colors, Q, fog) to validate native clipping |
| `rwident.py` | Names the PDS pipeline whose microcode a VU1 code dump holds |

To identify the microprograms in use: `PS2X_VU1_PROG_STATS=1` (VU1 pairs per microcode image; each image is written as
`vu1prog_<hash>.bin` in the runner's folder, i.e. `disc/`).

VU1 memory layout (SDK `rwcore.h`, `vuSD*`): q3f0-q3f3 object-to-screen matrix, q3f7 (width, height, z scale), q3f8.z z
offset, q3f9 screen offset (2048, 2048), q3fa GIF tag, q3fb color scale (128/255), q3fc surface properties, q3ff
dispatch; lights from q3d0 (matrix to object space, then 2 qwords per light); batches of 4 qwords per vertex, double
buffered at 0 and 0x114, outputs at 0x228 and 0x2fc.

Snapshots: `PS2X_VU1_SNAP=M` (after M million VU1 pairs) records 64 programs into `disc/vu1_snap_NNN.bin`, resumed
`MSCNT` calls included (bit 31 of the start address). `PS2X_VU1_SNAP_ENTRY=hex` keeps a single entry point (for example
`2aa8` for `GenericPER`, `1658` for `A4DSkinGemPER`, `1310` for `A4DSkinGenericPER`). Reference snapshot sets are kept in
`disc/rwsnaps/<name>/` (not in the repository).

Pipelines identified in rounds (vote on 16-byte fragments against the `*_dt.obj` files of `librppds.a`):

| Resume entry | Pipeline | Native handling |
|---|---|---|
| 0x2aa8 | `G3_GenericPER` | complete (exact, approximate clipping) |
| 0x1658 | `G3xd_A4DSkinGemPER` | complete without fog (variants 0 and culling); otherwise skinning only |
| 0x1310 | `G3xd_A4DSkinGenericPER` | complete without fog or culling (skinning, A4D lighting, projection); otherwise skinning only |
| 0x2d78 | `G3_SkinUvaPER` (or `SkinGenericPER`) | complete: skinning pass (5-qword vertices packed into 4, palette 696-699) in place of `GenericPER`'s conversion pass, then the common computation; buffers 430/565, variants +90; morphing left to the VU1 |
| 0x28a8 | `G3_GemGenericPER` | variants 444 and 646 without clipping (`GenericPER` computation + environment map pass, 3 buffers) |
| 0x2b50 | `G3_UvaPER` | complete (`GenericPER` + UV pass at 0xd20: uv = q958 + q956*u + q957*v; buffers 544/750, variants +21) |
| 0x2b08 | `G3_SkinGemGenericPER` | none |
