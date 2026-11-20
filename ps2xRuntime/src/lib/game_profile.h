// buzz-native: game address profile (docs/NOUVEAU_JEU.md, « Profil d'adresses »).
//
// Every guest address of the game the runtime hooks or reads (Buzz overrides, RenderWare entry points and variables)
// has a stable symbolic name ("rw.RwCameraShowRaster", "buzz.videoRingAdvance", ...). The reference game, Buzz! Le
// Plus Malin des Français (SCES_553.86), uses the defaults below and needs no file. Another game built from the same
// engine loads a text profile of "name,0xaddress" lines (games/<ELF name>.profile of buzz-native, made by
// tools/port/profile.py, or PS2X_GAME_PROFILE=path), chosen from the ELF at load time (select, before the game
// overrides). A name missing from that profile is 0: the feature that needs it turns itself off with one message
// (require), never a hook at an address of the reference game. An unknown game has no address at all.
// Header only (no CMake change); included by a few .cpp, never by the generated code's headers.
// tools/port/profile_names.csv holds the same table (tests/run_game_profile.sh checks they agree).
#pragma once
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gameprofile
{
    struct Default
    {
        const char *name;
        uint32_t addr;
    };
    inline constexpr const char *kReferenceElf = "SCES_553.86";
    // the reference game's addresses (tools/port/profile_names.csv: the same names, with their use)
    inline constexpr Default kDefaults[] = {
        {"game.entry",                                         0x00100008u},
        {"game.gp",                                            0x00517bf0u},
        {"buzz.videoRingAdvance",                              0x002d1f48u},
        {"buzz.setDisplayType",                                0x0023aaf8u},
        {"buzz.displayType",                                   0x003f625cu},
        {"buzz.beginRender",                                   0x0023ab18u},
        {"buzz.endRender",                                     0x0023ac00u},
        {"rw.RwCameraBeginUpdate",                             0x0032f398u},
        {"rw.RwCameraEndUpdate",                               0x0032f3b8u},
        {"rw.RwCameraShowRaster",                              0x0032f3e0u},
        {"rw.RxPipelineExecute",                               0x00356b80u},
        {"rw.PS2AllNodeBody",                                  0x003bcfa8u},
        {"rw.RwIm3DPS2AllObjectSetupCallBack",                 0x00322ff0u},
        {"rw.RpPDS_G3_Skin_PS2AllObjectSetupCallBack",         0x00396428u},
        {"rw.RpPDS_G3x_Generic_AtomicPS2AllSetupCallBack",     0x00397a60u},
        {"rw.RpAtomicPS2AllObjectSetupCallBack",               0x003bdf70u},
        {"rw.RpWorldSectorPS2AllObjectSetupCallBack",          0x003c0740u},
        {"rw.RwIm3DPS2AllInstanceCallBack",                    0x00323b10u},
        {"rw.RpPDS_G3_Skin_PS2AllInstanceCallBack",            0x00396c50u},
        {"rw.RpPDS_G3d_Skin_PS2AllInstanceCallBack",           0x003996e8u},
        {"rw.RpMeshPS2AllInstanceCallBack",                    0x003bfab0u},
        {"rw.RwIm3DPS2AllBridgeCallBack",                      0x00323188u},
        {"rw.RpPDS_G3_Gem_PS2AllMatBridgeCallBack",            0x00395a10u},
        {"rw.RpPDS_G3_Matfx_PS2AllMatBridgeCallBack",          0x003963a8u},
        {"rw.RpPDS_G3_Uva_PS2AllMatBridgeCallBack",            0x00396cd0u},
        {"rw.RpPDS_G3_Emb_PS2AllMatBridgeCallBack",            0x00399798u},
        {"rw.RpPDS_G3_Bem_PS2AllMatBridgeCallBack",            0x0039a018u},
        {"rw.RpPDS_G3_Dup_PS2AllMatBridgeCallBack",            0x0039aaf0u},
        {"rw.RpPDS_G3_DupUva_PS2AllMatBridgeCallBack",         0x0039b438u},
        {"rw.RpPDS_G3x_Gem_MeshPS2AllBridgeCallBack",          0x0039be30u},
        {"rw.RpMeshPS2AllBridgeCallBack",                      0x003be358u},
        {"rw.SkyIm2DRenderLine",                               0x00352d70u},
        {"rw.SkyIm2DRenderTriangle",                           0x00352dc8u},
        {"rw.SkyIm2DRenderPrimitive",                          0x00352e28u},
        {"rw.SkyIm2DRenderIndexedPrimitive",                   0x00352e98u},
        {"rw._skyTexCacheUploadRaster",                        0x00354218u},
        {"rw.G3xGenericBridgeCallBack",                        0x00397460u},
        {"rw.G3xSkinAtomicSetup",                              0x00397ef8u},
        {"rw._rpSkinMatrixUpdating",                           0x00398810u},
        {"rw.RpPDS_G3x_A4D_LightingUpload",                    0x00395610u},
        {"rw.openVU1SetupPktNew",                              0x00350180u},
        {"rw._rwDMAOpenVIFPkt",                                0x0033b328u},
        {"rw.RpSkyTexCacheAccessRaster",                       0x00354d18u},
        {"rw.RpSkyTexCacheAccessSpeculate",                    0x00355850u},
        {"rw.WorldSectorRender",                               0x0031fb18u},
        {"rw.RpClumpRender",                                   0x00315e18u},
        {"rw.AtomicDefaultRenderCallBack",                     0x00315c10u},
        {"rw.RpWorldRender",                                   0x0031f8c8u},
        {"rw.rwDMAHandler",                                    0x00339ca8u},
        {"rw.rwDMAVSYNCHandler",                               0x0033a218u},
        {"rw._rwDMAForceBufferSwap",                           0x0033a900u},
        {"rw._rwDMAForceBufferSwap.loop",                      0x0033a9d8u},
        {"rw._rwDMAForceBufferSwap.loopBranch",                0x0033aa10u},
        {"rw.SkyRasterLock",                                   0x00343098u},
        {"rw.SkyRasterUnlock",                                 0x00343968u},
        {"rw.SkyRasterLockPalette",                            0x00347a00u},
        {"rw.SkyRasterUnlockPalette",                          0x00347ab8u},
        {"rw.SkyRasterCreate",                                 0x0033fdf0u},
        {"rw.SkyRasterDestroy",                                0x00342150u},
        {"rw._rwSkyRasterSetImage",                            0x0034fec0u},
        {"rw.skinGeometryExtOffset",                           0x004bb0a8u},
        {"rw.ourGlobals",                                      0x00526588u},
        {"rw.gifTag128",                                       0x003f8e90u},
        {"rw.skyClipVect1",                                    0x003f8f10u},
        {"rw.xMaxYMax128",                                     0x003f8f70u},
        {"rw.gemEnvConstants",                                 0x004ba380u},
        {"rw.nodePS2AllCSL",                                   0x004bd1e0u},
        {"rw.nodePS2AllMatCSL",                                0x004bd230u},
        {"rw.g3xColourScales",                                 0x0050ff90u},
        {"rw.g3xGemColourScales",                              0x0050ffe0u},
        {"rw.rwDMAHYieldFunc",                                 0x00510328u},
        {"rw.rwDMAMinVsyncCnt",                                0x0051032cu},
        {"rw.skyFogcol",                                       0x005103a0u},
        {"rw.skyPrim_State",                                   0x005103c8u},
        {"rw.skyUploadedCode",                                 0x0051041cu},
        {"rw.skyUserSwitch2",                                  0x00510424u},
        {"rw.MatFXMaterialDataOffset",                         0x005105f8u},
        {"rw._rwDMAPktPtr",                                    0x005109f8u},
        {"rw._rwDMANumFlipsInQueue",                           0x00510a06u},
        {"rw._rwDMAFlipPending",                               0x00510a07u},
        {"rw._rwDMAFlipId",                                    0x00510a08u},
        {"rw.rwDMADispatching",                                0x00510a68u},
        {"rw.rwDMADispatchPtr",                                0x00510a70u},
        {"rw.rwDMADispatchEnd",                                0x00510a74u},
        {"rw.rwDMAVsyncCnt",                                   0x00510a79u},
        {"rw.rwDMASavedGP",                                    0x00510a84u},
        {"rw.skyRasterExt",                                    0x00510a90u},
    };

    namespace detail
    {
        struct State
        {
            std::string elf = kReferenceElf, source = "défauts du runtime";
            bool reference = true, known = true;
            std::unordered_map<std::string, uint32_t> table;
            std::unordered_set<std::string> warned;
            std::vector<void (*)()> listeners;
            std::mutex mutex;
        };
        inline void fillDefaults(State &s)
        {
            s.table.clear();
            for (const Default &d : kDefaults)
                s.table.emplace(d.name, d.addr);
        }
        inline State &state()
        {
            static State s;
            static const bool init = []
            {
                fillDefaults(s);
                return true;
            }();
            (void)init;
            return s;
        }
        inline bool equalsIgnoreCase(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i)
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                    return false;
            return true;
        }
    }

    // the current game's address of name, 0 if it has none
    inline uint32_t addr(std::string_view name)
    {
        const detail::State &s = detail::state();
        const auto it = s.table.find(std::string(name));
        return it == s.table.end() ? 0u : it->second;
    }
    // byte offset of a variable read through $gp: gp - offset is its address (0 if either is unknown)
    inline uint32_t gpOffset(std::string_view name)
    {
        const uint32_t gp = addr("game.gp"), a = addr(name);
        return gp && a ? gp - a : 0u;
    }
    inline const std::string &elfName() { return detail::state().elf; }
    inline bool isReference() { return detail::state().reference; } // the reference game (defaults)
    inline bool known() { return detail::state().known; }           // a game with a profile

    // true when every name has an address; otherwise one message per feature and false (the feature stays off)
    inline bool require(const char *feature, std::initializer_list<std::string_view> names)
    {
        for (std::string_view n : names)
            if (addr(n) == 0u)
            {
                detail::State &s = detail::state();
                std::lock_guard<std::mutex> lock(s.mutex);
                if (s.warned.insert(feature).second)
                    std::fprintf(stderr, "[profil] %s coupé : %.*s absent du profil d'adresses de %s\n", feature,
                                 static_cast<int>(n.size()), n.data(), s.elf.c_str());
                return false;
            }
        return true;
    }

    // "name,0xaddress" lines, '#' comments; false (and why) if unreadable or empty
    inline bool parse(std::istream &in, std::unordered_map<std::string, uint32_t> &table, std::string *why)
    {
        std::string line;
        size_t n = 0;
        while (std::getline(in, line))
        {
            ++n;
            const size_t hash = line.find('#');
            if (hash != std::string::npos)
                line.resize(hash);
            const size_t comma = line.find(',');
            if (comma == std::string::npos)
            {
                if (line.find_first_not_of(" \t\r") != std::string::npos && why)
                    *why = "ligne " + std::to_string(n) + " sans virgule";
                if (line.find_first_not_of(" \t\r") != std::string::npos)
                    return false;
                continue;
            }
            const auto trim = [](std::string v)
            {
                const size_t b = v.find_first_not_of(" \t\r"), e = v.find_last_not_of(" \t\r");
                return b == std::string::npos ? std::string() : v.substr(b, e - b + 1);
            };
            const std::string name = trim(line.substr(0, comma)), value = trim(line.substr(comma + 1));
            char *end = nullptr;
            const unsigned long a = std::strtoul(value.c_str(), &end, 0);
            if (name.empty() || value.empty() || *end != '\0' || a > 0xFFFFFFFFul)
            {
                if (why)
                    *why = "ligne " + std::to_string(n) + " illisible";
                return false;
            }
            table[name] = static_cast<uint32_t>(a);
        }
        if (table.empty() && why)
            *why = "aucune adresse";
        return !table.empty();
    }

    // called now (current profile) and again by each select: code that keeps addresses in variables
    struct OnSelect
    {
        explicit OnSelect(void (*fn)())
        {
            detail::state().listeners.push_back(fn);
            fn();
        }
    };

    // the profile file of an ELF: PS2X_GAME_PROFILE, else games/<family>/<ELF>.profile, games/<ELF>.profile (or
    // <ELF>.profile) next to the ELF, in the working directory, the executable's directory or one of their parents
    inline std::string findProfile(const std::string &elfPath, const std::string &elf)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        std::vector<fs::path> bases;
        bases.push_back(fs::absolute(fs::path(elfPath), ec).parent_path());
        bases.push_back(fs::current_path(ec));
        const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
        if (!ec)
            bases.push_back(exe.parent_path());
        for (fs::path base : bases)
            for (int up = 0; up < 7 && !base.empty(); ++up, base = base.parent_path())
            {
                for (const fs::path &p : {base / "games" / (elf + ".profile"), base / (elf + ".profile")})
                    if (fs::is_regular_file(p, ec))
                        return p.string();
                if (fs::is_directory(base / "games", ec)) // one folder per game family (games/schools-quiz/…)
                    for (const fs::directory_entry &d : fs::directory_iterator(base / "games", ec))
                        if (d.is_directory(ec) && fs::is_regular_file(d.path() / (elf + ".profile"), ec))
                            return (d.path() / (elf + ".profile")).string();
                if (base == base.parent_path())
                    break;
            }
        return {};
    }

    // choose the profile of the ELF being loaded (ps2_runtime.cpp, before the game overrides)
    inline void select(const std::string &elfPath, uint32_t entry)
    {
        detail::State &s = detail::state();
        const size_t slash = elfPath.find_last_of("/\\");
        s.elf = slash == std::string::npos ? elfPath : elfPath.substr(slash + 1);
        s.warned.clear();
        const char *env = std::getenv("PS2X_GAME_PROFILE");
        std::string path = env && *env && std::string(env) != "0" ? std::string(env) : std::string();
        uint32_t referenceEntry = 0;
        for (const Default &d : kDefaults)
            if (std::string_view(d.name) == "game.entry")
                referenceEntry = d.addr;
        if (path.empty() && detail::equalsIgnoreCase(s.elf, kReferenceElf) && entry == referenceEntry)
        {
            detail::fillDefaults(s);
            s.reference = s.known = true, s.source = "défauts du runtime";
        }
        else
        {
            if (path.empty())
                path = findProfile(elfPath, s.elf);
            s.table.clear();
            s.reference = s.known = false;
            std::string why = "aucun fichier " + s.elf + ".profile";
            std::ifstream in(path);
            if (!path.empty() && in && parse(in, s.table, &why))
            {
                const auto e = s.table.find("game.entry");
                if (e != s.table.end() && e->second != entry)
                    why = "point d'entrée différent de l'ELF", s.table.clear();
                else
                    s.known = true, s.source = path;
            }
            else
                s.table.clear();
            if (!s.known)
                std::fprintf(stderr, "[profil] %s : pas de profil d'adresses (%s%s%s) : crochets du jeu coupés\n", s.elf.c_str(),
                             why.c_str(), path.empty() ? "" : ", ", path.c_str());
        }
        if (s.known)
            std::fprintf(stderr, "[profil] %s : %zu adresses (%s)\n", s.elf.c_str(), s.table.size(), s.source.c_str());
        for (void (*fn)() : s.listeners)
            fn();
    }
}
