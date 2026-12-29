// A masked PATH3 DMA chain reuses palette memory between two VIF draw windows.
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include <cstdio>
#include <cstring>
#include <vector>

static void qword(std::vector<uint8_t> &out, uint64_t lo, uint64_t hi)
{
    const size_t n=out.size(); out.resize(n+16);
    std::memcpy(out.data()+n,&lo,8); std::memcpy(out.data()+n+8,&hi,8);
}
static void palette(std::vector<uint8_t> &out, uint32_t color)
{
    // Odd REGLIST count: the second 64-bit slot is alignment, not a GIFtag.
    qword(out,1ull | (1ull<<58) | (1ull<<60),0xf);
    qword(out,0,0);
    qword(out,4ull | (1ull<<60),0xe);
    qword(out,(8ull<<32)|(1ull<<48),GS_REG_BITBLTBUF);
    qword(out,0,GS_REG_TRXPOS);
    qword(out,1ull|(1ull<<32),GS_REG_TRXREG);
    qword(out,0,GS_REG_TRXDIR);
    qword(out,1ull | (2ull<<58),0);
    qword(out,color,0);
    qword(out,1ull | (1ull<<15) | (1ull<<60),0xe);
    qword(out,0,0x7f);
}
int main()
{
    PS2Memory memory;
    if (!memory.initialize()) return 1;
    GS gs;
    gs.init(memory.getGSVRAM(),4u<<20);
    auto backend=std::make_unique<GSCpuBackend>();
    auto *cpu=backend.get(); gs.setRasterBackend(std::move(backend));
    size_t emitted=0;
    memory.setGifPacketCallback([&](const uint8_t *p,uint32_t n){++emitted;gs.processGIFPacket(p,n);});
    auto mask=[&](bool on){const uint32_t command=0x06000000u|(on?0x8000u:0u);memory.processVIF1Data(reinterpret_cast<const uint8_t*>(&command),4);};
    // the unmask and the next mask of one VIF1 stream: a stream that ends unmasked lets everything through
    auto window=[&](){const uint32_t commands[2]={0x06000000u,0x06008000u};memory.processVIF1Data(reinterpret_cast<const uint8_t*>(commands),8);};
    GSDrawState state{};
    state.context.tex0={0,2,GS_PSM_T4,3,3,1,1,8,GS_PSM_CT32,0,0,1};
    state.textureWidth=state.textureHeight=8;
    auto color=[&](){cpu->LoadClut(state.context.tex0,state.texclut);std::vector<uint32_t> pixels(64);cpu->DecodeTexture(state,pixels.data());return pixels[0];};
    std::vector<uint8_t> chain; palette(chain,0x800000ff); palette(chain,0x80ff0000);
    mask(true); memory.submitGifPacket(GifPathId::Path3,chain.data(),chain.size());
    bool ok=emitted==0;
    window();
    const uint32_t first=color(); ok &= emitted==1 && first==0x800000ff;
    window();
    const uint32_t second=color(); ok &= emitted==2 && second==0x80ff0000;
    std::printf("PATH3 palette windows: %08x / %08x, emitted=%zu (expected red / blue, 2 packets)\n",first,second,emitted);
    // A later unmasked submission must keep the remainder ahead of new data.
    mask(false); memory.submitGifPacket(GifPathId::Path3,chain.data(),chain.size());
    ok &= color()==0x80ff0000;
    return ok?0:1;
}
