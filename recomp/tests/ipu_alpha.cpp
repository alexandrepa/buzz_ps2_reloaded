// One neutral intra macroblock: verify the IPU RGB16 threshold/alpha encoding.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include "runtime/ps2_ipu.h"
int main()
{
    std::string bits="1";
    for(int i=0;i<4;++i) bits+="10010"; // intra Y: DC size 0, EOB (B.14)
    for(int i=0;i<2;++i) bits+="0010";  // chroma: DC size 0, EOB
    while(bits.size()%8) bits+='0';
    bits+="00000000000000000000000110110000";
    while(bits.size()%128) bits+='0';
    std::vector<uint8_t> data(bits.size()/8);
    for(size_t i=0;i<bits.size();++i) data[i/8]|=(bits[i]-'0')<<(7-i%8);
    int failures=0;
    for (unsigned threshold : {0u,0x00ff0000u,200u})
    {
        Ps2Ipu ipu;
        ipu.writeRegister(Ps2Ipu::kRegCtrl,1u<<30);
        ipu.loadDefaultMatrices();
        ipu.writeRegister(Ps2Ipu::kRegCmd,0x90000000u|threshold);
        for(size_t i=0;i<data.size();i+=16) ipu.writeInputFifo(data.data()+i);
        ipu.writeRegister(Ps2Ipu::kRegCmd,0x18010000u); // IDEC, RGB16, QSC=1
        ipu.advance(1u<<20);
        std::vector<uint16_t> out(256);
        const size_t n=ipu.takeOutput(reinterpret_cast<uint8_t *>(out.data()),512);
        const unsigned alpha=threshold==0x00ff0000u ? 0x8000u : 0u;
        const bool valid=n==512 && std::all_of(out.begin(),out.end(),[&](uint16_t p) {
            return (p&0x8000u)==alpha && (threshold!=200u || p==0);
        });
        std::printf("IPU threshold=%08x output=%zu sample=%04x expected alpha=%04x: %s\n",
                    threshold,n,out[0],alpha,valid ? "ok" : "FAILED");
        failures+=!valid;
    }
    return failures ? 1 : 0;
}
