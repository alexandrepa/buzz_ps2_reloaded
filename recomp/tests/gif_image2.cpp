// GIF FLG=3 (IMAGE2) carries image qwords, including through a wrapped XGKICK.
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include <cstdio>
#include <cstring>
#include <vector>

int main()
{
    PS2Memory memory; if (!memory.initialize()) return 1;
    GS gs; gs.init(memory.getGSVRAM(), PS2_GS_VRAM_SIZE);
    auto backend = std::make_unique<GSCpuBackend>(); auto *cpu = backend.get();
    gs.setRasterBackend(std::move(backend));
    size_t packets = 0;
    std::vector<uint8_t> lastPacket;
    memory.setGifPacketCallback([&](const uint8_t *p, uint32_t n) {
        ++packets; lastPacket.assign(p,p+n); gs.processGIFPacket(p,n);
    });
    auto *code = memory.getVU1Code(); auto *data = memory.getVU1Data();
    const uint32_t program[] = {0x80000efc, 0x000002ff}; // XGKICK vi1 | NOP
    std::memcpy(code, program, sizeof(program));
    bool valid = true;
    for (unsigned format : {2u, 3u}) {
        gs.writeRegister(GS_REG_BITBLTBUF, 1ull<<48);
        gs.writeRegister(GS_REG_TRXPOS, 0);
        gs.writeRegister(GS_REG_TRXREG, 4ull | (1ull<<32));
        gs.writeRegister(GS_REG_TRXDIR, 0);
        gs.writeRegister(GS_REG_PRIM, 0);
        // PRE/PRIM are ignored outside a nonempty PACKED tag.
        const uint64_t tag = 1ull | (1ull<<15) | (1ull<<46) | (6ull<<47) | (uint64_t(format)<<58);
        std::memset(data, 0, PS2_VU1_DATA_SIZE);
        std::memcpy(data+PS2_VU1_DATA_SIZE-16, &tag, 8);
        const uint32_t colors[] = {0x80332211u+format,0x80443322u,0x80554433u,0x80665544u};
        std::memcpy(data, colors, sizeof(colors));
        VU1Interpreter vu;
        vu.state().vi[1] = PS2_VU1_DATA_SIZE/16-1;
        const size_t before = packets;
        vu.execute(code,PS2_VU1_CODE_SIZE,data,PS2_VU1_DATA_SIZE,gs,&memory,0,0,0,3);
        bool ok = packets == before+1;
        for (unsigned x=0;x<4;++x) ok &= cpu->ReadVram(GS_PSM_CT32,0,1,x,0)==colors[x];
        ok &= gs.getDebugSnapshot().prim.type == GS_PRIM_POINT;
        std::printf("GIF format %u: packets=%zu wrapped image pixels: %s\n",format,packets-before,ok?"ok":"FAILED");
        valid &= ok;
    }
    const uint64_t emptyPacked[] = {(1ull<<46)|(6ull<<47),0};
    gs.writeRegister(GS_REG_PRIM,0);
    gs.processGIFPacket(reinterpret_cast<const uint8_t *>(emptyPacked),sizeof(emptyPacked));
    const bool emptyOk = gs.getDebugSnapshot().prim.type==GS_PRIM_POINT;
    const uint64_t reglist[] = {1ull|(1ull<<46)|(6ull<<47)|(1ull<<58)|(1ull<<60),0xf,0,0};
    gs.processGIFPacket(reinterpret_cast<const uint8_t *>(reglist),sizeof(reglist));
    const bool reglistOk = gs.getDebugSnapshot().prim.type==GS_PRIM_POINT;
    std::printf("PRE ignored for empty PACKED / REGLIST: %s / %s\n",emptyOk?"ok":"FAILED",reglistOk?"ok":"FAILED");
    valid &= emptyOk && reglistOk;
    // Captured from Buzz at PATH1 src=0xc00, offset=0x140: zero loops,
    // EOP set, upper tag bits left over from a float. No image payload follows.
    std::memset(data,0,PS2_VU1_DATA_SIZE);
    const uint64_t head = 1ull|(1ull<<60), regs = 0xe;
    std::memcpy(data+PS2_VU1_DATA_SIZE-16,&head,8);
    std::memcpy(data+PS2_VU1_DATA_SIZE-8,&regs,8);
    const uint64_t nop = 0x7f;
    std::memcpy(data+8,&nop,8);
    const uint64_t terminator = 0x3fcff47400008000ull;
    std::memcpy(data+16,&terminator,8);
    VU1Interpreter vu;
    vu.state().vi[1] = PS2_VU1_DATA_SIZE/16-1;
    const size_t before = packets;
    vu.execute(code,PS2_VU1_CODE_SIZE,data,PS2_VU1_DATA_SIZE,gs,&memory,0,0,0,5);
    bool terminatorOk = packets==before+1 && lastPacket.size()==48;
    if (terminatorOk) {
        uint64_t observed = 0; std::memcpy(&observed,lastPacket.data()+32,8);
        terminatorOk = observed==terminator;
    }
    std::printf("Buzz empty IMAGE2 terminator preserves preceding packet: %s\n",terminatorOk?"ok":"FAILED");
    valid &= terminatorOk;
    return valid?0:1;
}
