// Decode uploaded texture memory captured by the runner's "gsdump PATH" command.
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <tuple>
#include <vector>

int main(int argc, char **argv)
{
    const bool pcsx2 = argc == 4 && std::string(argv[1]) == "--pcsx2";
    const bool capture = argc == 4 && std::string(argv[1]) == "--capture";
    if (argc != 3 && !pcsx2 && !capture)
    {
        std::fprintf(stderr, "usage: gsinspect [--pcsx2|--capture] capture-or-prefix outdir\n");
        return 1;
    }
    std::ifstream in(capture ? std::string(argv[2])+".state" : argv[pcsx2 ? 2 : 1], std::ios::binary);
    GSDebugSnapshot gs{};
    std::vector<GSDebugHistoryEntry> history;
    std::vector<uint8_t> vram;
    std::array<uint16_t,512> capturedClut{};
    if (capture)
    {
        GSDrawState state{};
        in.read(reinterpret_cast<char *>(&state),sizeof(state));
        in.read(reinterpret_cast<char *>(capturedClut.data()),sizeof(capturedClut));
        std::ifstream raw(std::string(argv[2])+".vram",std::ios::binary);
        uint32_t range[2]{};
        raw.read(reinterpret_cast<char *>(range),sizeof(range));
        if (!in || !raw || range[0] > (4u<<20) || range[1] > (4u<<20)-range[0]) return 1;
        vram.resize(4u<<20);
        raw.read(reinterpret_cast<char *>(vram.data()+range[0]),range[1]);
        if (!raw) return 1;
        gs.ctx[0]=gs.ctx[1]=state.context;
        gs.texa=state.texa;
        gs.texclut=state.texclut;
    }
    else if (pcsx2)
    {
        // PCSX2 GSState::Freeze v9: serialized registers/transfer state (425
        // bytes), 4 MiB local memory, four 20-byte GIF paths, float Q.
        // https://github.com/PCSX2/pcsx2/blob/master/pcsx2/GS/GSState.cpp
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), {});
        uint32_t version = 0;
        if (bytes.size() >= 4) std::memcpy(&version, bytes.data(), 4);
        if (version != 9 || bytes.size() != 425u + (4u << 20) + 84u)
        {
            std::fprintf(stderr, "unsupported PCSX2 GS freeze layout\n");
            return 1;
        }
        auto u64 = [&](size_t offset) { uint64_t v; std::memcpy(&v, bytes.data()+offset, 8); return v; };
        for (int i = 0; i < 2; ++i)
        {
            const uint64_t v = u64(132 + i*96);
            auto &t = gs.ctx[i].tex0;
            t.tbp0=v&0x3fff; t.tbw=(v>>14)&63; t.psm=(v>>20)&63;
            t.tw=(v>>26)&15; t.th=(v>>30)&15; t.tcc=(v>>34)&1; t.tfx=(v>>35)&3;
            t.cbp=(v>>37)&0x3fff; t.cpsm=(v>>51)&15; t.csm=(v>>55)&1;
            t.csa=(v>>56)&31; t.cld=(v>>61)&7;
        }
        const uint64_t a=u64(36), c=u64(20);
        gs.texa={uint8_t(a),bool((a>>15)&1),uint8_t(a>>32)};
        gs.texclut={uint8_t(c&63),uint8_t((c>>6)&63),uint16_t((c>>12)&1023)};
        vram.assign(bytes.begin()+425, bytes.begin()+425+(4u<<20));
    }
    else
    {
    uint32_t header[6]{};
    in.read(reinterpret_cast<char *>(header), sizeof(header));
    if (!in || header[0] != 0x31444742 || header[1] != sizeof(GSDebugSnapshot) ||
        header[2] != sizeof(GSDebugHistoryEntry) || header[3] > 100000 || header[4] != (4u << 20))
    {
        std::fprintf(stderr, "unsupported dump or structures from another build\n");
        return 1;
    }
    history.resize(header[3]);
    vram.resize(header[4]);
    in.read(reinterpret_cast<char *>(&gs), sizeof(gs));
    in.read(reinterpret_cast<char *>(history.data()), history.size() * sizeof(history[0]));
    in.read(reinterpret_cast<char *>(vram.data()), vram.size());
    if (!in)
        return 1;
    }
    const std::filesystem::path outdir(argv[(pcsx2 || capture) ? 3 : 2]);
    std::filesystem::create_directories(outdir);
    std::ofstream raw(outdir / "vram.bin", std::ios::binary);
    raw.write(reinterpret_cast<char *>(vram.data()), vram.size());
    GSCpuBackend cpu;
    if (const char *overrideVram = std::getenv("GSINSPECT_VRAM"))
    {
        std::ifstream replacement(overrideVram, std::ios::binary);
        replacement.read(reinterpret_cast<char *>(vram.data()), vram.size());
        if (!replacement) return 1;
    }
    cpu.Initialize(vram.data(), vram.size());
    using Key = std::tuple<unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,unsigned>;
    std::map<Key, GSTex0Reg> textures;
    auto add = [&](const GSTex0Reg &t)
    {
        if (t.tbw && t.tw <= 10 && t.th <= 10)
            textures[{t.tbp0,t.tbw,t.psm,t.tw,t.th,t.cbp,t.cpsm,t.csm,t.csa}] = t;
    };
    for (const auto &ctx : gs.ctx) add(ctx.tex0);
    for (const auto &e : history) if (e.kind == GSDebugEventKind::Draw) add(e.tex0);
    std::ofstream meta(outdir / "textures.tsv");
    meta << "base\twidth_units\tpsm\twidth\theight\tclut_base\tclut_psm\tcsm\tcsa\tfile\n";
    for (const auto &[key, texture] : textures)
    {
        GSDrawState state{};
        state.context.tex0 = texture;
        state.context.tex0.cld = 1;
        state.texa = gs.texa;
        state.texclut = gs.texclut;
        const unsigned w = 1u << texture.tw, h = 1u << texture.th;
        state.textureWidth = w;
        state.textureHeight = h;
        if (capture && !std::getenv("GSINSPECT_RELOAD_CLUT"))
            std::memcpy(const_cast<uint16_t *>(cpu.ClutData()),capturedClut.data(),sizeof(capturedClut));
        else
            cpu.LoadClut(state.context.tex0, state.texclut);
        std::vector<uint32_t> pixels(w * h);
        cpu.DecodeTexture(state, pixels.data());
        char name[160];
        std::snprintf(name, sizeof(name), "tex_%u_bw%u_psm%u_%ux%u_cb%u_csa%u.ppm",
                      texture.tbp0,texture.tbw,texture.psm,w,h,texture.cbp,texture.csa);
        meta << texture.tbp0 << '\t' << unsigned(texture.tbw) << '\t' << unsigned(texture.psm) << '\t'
             << w << '\t' << h << '\t' << texture.cbp << '\t' << unsigned(texture.cpsm) << '\t'
             << unsigned(texture.csm) << '\t' << unsigned(texture.csa) << '\t' << name << '\n';
        std::ofstream out(outdir / name, std::ios::binary);
        out << "P6\n" << w*2 << " " << h << "\n255\n";
        for (unsigned y = 0; y < h; ++y)
        {
            for (unsigned x = 0; x < w; ++x)
            {
                const uint32_t p = pixels[y*w+x];
                const char rgb[] = {char(p), char(p>>8), char(p>>16)};
                out.write(rgb, 3);
            }
            for (unsigned x = 0; x < w; ++x)
            {
                const char a = char(std::min(255u, (pixels[y*w+x]>>24)*2u));
                const char rgb[] = {a,a,a};
                out.write(rgb, 3);
            }
        }
    }
    std::printf("%zu textures, %zu events, uploaded VRAM only (render/depth caches not flushed)\n",
                textures.size(), history.size());
}
