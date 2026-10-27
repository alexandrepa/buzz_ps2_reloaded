// buzz-native: IPU (MPEG image processing unit) emulation at register level.
//
// Buzz decodes its small animations (LED screen, animated portraits, backgrounds) by feeding MPEG-2 intra
// macroblock data to the IPU itself: toIPU DMA (channel 4) fills the input FIFO, FDEC peeks a header, IDEC
// decodes the macroblocks and converts them to RGB16/RGB32, fromIPU DMA (channel 3) reads the result back,
// one 16x16 macroblock (256 pixels in raster order) after the other. The runtime used to only store the IPU
// registers, so those textures stayed uninitialised.
//
// Implemented: BCLR, IDEC, FDEC, SETIQ, SETVQ (ignored), SETTH; BDEC/VDEC/CSC/PACK are logged once and treat
// as no-ops. Commands run to completion when written (CTRL.BUSY reads 0); IDEC's whole output is buffered until
// the fromIPU DMA drains it.
//
// IPU_CTRL bits as observed with Buzz's streams (they decode only this way): bit 22 selects the intra VLC table
// B.15 and quantiser_scale_code maps linearly (2*code) when bit 21 is clear. PCSX2's header names these bits
// IVF=21, QST=22; the data says the opposite, so the observed meaning is used.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

