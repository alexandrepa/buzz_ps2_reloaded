#pragma once

// buzz-native: file overlay of the disc (mods). PS2X_MOD_DIR lists directories (separated by ':' or ';'; a relative
// one is taken from the disc root) whose files replace the disc file of the same relative path when the game opens
// it (sceCdSearchFile and cdrom0: of fio), case-insensitively. Nothing on the disc is modified. "0" or empty: off.
// The runner's default is "mods/8p_all_rounds" (docs/EIGHT_PLAYER_ROUNDS.md, tools/mods/8p_all_rounds.py); a missing
// directory is ignored. The top-level directory "mods" of the disc root is left out of the leaf index of CD lookups.

#include <filesystem>

namespace ps2x
{
    // The overlay file for RELATIVE (path inside the disc, '/' or '\\' separators) under CD_ROOT, if any.
    bool modOverlayResolve(const std::filesystem::path &cdRoot, const std::filesystem::path &relative,
                           std::filesystem::path &out);
}
