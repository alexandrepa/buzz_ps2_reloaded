// GPU/software comparisons: VRAM aliases, feedback, alpha masks and packed targets.
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "raylib.h"
#include <cstdio>
#include <limits>
#include <vector>

static GSPrimitiveBatch rect(unsigned page, unsigned y, unsigned height, unsigned color)
{
    GSPrimitiveBatch b{};
    b.vertexCount = 2;
    b.state.prim.type = GS_PRIM_SPRITE;
    b.state.colclamp = 1;
    b.state.context.frame = {page, 1, GS_PSM_CT32, 0};
    b.state.context.zbuf = {400, GS_PSM_Z32, true};
    b.state.context.scissor = {0, 63, 0, 1023};
    b.state.context.test = (1ull << 16) | (1ull << 17); // ZTE, ALWAYS
    for (auto &v : b.vertices) { v.r=color; v.g=color>>8; v.b=color>>16; v.a=128; }
    b.vertices[0].x = 0; b.vertices[0].y = float(y);
    b.vertices[1].x = 64; b.vertices[1].y = float(y + height);
    return b;
}
int main()
{
    SetConfigFlags(FLAG_WINDOW_HIDDEN); SetTraceLogLevel(LOG_WARNING);
    InitWindow(64,64,"GPU alias regression"); GSGpuBackend::PrepareContext();
    int failures = 0;
    {
        std::vector<uint8_t> gv(4u<<20), cv(4u<<20);
        GSGpuBackend gpu; GSCpuBackend cpu;
        gpu.Initialize(gv.data(),gv.size()); cpu.Initialize(cv.data(),cv.size());
        auto draw = [&](const GSPrimitiveBatch &b) { gpu.Submit(b); cpu.Submit(b); };
        auto check = [&](const char *name, unsigned page = 0, unsigned psm=GS_PSM_CT32, unsigned mask=0xffffffu) {
            gpu.WriteBackAll(); cpu.Sync(GSSyncReason::Presentation);
            unsigned mismatches=0;
            GSCpuBackend reader; reader.Initialize(gv.data(),gv.size());
            for(unsigned y=0;y<96;++y) for(unsigned x=0;x<64;++x)
                if ((reader.ReadVram(psm,page*32,1,x,y)&mask) !=
                    (cpu.ReadVram(psm,page*32,1,x,y)&mask)) ++mismatches;
            std::printf("%s: %u differing pixels\n",name,mismatches);
            failures += mismatches != 0;
        };
        draw(rect(0,0,96,0x0000ff)); check("initial red");
        draw(rect(1,0,32,0x00ff00)); check("green alias at page 1");
        draw(rect(0,0,16,0xff0000)); check("blue top must preserve green alias");
        draw(rect(0,0,96,0x101010));
        draw(rect(1,0,32,0x224466));
        draw(rect(0,0,16,0x6688aa));
        check("alternating aliases without intervening readback");
        auto wide = rect(0,32,16,0x123456);
        wide.state.context.frame.fbw = 2;
        draw(wide);
        draw(rect(0,0,16,0xabcdef));
        check("stride alias survives subsequent draw");
        auto textured = rect(100,0,96,0x808080);
        textured.state.prim.tme = true;
        textured.state.prim.fst = true;
        auto &tex = textured.state.context.tex0;
        tex.tbp0=0; tex.tbw=1; tex.psm=GS_PSM_CT32; tex.tw=6; tex.th=7; tex.tfx=1; tex.tcc=1;
        textured.state.textureWidth=64; textured.state.textureHeight=128;
        textured.vertices[1].u=64*16; textured.vertices[1].v=96*16;
        draw(textured);
        check("sampling a cached alias sees recent writes",100);
        draw(rect(200,0,16,0x112233));
        GSTransferCommand transfer{};
        transfer.direction = 0;
        transfer.bitbltbuf.dbp = 202*32;
        transfer.bitbltbuf.dbw = 1;
        transfer.bitbltbuf.dpsm = GS_PSM_CT32;
        transfer.trxreg = {64,16};
        std::vector<uint32_t> upload(64*16,0x8000ff00);
        gpu.BeginTransfer(transfer); cpu.BeginTransfer(transfer);
        gpu.UploadImage(reinterpret_cast<uint8_t *>(upload.data()),upload.size()*4);
        cpu.UploadImage(reinterpret_cast<uint8_t *>(upload.data()),upload.size()*4);
        draw(rect(200,0,8,0x0000ff)); // retain GPU rows while the higher upload remains pending
        textured.state.context.frame.fbp = 300;
        textured.state.context.tex0.tbp0 = 200*32;
        draw(textured);
        check("upload outside previously drawn rows refreshes cached texture",300);
        draw(rect(350,0,96,0x112233));
        draw(rect(300,0,96,0x334455));
        GSTransferCommand copy{};
        copy.direction = 2; // TRXDIR: local -> local; TRXPOS.dir remains normal forward order
        copy.bitbltbuf = {300*32, 1, GS_PSM_CT32, 350*32, 1, GS_PSM_CT32};
        copy.trxreg = {64,96};
        gpu.BeginTransfer(copy); cpu.BeginTransfer(copy);
        check("local copy synchronizes GPU source and destination",350);
        draw(rect(300,0,16,0x56789a));
        GSTransferCommand readback{};
        readback.direction = 1;
        readback.bitbltbuf.sbp = 300*32;
        readback.bitbltbuf.sbw = 1;
        readback.bitbltbuf.spsm = GS_PSM_CT32;
        readback.trxreg = {64,16};
        gpu.BeginTransfer(readback); cpu.BeginTransfer(readback);
        std::vector<uint8_t> actual(64*16*4), expected(actual.size());
        const auto gn = gpu.ConsumeLocalToHostBytes(actual.data(), actual.size());
        const auto cn = cpu.ConsumeLocalToHostBytes(expected.data(), expected.size());
        const bool readbackOk = gn == actual.size() && cn == expected.size() && actual == expected;
        std::printf("local-to-host readback synchronizes GPU writes: %s\n", readbackOk ? "ok" : "FAILED");
        failures += !readbackOk;
        // Indexed textures are streamed through the same physical page.
        GSTransferCommand pal{};
        pal.direction = 0;
        pal.bitbltbuf = {0,0,0,8,1,GS_PSM_CT32};
        pal.trxreg = {16,2};
        std::vector<uint32_t> colors(32,0x800000ff);
        colors[1] = 0x80ff0000;
        gpu.BeginTransfer(pal); cpu.BeginTransfer(pal);
        gpu.UploadImage(reinterpret_cast<uint8_t *>(colors.data()),colors.size()*4);
        cpu.UploadImage(reinterpret_cast<uint8_t *>(colors.data()),colors.size()*4);
        auto indexed = rect(400,0,8,0x808080);
        indexed.vertices[1].x = 8;
        indexed.vertices[1].u = indexed.vertices[1].v = 8*16;
        indexed.state.prim.tme = indexed.state.prim.fst = true;
        indexed.state.context.tex0 = {0,2,GS_PSM_T4,3,3,1,1,8,GS_PSM_CT32,0,0,1};
        indexed.state.textureWidth = indexed.state.textureHeight = 8;
        GSTransferCommand uploadIndices{};
        uploadIndices.direction=0;
        uploadIndices.bitbltbuf={0,0,0,0,2,GS_PSM_T4};
        uploadIndices.trxreg={8,8};
        auto indices = [&](uint8_t value) {
            std::vector<uint8_t> bytes(32,value);
            gpu.BeginTransfer(uploadIndices); cpu.BeginTransfer(uploadIndices);
            gpu.UploadImage(bytes.data(),bytes.size()); cpu.UploadImage(bytes.data(),bytes.size());
            gpu.TextureFlush(); cpu.TextureFlush();
        };
        indices(0x00);
        gpu.LoadClut(indexed.state.context.tex0,{}); cpu.LoadClut(indexed.state.context.tex0,{});
        draw(indexed); check("indexed texture before page reuse",400);
        indices(0x11);
        draw(indexed); check("TEXFLUSH exposes rewritten indexed texture page",400);
        // Source and destination regions are disjoint, but OpenGL still forbids
        // sampling the colour attachment of the active draw framebuffer.
        draw(rect(420,0,96,0x112233));
        draw(rect(420,0,16,0x22cc44));
        auto feedback = rect(420,32,16,0x808080);
        feedback.state.prim.tme = feedback.state.prim.fst = true;
        feedback.state.context.tex0 = {420*32,1,GS_PSM_CT32,6,7,1,1};
        feedback.state.textureWidth=64; feedback.state.textureHeight=128;
        feedback.vertices[1].u=64*16; feedback.vertices[1].v=16*16;
        gpu.TextureFlush(); cpu.TextureFlush();
        draw(feedback);
        check("render target sampled while writing another region",420);
        draw(rect(420,0,16,0xcc2244));
        feedback.vertices[0].y=64; feedback.vertices[1].y=80;
        gpu.TextureFlush(); cpu.TextureFlush();
        draw(feedback);
        check("feedback copy refreshed after its source changes",420);
        // FRAME can change while TEX0 stays identical to the previous draw.
        feedback.state.context.frame.fbp=430;
        feedback.vertices[0].y=0; feedback.vertices[1].y=16;
        draw(feedback);
        check("leaving feedback with the same texture descriptor",430);
        for (unsigned mode : {0u,1u}) {
            auto background = rect(440,0,96,0x22cc44);
            for (auto &v : background.vertices) v.a=0;
            draw(background);
            draw(rect(440,0,16,0x4422cc)); // only these pixels have alpha bit 7 set
            auto masked = rect(440,0,96,0xcc4422);
            masked.state.context.test |= (1ull<<14) | (uint64_t(mode)<<15);
            draw(masked);
            check(mode ? "DATE selects alpha bit 1" : "DATE selects alpha bit 0",440);
        }
        auto rgb24 = rect(440,0,96,0x22cc44);
        rgb24.state.context.frame.psm=GS_PSM_CT24;
        draw(rgb24);
        auto date24 = rgb24;
        for (auto &v : date24.vertices) { v.r=0x22;v.g=0x44;v.b=0xcc; }
        date24.state.context.test |= (1ull<<14);
        draw(date24);
        check("DATE always passes for RGB24",440);
        draw(rect(440,0,96,0x112233));
        auto dateSequence = rect(440,0,96,0x334455);
        dateSequence.state.context.test |= (1ull<<14)|(1ull<<15);
        for (auto &v : dateSequence.vertices) v.a=0;
        draw(dateSequence); // accepted, then clears the destination alpha bit
        for (auto &v : dateSequence.vertices) { v.r=0xcc;v.g=0;v.b=0;v.a=128; }
        draw(dateSequence); // same registers; now every pixel must fail DATE
        check("DATE observes alpha written by the preceding primitive",440);
        auto transparent = rect(440,0,96,0x112233);
        for (auto &v : transparent.vertices) v.a=0;
        draw(transparent);
        auto offsetMask=rect(440,64,16,0x334455);
        offsetMask.vertices[0].x=16;offsetMask.vertices[1].x=32;
        draw(offsetMask);
        for (auto &v : offsetMask.vertices) { v.r=0xcc;v.g=0x88;v.b=0x44; }
        offsetMask.state.context.test |= (1ull<<14)|(1ull<<15);
        draw(offsetMask);
        check("DATE copies the mask at nonzero framebuffer coordinates",440);
        for (unsigned format : {unsigned(GS_PSM_CT16),unsigned(GS_PSM_CT16S)}) {
        const bool signedLayout=format==GS_PSM_CT16S;
        auto smallColor=rect(460,0,16,0x563412);
        smallColor.state.context.frame.psm=format;
        draw(smallColor);
        check(signedLayout?"RGB16S target writes packed 5551 pixels":"RGB16 target writes packed 5551 pixels",460,format);
        GSTransferCommand upload16{};
        upload16.direction=0; upload16.bitbltbuf.dbp=460*32;
        upload16.bitbltbuf.dbw=1;upload16.bitbltbuf.dpsm=format;
        upload16.trxreg={64,16};
        std::vector<uint16_t> red16(64*16,0x801f);
        gpu.BeginTransfer(upload16);cpu.BeginTransfer(upload16);
        gpu.UploadImage(reinterpret_cast<const uint8_t *>(red16.data()),red16.size()*2);
        cpu.UploadImage(reinterpret_cast<const uint8_t *>(red16.data()),red16.size()*2);
        smallColor.state.prim.abe=true;
        smallColor.state.context.alpha=0x44; // Cs*As + Cd*(1-As), As=0 preserves uploaded RGB
        for (auto &v : smallColor.vertices) v.a=0;
        draw(smallColor);
        check(signedLayout?"uploaded RGB16S target retains its decoded colours":"uploaded RGB16 target retains its decoded colours",460,format);
        auto sample16=rect(470,0,16,0x808080);
        sample16.state.prim.tme=sample16.state.prim.fst=true;
        sample16.state.context.tex0={460*32,1,GS_PSM_CT16,6,4,1,1};
        sample16.state.context.tex0.psm=format;
        sample16.state.texa.ta0=48;sample16.state.texa.ta1=96;sample16.state.texa.aem=false;
        sample16.state.textureWidth=64;sample16.state.textureHeight=16;
        sample16.vertices[1].u=64*16;sample16.vertices[1].v=16*16;
        draw(sample16);
        check(signedLayout?"RGB16S render target texture uses TEXA alpha":"RGB16 render target texture uses TEXA alpha",470,GS_PSM_CT32,0xffffffffu);
        }
        auto target24=rect(480,0,16,0x123456);
        target24.state.context.frame.psm=GS_PSM_CT24;
        draw(target24);
        auto sample24=rect(490,0,16,0x808080);
        sample24.state.prim.tme=sample24.state.prim.fst=true;
        sample24.state.context.tex0={480*32,1,GS_PSM_CT24,6,4,1,1};
        sample24.state.texa.ta0=96;
        sample24.state.textureWidth=64;sample24.state.textureHeight=16;
        sample24.vertices[1].u=64*16;sample24.vertices[1].v=16*16;
        draw(sample24);
        check("RGB24 render target texture uses TEXA alpha",490,GS_PSM_CT32,0xffffffffu);
        GSTransferCommand patternUpload{};
        patternUpload.direction=0;patternUpload.bitbltbuf.dbp=500*32;
        patternUpload.bitbltbuf.dbw=1;patternUpload.bitbltbuf.dpsm=GS_PSM_CT32;
        patternUpload.trxreg={8,8};
        std::vector<uint32_t> pattern(64,0x800000ff);
        pattern[0]=0x8000ff00;pattern[63]=0x80ff0000;
        gpu.BeginTransfer(patternUpload);cpu.BeginTransfer(patternUpload);
        gpu.UploadImage(reinterpret_cast<const uint8_t *>(pattern.data()),pattern.size()*4);
        cpu.UploadImage(reinterpret_cast<const uint8_t *>(pattern.data()),pattern.size()*4);
        auto projected=rect(490,0,8,0x808080);
        projected.state.prim.type=GS_PRIM_TRIANGLE;
        projected.vertexCount=3;
        projected.state.prim.tme=true;projected.state.prim.fst=false;
        projected.state.context.tex0={500*32,1,GS_PSM_CT32,3,3,1,1};
        projected.state.textureWidth=projected.state.textureHeight=8;
        projected.vertices[0].x=.125f;projected.vertices[0].y=.125f;
        projected.vertices[1].x=7.625f;projected.vertices[1].y=.125f;
        projected.vertices[2].x=.125f;projected.vertices[2].y=7.625f;
        for (float q : {1.0f,-1.0f,0.0f}) {
            draw(rect(490,0,96,0));
            for (auto &v : projected.vertices) { v.s=.125f;v.t=.125f;v.q=q; }
            draw(projected);
            check(q>0?"positive Q texture projection":q<0?"negative Q texture projection":"zero Q texture projection",490);
        }
        projected.state.prim.type=GS_PRIM_SPRITE;projected.vertexCount=2;
        projected.vertices[0].x=projected.vertices[0].y=0;
        projected.vertices[1].x=projected.vertices[1].y=8;
        for (float q : {1.0f,-1.0f,0.0f}) {
            draw(rect(490,0,96,0));
            for (auto &v : projected.vertices) { v.s=.125f;v.t=.125f;v.q=q; }
            draw(projected);
            check(q>0?"sprite positive Q":q<0?"sprite negative Q":"sprite zero Q",490);
        }
        projected.state.prim.type=GS_PRIM_TRIANGLE;projected.vertexCount=3;
        projected.state.prim.tme=false;
        projected.vertices[0].x=.125f;projected.vertices[0].y=.125f;
        projected.vertices[1].x=7.625f;projected.vertices[1].y=.125f;
        projected.vertices[2].x=.125f;projected.vertices[2].y=7.625f;
        for (int i=0;i<3;++i) {
            auto &v=projected.vertices[i];
            v.s=i?std::numeric_limits<float>::max():-std::numeric_limits<float>::max();
            v.t=v.s;v.q=std::numeric_limits<float>::quiet_NaN();
        }
        draw(rect(490,0,96,0));draw(projected);
        check("solid triangles ignore arbitrary STQ attributes",490);
        // Two narrow draws enclose an upload that neither draw touches. A
        // bounding dirty interval must not write stale GPU pixels over it.
        draw(rect(200,0,96,0x112233));
        check("background before disjoint narrow draws",200);
        gpu.BeginTransfer(transfer);cpu.BeginTransfer(transfer);
        gpu.UploadImage(reinterpret_cast<const uint8_t *>(upload.data()),upload.size()*4);
        cpu.UploadImage(reinterpret_cast<const uint8_t *>(upload.data()),upload.size()*4);
        auto narrowTop=rect(200,0,8,0x334455);
        narrowTop.state.context.scissor.y1=7;
        draw(narrowTop);
        auto narrowBottom=rect(200,80,8,0x556677);
        narrowBottom.state.context.scissor.y0=80;
        narrowBottom.state.context.scissor.y1=87;
        draw(narrowBottom);
        check("narrow draws preserve an upload between their dirty rows",200);
    }
    CloseWindow(); return failures ? 1 : 0;
}
