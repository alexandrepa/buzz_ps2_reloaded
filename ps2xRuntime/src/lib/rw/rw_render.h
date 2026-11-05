// buzz-native: native RenderWare rendering, vertex stage of the B1 objects on the GPU (chantier 1, voie V4;
// tools/rwcap/README.md, rwrender).
#pragma once
#include "runtime/gs/gs_rw_object.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace buzz::rwrender
{
    // GLSL of the vertex stage, written once for GLSL 3.30 and GLSL ES 3.00 (prefix as gs_gpu_backend's
    // shaderSource): lights (ambient, directional, point), projection, fog, UV of an object (gs_rw_object.h). Its
    // outputs are those of gs_gpu_backend's vertex shader (vTex, vColor, vFog, vFlat, in GS units), so that it can
    // be linked with its fragment shader (V5). feedback adds vScreen (x, y in 1/16 snapped GS pixels, integer z),
    // captured with the other outputs by transform feedback.
    // clipDistance: gl_ClipDistance for the w planes of FNear objects (GLES: EXT_clip_cull_distance)
    std::string vertexShader(bool es, bool feedback, int clipDistance = 0);

    // object-space extent of a mesh and the range of its UVs (rows a draw can touch and sample, without its vertices)
    struct MeshBounds
    {
        float lo[3] = {3.4e38f, 3.4e38f, 3.4e38f}, hi[3] = {-3.4e38f, -3.4e38f, -3.4e38f};
        float uvLo[2] = {3.4e38f, 3.4e38f}, uvHi[2] = {-3.4e38f, -3.4e38f};
    };

    // Meshes (static per-vertex data: position, UV, base colour, normal) live in VBOs keyed by their source; per
    // draw, only uniforms: matrix, screen offset, colour scale, fog, lights. Needs a current OpenGL 3.3 or
    // OpenGL ES 3.0 context on the calling thread, from init() on.
    class ObjectRenderer
    {
    public:
        struct Stats
        {
            uint64_t draws = 0, vertices = 0, meshHits = 0, meshMisses = 0, uploadBytes = 0, meshes = 0, streamed = 0;
            uint64_t timedDraws = 0, gpuNs = 0; // GL_TIME_ELAPSED of each draw (none on GLES without the extension)
        };
        ObjectRenderer();
        ~ObjectRenderer();
        bool init(bool es);
        // the object's vertices computed on the GPU and read back (transform feedback, offline): what
        // rwobj::vertices gives on the CPU, to within float rounding. source identifies the mesh (0: hash of the
        // object's vertices).
        bool transform(const uint8_t *packet, const rwobj::RwObjectHeader &h, std::vector<GSVertex> &verts,
                       uint64_t source = 0);

        // Drawing (gs_gpu_backend's worker, V5): the vertex stage linked with fragment (the backend's fragment shader,
        // whole source); returns the program (0 on failure), whose fragment uniforms the backend sets itself
        uint32_t initDraw(bool es, const std::string &fragment);
        // the object's mesh, uploaded if new: its bounds (nullptr when it cannot be drawn), valid until bindDraw
        const MeshBounds *prepare(const uint8_t *packet, const rwobj::RwObjectHeader &h, uint64_t source = 0);
        // uses the draw program, sets the vertex stage's uniforms and binds the prepared mesh's vertex array; target:
        // GS primitive coordinates of the target's origin (x, y) and 2 / its size (z, w); zScale: 1 / zmax. Returns
        // the vertices to draw with the object's primitive (0: nothing prepared)
        uint32_t bindDraw(const uint8_t *packet, const rwobj::RwObjectHeader &h, const float target[4], float zScale);
        // after the draws of a bound object: the GL state bindDraw changed for it back (FNear's clip distances)
        void endDraw();
        // the extent prepare() gives for a skinned token (FSkin): its mesh's through the bones (nullptr if not one)
        const MeshBounds *skinnedBounds(const uint8_t *packet, const rwobj::RwObjectHeader &h);
        const Stats &stats() const;
        void resetStats();

        struct Impl;

    private:
        std::unique_ptr<Impl> m;
    };
}
