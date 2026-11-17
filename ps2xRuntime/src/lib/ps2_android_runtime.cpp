// buzz-native: Android (TV) side of the runner.
// - Inputs: the TV remote and up to eight gamepads become Buzz! buzzers (ps2_pad.cpp; players 5-8 need the second set,
//   PS2X_BUZZ_SETS, on by default). raylib drops DPAD_CENTER (the
//   remote's OK button) and folds every gamepad into gamepad 0, so the NativeActivity input callback is wrapped here:
//   each input device takes the next free controller slot on its first key press (remote or first pad = player 1).
//   Colours: OK / Enter / A / Start = red, up / Y = blue, right / B = orange, left / X = green, down / L1 / R1 = yellow
//   (D-pad hats too). A press stays visible for at least 200 ms, so `adb shell input keyevent` (down and up in the same
//   millisecond) reaches the buzzer poll. BACK is eaten by raylib: the game never quits behind the players' back.
// - Menu, Info, Guide or Select (remote or pad) shows or hides the QR code of the phone buzzers (phone/phone_server.cpp).
// - Environment: <files>/env (next to disc/), one VAR=value per line, read before the runtime starts; PS2X_CONTROL
//   defaults to the abstract socket @buzz-control (adb forward localfilesystem:/tmp/x.sock localabstract:buzz-control).
// TODO: on-screen touch joystick / button overlay.
#if defined(__ANDROID__)
#include <android_native_app_glue.h>
#include <android/input.h>
#include <android/keycodes.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

extern "C" struct android_app *GetAndroidApp(void); // raylib, rcore_android.c
namespace buzz { void phoneToggleOverlay(); } // phone/phone_server.cpp
namespace ps2x::iop { int buzzerSets(); }     // ps2xIOP buzzer.cpp: 1 or 2 Buzz! sets (4 or 8 players)

namespace
{
    enum Colour { kRed = 0, kYellow = 1, kGreen = 2, kOrange = 3, kBlue = 4 }; // bit 5*c + colour (ps2_pad.cpp)
    constexpr int kSlots = 8;
    constexpr int64_t kMinPressMs = 200;

    int32_t (*g_raylibInput)(android_app *, AInputEvent *) = nullptr;
    std::mutex g_slotMutex;
    int32_t g_slotDevice[kSlots];
    int g_slotsUsed = 0;
    std::atomic<uint64_t> g_held{0};
    std::atomic<int64_t> g_pressedAt[5 * kSlots];
    uint32_t g_hatBits[kSlots]; // input thread only

