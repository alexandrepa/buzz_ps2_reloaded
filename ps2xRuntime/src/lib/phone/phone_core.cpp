// buzz-native: pure helpers of the phone buzzers (see phone_core.h).
#include "phone_core.h"

#include <array>
#include <cstdlib>
#include <cstring>

namespace buzz_phone
{
    namespace
    {
        // ---- QR code (port of quizzy's qr_code.gd: byte mode, level M, versions 1 to 6) ----
        // per version: size, data codewords per block, ecc codewords per block, blocks
        constexpr int kVersions[6][4] = {{21, 16, 10, 1}, {25, 28, 16, 1}, {29, 44, 26, 1},
                                         {33, 32, 18, 2}, {37, 43, 24, 2}, {41, 27, 16, 4}};
        constexpr int kAlign[6] = {0, 18, 22, 26, 30, 34}; // second alignment centre (the first is 6), none for v1

        using Grid = std::vector<std::vector<int>>;

        struct Gf
        {
            int exp[512];
            int log[256];
            Gf()
            {
                int x = 1;
                for (int i = 0; i < 255; ++i)
                {
                    exp[i] = x;
                    log[x] = i;
                    x <<= 1;
                    if (x & 0x100)
                        x ^= 0x11D;
                }
                for (int i = 255; i < 512; ++i)
                    exp[i] = exp[i - 255];
            }
            int mul(int a, int b) const { return (a == 0 || b == 0) ? 0 : exp[log[a] + log[b]]; }
        };
        const Gf &gf()
        {
            static const Gf g;
            return g;
        }

        std::vector<uint8_t> reedSolomon(const std::vector<uint8_t> &data, int eccCount)
        {
            const Gf &g = gf();
            std::vector<int> poly{1}; // ascending degree
            for (int i = 0; i < eccCount; ++i)
            {
                std::vector<int> next(poly.size() + 1, 0);
                for (size_t j = 0; j < poly.size(); ++j)
                {
                    next[j] ^= g.mul(poly[j], g.exp[i]);
                    next[j + 1] ^= poly[j];
                }
                poly = next;
            }
            std::vector<int> divisor;
            for (int i = static_cast<int>(poly.size()) - 2; i >= 0; --i)
                divisor.push_back(poly[i]);
            std::vector<int> rem(eccCount, 0);
            for (uint8_t byte : data)
            {
                const int factor = byte ^ rem[0];
                for (int i = 0; i + 1 < eccCount; ++i)
                    rem[i] = rem[i + 1];
                rem[eccCount - 1] = 0;
                for (int i = 0; i < eccCount; ++i)
                    rem[i] ^= g.mul(divisor[i], factor);
            }
            return std::vector<uint8_t>(rem.begin(), rem.end());
        }

        std::vector<uint8_t> codewords(const std::string &text, int version)
        {
            const int *e = kVersions[version - 1];
            const int perBlock = e[1], ecc = e[2], blocks = e[3], total = perBlock * blocks;
            const size_t n = text.size();
            std::vector<uint8_t> bits;
            bits.push_back(static_cast<uint8_t>(0x40 | (n >> 4)));
            bits.push_back(static_cast<uint8_t>((n & 0x0F) << 4));
            for (size_t i = 0; i < n; ++i)
            {
                const uint8_t c = static_cast<uint8_t>(text[i]);
                bits.back() |= c >> 4;
                bits.push_back(static_cast<uint8_t>((c & 0x0F) << 4));
            }
            const size_t padStart = bits.size();
            bits.resize(total);
            for (size_t i = padStart; i < static_cast<size_t>(total); ++i)
                bits[i] = ((i - padStart) % 2 == 0) ? 0xEC : 0x11;
            std::vector<std::vector<uint8_t>> dataBlocks, eccBlocks;
            for (int b = 0; b < blocks; ++b)
            {
                dataBlocks.emplace_back(bits.begin() + b * perBlock, bits.begin() + (b + 1) * perBlock);
                eccBlocks.push_back(reedSolomon(dataBlocks.back(), ecc));
            }
            std::vector<uint8_t> out;
            for (int i = 0; i < perBlock; ++i)
                for (int b = 0; b < blocks; ++b)
                    out.push_back(dataBlocks[b][i]);
            for (int i = 0; i < ecc; ++i)
                for (int b = 0; b < blocks; ++b)
                    out.push_back(eccBlocks[b][i]);
            return out;
        }

