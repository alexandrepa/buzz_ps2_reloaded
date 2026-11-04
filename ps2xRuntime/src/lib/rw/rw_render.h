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
    std::string vertexShader(bool es, bool feedback);

    // Meshes (static per-vertex data: position, UV, base colour, normal) live in VBOs keyed by their source; per
    // draw, only uniforms: matrix, screen offset, colour scale, fog, lights. Needs a current OpenGL 3.3 or
    // OpenGL ES 3.0 context on the calling thread, from init() on.
    class ObjectRenderer
    {
    public:
        struct Stats
        {
            uint64_t draws = 0, vertices = 0, meshHits = 0, meshMisses = 0, uploadBytes = 0, meshes = 0;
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
        const Stats &stats() const;
        void resetStats();

        struct Impl;

    private:
        std::unique_ptr<Impl> m;
    };
}
