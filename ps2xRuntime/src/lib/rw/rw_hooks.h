// buzz-native: native RenderWare meshes in game (chantier 1, voie V5).
#pragma once

#include <cstdint>

class PS2Runtime;

namespace buzz::rwhooks
{
    // PS2X_RWGPU=2: interpose the PS2All bridge callbacks (the mechanism of rw_trace.cpp: their slot in the
    // recompiled function table, chained with the trace's when both are on). At each mesh drawn, the instance data
    // of its resource entry is read once (rw_mesh.h) and its batches registered by their positions; rw_native then
    // sends a token (gs_rw_object.h, FMesh) for a batch it finds instead of the batch's vertices, and the GPU backend
    // draws it from its persistent mesh. Otherwise nothing is installed.
    void install(PS2Runtime &runtime);

    // PS2X_RWGPU=3: asked by the VIF1 DMA chain walker (ps2_memory.cpp, EE thread) at each CALL tag: true when the
    // call's target is the instance data of a mesh the bridges marked; out: the two VIF codes to send in place of the
    // tag's (gs_rw_object.h, kTokenMscal); keepCall: verify mode, the call goes on as well
    inline bool (*g_callMarker)(uint32_t target, const uint8_t *codes, uint32_t out[2], bool &keepCall) = nullptr;
}
