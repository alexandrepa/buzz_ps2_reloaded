// buzz-native: native RenderWare meshes in game (chantier 1, voie V5).
#pragma once

class PS2Runtime;

namespace buzz::rwhooks
{
    // PS2X_RWGPU=2: interpose the PS2All bridge callbacks (the mechanism of rw_trace.cpp: their slot in the
    // recompiled function table, chained with the trace's when both are on). At each mesh drawn, the instance data
    // of its resource entry is read once (rw_mesh.h) and its batches registered by their positions; rw_native then
    // sends a token (gs_rw_object.h, FMesh) for a batch it finds instead of the batch's vertices, and the GPU backend
    // draws it from its persistent mesh. Otherwise nothing is installed.
    void install(PS2Runtime &runtime);
}
