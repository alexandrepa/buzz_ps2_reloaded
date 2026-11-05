// buzz-native: survey of the texture uploads of RenderWare (chantier 1, voie V6).
#pragma once

class PS2Runtime;

namespace buzz::rwtextures
{
    // PS2X_RWTEXSTAT=1: interpose _skyTexCacheUploadRaster and RwCameraShowRaster (the mechanism of rw_trace.cpp,
    // chained with the trace and rw_hooks when they are on). Each upload's raster is read in guest memory: pixels and
    // palette hashed, then classed against the raster's previous upload (identical, changed, new raster, content
    // already seen under another raster). Summary on stderr every PS2X_RWTEXSTAT_REPORT images (600). Otherwise
    // nothing is installed.
    void install(PS2Runtime &runtime);
}