        bool maskAt(int mask, int x, int y)
        {
            switch (mask)
            {
            case 0: return (x + y) % 2 == 0;
            case 1: return y % 2 == 0;
            case 2: return x % 3 == 0;
            case 3: return (x + y) % 3 == 0;
            case 4: return (y / 2 + x / 3) % 2 == 0;
            case 5: return (x * y) % 2 + (x * y) % 3 == 0;
            case 6: return ((x * y) % 2 + (x * y) % 3) % 2 == 0;
            default: return ((x + y) % 2 + (x * y) % 3) % 2 == 0;
            }
        }

        Grid buildMatrix(const std::vector<uint8_t> &cw, int version, int mask)
        {
            const int size = kVersions[version - 1][0];
            Grid grid(size, std::vector<int>(size, 0)), res(size, std::vector<int>(size, 0));
            const int corners[3][2] = {{0, 0}, {size - 7, 0}, {0, size - 7}};
            for (const auto &c : corners)
                for (int y = -1; y < 8; ++y)
                    for (int x = -1; x < 8; ++x)
                    {
                        const int px = c[0] + x, py = c[1] + y;
                        if (px < 0 || py < 0 || px >= size || py >= size)
                            continue;
                        const bool dark = (x >= 0 && x <= 6 && (y == 0 || y == 6)) || (y >= 0 && y <= 6 && (x == 0 || x == 6)) ||
                                          (x >= 2 && x <= 4 && y >= 2 && y <= 4);
                        grid[py][px] = dark;
                        res[py][px] = 1;
                    }
            for (int i = 8; i < size - 8; ++i)
            {
                const int dark = i % 2 == 0;
                if (!res[6][i])
                    grid[6][i] = dark, res[6][i] = 1;
                if (!res[i][6])
                    grid[i][6] = dark, res[i][6] = 1;
            }
            if (kAlign[version - 1])
            {
                const int centres[2] = {6, kAlign[version - 1]};
                for (int cy : centres)
                    for (int cx : centres)
                    {
                        if (res[cy][cx])
                            continue;
                        for (int y = -2; y <= 2; ++y)
                            for (int x = -2; x <= 2; ++x)
                            {
                                grid[cy + y][cx + x] = std::abs(x) == 2 || std::abs(y) == 2 || (x == 0 && y == 0);
                                res[cy + y][cx + x] = 1;
                            }
                    }
            }
            grid[size - 8][8] = 1;
            res[size - 8][8] = 1;
            for (int i = 0; i < 9; ++i)
                res[8][i] = res[i][8] = 1;
            for (int i = 0; i < 8; ++i)
                res[8][size - 1 - i] = res[size - 1 - i][8] = 1;
            // data: zigzag from the bottom right, two columns at a time, skipping the timing column
            size_t bit = 0;
            const size_t totalBits = cw.size() * 8;
            bool upward = true;
            for (int col = size - 1; col > 0; col -= 2)
            {
                if (col == 6)
                    col = 5;
                for (int i = 0; i < size; ++i)
                {
                    const int y = upward ? size - 1 - i : i;
                    for (int dx = 0; dx < 2; ++dx)
                    {
                        const int x = col - dx;
                        if (res[y][x])
                            continue;
                        int v = 0;
                        if (bit < totalBits)
                        {
                            v = (cw[bit >> 3] >> (7 - (bit & 7))) & 1;
                            ++bit;
                        }
                        if (maskAt(mask, x, y))
                            v ^= 1;
                        grid[y][x] = v;
                    }
                }
                upward = !upward;
            }
            // format: level M (00) and the mask, BCH, XOR 0x5412, written twice
            const int value = (0 << 3) | mask;
            int bch = value << 10;
            for (int i = 4; i >= 0; --i)
                if (bch & (1 << (i + 10)))
                    bch ^= 0x537 << i;
            const int bits = ((value << 10) | bch) ^ 0x5412;
            for (int i = 0; i < 15; ++i)
            {
                const int b = (bits >> i) & 1;
                if (i < 6)
                    grid[i][8] = b;
                else if (i == 6)
                    grid[7][8] = b;
                else if (i == 7)
                    grid[8][8] = b;
                else if (i == 8)
                    grid[8][7] = b;
                else
                    grid[8][14 - i] = b;
                if (i < 8)
                    grid[8][size - 1 - i] = b;
                else
                    grid[size - 15 + i][8] = b;
            }
            return grid;
        }

