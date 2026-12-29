# Frame captures and offline replay (`tools/rwcap`)

Goal: iterate on rendering (draw batches, texture views, the RenderWare adapter) without restarting the game, whose
startup to a round takes about 3 minutes. A capture replays in a few milliseconds. Captures (`.h/caps/`) contain game
data and never go into Git.

## GS level

`PS2X_GS_CAPTURE=<VBlank>[,n]`, or the socket command `gscap PATH n`, records from the next GS call:

1. the full state: GS front-end registers, privileged registers, VRAM (GPU targets written back to memory), CLUT and
   the transfer in progress;
2. every front-end call for `n` VBlanks (GIF packets, native compact packets, image uploads, registers, clears, GS -> EE
   reads, presents), in the order the GsFeeder thread processes them;
3. the final state, used as the reference.

The state is a raw copy of the structures: a capture can only be replayed with the same runtime build.

`gsreplay` reloads the initial state, replays the events with the software rasterizer or the OpenGL backend (`--gpu`,
hidden window), then compares the displayed image (DISPFB circuit) with the game's: PSNR, percentage of differing
pixels, event count, time. `--repeat N` keeps the best time, `--out DIR` writes the images. With `--gpu`, an extra pass
measures the GPU time of the draws per VBlank (`GL_TIME_ELAPSED` queries around each batch, read when the queue is
empty; GL only, not GLES; uploads and copies excluded). The replay spreads the work over more than a second (VU1
replayed): the GPU runs slowly, so the value is only for comparing two settings (for example `PS2X_GPU_MERGE=1`).
`PS2X_GS_GPU_STATS=1` adds the batch breaks per frame at the end (`[gs-gpu] breaks`).

```bash
tools/h cap q1 --game        # starts the game up to the first question and captures 2 VBlanks
tools/h replay q1 --gpu --repeat 5
```

## VIF/VU1 level

The socket command `vucap PREFIX n` (used by `tools/h cap`) records, from a VuWorker job on, the VU1 state (code and
data memories, registers, pipelines, PATH1 in progress), the VIF1 registers, the masked PATH2/PATH3 state, then every
job (GIF and VIF1 transfers, bytes included) for `n` VBlanks into `PREFIX.vu`. A marker passed through the GsFeeder
queue starts and ends the GS capture `PREFIX.gs` at exactly the same point of the GIF stream; each GIF packet is marked
according to whether it came from the VuWorker.

`gsreplay PREFIX.gs --vu PREFIX.vu` first replays the jobs in a standalone runtime (VIF1, VU1, native RenderWare
pipelines), checks that the produced packets are identical to the game's, then renders the image from those packets.

Since version 2 of the `.vu` file, each transfer also carries its sources: (offset in the data, EE RAM or scratchpad
address with bit 31) of every chunk of a DMA chain, recorded only during a capture. This is the stable identity of
pre-instanced geometry.

## RenderWare level: `rwcap` trace and capture

`PS2X_RWTRACE=1` replaces, in the recompiled function table, the entry of the RenderWare points listed in
`ps2xRuntime/src/lib/rw/rw_trace_format.h` (addresses from `port/rw_symbols.csv`) with `rw_trace.cpp`, which records
the call and then runs the original function: behavior is unchanged. Only the entry address is hooked; resuming after a
scheduler checkpoint returns into the original function, so each call is seen once. Traced points: camera
(`RwCameraBeginUpdate`, `EndUpdate`, `ShowRaster`), `RxPipelineExecute`, `PS2AllNodeBody`, PS2All callbacks (object
setup, instancing, material bridge, including those of the PDS pipelines), `SkyIm2DRender*`, `_skyTexCacheUploadRaster`.
PS2AllMat callbacks without a name in `rw_symbols.csv` are found at run time: nodes of pipelines whose definition is
`nodePS2AllMatCSL` (`rxNodePS2AllMatPvtData`, callbacks at offsets 8 and 12), hooked the first time they are seen (name
`fn_ADDRESS`). Without the variable nothing is installed (zero cost).

A frame starts at the first `RwCameraBeginUpdate` after a `RwCameraShowRaster`. A summary goes to stderr every
`PS2X_RWTRACE_REPORT` frames (300): calls per kind and structure checks. `PS2X_RWTRACE=2` also writes the list of every
call to `PS2X_RWTRACE_FILE` (`rwtrace.txt`, at most `PS2X_RWTRACE_FRAMES` frames).

