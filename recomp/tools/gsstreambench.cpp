// Stream palettes into unused framebuffer rows while drawing the visible area.
#include "runtime/gs/gs_gpu_backend.h"
#include "raylib.h"
#include <chrono>
#include <cstdio>
#include <vector>
int main()
{
    SetConfigFlags(FLAG_WINDOW_HIDDEN); SetTraceLogLevel(LOG_WARNING);
    InitWindow(64,64,"GS streamed palettes"); GSGpuBackend::PrepareContext();
    std::vector<uint8_t> vram(4u<<20);
    {
        GSGpuBackend gpu; gpu.Initialize(vram.data(),vram.size());
        GSPrimitiveBatch b{}; b.vertexCount=2;
        b.state.prim.type=GS_PRIM_SPRITE; b.state.colclamp=1;
        b.state.context.frame={80,10,GS_PSM_CT32,0};
        b.state.context.zbuf={400,GS_PSM_Z32,true};
        b.state.context.scissor={0,639,0,447};
        b.state.context.test=(1ull<<16)|(1ull<<17);
        b.vertices[1].x=16; b.vertices[1].y=16;
        for(auto &v:b.vertices){v.r=255;v.a=128;}
        std::vector<uint8_t> readback;
        gpu.Submit(b); gpu.SnapshotVram(readback);
        std::vector<uint32_t> palette(256,0x800000ff);
        const auto start=std::chrono::steady_clock::now();
        for(unsigned frame=0;frame<10;++frame)
            for(unsigned i=0;i<42;++i)
            {
                GSTransferCommand t{};t.direction=0;
                t.bitbltbuf.dbp=10240+(i%20)*32;t.bitbltbuf.dbw=1;t.bitbltbuf.dpsm=GS_PSM_CT32;
                t.trxreg={16,16};
                palette[0]=0x80000000u|(frame<<8)|i;
                gpu.BeginTransfer(t);gpu.UploadImage(reinterpret_cast<uint8_t*>(palette.data()),1024);
                gpu.Submit(b);
            }
        gpu.SnapshotVram(readback);
        const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        std::printf("420 streamed palettes and visible draws: %.1f ms\n",ms);
    }
    CloseWindow();
}
