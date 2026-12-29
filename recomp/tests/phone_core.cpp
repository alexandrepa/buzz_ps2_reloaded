// phone buzzers, pure helpers (phone_core.cpp). Prints the QR matrix of each argument (one line per row,
// 1 = dark) for run_phone_core.sh, which compares it with Python's qrcode; checks the WebSocket handshake and frames.
#include "phone/phone_core.h"

#include <cstdio>
#include <cstring>

int main(int argc, char **argv)
{
    int fails = 0;
    // RFC 6455, 1.3
    const std::string accept = buzz_phone::wsAccept("dGhlIHNhbXBsZSBub25jZQ==");
    if (accept != "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")
        std::fprintf(stderr, "FAIL wsAccept %s\n", accept.c_str()), ++fails;
    // RFC 6455, 5.7: a masked "Hello"
    std::string buf("\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58", 11);
    buzz_phone::WsFrame f;
    if (buzz_phone::wsParse(buf, f) != 1 || f.opcode != 1 || f.payload != "Hello" || !buf.empty())
        std::fprintf(stderr, "FAIL wsParse\n"), ++fails;
    std::string part("\x81\x85\x37\xfa", 4);
    if (buzz_phone::wsParse(part, f) != 0)
        std::fprintf(stderr, "FAIL wsParse partial\n"), ++fails;
    if (buzz_phone::wsFrame(1, "Hello") != std::string("\x81\x05Hello", 7))
        std::fprintf(stderr, "FAIL wsFrame\n"), ++fails;
    for (int i = 1; i < argc; ++i)
    {
        for (int mask = 0; mask < 8; ++mask) // every mask: the reference picks its own (quizzy's test_qr_code.gd)
        {
            for (const auto &row : buzz_phone::qrEncode(argv[i], mask))
            {
                for (bool v : row)
                    std::putchar(v ? '1' : '0');
                std::putchar('\n');
            }
            std::puts("--");
        }
        if (buzz_phone::qrEncode(argv[i]).empty())
            std::fprintf(stderr, "FAIL qrEncode %s\n", argv[i]), ++fails;
    }
    return fails ? 1 : 0;
}
