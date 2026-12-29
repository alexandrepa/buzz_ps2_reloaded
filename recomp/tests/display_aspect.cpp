// The host must follow the screen mode actually visible through the EE OSD ABI.
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "Syscalls/System.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

extern const uint32_t g_ps2RecompiledFunctionTableBase = 0;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = 0;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[1] = {};

int main()
{
    PS2Runtime runtime;
    std::vector<uint8_t> ram(PS2_RAM_SIZE);
    R5900Context context{};
    SET_GPR_U32(&context,4,0x2000);
    ps2_syscalls::GetOsdConfigParam(ram.data(),&context,&runtime);
    uint32_t original=0;std::memcpy(&original,ram.data()+0x2000,4);
    bool valid=true;
    for (unsigned screen : {0u,1u,2u}) {
        const uint32_t setting=(original&~6u)|(screen<<1);
        std::memcpy(ram.data()+0x2000,&setting,4);
        ps2_syscalls::SetOsdConfigParam(ram.data(),&context,&runtime);
        ps2_syscalls::GetOsdConfigParam(ram.data(),&context,&runtime);
        uint32_t guest=0;std::memcpy(&guest,ram.data()+0x2000,4);
        const float aspect=ps2_syscalls::getOsdDisplayAspectRatio();
        const float expected=screen==2 ? 16.0f/9.0f : 4.0f/3.0f;
        const bool ok=((guest>>1)&3u)==screen && std::fabs(aspect-expected)<1e-6f;
        std::printf("OSD screen %u: guest=%u host aspect=%.6f %s\n",screen,(guest>>1)&3u,aspect,ok?"ok":"FAILED");
        valid &= ok;
    }
    std::memcpy(ram.data()+0x2000,&original,4);
    ps2_syscalls::SetOsdConfigParam(ram.data(),&context,&runtime);
    return valid?0:1;
}