One line per call, read from guest memory with the offsets of `docs/RW_LAYOUT.md`:

| Kind | Content |
|---|---|
| `cam+`, `cam-`, `show` | camera; frame buffer (raster: address, size, depth, type, format) and Z |
| `pipe` | pipeline (nodes, `pluginId`/`pluginData`), object; for an atomic: its pipeline, geometry (flags, vertices, triangles, morph targets, meshes), frame and hash of its `ltm`, vertices and their hash |
| `ps2all` | node, `RxPipelineNodeParam` object, private data and its first word |
| `setup NAME` | `RxPS2AllPipeData`: object, id, morph targets, `transType`, `primType`; skin: `RpSkin`, bones, hash of the palette (`pMatrixArray` of the hierarchy) |
| `inst NAME`, `mesh NAME` | mesh (indices, material), texture (name, raster), color, id, `vu1CodeIndex`, `transType`, `primType` |
| `im2d.*` | primitive, vertices, indices, hash of the copied vertices (64 bytes each) |
| `upload` | uploaded raster |

Structure checks (`ok/total` counters): `node.obj` (`dataParam` = the pipeline's object), `setup.obj`, `setup.mesh`,
`setup.morph`, `bridge.obj`, `bridge.mesh` (the `RpMesh` is one of the header's), `bridge.mat` (texture, color and
`surfProps` = the material's), `resentry` (`*cacheEntryRef` is a `RwResEntry` followed by a `rwPS2AllResEntryHeader`
whose ids are those of `RxPS2AllPipeData`), `skin.bones` (first word of `RpSkin` = `numNodes` of the hierarchy),
`node.setupcb` (first word of the PS2All node's private data = a known setup callback).

**Capture.** With `PS2X_RWTRACE=1`, the socket command `rwcap PREFIX n` (or `tools/h cap NAME --game --rw`, `RWCAP_FRAMES`
frames, 2 by default: with a single frame, a game effect reads a target rendered in the previous frame and the GS
replay only reaches 25 dB) records from the next frame:

1. `PREFIX.rwt`: `RWT1` header, then per frame a frame record (number, VBlank), an RDRAM (32 MiB) and scratchpad
   snapshot taken just before the frame's first draw (after the camera synchronized the frames), and every call:
   address, registers `$a0`-`$a3`, `$t0`, short-lived bytes read by the call (`RxPS2AllPipeData` on the stack, Im2D
   vertices and indices) and the line the game printed;
2. `PREFIX.vu` and `PREFIX.gs` for the same interval: at the start the VuWorker is drained (everything the previous
   frame sent has reached the GS) and the VU capture starts at the next job; at the end, same drain and stop at the next
   job. `gsreplay` and `h check` replay them like other captures.

`rwtrace PREFIX.rwt [--list] [--game] [--diffs N]` rereads the capture and reprints every call by reading the structures
in the frame's snapshot, with the same code as the game, then compares line by line (exit code 0 if everything is equal)
and gives a hash of the listing (the same on every reread).

```bash
tools/h cap q2rw --game --rw
"$BUZZ_BUILD/rwtrace" .h/caps/q2rw.rwt
```

## Im2D and texture uploads

Im2D is negligible: in the menu and in rounds there are about 7 `SkyIm2DRenderPrimitive` calls per frame, all a 4-vertex
full-screen quad. Text and interface go through Im3D and atomics. Native `SkyIm2DRender*` are not written.

`PS2X_RWTEXSTAT=1` (`src/lib/rw/rw_textures.cpp`) hooks `_skyTexCacheUploadRaster` and `RwCameraShowRaster` (chained with
the trace and `rw_hooks`). At each upload the raster's pixels and palette are hashed and the upload is classified against
the previous upload of the same raster: identical, modified, new raster, content already seen under another raster. A
`[rwtex]` summary is printed every `PS2X_RWTEXSTAT_REPORT` frames (600): uploads and KiB per frame, distinct rasters,
classes, most often re-sent rasters. Hashing itself costs about 0.5 ms per frame on the GameThread, so do not use it for
absolute cost. `PS2X_RWTEXSTAT=2` is measurement only: identical uploads are skipped and the images are wrong.
In rounds about 98 % of uploads are identical to the previous upload of the same raster.

`PS2X_RWRASTER=1` (`src/lib/rw/rw_raster.cpp`, off by default) sends identical raster uploads as markers. In this game
sky2 has no cached upload packets: each upload is a REF on the GIF DMA chain to the raster's memory block at
`cpPixels - 0x50` (palette: `palette - 0x50`), which holds an A+D packet (TRXPOS, TRXREG, TRXDIR; BITBLTBUF comes
earlier from the cache), then the IMAGE packet, sometimes followed by the palette's. The DMA walk (`ps2_memory.cpp`)
hands these REFs to `rw_raster`. Key: (block, raster version); the version changes at `SkyRasterLock` / `Unlock`,
`...Palette`, `SkyRasterCreate` / `Destroy` and `_rwSkyRasterSetImage`. First upload of a key: a record marker (A+D write
to the nonexistent register `0x7E`) follows TRXDIR and precedes the data, which the GPU backend keeps. Later uploads: the
A+D are kept and a replay marker replaces each IMAGE packet. Palettes (up to 64 qwords) pass through unchanged because
the game animates one by writing it directly. In the backend, a texture that fills whole pages of its format writes
exactly the VRAM bytes `[dbp * 256, + pages * 8192)` whatever `dbp` is; those bytes, kept at record time, are copied to
the replay's `dbp` (no swizzle, page hashes reused at the same offset); other textures are re-sent from the kept data.
A GS capture keeps the chain's sources, not the chain: nothing is replayed during a capture.
`PS2X_RWRASTER_VERIFY=1` still sends the data and compares it with the recording, and the resulting VRAM with the image
the replay would have copied.

## Native object path

Each stage below is selected by environment variables and is checked offline with `rwrender` and `tools/h check`.

- **Object batches** (`PS2X_RWOBJ=1`, off by default). `GenericPER`, `UvaPER` and `SkinUvaPER` batches drawn without
  clipping are sent as objects (`gs_rw_object.h`): a valid GIF packet (PACKED tag whose only register is NOP, ignored by
  the GS) carrying the batch's tag, the matrix (vf28-vf31, vf2), color scale, fog, lights brought into object space and
  the vertices (position, UV, base color, normal). The arbiter, the GsFeeder queue and the captures carry it unchanged;
  the front-end recognizes it, computes lighting, projection and fog in ordinary floats and hands the triangle list to
  the backend. Threshold: 85 dB while the computation is on the CPU (`PS2X_RWOBJ=1 tools/h check 85`), 40 dB and under
  1 % of pixels for the GPU computation.
- **GPU vertex stage** (`src/lib/rw/rw_render.cpp`): the object vertex stage (CPU reference `rwobj::vertices` in
  `gs_rw_object.h`) in GLSL for GL 3.3 and GLES 3.0, with persistent meshes in VBOs identified by their source; only
  constants change per draw. `rwrender` replays `NAME.vu` with `PS2X_RWOBJ=1`, then `NAME.gs` on the GPU backend; the
  `rwobj::g_vertexStage` hook makes the shader compute the object vertices (transform feedback, read back) and the
  backend draws them into the replayed target. It compares the image (as `gsreplay --out`) and the vertices with the CPU
  stage and reports GPU time per object. `--only I,J` selects objects (the others stay on the CPU); `--list` prints one
  object per line (vertices, lights, PRIM, alpha and Z tests, mesh, occurrences); `--cpu` is the reference;
  `PS2X_GL_ES=1` uses GLES 3 contexts; `--draw` takes the in-game path.
  ```bash
  rwrender .h/caps/q2.gs --vu .h/caps/q2.vu --only 84 --out DIR
  ```
- **`PS2X_RWGPU=1`**: the GPU backend draws objects itself from persistent meshes (`GSGpuBackend::SubmitObject`), with no
  vertex computation or readback.
- **Guest meshes and tokens** (`PS2X_RWGPU=2`, `=3`). The game's geometries are native: no CPU-side vertices, only the
  DMA chain of the PS2All instance data (`rwPS2AllResEntryHeader::data`, empty `clquickinfo` fields). `src/lib/rw/rw_mesh.h`
  rereads it: per batch STCYCL (CL 4 or 5, WL 1), UNPACK at fixed offsets of the input buffer, ITOP, MSCALF. Layouts:
  Generic (GenericPER, Matfx, Uva) xyz V3-32, uv V2-32, rgba V4-8 unsigned, normal V3-8 signed; Skin, the same plus a
  V4-32 at 4; Gem: another layout, not read. `rwrender --rw NAME.rwt` decodes each frame's meshes (bridge callbacks:
  `cacheEntryRef`) and draws each object from its batch. In game, `rw_hooks.cpp` hooks the PS2All bridge callbacks
  (same mechanism as the trace, chained), decodes each mesh once and records it by the hash of its batches' positions;
  for a batch found, `rw_native` sends a vertex-less token (`FMesh`, `source`) that the backend draws from its
  persistent mesh. With `PS2X_RWGPU=3` the token is sent at the bridge (the DMA CALL of the instance data is replaced by
  a marker, constants read from VU memory). A capture made with `PS2X_RWGPU=3` replays **without `--vu`**
  (`gsreplay NAME.gs --gpu`): the VU stream holds the markers, which the replay cannot run without the guest meshes; the
  GS stream has the tokens expanded. `RWRENDER_DIFFS=1` details differences and objects not found.
- **Skinned tokens** (`PS2X_RWSKIN=1`): a `G3_SkinUvaPER` batch whose guest mesh is known (pre-skinning positions, UV,
  colors, normals and weights identical) is sent as an `FSkin` token with the bone palette; the `rw_render.cpp` shader
  skins. `rwrender NAME.gs --vu NAME.vu --rw NAME.rwt --skin` replays skinned batches this way; without `--draw` each
  token goes through transform feedback and is compared with the CPU stage, with a bounds check. `PS2X_RWSKIN_VERIFY=1`
  compares each skinned token with the object of the same batch. `PS2X_RWSKIN=2`: skinned batches judged on their
  bounds (mesh box through each bone of non-zero weight) without `skinGeneric`. A weight's bone index is 10 bits
  (`& 0x3FF`, folded VU address).
- **Clipped batches** (`PS2X_RWCLIP=1`): a batch straddling only the x / y planes of the clipping volume (all vertices
  between the w planes, hence in front of the eye) is sent as an `FClip` token: screen positions not folded to 16 bits,
  clipping by the GPU (on the CPU, `rwobj::triangles` in 2D over 0-4096); a batch crossing the near plane still runs on
  the VU1. `rwrender` prints `N px > 8`; `h check` replays q2rw and q4rw with `PS2X_RWCLIP=1 PS2X_RWSKIN=2` (at most
  `RWCLIP_PX`, 4, pixels over 8: the VU1 clipper rounds its new vertices, so a few silhouette pixels move).
- **Remaining batches**, three optional blocks of the packet (`gs_rw_object.h`, after the lights and the palette):
  - `PS2X_RWGEM=1`: a lit `G3_GemGenericPER` batch is sent as two objects, the base pass (`GenericPER`'s) and the
    environment pass (`FEnv`, rows q963-q966: `st = ((q963*n.x + q964*n.y) + q965*n.z - q966).xy * -q966.zw * q`, color
    `min(lit color * q965.w, 255)`, alpha kept; GIF tag from q962), preceded by the fixed packets 959 and 956 like the
    VU1's XGKICKs; the two parts of variant 646 form a single strip.
  - `PS2X_RWNEAR=1` (with `PS2X_RWCLIP=1`): a batch crossing a w plane is sent as an `FClip | FNear` token with the VU1
    test `|q3fe.z * w + q3fd.z| <= w` (`RwObjectPlanes`). On GL: homogeneous positions and `gl_ClipDistance`; on GLES
    (no `noperspective`), w stays 1 and the test divided by w is only valid if all w >= 1, otherwise the batch runs
    (`EXT_clip_cull_distance` required, otherwise always run; level in `rwobj::g_gpuNear`). On the CPU,
    `rwobj::triangles(..., packet)` clips in w before the 2D clipping. `ObjectRenderer::endDraw()` closes
    `GL_CLIP_DISTANCE0/1` after each object.
  - `PS2X_RWUVA=1`: a `G3_UvaPER` batch of a known mesh is sent as an `FUva` token (rows q956-q958 applied to the mesh
    UVs in the shader); at the bridge, `rw_hooks` also marks the Uva bridge's instance data. In game these are shared
    with another bridge (Matfx) whose pass reads the animated UVs from VU memory: at the marker, `rw_native` keeps the
    matrix of each mesh's last Uva pass and applies it to the following passes of the other programs.

  `rwrender ... --draw --rw NAME.rwt --skin` replays them with these variables; `h check` adds the `v13=` (GL) and
  `v13es=` (GLES) lines.
