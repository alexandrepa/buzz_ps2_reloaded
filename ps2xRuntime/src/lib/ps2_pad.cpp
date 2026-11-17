#include <atomic>
#include <cstdlib>
#include <vector>
#include <string>
#include <sstream>
#include <chrono>
#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include <cstring>

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;
}

bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    uint16_t btns = 0xFFFFu;
    constexpr int kGamepad = 0;
    const bool useGamepad = IsGamepadAvailable(kGamepad);
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    if (useGamepad)
    {
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_UP))
            clearBit(PAD_UP);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN))
            clearBit(PAD_DOWN);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT))
            clearBit(PAD_LEFT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT))
            clearBit(PAD_RIGHT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            clearBit(PAD_CROSS);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            clearBit(PAD_CIRCLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT))
            clearBit(PAD_SQUARE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP))
            clearBit(PAD_TRIANGLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            clearBit(PAD_L1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            clearBit(PAD_R1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2))
            clearBit(PAD_L2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2))
            clearBit(PAD_R2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            clearBit(PAD_START);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_LEFT))
            clearBit(PAD_SELECT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_THUMB))
            clearBit(PAD_L3);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_THUMB))
            clearBit(PAD_R3);

        float lx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_Y);
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
    }
    else
    {
        if (IsKeyDown(KEY_UP) || IsKeyDown(KEY_W))
            clearBit(PAD_UP);
        if (IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S))
            clearBit(PAD_DOWN);
        if (IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A))
            clearBit(PAD_LEFT);
        if (IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D))
            clearBit(PAD_RIGHT);
        if (IsKeyDown(KEY_X) || IsKeyDown(KEY_SPACE))
            clearBit(PAD_CROSS);
        if (IsKeyDown(KEY_C) || IsKeyDown(KEY_ESCAPE))
            clearBit(PAD_CIRCLE);
        if (IsKeyDown(KEY_Z) || IsKeyDown(KEY_KP_0))
            clearBit(PAD_SQUARE);
        if (IsKeyDown(KEY_V) || IsKeyDown(KEY_KP_1))
            clearBit(PAD_TRIANGLE);
        if (IsKeyDown(KEY_Q))
            clearBit(PAD_L1);
        if (IsKeyDown(KEY_E))
            clearBit(PAD_R1);
        if (IsKeyDown(KEY_LEFT_SHIFT))
            clearBit(PAD_L2);
        if (IsKeyDown(KEY_RIGHT_SHIFT))
            clearBit(PAD_R2);
        if (IsKeyDown(KEY_ENTER))
            clearBit(PAD_START);
        if (IsKeyDown(KEY_TAB))
            clearBit(PAD_SELECT);
    }

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}

// buzz-native: keyboard -> Buzz! buzzers for the native BUZZER.IRX replacement (ps2xIOP/src/modules/buzzer.cpp).
// Physical key positions (US names): player c uses keyboard column c (c = 0..7; players 5-8 are the second set):
//   blue = 1..8, orange = Q W E R T Y U I, green = A S D F G H J K, yellow = Z X C V B N M ,
//   red (big button) = F1..F8.
// Bit layout: bit 5*c + b, b: 0 red, 1 yellow, 2 green, 3 orange, 4 blue (40 bits).
namespace ps2x::iop
{
    extern uint64_t (*g_buzzerButtons)();
}
namespace buzz
{
    std::atomic<uint64_t> g_controlButtons{0}; // held by the control socket (ps2_runtime.cpp, PS2X_CONTROL)
#if defined(__ANDROID__)
    uint64_t androidButtons(); // TV remote and gamepads (ps2_android_runtime.cpp)
#endif
    uint64_t phoneButtons(); // the players' phones (phone/phone_server.cpp, PS2X_PHONE_BUZZ)
}
namespace
{
    uint64_t buzzKeyboardButtons()
    {
        static const int kRed[8] = {KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8};
        static const int kYellow[8] = {KEY_Z, KEY_X, KEY_C, KEY_V, KEY_B, KEY_N, KEY_M, KEY_COMMA};
        static const int kGreen[8] = {KEY_A, KEY_S, KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K};
        static const int kOrange[8] = {KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I};
        static const int kBlue[8] = {KEY_ONE, KEY_TWO, KEY_THREE, KEY_FOUR, KEY_FIVE, KEY_SIX, KEY_SEVEN, KEY_EIGHT};
        uint64_t bits = 0;
        for (int c = 0; c < 8; ++c)
        {
            const int keys[5] = {kRed[c], kYellow[c], kGreen[c], kOrange[c], kBlue[c]};
            for (int b = 0; b < 5; ++b)
                if (IsKeyDown(keys[b]))
                    bits |= uint64_t{1} << (5 * c + b);
        }
        // PS2X_BUZZ_SCRIPT="70:p1.orange,80.5:p6.red" (p1..p8) holds each button for 0.3 s at the given time (seconds since
        // the first buzzer poll): scripted input for autonomous tests.
        struct Press { double at; uint64_t bit; };
        static std::vector<Press> s_script;
        static bool s_parsed = false;
        static const auto s_start = std::chrono::steady_clock::now();
        if (!s_parsed)
        {
            s_parsed = true;
            if (const char *env = std::getenv("PS2X_BUZZ_SCRIPT"))
            {
                static const char *kNames[5] = {"red", "yellow", "green", "orange", "blue"};
                std::string spec(env), item;
                std::stringstream ss(spec);
                while (std::getline(ss, item, ','))
                {
                    const size_t colon = item.find(':'), dot = item.find('.');
                    if (colon == std::string::npos || dot == std::string::npos || item[colon + 1] != 'p')
                        continue;
                    const int c = item[colon + 2] - '1';
                    const std::string colour = item.substr(dot + 1);
                    for (int b = 0; b < 5; ++b)
                        if (colour == kNames[b] && c >= 0 && c < 8)
                            s_script.push_back({std::stod(item.substr(0, colon)), uint64_t{1} << (5 * c + b)});
                }
            }
        }
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_start).count();
        for (const Press &p : s_script)
            if (t >= p.at && t < p.at + 0.3)
                bits |= p.bit;
#if defined(__ANDROID__)
        bits |= buzz::androidButtons();
#endif
        bits |= buzz::phoneButtons();
        return bits | buzz::g_controlButtons.load(std::memory_order_relaxed);
    }
    struct BuzzKeyboardInstaller
    {
        BuzzKeyboardInstaller() { ps2x::iop::g_buzzerButtons = &buzzKeyboardButtons; }
    } g_buzzKeyboardInstaller;
}
