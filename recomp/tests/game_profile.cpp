// Address profiles (game_profile.h): defaults, selection by ELF, profile files, missing names.
//   game_profile_test defaults            -> name,0xaddress of the runtime defaults
//   game_profile_test load ELF ENTRY      -> select(ELF, ENTRY) (PS2X_GAME_PROFILE honoured), then its table
//   game_profile_test self                -> checks: kHooks of rw_trace_format.h, selection rules, listeners
#include "game_profile.h"
#include "rw/rw_trace_format.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

namespace
{
    int g_calls = 0;
    uint32_t g_seen = 0;
    const gameprofile::OnSelect g_listener([]
    {
        ++g_calls;
        g_seen = gameprofile::addr("rw.RwCameraShowRaster");
    });

    void dump()
    {
        std::map<std::string, uint32_t> sorted(gameprofile::detail::state().table.begin(), gameprofile::detail::state().table.end());
        for (const auto &[name, a] : sorted)
            std::printf("%s,0x%08x\n", name.c_str(), a);
    }

    int bad = 0;
    void check(bool ok, const char *what)
    {
        if (!ok)
            ++bad, std::printf("FAIL %s\n", what);
    }
}

int main(int argc, char **argv)
{
    const std::string mode = argc > 1 ? argv[1] : "self";
    if (mode == "defaults")
    {
        for (const gameprofile::Default &d : gameprofile::kDefaults)
            std::printf("%s,0x%08x\n", d.name, d.addr);
        return 0;
    }
    if (mode == "load" && argc > 3)
    {
        gameprofile::select(argv[2], static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 0)));
        if (!gameprofile::known())
            return 1;
        dump();
        return 0;
    }
    // the trace's table (offline readers) holds the reference addresses of the same names
    for (const rwtrace::Hook &h : rwtrace::kHooks)
        check(gameprofile::addr(std::string("rw.") + h.name) == h.addr, h.name);
    check(gameprofile::addr("rw.nodePS2AllCSL") == rwtrace::kNodeDefPS2All, "kNodeDefPS2All");
    check(gameprofile::addr("rw.nodePS2AllMatCSL") == rwtrace::kNodeDefPS2AllMat, "kNodeDefPS2AllMat");
    check(g_calls == 1 && g_seen == 0x0032f3e0u, "listener at registration, defaults before any select");
    // the reference game: defaults, no file
    unsetenv("PS2X_GAME_PROFILE");
    gameprofile::select("/nowhere/sces_553.86", 0x100008u);
    check(gameprofile::isReference() && gameprofile::known() && g_calls == 2 && g_seen == 0x0032f3e0u, "reference ELF");
    check(gameprofile::gpOffset("rw.rwDMAMinVsyncCnt") == 0x78c4u && gameprofile::gpOffset("rw.rwDMADispatchPtr") == 0x7180u,
          "gp offsets of the reference game");
    // same name, other entry: not the reference game, no profile: every address 0, features off
    gameprofile::select("/nowhere/SCES_553.86", 0x200000u);
    check(!gameprofile::known() && gameprofile::addr("rw.RwCameraShowRaster") == 0u && g_seen == 0u, "other entry: unknown");
    check(!gameprofile::require("test", {"rw.RwCameraShowRaster"}) && gameprofile::gpOffset("rw.rwDMADispatchPtr") == 0u,
          "require false on an unknown game");
    // a profile file: names it lacks are 0, entry checked
    const char *path = "game_profile_test.profile";
    if (FILE *f = std::fopen(path, "w"))
    {
        std::fputs("# test\ngame.entry,0x2078c0\nrw.RwCameraShowRaster, 0x002da270 # comment\n\n", f);
        std::fclose(f);
    }
    setenv("PS2X_GAME_PROFILE", path, 1);
    gameprofile::select("/nowhere/SCES_552.13", 0x2078c0u);
    check(gameprofile::known() && !gameprofile::isReference() && g_seen == 0x002da270u, "profile file");
    check(gameprofile::addr("rw.rwDMAVSYNCHandler") == 0u && !gameprofile::require("test2", {"rw.rwDMAVSYNCHandler"}),
          "name missing from the file");
    gameprofile::select("/nowhere/SCES_552.13", 0x100008u);
    check(!gameprofile::known() && g_seen == 0u, "profile file of another entry refused");
    unsetenv("PS2X_GAME_PROFILE");
    std::remove(path);
    std::printf("game_profile: %d failure(s)\n", bad);
    return bad ? 1 : 0;
}
