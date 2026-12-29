// A CLD=1 palette reload must observe new palette memory, even on the same cached page.
#include "runtime/gs/gs_cpu_backend.h"
#include <cstdio>
#include <vector>

int main()
{
    std::vector<uint8_t> vram(4u << 20);
    GSCpuBackend cpu;
    cpu.Initialize(vram.data(), vram.size());
    GSDrawState state{};
    state.context.tex0 = {0,2,GS_PSM_T4,3,3,1,1,8,GS_PSM_CT32,0,0,1};
    state.textureWidth = state.textureHeight = 8;
    auto uploadPalette = [&](uint32_t color, uint32_t alternate = 0) {
        GSTransferCommand t{};
        t.direction = 0;
        t.bitbltbuf.dbp = 8;
        t.bitbltbuf.dbw = 1;
        t.bitbltbuf.dpsm = GS_PSM_CT32;
        t.trxreg = {16,2};
        std::vector<uint32_t> colors(32,color);
        if (alternate) colors[1] = alternate;
        cpu.BeginTransfer(t);
        cpu.UploadImage(reinterpret_cast<uint8_t *>(colors.data()),colors.size()*4);
    };
    std::vector<uint32_t> pixels(64);
    uploadPalette(0x800000ff);
    cpu.LoadClut(state.context.tex0,state.texclut);
    cpu.DecodeTexture(state,pixels.data());
    const uint32_t first = pixels[0];
    uploadPalette(0x80ff0000);
    cpu.LoadClut(state.context.tex0,state.texclut);
    cpu.DecodeTexture(state,pixels.data());
    const uint32_t second = pixels[0];
    std::printf("palette reload: first=%08x second=%08x expected=800000ff/80ff0000\n",first,second);
    bool ok = first == 0x800000ff && second == 0x80ff0000;
    uploadPalette(0x80ff0000,0x8000ff00);
    cpu.LoadClut(state.context.tex0,state.texclut);
    cpu.DecodeTexture(state,pixels.data());
    GSTransferCommand indices{};
    indices.direction=0;
    indices.bitbltbuf={0,0,0,0,2,GS_PSM_T4};
    indices.trxreg={8,8};
    std::vector<uint8_t> newIndices(32,0x11);
    cpu.BeginTransfer(indices);
    cpu.UploadImage(newIndices.data(),newIndices.size());
    cpu.DecodeTexture(state,pixels.data());
    std::printf("texture upload: pixel=%08x expected=8000ff00\n",pixels[0]);
    ok &= pixels[0] == 0x8000ff00;
    GSDrawState direct{};
    direct.context.tex0={16,1,GS_PSM_CT32,3,3,1,1,0,0,0,0,0};
    std::vector<uint32_t> rectangle(64,0x800000ff);
    cpu.WriteRect(GS_PSM_CT32,16,1,0,0,8,8,rectangle.data());
    cpu.DecodeTexture(direct,pixels.data());
    std::fill(rectangle.begin(),rectangle.end(),0x80ff0000);
    cpu.WriteRect(GS_PSM_CT32,16,1,0,0,8,8,rectangle.data());
    cpu.DecodeTexture(direct,pixels.data());
    std::printf("texture rectangle write: pixel=%08x expected=80ff0000\n",pixels[0]);
    ok &= pixels[0] == 0x80ff0000;
    return ok ? 0 : 1;
}