        int penalty(const Grid &g)
        {
            const int size = static_cast<int>(g.size());
            int score = 0;
            for (int pass = 0; pass < 2; ++pass)
                for (int a = 0; a < size; ++a)
                {
                    int run = 1, prev = -1;
                    for (int b = 0; b < size; ++b)
                    {
                        const int v = pass == 0 ? g[a][b] : g[b][a];
                        if (v == prev)
                            ++run;
                        else
                        {
                            if (run >= 5)
                                score += 3 + (run - 5);
                            run = 1;
                            prev = v;
                        }
                    }
                    if (run >= 5)
                        score += 3 + (run - 5);
                }
            for (int y = 0; y + 1 < size; ++y)
                for (int x = 0; x + 1 < size; ++x)
                {
                    const int v = g[y][x];
                    if (g[y][x + 1] == v && g[y + 1][x] == v && g[y + 1][x + 1] == v)
                        score += 3;
                }
            static const int kT[11] = {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0};
            static const int kR[11] = {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1};
            for (int a = 0; a < size; ++a)
                for (int b = 0; b + 10 < size; ++b)
                {
                    bool rm = true, cm = true, rr = true, cr = true;
                    for (int k = 0; k < 11; ++k)
                    {
                        rm &= g[a][b + k] == kT[k];
                        cm &= g[b + k][a] == kT[k];
                        rr &= g[a][b + k] == kR[k];
                        cr &= g[b + k][a] == kR[k];
                    }
                    score += 40 * (rm + cm + rr + cr);
                }
            int dark = 0;
            for (const auto &row : g)
                for (int v : row)
                    dark += v;
            const int percent = dark * 100 / (size * size);
            score += (std::abs(percent - 50) / 5) * 10;
            return score;
        }
    }

    std::vector<std::vector<bool>> qrEncode(const std::string &text, int forcedMask)
    {
        int version = -1;
        for (int i = 0; i < 6; ++i)
            if (static_cast<int>(text.size()) <= kVersions[i][1] * kVersions[i][3] - 2)
            {
                version = i + 1;
                break;
            }
        if (version < 0)
            return {};
        const std::vector<uint8_t> cw = codewords(text, version);
        Grid best;
        int bestPenalty = -1;
        for (int mask = 0; mask < 8; ++mask)
        {
            if (forcedMask >= 0 && mask != forcedMask)
                continue;
            Grid g = buildMatrix(cw, version, mask);
            const int p = penalty(g);
            if (bestPenalty < 0 || p < bestPenalty)
            {
                bestPenalty = p;
                best = std::move(g);
            }
        }
        std::vector<std::vector<bool>> out(best.size());
        for (size_t y = 0; y < best.size(); ++y)
            for (int v : best[y])
                out[y].push_back(v != 0);
        return out;
    }

    std::string base64(const uint8_t *data, size_t size)
    {
        static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        for (size_t i = 0; i < size; i += 3)
        {
            const uint32_t v = (uint32_t(data[i]) << 16) | (i + 1 < size ? uint32_t(data[i + 1]) << 8 : 0u) |
                               (i + 2 < size ? uint32_t(data[i + 2]) : 0u);
            out += kAlphabet[(v >> 18) & 63];
            out += kAlphabet[(v >> 12) & 63];
            out += i + 1 < size ? kAlphabet[(v >> 6) & 63] : '=';
            out += i + 2 < size ? kAlphabet[v & 63] : '=';
        }
        return out;
    }

