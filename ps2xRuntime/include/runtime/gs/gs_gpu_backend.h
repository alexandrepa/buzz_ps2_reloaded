#pragma once

#include "runtime/gs/gs_backend.h"

#include <memory>

// buzz-native: OpenGL GS backend (gs_gpu_backend.cpp). Primitives are drawn on the GPU by a worker thread with its own
// OpenGL context, shared with the window's (PrepareContext, main thread). Transfers, CLUT loads and the display
// circuit keep running on a GSCpuBackend over the same VRAM: render targets live on the GPU and are written back to
// VRAM when the CPU side needs their pixels (presentation, readbacks, textures reinterpreting them).
// Used by the game runtime unless PS2X_GS_GPU=0.
class GSGpuBackend final : public GSRasterBackend
{
public:
    GSGpuBackend();
    ~GSGpuBackend() override;

    static bool Requested();
    // main thread, once the window (and its OpenGL context) exists
    static void PrepareContext();

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    // buzz-native: count / 3 triangles (count vertices) sharing one state, as one command
    void SubmitTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t count);
    // buzz-native: a RenderWare object carrier packet (gs_rw_object.h) drawn in state: from its persistent mesh by the
    // native vertex stage with PS2X_RWGPU=1 (rw/rw_render.cpp), else from its vertices computed on the worker
    void SubmitObject(const GSDrawState &state, const uint8_t *packet, uint32_t bytes);
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;
    // buzz-native: a texture upload marker (rw/rw_raster.h, PS2X_RWRASTER=1): record the coming IMAGE data, or replay
    // a record in place of them (VRAM pages restored, or the kept data uploaded again)
    void RasterMarker(uint64_t value);

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;
    void SaveState(std::vector<uint8_t> &out) const override;
    bool LoadState(const uint8_t *data, size_t size) override;

    // tools: wait for the queue, write every render target back to VRAM
    void WriteBackAll();

    struct Impl;

private:
    std::unique_ptr<Impl> m;
};