namespace buzz::ipu
{
    namespace
    {
        constexpr uint8_t kZigzag[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
                                         41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22,
                                         15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47,
                                         55, 62, 63};
        constexpr uint8_t kAlternate[64] = {0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18,
                                            3, 11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43, 51, 59, 20, 28, 5, 13, 6, 14,
                                            21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54,
                                            62, 39, 47, 55, 63};
        constexpr uint8_t kDefaultIntra[64] = {8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37,
                                               19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
                                               22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58,
                                               26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83};
        constexpr uint8_t kNonLinearQ[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22,
                                             24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};
        constexpr int kDither[4][4] = {{-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};

        // DCT coefficient VLCs (ISO 13818-2 tables B.14 and B.15): {code, length}, then run/level per index;
        // the last two entries are escape and end of block.
        constexpr int kRlCount = 111;
        constexpr uint16_t kTableB14[kRlCount + 2][2] = {
            {0x3, 2}, {0x4, 4}, {0x5, 5}, {0x6, 7}, {0x26, 8}, {0x21, 8}, {0xa, 10}, {0x1d, 12}, {0x18, 12},
            {0x13, 12}, {0x10, 12}, {0x1a, 13}, {0x19, 13}, {0x18, 13}, {0x17, 13}, {0x1f, 14}, {0x1e, 14},
            {0x1d, 14}, {0x1c, 14}, {0x1b, 14}, {0x1a, 14}, {0x19, 14}, {0x18, 14}, {0x17, 14}, {0x16, 14},
            {0x15, 14}, {0x14, 14}, {0x13, 14}, {0x12, 14}, {0x11, 14}, {0x10, 14}, {0x18, 15}, {0x17, 15},
            {0x16, 15}, {0x15, 15}, {0x14, 15}, {0x13, 15}, {0x12, 15}, {0x11, 15}, {0x10, 15}, {0x3, 3},
            {0x6, 6}, {0x25, 8}, {0xc, 10}, {0x1b, 12}, {0x16, 13}, {0x15, 13}, {0x1f, 15}, {0x1e, 15},
            {0x1d, 15}, {0x1c, 15}, {0x1b, 15}, {0x1a, 15}, {0x19, 15}, {0x13, 16}, {0x12, 16}, {0x11, 16},
            {0x10, 16}, {0x5, 4}, {0x4, 7}, {0xb, 10}, {0x14, 12}, {0x14, 13}, {0x7, 5}, {0x24, 8}, {0x1c, 12},
            {0x13, 13}, {0x6, 5}, {0xf, 10}, {0x12, 12}, {0x7, 6}, {0x9, 10}, {0x12, 13}, {0x5, 6}, {0x1e, 12},
            {0x14, 16}, {0x4, 6}, {0x15, 12}, {0x7, 7}, {0x11, 12}, {0x5, 7}, {0x11, 13}, {0x27, 8}, {0x10, 13},
            {0x23, 8}, {0x1a, 16}, {0x22, 8}, {0x19, 16}, {0x20, 8}, {0x18, 16}, {0xe, 10}, {0x17, 16}, {0xd, 10},
            {0x16, 16}, {0x8, 10}, {0x15, 16}, {0x1f, 12}, {0x1a, 12}, {0x19, 12}, {0x17, 12}, {0x16, 12},
            {0x1f, 13}, {0x1e, 13}, {0x1d, 13}, {0x1c, 13}, {0x1b, 13}, {0x1f, 16}, {0x1e, 16}, {0x1d, 16},
            {0x1c, 16}, {0x1b, 16}, {0x1, 6}, {0x2, 2}};
        constexpr uint16_t kTableB15[kRlCount + 2][2] = {
            {0x02, 2}, {0x06, 3}, {0x07, 4}, {0x1c, 5}, {0x1d, 5}, {0x05, 6}, {0x04, 6}, {0x7b, 7}, {0x7c, 7},
            {0x23, 8}, {0x22, 8}, {0xfa, 8}, {0xfb, 8}, {0xfe, 8}, {0xff, 8}, {0x1f, 14}, {0x1e, 14}, {0x1d, 14},
            {0x1c, 14}, {0x1b, 14}, {0x1a, 14}, {0x19, 14}, {0x18, 14}, {0x17, 14}, {0x16, 14}, {0x15, 14},
            {0x14, 14}, {0x13, 14}, {0x12, 14}, {0x11, 14}, {0x10, 14}, {0x18, 15}, {0x17, 15}, {0x16, 15},
            {0x15, 15}, {0x14, 15}, {0x13, 15}, {0x12, 15}, {0x11, 15}, {0x10, 15}, {0x02, 3}, {0x06, 5},
            {0x79, 7}, {0x27, 8}, {0x20, 8}, {0x16, 13}, {0x15, 13}, {0x1f, 15}, {0x1e, 15}, {0x1d, 15},
            {0x1c, 15}, {0x1b, 15}, {0x1a, 15}, {0x19, 15}, {0x13, 16}, {0x12, 16}, {0x11, 16}, {0x10, 16},
            {0x05, 5}, {0x07, 7}, {0xfc, 8}, {0x0c, 10}, {0x14, 13}, {0x07, 5}, {0x26, 8}, {0x1c, 12}, {0x13, 13},
            {0x06, 6}, {0xfd, 8}, {0x12, 12}, {0x07, 6}, {0x04, 9}, {0x12, 13}, {0x06, 7}, {0x1e, 12}, {0x14, 16},
            {0x04, 7}, {0x15, 12}, {0x05, 7}, {0x11, 12}, {0x78, 7}, {0x11, 13}, {0x7a, 7}, {0x10, 13}, {0x21, 8},
            {0x1a, 16}, {0x25, 8}, {0x19, 16}, {0x24, 8}, {0x18, 16}, {0x05, 9}, {0x17, 16}, {0x07, 9}, {0x16, 16},
            {0x0d, 10}, {0x15, 16}, {0x1f, 12}, {0x1a, 12}, {0x19, 12}, {0x17, 12}, {0x16, 12}, {0x1f, 13},
            {0x1e, 13}, {0x1d, 13}, {0x1c, 13}, {0x1b, 13}, {0x1f, 16}, {0x1e, 16}, {0x1d, 16}, {0x1c, 16},
            {0x1b, 16}, {0x01, 6}, {0x06, 4}};
        constexpr int8_t kLevel[kRlCount] = {
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28,
            29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
            17, 18, 1, 2, 3, 4, 5, 1, 2, 3, 4, 1, 2, 3, 1, 2, 3, 1, 2, 3, 1, 2, 1, 2, 1, 2, 1, 2,
            1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
        constexpr int8_t kRun[kRlCount] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 3, 3, 3, 3, 4,
            4, 4, 5, 5, 5, 6, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16, 17,
            18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
        constexpr uint16_t kDcLumCode[12] = {0x4, 0x0, 0x1, 0x5, 0x6, 0xe, 0x1e, 0x3e, 0x7e, 0xfe, 0x1fe, 0x1ff};
        constexpr uint8_t kDcLumBits[12] = {3, 2, 2, 3, 3, 4, 5, 6, 7, 8, 9, 9};
        constexpr uint16_t kDcChrCode[12] = {0x0, 0x1, 0x2, 0x6, 0xe, 0x1e, 0x3e, 0x7e, 0xfe, 0x1fe, 0x3fe, 0x3ff};
        constexpr uint8_t kDcChrBits[12] = {2, 2, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10};
        constexpr uint8_t kMbaCode[33][2] = {{0x1, 1}, {0x3, 3}, {0x2, 3}, {0x3, 4}, {0x2, 4}, {0x3, 5}, {0x2, 5},
                                             {0x7, 7}, {0x6, 7}, {0xb, 8}, {0xa, 8}, {0x9, 8}, {0x8, 8}, {0x7, 8},
                                             {0x6, 8}, {0x17, 10}, {0x16, 10}, {0x15, 10}, {0x14, 10}, {0x13, 10},
                                             {0x12, 10}, {0x23, 11}, {0x22, 11}, {0x21, 11}, {0x20, 11}, {0x1f, 11},
                                             {0x1e, 11}, {0x1d, 11}, {0x1c, 11}, {0x1b, 11}, {0x1a, 11}, {0x19, 11},
                                             {0x18, 11}};

        // Lookup tables indexed by the next 16 bits: value = index + 1 and length, 0 = no code
        struct Vlc16
        {
            std::vector<uint16_t> symbol; // index + 1
            std::vector<uint8_t> length;
            template <size_t N>
            void build(const uint16_t (&table)[N][2])
            {
                symbol.assign(1u << 16, 0);
                length.assign(1u << 16, 0);
                for (size_t i = 0; i < N; ++i)
                {
                    const uint32_t code = table[i][0], bits = table[i][1];
                    const uint32_t first = code << (16u - bits), count = 1u << (16u - bits);
                    for (uint32_t k = 0; k < count; ++k)
                    {
                        symbol[first + k] = static_cast<uint16_t>(i + 1u);
                        length[first + k] = static_cast<uint8_t>(bits);
                    }
                }
            }
        };

        struct Ipu
        {
            std::mutex mutex;
            std::vector<uint8_t> input; // bitstream bytes (FIFO order)
            size_t bitPos = 0;          // read position in input, in bits
            std::deque<uint8_t> output;
            uint32_t cmdData = 0;
            uint32_t ctrl = 0;
            uint32_t th0 = 0, th1 = 0;
            std::array<uint8_t, 64> intraMatrix{}; // raster order
            std::array<uint8_t, 64> nonIntraMatrix{};
            Vlc16 b14, b15, mba;
            float cosTable[8][8];
            bool logged[16] = {};

            Ipu()
            {
                b14.build(kTableB14);
                b15.build(kTableB15);
                uint16_t mbaTable[33][2];
                for (int i = 0; i < 33; ++i)
                {
                    mbaTable[i][0] = kMbaCode[i][0];
                    mbaTable[i][1] = kMbaCode[i][1];
                }
                mba.build(mbaTable);
                std::memcpy(intraMatrix.data(), kDefaultIntra, 64);
                nonIntraMatrix.fill(16);
                for (int x = 0; x < 8; ++x)
                    for (int u = 0; u < 8; ++u)
                        cosTable[x][u] = static_cast<float>((u == 0 ? std::sqrt(0.5) : 1.0) *
                                                            std::cos((2 * x + 1) * u * M_PI / 16.0) / 2.0);
            }

            uint32_t peek(uint32_t bits) const
            {
                uint64_t value = 0;
                for (uint32_t i = 0; i < bits; ++i)
                {
                    const size_t bit = bitPos + i;
                    const size_t byte = bit >> 3;
                    const uint32_t b = byte < input.size() ? (input[byte] >> (7u - (bit & 7u))) & 1u : 0u;
                    value = (value << 1) | b;
                }
                return static_cast<uint32_t>(value);
            }
            uint32_t peek16() const
            {
                const size_t byte = bitPos >> 3;
                uint32_t window = 0;
                for (size_t i = 0; i < 4; ++i)
                    window = (window << 8) | (byte + i < input.size() ? input[byte + i] : 0u);
                return (window << (bitPos & 7u)) >> 16;
            }
            uint32_t get(uint32_t bits)
            {
                const uint32_t value = peek(bits);
                bitPos += bits;
                return value;
            }
            size_t bitsLeft() const { return input.size() * 8u > bitPos ? input.size() * 8u - bitPos : 0u; }
            int vlc(const Vlc16 &table)
            {
                const uint32_t window = peek16();
                const uint16_t symbol = table.symbol[window];
                if (symbol == 0u)
                    return -1;
                bitPos += table.length[window];
                return symbol - 1;
            }
            int dcSize(bool luma)
            {
                const uint16_t *codes = luma ? kDcLumCode : kDcChrCode;
                const uint8_t *bits = luma ? kDcLumBits : kDcChrBits;
                for (int size = 0; size < 12; ++size)
                    if (peek(bits[size]) == codes[size])
                    {
                        bitPos += bits[size];
                        return size;
                    }
                return -1;
            }
            void compact()
            {
                const size_t bytes = bitPos >> 3;
                if (bytes > 65536u)
                {
                    input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(bytes));
                    bitPos -= bytes * 8u;
                }
            }

            void idct(const int *coefficients, uint8_t *out, int stride)
            {
                float tmp[64];
                for (int v = 0; v < 8; ++v) // rows: inverse transform along u
                    for (int x = 0; x < 8; ++x)
                    {
                        float sum = 0.0f;
                        for (int u = 0; u < 8; ++u)
                            sum += cosTable[x][u] * static_cast<float>(coefficients[v * 8 + u]);
                        tmp[v * 8 + x] = sum;
                    }
                for (int x = 0; x < 8; ++x)
                    for (int y = 0; y < 8; ++y)
                    {
                        float sum = 0.0f;
                        for (int v = 0; v < 8; ++v)
                            sum += cosTable[y][v] * tmp[v * 8 + x];
                        const int value = static_cast<int>(std::floor(sum + 0.5f));
                        out[y * stride + x] = static_cast<uint8_t>(std::clamp(value, 0, 255));
                    }
            }

            // One intra block into coefficients; false on a bitstream error
            bool block(int *coefficients, int component, int &predictor, int quantiser, bool mpeg1, bool b15Table,
                       bool alternate, int dcShift)
            {
                std::memset(coefficients, 0, 64 * sizeof(int));
                const int size = dcSize(component == 0);
                if (size < 0)
                    return false;
                int diff = 0;
                if (size > 0)
                {
                    const int value = static_cast<int>(get(static_cast<uint32_t>(size)));
                    diff = value >= (1 << (size - 1)) ? value : value - ((1 << size) - 1);
                }
                predictor += diff;
                coefficients[0] = predictor << dcShift;
                int sum = coefficients[0];
                const uint8_t *scan = alternate ? kAlternate : kZigzag;
                const Vlc16 &table = b15Table ? b15 : b14;
                for (int i = 1;; ++i)
                {
                    int run = 0, level = 0;
                    const int symbol = vlc(table);
                    if (symbol < 0)
                        return false;
                    if (symbol == kRlCount + 1) // end of block
                        break;
                    if (symbol == kRlCount) // escape
                    {
                        run = static_cast<int>(get(6));
                        if (mpeg1)
                        {
                            level = static_cast<int>(get(8));
                            if (level == 0)
                                level = static_cast<int>(get(8));
                            else if (level == 128)
                                level = static_cast<int>(get(8)) - 256;
                            else if (level > 128)
                                level -= 256;
                        }
                        else
                        {
                            level = static_cast<int>(get(12));
                            if (level >= 2048)
                                level -= 4096;
                        }
                    }
                    else
                    {
                        run = kRun[symbol];
                        level = kLevel[symbol];
                        if (get(1))
                            level = -level;
                    }
                    i += run;
                    if (i > 63)
                        return false;
                    const int position = scan[i];
                    int value = std::abs(level) * quantiser * intraMatrix[position];
                    value = mpeg1 ? ((value >> 3) - 1) | 1 : (value * 2) / 32;
                    if (mpeg1 && value == 0)
                        value = 0;
                    if (level < 0)
                        value = -value;
                    value = std::clamp(value, -2048, 2047);
                    coefficients[position] = value;
                    sum += value;
                }
                if (!mpeg1 && (sum & 1) == 0)
                    coefficients[63] ^= 1;
                return true;
            }

            void idec(uint32_t command)
            {
                bitPos += command & 0x3Fu; // FB
                int quantiserCode = static_cast<int>((command >> 16) & 0x1Fu);
                const bool fieldDctFlag = (command >> 24) & 1u; // DTD
                const bool dither = (command >> 26) & 1u;        // DTE
                const bool rgb16 = (command >> 27) & 1u;         // OFM
                const int idp = static_cast<int>((ctrl >> 16) & 3u);
                const bool alternate = (ctrl >> 20) & 1u;
                const bool nonLinear = (ctrl >> 21) & 1u;
                const bool b15Table = (ctrl >> 22) & 1u;
                const bool mpeg1 = (ctrl >> 23) & 1u;
                const auto scale = [&](int code) { return nonLinear ? kNonLinearQ[code & 31] : (code & 31) * 2; };
                int quantiser = scale(quantiserCode);
                const int dcReset = 1 << (7 + idp);
                int predictor[3] = {dcReset, dcReset, dcReset};
                const int dcShift = 3 - idp;
                bool error = false;
                int macroblocks = 0;
                alignas(16) int coefficients[64];
                uint8_t yPlane[16 * 16], cb[8 * 8], cr[8 * 8];
                while (bitsLeft() > 0u)
                {
                    bool quant = false;
                    if (peek(1))
                        get(1);
                    else if (peek(2) == 1u)
                    {
                        get(2);
                        quant = true;
                    }
                    else
                    {
                        error = true;
                        break;
                    }
                    bool fieldDct = false;
                    if (fieldDctFlag)
                        fieldDct = get(1) != 0u;
                    if (quant)
                    {
                        quantiserCode = static_cast<int>(get(5));
                        quantiser = scale(quantiserCode);
                    }
                    for (int b = 0; b < 6 && !error; ++b)
                    {
                        const int component = b < 4 ? 0 : b - 3;
                        if (!block(coefficients, component, predictor[component], quantiser, mpeg1, b15Table, alternate,
                                   dcShift))
                        {
                            error = true;
                            break;
                        }
                        if (b < 4)
                        {
                            const int bx = (b & 1) * 8;
                            if (fieldDct)
                                idct(coefficients, yPlane + (b >> 1) * 16 + bx, 32); // interleaved rows
                            else
                                idct(coefficients, yPlane + (b >> 1) * 8 * 16 + bx, 16);
                        }
                        else
                            idct(coefficients, b == 4 ? cb : cr, 8);
                    }
                    if (error)
                        break;
                    emit(yPlane, cb, cr, rgb16, dither);
                    ++macroblocks;
                    if (peek(23) == 0u) // start code: end of the picture data
                    {
                        ctrl |= 1u << 15; // SCD
                        break;
                    }
                    int increment = 0;
                    for (;;)
                    {
                        const uint32_t code11 = peek(11);
                        if (code11 == 0x8u) // escape: +33
                        {
                            get(11);
                            increment += 33;
                            continue;
                        }
                        if (code11 == 0xFu) // stuffing
                        {
                            get(11);
                            continue;
                        }
                        const int symbol = vlc(mba);
                        if (symbol < 0)
                        {
                            error = true;
                            break;
                        }
                        increment += symbol + 1;
                        break;
                    }
                    if (error)
                        break;
                    if (increment > 1)
                    {
                        predictor[0] = predictor[1] = predictor[2] = dcReset;
                    }
                }
                if (error)
                    ctrl |= 1u << 14; // ECD
                static int s_logs = 0;
                if (std::getenv("PS2X_IPU_LOG") && s_logs++ < 100000)
                    std::fprintf(stderr, "[ipu] IDEC 0x%08x ctrl=0x%08x: %d macroblocks%s, %zu bits left\n", command, ctrl,
                                 macroblocks, error ? " (error)" : "", bitsLeft());
                compact();
            }

            void emit(const uint8_t *yPlane, const uint8_t *cb, const uint8_t *cr, bool rgb16, bool dither)
            {
                for (int y = 0; y < 16; ++y)
                    for (int x = 0; x < 16; ++x)
                    {
                        const int Y = yPlane[y * 16 + x];
                        const int Cb = cb[(y >> 1) * 8 + (x >> 1)] - 128;
                        const int Cr = cr[(y >> 1) * 8 + (x >> 1)] - 128;
                        const int lum = std::max(Y - 16, 0) * 0x95;
                        int r = (lum + 0xCC * Cr) >> 7;
                        int g = (lum - 0x68 * Cr - 0x32 * Cb) >> 7;
                        int b = (lum + 0x102 * Cb) >> 7;
                        r = std::clamp(r, 0, 255);
                        g = std::clamp(g, 0, 255);
                        b = std::clamp(b, 0, 255);
                        const bool belowTh0 = r < static_cast<int>(th0) && g < static_cast<int>(th0) && b < static_cast<int>(th0);
                        const bool belowTh1 = r < static_cast<int>(th1) && g < static_cast<int>(th1) && b < static_cast<int>(th1);
                        if (rgb16)
                        {
                            if (dither)
                            {
                                const int d = kDither[y & 3][x & 3];
                                r = std::clamp(r + d, 0, 255);
                                g = std::clamp(g + d, 0, 255);
                                b = std::clamp(b + d, 0, 255);
                            }
                            uint16_t pixel = static_cast<uint16_t>((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
                            if (belowTh0)
                                pixel = 0;
                            else if (belowTh1)
                                // RGB16's A bit encodes the intermediate
                                // threshold (RGB32 A=0x40), not full A=0x80.
                                pixel |= 0x8000u;
                            output.push_back(static_cast<uint8_t>(pixel));
                            output.push_back(static_cast<uint8_t>(pixel >> 8));
                        }
                        else
                        {
                            uint8_t alpha = 0x80;
                            if (belowTh0)
                                r = g = b = alpha = 0;
                            else if (belowTh1)
                                alpha = 0x40;
                            output.push_back(static_cast<uint8_t>(r));
                            output.push_back(static_cast<uint8_t>(g));
                            output.push_back(static_cast<uint8_t>(b));
                            output.push_back(alpha);
                        }
                    }
            }

            void command(uint32_t value)
            {
                const uint32_t code = value >> 28;
                switch (code)
                {
                case 0: // BCLR
                    input.clear();
                    bitPos = value & 0x7Fu;
                    break;
                case 1: // IDEC
                    ctrl &= ~((1u << 14) | (1u << 15));
                    idec(value);
                    break;
                case 4: // FDEC
                    bitPos += value & 0x3Fu;
                    cmdData = peek(32);
                    break;
                case 5: // SETIQ: 64 bytes in scan order
                {
                    bitPos += value & 0x3Fu;
                    std::array<uint8_t, 64> &matrix = ((value >> 27) & 1u) ? nonIntraMatrix : intraMatrix;
                    for (int i = 0; i < 64; ++i)
                        matrix[kZigzag[i]] = static_cast<uint8_t>(get(8));
                    break;
                }
                case 6: // SETVQ: 32 bytes of VQ CLUT (unused by IDEC)
                    bitPos += 256u;
                    break;
                case 9: // SETTH
                    th0 = value & 0x1FFu;
                    th1 = (value >> 16) & 0x1FFu;
                    break;
                default:
                    if (!logged[code])
                    {
                        logged[code] = true;
                        std::fprintf(stderr, "[ipu] unsupported command 0x%08x\n", value);
                    }
                    break;
                }
            }
        };

        Ipu &ipu()
        {
            static Ipu s_ipu;
            return s_ipu;
        }
    }

    void writeCommand(uint32_t value)
    {
        Ipu &state = ipu();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.command(value);
    }

    void writeControl(uint32_t value)
    {
        Ipu &state = ipu();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (value & (1u << 30)) // RST
        {
            state.input.clear();
            state.bitPos = 0;
            state.output.clear();
            state.cmdData = 0;
            state.ctrl = 0;
        }
        state.ctrl = (state.ctrl & 0x0000C000u) | (value & 0x0FFF0000u); // keep ECD/SCD, take IDP..PCT
    }

    uint32_t readRegister(uint32_t address)
    {
        Ipu &state = ipu();
        std::lock_guard<std::mutex> lock(state.mutex);
        switch (address)
        {
        case 0x10002000u: // CMD: data of the last FDEC/VDEC
            return state.cmdData;
        case 0x10002004u: // CMD upper word: BUSY (never, commands complete when written)
            return 0u;
        case 0x10002010u: // CTRL: IFC/OFC from the buffers, never busy
        {
            const uint32_t ifc = static_cast<uint32_t>(std::min<size_t>(8u, (state.bitsLeft() + 127u) / 128u));
            const uint32_t ofc = static_cast<uint32_t>(std::min<size_t>(8u, (state.output.size() + 15u) / 16u));
            return (state.ctrl & ~0x800000FFu) | ifc | (ofc << 4);
        }
        case 0x10002020u: // BP: bit position in the current qword, FIFO qwords
        {
            const uint32_t ifc = static_cast<uint32_t>(std::min<size_t>(8u, state.bitsLeft() / 128u));
            return static_cast<uint32_t>(state.bitPos & 127u) | (ifc << 8);
        }
        case 0x10002030u: // TOP: next 32 bits
            return state.peek(32);
        case 0x10002034u:
            return 0u;
        default:
            return 0u;
        }
    }

    void pushInput(const uint8_t *data, size_t bytes)
    {
        Ipu &state = ipu();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.input.insert(state.input.end(), data, data + bytes);
    }

    size_t popOutput(uint8_t *dst, size_t bytes)
    {
        Ipu &state = ipu();
        std::lock_guard<std::mutex> lock(state.mutex);
        const size_t count = std::min(bytes, state.output.size());
        std::copy(state.output.begin(), state.output.begin() + static_cast<std::ptrdiff_t>(count), dst);
        state.output.erase(state.output.begin(), state.output.begin() + static_cast<std::ptrdiff_t>(count));
        return count;
    }

    // sceIpuInit's tables: the default MPEG intra matrix and a flat non-intra one, threshold 0
    void loadDefaultTables()
    {
        Ipu &state = ipu();
        std::lock_guard<std::mutex> lock(state.mutex);
        std::memcpy(state.intraMatrix.data(), kDefaultIntra, 64);
        state.nonIntraMatrix.fill(16);
        state.th0 = state.th1 = 0;
        state.input.clear();
        state.bitPos = 0;
        state.output.clear();
    }
}