    void sha1(const uint8_t *data, size_t size, uint8_t out[20])
    {
        uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
        std::vector<uint8_t> msg(data, data + size);
        const uint64_t bitLen = static_cast<uint64_t>(size) * 8u;
        msg.push_back(0x80);
        while (msg.size() % 64 != 56)
            msg.push_back(0);
        for (int i = 7; i >= 0; --i)
            msg.push_back(static_cast<uint8_t>(bitLen >> (8 * i)));
        auto rol = [](uint32_t v, int s) { return (v << s) | (v >> (32 - s)); };
        for (size_t off = 0; off < msg.size(); off += 64)
        {
            uint32_t w[80];
            for (int i = 0; i < 16; ++i)
                w[i] = (uint32_t(msg[off + 4 * i]) << 24) | (uint32_t(msg[off + 4 * i + 1]) << 16) |
                       (uint32_t(msg[off + 4 * i + 2]) << 8) | uint32_t(msg[off + 4 * i + 3]);
            for (int i = 16; i < 80; ++i)
                w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
            uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
            for (int i = 0; i < 80; ++i)
            {
                uint32_t f, k;
                if (i < 20)
                    f = (b & c) | (~b & d), k = 0x5A827999u;
                else if (i < 40)
                    f = b ^ c ^ d, k = 0x6ED9EBA1u;
                else if (i < 60)
                    f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
                else
                    f = b ^ c ^ d, k = 0xCA62C1D6u;
                const uint32_t t = rol(a, 5) + f + e + k + w[i];
                e = d;
                d = c;
                c = rol(b, 30);
                b = a;
                a = t;
            }
            h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
        }
        for (int i = 0; i < 5; ++i)
            for (int j = 0; j < 4; ++j)
                out[4 * i + j] = static_cast<uint8_t>(h[i] >> (24 - 8 * j));
    }

    std::string wsAccept(const std::string &key)
    {
        const std::string s = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        uint8_t digest[20];
        sha1(reinterpret_cast<const uint8_t *>(s.data()), s.size(), digest);
        return base64(digest, sizeof(digest));
    }

    int wsParse(std::string &buf, WsFrame &frame)
    {
        if (buf.size() < 2)
            return 0;
        const uint8_t b0 = static_cast<uint8_t>(buf[0]), b1 = static_cast<uint8_t>(buf[1]);
        const bool masked = (b1 & 0x80) != 0;
        uint64_t len = b1 & 0x7F;
        size_t pos = 2;
        if (len == 126)
        {
            if (buf.size() < 4)
                return 0;
            len = (uint64_t(uint8_t(buf[2])) << 8) | uint8_t(buf[3]);
            pos = 4;
        }
        else if (len == 127)
            return -1; // nothing this page sends is that long
        if (!masked || len > 4096)
            return -1; // RFC 6455 5.1: a client always masks
        if (buf.size() < pos + 4 + len)
            return 0;
        const uint8_t *mask = reinterpret_cast<const uint8_t *>(buf.data()) + pos;
        frame.fin = (b0 & 0x80) != 0;
        frame.opcode = b0 & 0x0F;
        frame.payload.assign(buf, pos + 4, static_cast<size_t>(len));
        for (size_t i = 0; i < frame.payload.size(); ++i)
            frame.payload[i] = static_cast<char>(frame.payload[i] ^ mask[i & 3]);
        buf.erase(0, pos + 4 + static_cast<size_t>(len));
        return 1;
    }

    std::string wsFrame(int opcode, const std::string &payload)
    {
        std::string out;
        out += static_cast<char>(0x80 | (opcode & 0x0F));
        if (payload.size() < 126)
            out += static_cast<char>(payload.size());
        else
        {
            out += static_cast<char>(126);
            out += static_cast<char>((payload.size() >> 8) & 0xFF);
            out += static_cast<char>(payload.size() & 0xFF);
        }
        return out + payload;
    }
}