    int64_t nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    int slotOf(int32_t device, bool assign)
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        for (int i = 0; i < g_slotsUsed; ++i)
            if (g_slotDevice[i] == device)
                return i;
        if (!assign || g_slotsUsed == std::min(kSlots, 4 * ps2x::iop::buzzerSets()))
            return -1;
        g_slotDevice[g_slotsUsed] = device;
        std::fprintf(stderr, "[android] input device %d -> player %d\n", device, g_slotsUsed + 1);
        return g_slotsUsed++;
    }

    int colourOf(int32_t keycode)
    {
        switch (keycode)
        {
        case AKEYCODE_DPAD_CENTER: case AKEYCODE_ENTER: case AKEYCODE_NUMPAD_ENTER:
        case AKEYCODE_BUTTON_A: case AKEYCODE_BUTTON_START:
            return kRed;
        case AKEYCODE_DPAD_UP: case AKEYCODE_BUTTON_Y:
            return kBlue;
        case AKEYCODE_DPAD_RIGHT: case AKEYCODE_BUTTON_B:
            return kOrange;
        case AKEYCODE_DPAD_LEFT: case AKEYCODE_BUTTON_X:
            return kGreen;
        case AKEYCODE_DPAD_DOWN: case AKEYCODE_BUTTON_L1: case AKEYCODE_BUTTON_R1:
            return kYellow;
        default:
            return -1;
        }
    }

    void setBit(int bit, bool down)
    {
        if (down)
        {
            g_pressedAt[bit].store(nowMs(), std::memory_order_relaxed);
            g_held.fetch_or(uint64_t{1} << bit, std::memory_order_relaxed);
        }
        else
            g_held.fetch_and(~(uint64_t{1} << bit), std::memory_order_relaxed);
    }

    int32_t inputCallback(android_app *app, AInputEvent *event)
    {
        const int32_t device = AInputEvent_getDeviceId(event);
        if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_KEY)
        {
            const int32_t keycode = AKeyEvent_getKeyCode(event);
            const int colour = colourOf(keycode);
            const int32_t action = AKeyEvent_getAction(event);
            if (keycode == AKEYCODE_MENU || keycode == AKEYCODE_INFO || keycode == AKEYCODE_GUIDE ||
                keycode == AKEYCODE_BUTTON_SELECT)
            {
                if (action == AKEY_EVENT_ACTION_DOWN && AKeyEvent_getRepeatCount(event) == 0)
                    buzz::phoneToggleOverlay();
                return 1;
            }
            if (colour >= 0 && (action == AKEY_EVENT_ACTION_DOWN || action == AKEY_EVENT_ACTION_UP))
            {
                const int slot = slotOf(device, action == AKEY_EVENT_ACTION_DOWN);
                if (slot >= 0 && AKeyEvent_getRepeatCount(event) == 0)
                    setBit(5 * slot + colour, action == AKEY_EVENT_ACTION_DOWN);
                return 1;
            }
        }
        else if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
                 (AInputEvent_getSource(event) & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK)
        {
            const float x = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_X, 0);
            const float y = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_Y, 0);
            const uint32_t bits = (x < -0.5f ? 1u << kGreen : 0) | (x > 0.5f ? 1u << kOrange : 0) |
                                  (y < -0.5f ? 1u << kBlue : 0) | (y > 0.5f ? 1u << kYellow : 0);
            const int slot = slotOf(device, bits != 0);
            if (slot >= 0 && bits != g_hatBits[slot])
            {
                for (int c = 0; c < 5; ++c)
                    if (((bits ^ g_hatBits[slot]) >> c) & 1)
                        setBit(5 * slot + c, (bits >> c) & 1);
                g_hatBits[slot] = bits;
            }
        }
        return g_raylibInput ? g_raylibInput(app, event) : 0;
    }
}

namespace buzz
{
    // ps2_pad.cpp: buzzer bits held on the remote and gamepads, a press lasting at least kMinPressMs
    uint64_t androidButtons()
    {
        uint64_t bits = g_held.load(std::memory_order_relaxed);
        const int64_t now = nowMs();
        for (int b = 0; b < 5 * kSlots; ++b)
        {
            const int64_t at = g_pressedAt[b].load(std::memory_order_relaxed);
            if (at != 0 && now - at < kMinPressMs)
                bits |= uint64_t{1} << b;
        }
        return bits;
    }

    // main.cpp, after InitWindow (main thread, which polls the looper)
    void androidInstallInput()
    {
        android_app *app = GetAndroidApp();
        if (!app || app->onInputEvent == inputCallback)
            return;
        g_raylibInput = app->onInputEvent;
        app->onInputEvent = inputCallback;
    }

#ifdef PS2X_HAVE_MALI_COUNTERS
    void maliCountersStart(const std::filesystem::path &filesDir); // ps2_mali_counters.cpp
#endif

    // main.cpp, before the runtime: <files>/env, then the defaults
    void androidLoadEnvironment(const std::filesystem::path &filesDir)
    {
        std::ifstream in(filesDir / "env");
        std::string line;
        while (std::getline(in, line))
        {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.pop_back();
            const size_t eq = line.find('=');
            if (line.empty() || line[0] == '#' || eq == std::string::npos || eq == 0)
                continue;
            setenv(line.substr(0, eq).c_str(), line.substr(eq + 1).c_str(), 1);
            std::fprintf(stderr, "[android] env %s\n", line.c_str());
        }
        setenv("PS2X_CONTROL", "@buzz-control", 0);
#ifdef PS2X_HAVE_MALI_COUNTERS
        maliCountersStart(filesDir); // PS2X_MALI_COUNTERS=1
#endif
    }
}
#endif // __ANDROID__
