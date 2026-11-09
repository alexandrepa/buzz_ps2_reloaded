#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_texture_page_cache.h"

#include <array>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

class GSCpuBackend final : public GSRasterBackend
{
public:
    GSCpuBackend();
    ~GSCpuBackend() override;

    // buzz-native: run the rasterizer on its own thread. Draws, uploads, CLUT loads and texture flushes are
    // queued in order; every call that reads back GS state (VRAM reads, presentation, transfers) waits for the
    // queue to drain first.
    void EnableAsync();

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    // buzz-native: helpers for the GPU backend (gs_gpu_backend.cpp), synchronous mode only. DecodeTexture writes the
    // whole (1 << tw) x (1 << th) texture as RGBA8 (texel lookup, CLUT and TEXA as the rasterizer samples it);
    // ReadRect/WriteRect move raw pixels of a psm (block base, width in 64-pixel units).
    void DecodeTexture(const GSDrawState &state, uint32_t *out);
    void DecodeTextureGeneric(const GSDrawState &state, uint32_t *out);
    void ReadRect(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out);
    void WriteRect(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   const uint32_t *in);
    // buzz-native: VRAM written from outside (pages copied by the GPU backend): the texture read caches are stale
    void VramWritten();
    const uint16_t *ClutData() const { return m_clut.data(); }
    // buzz-native (PS2X_GPU_LEAN): a stamp of the content of VRAM pages [first, end) (0: unknown), given by the GPU
    // backend; CLUT loads from unchanged pages then reuse their entries
    using VramStampFunc = uint64_t (*)(void *, uint32_t, uint32_t);
    void SetVramStamp(VramStampFunc fn, void *ctx) { m_vramStamp = fn; m_vramStampCtx = ctx; }

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;
    void SaveState(std::vector<uint8_t> &out) const override;
    bool LoadState(const uint8_t *data, size_t size) override;

private:
    struct QueuedCommand
    {
        enum class Kind : uint8_t
        {
            Draw,
            LoadClut,
            BeginTransfer,
            Upload,
            TextureFlush
        } kind = Kind::Draw;
        GSPrimitiveBatch batch{};
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
        GSTransferCommand transfer{};
        std::vector<uint8_t> data;
        uint32_t csr = 0x1F80u; // producer's SSE control/status (rounding mode) when queued
    };
    void Enqueue(QueuedCommand &&command);
    void Drain() const;
    void WorkerLoop();
    void ProcessCommands(std::vector<QueuedCommand> &work);
    bool RecordSegmentBegin(const std::vector<QueuedCommand> &work);
    void RecordSegmentEnd();
    void SubmitNow(const GSPrimitiveBatch &batch);
    void LoadClutNow(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    void BeginTransferNow(const GSTransferCommand &command);
    void UploadImageNow(const uint8_t *data, uint32_t sizeBytes);
    void TextureFlushNow();

    bool m_async = false;
    std::thread m_worker;
    mutable std::mutex m_queueMutex;
    mutable std::condition_variable m_queueCv;
    mutable std::condition_variable m_idleCv;
    std::vector<QueuedCommand> m_queue;
    uint64_t m_submittedCommands = 0; // guarded by m_queueMutex
    uint64_t m_completedCommands = 0;
    bool m_workerBusy = false;
    bool m_stopWorker = false;

    void ResetUnlocked();
    void LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    uint32_t ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;
    uint32_t ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y);
    void WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

    void DrawPrimitive(const GSPrimitiveBatch &batch);
    void DrawSprite(const GSPrimitiveBatch &batch);
    void DrawTriangle(const GSPrimitiveBatch &batch);
    void DrawLine(const GSPrimitiveBatch &batch);
    void WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog);
    uint32_t SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v);
    uint32_t LookupCLUT(const GSDrawState &state, uint8_t index, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm);

    void PerformLocalToLocalTransfer();
    void PerformLocalToHostTransfer();
    PresentationFrame PresentFromLocalMemory(const GSPresentationRequest &request);
    bool CopyFrameToHostRgba(const GSFrameReg &frame,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t> &outPixels,
                             bool preserveAlpha,
                             bool useLocalMemoryLayout,
                             bool frameBaseIsPages,
                             uint32_t sourceOriginX,
                             uint32_t sourceOriginY) const;

    using WriteVramFunc = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using ReadVramFunc = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);

    static constexpr size_t kPsmHandlerCount = 1u << 6u;
    mutable std::mutex m_mutex;
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;
    std::array<ReadVramFunc, kPsmHandlerCount> m_readVramFuncs{};
    std::array<WriteVramFunc, kPsmHandlerCount> m_writeVramFuncs{};
    std::array<uint16_t, 512> m_clut{};
    std::array<uint32_t, 2> m_clutCbp{};
    VramStampFunc m_vramStamp = nullptr;
    void *m_vramStampCtx = nullptr;
    GSMem::TexturePageCache m_texturePageCache;

    GSTransferCommand m_transfer{};
    GSTransferSnapshot m_transferState{};
    // buzz-native: bytes of a 24-bit pixel split between two uploads of the same transfer
    uint8_t m_uploadCarry[3]{};
    uint32_t m_uploadCarryBytes = 0;
    std::vector<uint8_t> m_localToHostBuffer;
    size_t m_localToHostReadPos = 0;
};
