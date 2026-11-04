// buzz-native: RenderWare call trace and capture (chantier 1, voie V3; tools/rwcap/README.md).
#pragma once
#include <cstdint>
#include <string>

class PS2Runtime;

namespace buzz::rwtrace
{
    // PS2X_RWTRACE=1: interpose the RenderWare entry points of rw_trace_format.h, summary on stderr every
    // PS2X_RWTRACE_REPORT images (default 300); =2: also every call to PS2X_RWTRACE_FILE (default rwtrace.txt).
    // Unset or 0: nothing is installed.
    void install(PS2Runtime &runtime);
    // control socket `rwcap PREFIX N`: from the next image on, N images of calls and RDRAM snapshots in
    // PREFIX.rwt, plus the VU and GS capture of the same interval (PREFIX.vu, PREFIX.gs). False if not installed.
    bool armCapture(const std::string &prefix, uint32_t frames);
    // -1: trace off, 0: none, 1: armed or recording, 2: written
    int captureStatus();
}
