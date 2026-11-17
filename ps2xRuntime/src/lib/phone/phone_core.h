// buzz-native: pure helpers of the phone buzzers (phone_server.cpp): QR code of the join address, WebSocket handshake
// (SHA-1, base64) and frame parsing. No socket and no raylib here, so tests/phone_core.cpp checks them alone.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace buzz_phone
{
    // QR code of `text` (byte mode, level M, versions 1 to 6: up to 106 bytes), rows of modules (true = dark), no
    // quiet zone; empty when the text does not fit. Port of quizzy's scripts/presentation/qr_code.gd, which matches
    // Python's `qrcode` bit for bit (tests/run_phone_core.sh checks this port the same way).
    // `mask` 0..7 forces the mask pattern (tests), -1 picks the lowest penalty as the standard says.
    std::vector<std::vector<bool>> qrEncode(const std::string &text, int mask = -1);

    std::string base64(const uint8_t *data, size_t size);
    void sha1(const uint8_t *data, size_t size, uint8_t out[20]);
    // Sec-WebSocket-Accept for a Sec-WebSocket-Key (RFC 6455, 4.2.2)
    std::string wsAccept(const std::string &key);

    struct WsFrame
    {
        int opcode = 0;          // 1 text, 2 binary, 8 close, 9 ping, 10 pong
        bool fin = true;
        std::string payload;     // unmasked
    };
    // One frame from the front of `buf` (removed on success). 1: a frame, 0: incomplete, -1: protocol error.
    int wsParse(std::string &buf, WsFrame &frame);
    // An unmasked server frame
    std::string wsFrame(int opcode, const std::string &payload);
}
