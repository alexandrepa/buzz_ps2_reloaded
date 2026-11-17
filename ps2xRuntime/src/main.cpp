#include "ps2_runtime.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <cstdlib>
#include <cstring>

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
#endif
    }
}

namespace buzz { extern bool g_gsAsyncAllowed; }

#if defined(__ANDROID__)
namespace buzz { void androidLoadEnvironment(const std::filesystem::path &filesDir); void androidInstallInput(); }
#endif

// buzz-native: the reference setting of chantier 1 is the default (a variable already set keeps its value;
// PS2X_LEGACY=1 keeps the old VIF -> VU1 -> GIF path). A constructor of priority 101 runs before the static
// initializers of the other files, some of which read these variables (rw_only.cpp: PS2X_RWONLY).
static void applyDefaultEnvironment();
__attribute__((constructor(101))) static void applyDefaultEnvironmentEarly()
{
#if defined(__ANDROID__) && defined(PS2X_DEFAULT_BOOT_ELF)
    // <files>/env first (its values and PS2X_LEGACY win; main loads it again, once stderr goes to logcat)
    buzz::androidLoadEnvironment(std::filesystem::path(PS2X_DEFAULT_BOOT_ELF).parent_path().parent_path());
#endif
    applyDefaultEnvironment();
}
static void applyDefaultEnvironment()
{
    static const char *const kDefaults[][2] = {
        {"PS2X_RWGPU", "3"}, {"PS2X_RWSKIN", "2"}, {"PS2X_RWCLIP", "1"}, {"PS2X_GPU_MERGE", "3"},
        {"PS2X_RWGEM", "1"}, {"PS2X_RWNEAR", "1"}, {"PS2X_RWUVA", "1"}, {"PS2X_RWRASTER", "1"},
        {"PS2X_WAIT_BLOCK", "1"}, {"PS2X_RWXD", "2"}, {"PS2X_RWONLY", "1"},
        {"PS2X_GPU_LEAN", "1"}, {"PS2X_RWMPG", "1"}, {"PS2X_RWSKINGEM", "1"}, {"PS2X_RWXDSETUP", "2"}, {"PS2X_RWVU0", "1"},
        {"PS2X_RWXDPAL", "1"}};
    // PS2X_TARGET=low (chantier 2, step C): the profile of small targets (Android TV, Switch). Native GS resolution
    // (640 wide) and no vertical supersampling of the progressive presentation: about a third of the GPU time of
    // the PC default (1280x1792). Also read from <files>/env on Android; an explicit variable still wins.
    // Step P (TCL TV, Mali-G52): the hardware bilinear filter (the shader's own costs it twice the frame rate there:
    // 11.5 -> 25 game frames per second in the menus) and a texture budget of 32 MiB (2.4 GB of memory, shared)
    if (const char *target = std::getenv("PS2X_TARGET"); target && std::strcmp(target, "low") == 0)
    {
        static const char *const kLow[][2] = {{"PS2X_GS_SCALE", "1"}, {"PS2X_GS_PROGRESSIVE", "0"},
                                               {"PS2X_GS_HWLINEAR", "1"}, {"PS2X_GS_TEX_BUDGET_MB", "32"}};
        for (const auto &d : kLow)
            setenv(d[0], d[1], 0);
    }
#if !defined(__ANDROID__)
    // PC (17 November, docs/ETAT_PERF_PC_20261117.md): specialized fragment programs (same image, GPU -29 %) and the
    // internal scale 4 (2560x2048 targets: a 16:9 picture on a 4K television is 2560 -> 3840 wide instead of 1920,
    // still 60 Hz with GS_SPEC=2 at about 1.7 of 2.7 GHz; scale 3 was the first above a 1200-line screen). The replay
    // tools keep the backend's own defaults (scale 2, no specialization), which their captures were made with.
    // Presentation (docs/NETTETE_4K_20261117.md): a bicubic of sharpness C = 0.75 clamped to its 2 x 2 texels when the
    // frame is enlarged (4K: +6 % of GPU cycles, 60 Hz kept), a 4-tap footprint filter when it is reduced (a 1080- or
    // 1200-line screen: free) instead of the bilinear quad
    setenv("PS2X_GS_SPEC", "2", 0);
    setenv("PS2X_GS_SCALE", "4", 0);
    setenv("PS2X_PRESENT_FILTER", "1", 0);
    setenv("PS2X_PRESENT_SHARP", "0.5", 0);
#endif
    // Mods (docs/MANCHES_8_JOUEURS.md): the disc overlay <disc>/mods/8p_all_rounds, made by tools/mods/8p_all_rounds.py
    // (the 8-player games get the 7 rounds of the 4-player ones); PS2X_MOD_DIR=0 plays the original scripts
    setenv("PS2X_MOD_DIR", "mods/8p_all_rounds", 0);
    const char *legacy = std::getenv("PS2X_LEGACY");
    if (legacy && legacy[0] && legacy[0] != '0')
        return;
    for (const auto &d : kDefaults)
        setenv(d[0], d[1], 0);
}

int main(int argc, char *argv[])
{
    buzz::g_gsAsyncAllowed = true; // buzz-native: rasterizer thread for the game (unit tests stay synchronous)
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#if defined(PS2X_DEFAULT_BOOT_ELF)
    buzz::androidLoadEnvironment(std::filesystem::path(PS2X_DEFAULT_BOOT_ELF).parent_path().parent_path()); // <files>/env
#endif
#endif
    setupTerminateLogger();

    try
    {
        std::filesystem::path pathObj = getExecutablePath(argc, argv);

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        PS2DebugPanel debugPanel;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }
#if defined(__ANDROID__)
        buzz::androidInstallInput(); // remote and gamepads -> buzzers (ps2_android_runtime.cpp)
#endif

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
