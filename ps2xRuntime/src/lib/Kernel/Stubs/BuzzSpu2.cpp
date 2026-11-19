// buzz-native: high-level SPU2 emulation behind libsd's sceSdRemote (the runtime had no sound output).
//
// Fed by the libsd remote commands the game sends from the EE (sceSdRemote):
//   VoiceTrans   -> copy ADPCM from IOP memory into the 2 MB SPU2 RAM
//   SetParam / SetSwitch / SetAddr and batches (0x80B0/0x80C0/0x81C0) -> voice registers, KON/KOFF
//   BlockTrans   -> core AutoDMA PCM stream from an IOP ring (looping), position reported by BlockTransStatus
//   GetSwitch ENDX -> voice end flags
// Mixed at 48 kHz into a raylib AudioStream (callback on the audio thread). Not emulated: reverb, noise, pitch
// modulation, volume sweeps (treated as fixed), sound-memory IRQs. PS2X_SPU2=0 disables it.
#include "ps2_runtime.h"
#include "raylib.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <algorithm>
#include <pthread.h>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace buzz_spu2
{
    namespace
    {
        constexpr uint32_t kRamBytes = 2u * 1024u * 1024u;
        constexpr int kVoices = 24;
        constexpr int kSampleRate = 48000;

        enum class EnvPhase : uint8_t { Off, Attack, Decay, Sustain, Release };

        struct Voice
        {
            uint32_t ssa = 0, lsa = 0, nax = 0;   // byte addresses in SPU RAM (block aligned)
            bool lsaSetByGame = false;
            uint16_t pitch = 0, adsr1 = 0, adsr2 = 0;
            int16_t volL = 0, volR = 0;
            // playback
            bool active = false;
            uint32_t counter = 0;                 // 12-bit fraction of the 28-sample block position
            int blockPos = 28;                    // index in decoded block (28 = need decode)
            std::array<int16_t, 28> block{};
            int32_t prev1 = 0, prev2 = 0;
            uint8_t blockFlags = 0;
            // envelope
            EnvPhase phase = EnvPhase::Off;
            int32_t env = 0;
            uint32_t envWait = 0;
        };

        struct Adma
        {
            bool active = false, loop = false;
            uint32_t iopBase = 0, size = 0;
            uint32_t pos = 0;                     // bytes consumed in the ring
            // Underrun guard: the game refills the half that is not playing. When it runs slower than real time,
            // a half may come round again before it was rewritten; we then wait (silence) instead of replaying
            // stale audio, for at most kMaxStallFrames.
            // One bit per 0x400-byte chunk (256 left + 256 right samples): set when the EE writes into the chunk,
            // cleared when the chunk starts playing. The game streams by writing right behind the read position, in
            // 0x400-aligned pieces that often straddle the two halves, so per-half bookkeeping misjudged freshness.
            std::atomic<uint32_t> freshChunks{0};
            uint32_t stallFrames = 0;
            // BlockTransStatus polls seen during the current stall. A writer that polled twice and still did not refill
            // the chunk only writes behind the read position (it waits for the chunk to be consumed): waiting cannot
            // help, so the chunk plays stale as on the console instead of after the full kMaxStallFrames.
            uint32_t stallPolls = 0;
        };

        constexpr uint32_t kMaxStallFrames = kSampleRate / 4;
        constexpr uint32_t kMinPolledStallFrames = kSampleRate / 50; // 20 ms: a polling writer's chance to refill

        struct Core
        {
            std::array<Voice, kVoices> voices{};
            uint32_t endx = 0;
            int16_t mvolL = 0x3FFF, mvolR = 0x3FFF, bvolL = 0x7FFF, bvolR = 0x7FFF;
            Adma adma;
        };

        struct State
        {
            std::mutex mutex;
            std::vector<uint8_t> ram = std::vector<uint8_t>(kRamBytes, 0);
            std::array<Core, 2> cores{};
            PS2Runtime *runtime = nullptr;
            bool streamStarted = false;
            AudioStream stream{};
        } g;

        // Debug: PS2X_SPU2_DUMP=path writes raw s16 6-channel 48 kHz (voices L/R, adma L/R before master volume, output L/R).
        FILE *dumpFile()
        {
            static FILE *f = [] { const char *e = std::getenv("PS2X_SPU2_DUMP"); return e ? std::fopen(e, "wb") : nullptr; }();
            return f;
        }
    // PS2X_SPU2_STALL_LOG=1: AutoDMA half boundaries, ring writes and status polls with millisecond timestamps
    bool stallLogOn()
    {
        static const bool on = std::getenv("PS2X_SPU2_STALL_LOG") != nullptr;
        return on;
    }
    double stallLogMs()
    {
        static const auto t0 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }

        bool logOn()
        {
            static const bool on = std::getenv("PS2X_SPU2_LOG") != nullptr;
            return on;
        }

        bool enabled()
        {
            static const bool on = [] { const char *e = std::getenv("PS2X_SPU2"); return !e || std::atoi(e) != 0; }();
            return on;
        }

        int16_t fixedVolume(uint16_t v)
        {
            if (v & 0x8000u) // sweep mode: not emulated, use a moderate fixed level
                return 0x3FFF;
            return static_cast<int16_t>(static_cast<uint16_t>(v << 1)) ; // 15-bit signed -> 16-bit
        }

        // ---------------------------------------------------------------------------------------------- ADPCM
        void decodeBlock(Voice &v)
        {
            static const int kPos[5] = {0, 60, 115, 98, 122};
            static const int kNeg[5] = {0, 0, -52, -55, -60};
            const uint32_t addr = v.nax & (kRamBytes - 16u);
            const uint8_t *b = g.ram.data() + addr;
            const int shift = b[0] & 0x0F;
            int filter = (b[0] >> 4) & 0x07;
            if (filter > 4)
                filter = 4;
            v.blockFlags = b[1];
            if (v.blockFlags & 0x04u) // loop start
            {
                v.lsa = addr;
            }
            for (int i = 0; i < 28; ++i)
            {
                const int nibble = (b[2 + i / 2] >> ((i & 1) * 4)) & 0x0F;
                int32_t s = static_cast<int16_t>(static_cast<uint16_t>(nibble << 12)) >> (shift > 12 ? 12 : shift);
                s += (v.prev1 * kPos[filter] + v.prev2 * kNeg[filter] + 32) >> 6;
                if (s > 32767) s = 32767;
                if (s < -32768) s = -32768;
                v.prev2 = v.prev1;
                v.prev1 = s;
                v.block[static_cast<size_t>(i)] = static_cast<int16_t>(s);
            }
        }

        // ---------------------------------------------------------------------------------------------- ADSR
        // Nocash PSX/PS2 SPU envelope: rate -> (cycles, step).
        void envTick(Voice &v)
        {
            if (v.phase == EnvPhase::Off)
                return;
            if (v.envWait > 0)
            {
                --v.envWait;
                return;
            }
            int rate = 0;
            bool decrease = false, exponential = false;
            switch (v.phase)
            {
            case EnvPhase::Attack:
                rate = (v.adsr1 >> 8) & 0x7F;
                exponential = (v.adsr1 & 0x8000u) != 0u;
                break;
            case EnvPhase::Decay:
                rate = ((v.adsr1 >> 4) & 0x0F) << 2;
                decrease = true;
                exponential = true;
                break;
            case EnvPhase::Sustain:
                rate = (v.adsr2 >> 6) & 0x7F;
                decrease = (v.adsr2 & 0x4000u) != 0u;
                exponential = (v.adsr2 & 0x8000u) != 0u;
                break;
            case EnvPhase::Release:
                rate = (v.adsr2 & 0x1F) << 2;
                decrease = true;
                exponential = (v.adsr2 & 0x20u) != 0u;
                break;
            default:
                break;
            }
            const int shift = rate >> 2;
            int step = decrease ? (-8 + (rate & 3)) : (7 - (rate & 3));
            uint32_t cycles = 1u << (shift > 11 ? shift - 11 : 0);
            step = step * (1 << (shift < 11 ? 11 - shift : 0));
            if (exponential && !decrease && v.env > 0x6000)
                cycles *= 4u;
            if (exponential && decrease)
                step = (step * v.env) / 0x8000;
            v.envWait = cycles - 1u;
            v.env += step;
            switch (v.phase)
            {
            case EnvPhase::Attack:
                if (v.env >= 0x7FFF)
                {
                    v.env = 0x7FFF;
                    v.phase = EnvPhase::Decay;
                }
                break;
            case EnvPhase::Decay:
            {
                const int32_t sustain = ((v.adsr1 & 0x0F) + 1) * 0x800;
                if (v.env <= sustain)
                {
                    v.env = sustain;
                    v.phase = EnvPhase::Sustain;
                }
                break;
            }
            case EnvPhase::Sustain:
                if (v.env > 0x7FFF) v.env = 0x7FFF;
                if (v.env < 0) v.env = 0;
                break;
            case EnvPhase::Release:
                if (v.env <= 0)
                {
                    v.env = 0;
                    v.phase = EnvPhase::Off;
                    v.active = false;
                }
                break;
            default:
                break;
            }
        }

        void keyOn(Core &core, int index)
        {
            Voice &v = core.voices[static_cast<size_t>(index)];
            v.nax = v.ssa;
            if (!v.lsaSetByGame)
                v.lsa = v.ssa;
            v.counter = 0;
            v.blockPos = 28;
            v.prev1 = v.prev2 = 0;
            v.env = 0;
            v.envWait = 0;
            v.phase = EnvPhase::Attack;
            v.active = true;
            if (logOn())
                std::fprintf(stderr, "[SPU2] KON c%d v%02d ssa=%06x lsa=%06x pitch=%04x adsr=%04x/%04x vol=%d/%d hdr=%02x%02x\n",
                             static_cast<int>(&core - g.cores.data()), index, v.ssa, v.lsa, v.pitch, v.adsr1, v.adsr2,
                             v.volL, v.volR, g.ram[v.ssa], g.ram[v.ssa + 1]);
            core.endx &= ~(1u << index);
        }

        void keyOff(Core &core, int index)
        {
            Voice &v = core.voices[static_cast<size_t>(index)];
            if (v.phase != EnvPhase::Off)
            {
                v.phase = EnvPhase::Release;
                v.envWait = 0;
            }
        }

        int32_t voiceSample(Core &core, int index)
        {
            Voice &v = core.voices[static_cast<size_t>(index)];
            if (!v.active)
                return 0;
            if (v.blockPos >= 28)
            {
                decodeBlock(v);
                v.blockPos = 0;
            }
            const int32_t s = v.block[static_cast<size_t>(v.blockPos)];
            envTick(v);
            v.counter += v.pitch > 0x3FFF ? 0x3FFF : v.pitch;
            while (v.counter >= 0x1000u)
            {
                v.counter -= 0x1000u;
                if (++v.blockPos >= 28)
                {
                    // end of block: apply loop flags of the block just played
                    if (v.blockFlags & 0x01u)
                    {
                        core.endx |= 1u << index;
                        if (v.blockFlags & 0x02u)
                            v.nax = v.lsa;
                        else
                        {
                            v.active = false;
                            v.phase = EnvPhase::Off;
                            v.env = 0;
                            break;
                        }
                    }
                    else
                        v.nax = (v.nax + 16u) & (kRamBytes - 1u);
                    if (v.active)
                    {
                        decodeBlock(v);
                        v.blockPos = 0;
                    }
                }
            }
            return (s * v.env) >> 15;
        }

        void mix(int16_t *out, unsigned frames)
        {
            std::lock_guard<std::mutex> lock(g.mutex);
            static std::vector<int16_t> dump;
            FILE *df = dumpFile();
            if (df)
                dump.assign(frames * 6u, 0);
            for (unsigned f = 0; f < frames; ++f)
            {
                int32_t outL = 0, outR = 0;
                for (int c = 0; c < 2; ++c)
                {
                    Core &core = g.cores[static_cast<size_t>(c)];
                    int32_t l = 0, r = 0;
                    for (int i = 0; i < kVoices; ++i)
                    {
                        if (!core.voices[static_cast<size_t>(i)].active)
                            continue;
                        const int32_t s = voiceSample(core, i);
                        const Voice &v = core.voices[static_cast<size_t>(i)];
                        l += (s * v.volL) >> 15;
                        r += (s * v.volR) >> 15;
                    }
                    if (df)
                    {
                        dump[f * 6u + 0u] = static_cast<int16_t>(std::max(-32768, std::min(32767, dump[f * 6u + 0u] + l)));
                        dump[f * 6u + 1u] = static_cast<int16_t>(std::max(-32768, std::min(32767, dump[f * 6u + 1u] + r)));
                    }
                    // AutoDMA stream: blocks of 0x200 bytes of left samples then 0x200 bytes of right samples
                    Adma &a = core.adma;
                    bool stalled = false;
                    if (a.active && a.size >= 0x800u && a.size <= 32u * 0x400u && g.runtime && (a.pos & 0x3FFu) == 0u)
                    {
                        // entering a chunk: was it rewritten since it last played?
                        const uint32_t bit = 1u << (a.pos / 0x400u);
                        const uint32_t fresh = a.freshChunks.load(std::memory_order_acquire);
                        const bool writerGaveUp = a.stallPolls >= 2u && a.stallFrames >= kMinPolledStallFrames;
                        if ((fresh & bit) == 0u && a.stallFrames < kMaxStallFrames && !writerGaveUp)
                        {
                            if (a.stallFrames == 0u && stallLogOn())
                                std::fprintf(stderr, "[spu-stall] %.1f c%d stall at chunk %u fresh=%x\n", stallLogMs(), c,
                                             a.pos / 0x400u, fresh);
                            ++a.stallFrames;
                            stalled = true;
                        }
                        else
                        {
                            if (a.stallFrames != 0u && stallLogOn())
                                std::fprintf(stderr, "[spu-stall] %.1f c%d resume chunk %u after %u frames%s\n", stallLogMs(), c,
                                             a.pos / 0x400u, a.stallFrames, (fresh & bit) ? "" : " (stale)");
                            a.freshChunks.fetch_and(~bit, std::memory_order_acq_rel);
                            a.stallFrames = 0;
                            a.stallPolls = 0;
                        }
                    }
                    if (a.active && a.size >= 0x400u && g.runtime && !stalled)
                    {
                        const uint32_t chunk = a.pos & ~0x3FFu, inChunk = (a.pos & 0x3FFu) / 2u;
                        int16_t sl = 0, sr = 0;
                        g.runtime->readIopMemory(a.iopBase + chunk + inChunk * 2u, &sl, 2);
                        g.runtime->readIopMemory(a.iopBase + chunk + 0x200u + inChunk * 2u, &sr, 2);
                        if (df)
                        {
                            dump[f * 6u + 2u] = sl;
                            dump[f * 6u + 3u] = sr;
                        }
                        l += (static_cast<int32_t>(sl) * core.bvolL) >> 15;
                        r += (static_cast<int32_t>(sr) * core.bvolR) >> 15;
                        a.pos += 2u;
                        if ((a.pos & 0x3FFu) == 0x200u) // consumed 256 left samples (and the 256 right ones)
                            a.pos += 0x200u;
                        if (a.pos >= a.size)
                        {
                            a.pos = 0;
                            if (!a.loop)
                                a.active = false;
                        }
                    }
                    outL += (l * core.mvolL) >> 14;
                    outR += (r * core.mvolR) >> 14;
                }
                if (outL > 32767) outL = 32767;
                if (outL < -32768) outL = -32768;
                if (outR > 32767) outR = 32767;
                if (outR < -32768) outR = -32768;
                if (df)
                {
                    dump[f * 6u + 4u] = static_cast<int16_t>(outL);
                    dump[f * 6u + 5u] = static_cast<int16_t>(outR);
                }
                out[2 * f] = static_cast<int16_t>(outL);
                out[2 * f + 1] = static_cast<int16_t>(outR);
            }
            if (df)
                std::fwrite(dump.data(), 2, dump.size(), df);
        }

        // The host device pulls audio in bursts (PulseAudio period: 3600 frames = 75 ms), longer than the game's whole
        // AutoDMA ring (2 x 32 ms): mixing inside the device callback consumed the ring in jumps and starved the game's
        // half-buffer refills. A mixer thread now advances the SPU2 at 48 kHz of wall-clock time in 1 ms steps, like
        // the hardware, into a FIFO that the device callback drains (about 100 ms of added latency).
        struct OutputFifo
        {
            static constexpr size_t kCapacity = kSampleRate; // frames (1 s)
            std::mutex mutex;
            std::vector<int16_t> data = std::vector<int16_t>(kCapacity * 2u);
            size_t readPos = 0, count = 0;

            void push(const int16_t *frames, size_t n)
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (size_t i = 0; i < n; ++i)
                {
                    if (count == kCapacity) // overflow: drop the oldest frame
                    {
                        readPos = (readPos + 1u) % kCapacity;
                        --count;
                    }
                    const size_t w = (readPos + count) % kCapacity;
                    data[2u * w] = frames[2u * i];
                    data[2u * w + 1u] = frames[2u * i + 1u];
                    ++count;
                }
            }

            size_t pop(int16_t *out, size_t n)
            {
                std::lock_guard<std::mutex> lock(mutex);
                const size_t take = std::min(n, count);
                for (size_t i = 0; i < take; ++i)
                {
                    out[2u * i] = data[2u * readPos];
                    out[2u * i + 1u] = data[2u * readPos + 1u];
                    readPos = (readPos + 1u) % kCapacity;
                }
                count -= take;
                return take;
            }

            size_t level()
            {
                std::lock_guard<std::mutex> lock(mutex);
                return count;
            }
        };
        OutputFifo g_fifo;

        void audioCallback(void *buffer, unsigned int frames)
        {
            int16_t *out = static_cast<int16_t *>(buffer);
            const size_t got = g_fifo.pop(out, frames);
            if (got < frames)
                std::memset(out + 2u * got, 0, (frames - got) * 2u * sizeof(int16_t));
        }

        void mixerThread()
        {
            pthread_setname_np(pthread_self(), "Spu2Mixer");
            constexpr unsigned kStep = kSampleRate / 1000u;        // 1 ms
            constexpr size_t kPrefill = kSampleRate / 10u;          // 100 ms head start for the device bursts
            constexpr size_t kLowWater = kSampleRate / 50u;         // 20 ms: device clock faster than ours
            constexpr size_t kHighWater = kSampleRate * 3u / 10u;   // 300 ms: device clock slower than ours
            std::vector<int16_t> silence(kPrefill * 2u, 0);
            g_fifo.push(silence.data(), kPrefill);
            std::array<int16_t, kStep * 2u> chunk{};
            const auto start = std::chrono::steady_clock::now();
            uint64_t produced = 0;
            for (;;)
            {
                const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                uint64_t due = static_cast<uint64_t>(elapsed * kSampleRate);
                const size_t level = g_fifo.level();
                if (level < kLowWater)
                    due += kStep; // let the device catch up with a tiny speed-up
                if (level > kHighWater)
                    produced = due; // device behind: skip ahead rather than grow the latency
                while (produced + kStep <= due)
                {
                    mix(chunk.data(), kStep);
                    g_fifo.push(chunk.data(), kStep);
                    produced += kStep;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
        }

        void ensureStream()
        {
            if (g.streamStarted || !IsAudioDeviceReady())
                return;
            SetAudioStreamBufferSizeDefault(1024);
            g.stream = LoadAudioStream(kSampleRate, 16, 2);
            SetAudioStreamCallback(g.stream, &audioCallback);
            PlayAudioStream(g.stream);
            g.streamStarted = true;
            std::thread(mixerThread).detach();
        }

        // ---------------------------------------------------------------------------------- register access
        void setParam(uint32_t entry, uint32_t value)
        {
            Core &core = g.cores[entry & 1u];
            const uint32_t reg = (entry >> 8) & 0xFFu;
            if (entry & 0x80u) // core parameter
            {
                switch (reg)
                {
                case 0x09: core.mvolL = fixedVolume(static_cast<uint16_t>(value)); break;
                case 0x0A: core.mvolR = fixedVolume(static_cast<uint16_t>(value)); break;
                case 0x0F: core.bvolL = static_cast<int16_t>(value & 0x7FFF); break;
                case 0x10: core.bvolR = static_cast<int16_t>(value & 0x7FFF); break;
                default: break;
                }
                return;
            }
            Voice &v = core.voices[((entry >> 1) & 0x1Fu) % kVoices];
            switch (reg)
            {
            case 0x00: v.volL = fixedVolume(static_cast<uint16_t>(value)); break;
            case 0x01: v.volR = fixedVolume(static_cast<uint16_t>(value)); break;
            case 0x02: v.pitch = static_cast<uint16_t>(value); break;
            case 0x03: v.adsr1 = static_cast<uint16_t>(value); break;
            case 0x04: v.adsr2 = static_cast<uint16_t>(value); break;
            case 0x05: v.env = static_cast<int32_t>(value & 0x7FFF); break;
            default: break;
            }
        }

        uint32_t getParam(uint32_t entry)
        {
            Core &core = g.cores[entry & 1u];
            const uint32_t reg = (entry >> 8) & 0xFFu;
            if (entry & 0x80u)
                return 0;
            const Voice &v = core.voices[((entry >> 1) & 0x1Fu) % kVoices];
            switch (reg)
            {
            case 0x02: return v.pitch;
            case 0x03: return v.adsr1;
            case 0x04: return v.adsr2;
            case 0x05: return static_cast<uint32_t>(v.env);
            default: return 0;
            }
        }

        void setSwitch(uint32_t entry, uint32_t value)
        {
            Core &core = g.cores[entry & 1u];
            const uint32_t reg = (entry >> 8) & 0xFFu;
            if (logOn())
            {
                static uint32_t n = 0;
                if (++n <= 200u)
                    std::fprintf(stderr, "[SPU2] switch entry=%04x value=%06x\n", entry, value);
            }
            for (int i = 0; i < kVoices; ++i)
            {
                if (!(value & (1u << i)))
                    continue;
                if (reg == 0x15)
                    keyOn(core, i);
                else if (reg == 0x16)
                    keyOff(core, i);
            }
        }

        uint32_t getSwitch(uint32_t entry)
        {
            Core &core = g.cores[entry & 1u];
            if (((entry >> 8) & 0xFFu) == 0x17)
                return core.endx & 0xFFFFFFu;
            return 0;
        }

        void setAddr(uint32_t entry, uint32_t value)
        {
            Core &core = g.cores[entry & 1u];
            Voice &v = core.voices[((entry >> 1) & 0x1Fu) % kVoices];
            switch ((entry >> 8) & 0xFFu)
            {
            case 0x20: v.ssa = value & (kRamBytes - 16u); v.lsaSetByGame = false; break;
            case 0x21: v.lsa = value & (kRamBytes - 16u); v.lsaSetByGame = true; break;
            case 0x22: v.nax = value & (kRamBytes - 16u); break;
            default: break;
            }
        }

        uint32_t getAddr(uint32_t entry)
        {
            const Voice &v = g.cores[entry & 1u].voices[((entry >> 1) & 0x1Fu) % kVoices];
            switch ((entry >> 8) & 0xFFu)
            {
            case 0x20: return v.ssa;
            case 0x21: return v.lsa;
            case 0x22: return v.nax;
            default: return 0;
            }
        }
    }

    // Called after the EE copied data into IOP memory (sceSifSetDma): marks the AutoDMA ring halves as refreshed.
    void notifyIopWrite(uint32_t address, uint32_t size)
    {
        if (!enabled() || size == 0u)
            return;
        for (Core &core : g.cores)
        {
            Adma &a = core.adma;
            if (!a.active || a.size < 0x800u)
                continue;
            if (a.size > 32u * 0x400u || address + size <= a.iopBase || address >= a.iopBase + a.size)
                continue;
            const uint32_t lo = std::max(address, a.iopBase) - a.iopBase;
            const uint32_t hi = std::min(address + size, a.iopBase + a.size) - a.iopBase;
            uint32_t bits = 0;
            for (uint32_t chunk = lo / 0x400u; chunk * 0x400u < hi; ++chunk)
                bits |= 1u << chunk;
            a.freshChunks.fetch_or(bits, std::memory_order_acq_rel);
            if (stallLogOn())
                std::fprintf(stderr, "[spu-stall] %.1f write off=%x size=%x pos=%x\n", stallLogMs(), lo, size, a.pos);
        }
    }

    // Called by sceSdRemote before its legacy bookkeeping. Returns true and sets ret when the SPU2 answers.
    bool remote(uint8_t *rdram, PS2Runtime *runtime, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3,
                uint32_t p4, uint32_t &ret)
    {
        if (!enabled())
            return false;
        g.runtime = runtime;
        ensureStream();
        std::lock_guard<std::mutex> lock(g.mutex);
        switch (cmd)
        {
        case 0x8010: setParam(p0, p1); return false;
        case 0x8020: ret = getParam(p0); return true;
        case 0x8030: setSwitch(p0, p1); return false;
        case 0x8040: ret = getSwitch(p0); return true;
        case 0x8050: setAddr(p0, p1); return false;
        case 0x8060: ret = getAddr(p0); return true;
        case 0x80D0: // VoiceTrans(channel, mode, iopAddr, spuAddr, size)
            if ((p1 & 3u) == 0u && p4 != 0u && runtime)
            {
                const uint32_t dst = p3 & (kRamBytes - 1u);
                const uint32_t n = std::min<uint32_t>(p4, kRamBytes - dst);
                runtime->readIopMemory(p2, g.ram.data() + dst, n);
            }
            return false;
        case 0x80E0: // BlockTrans(channel, mode, iopAddr, size, startAddr)
        {
            Adma &a = g.cores[p0 & 1u].adma;
            if ((p1 & 3u) == 2u) // stop
            {
                a.active = false;
                return false;
            }
            if (p3 != 0u)
            {
                a.iopBase = p2;
                a.size = p3;
                a.loop = (p1 & 0x10u) != 0u;
                a.pos = (p4 > p2 && p4 - p2 < p3) ? ((p4 - p2) & ~1u) : 0u;
                a.freshChunks.store(~0u, std::memory_order_release); // data written before the start counts as fresh
                a.stallFrames = 0;
                a.stallPolls = 0;
                a.active = true;
                if (logOn())
                    std::fprintf(stderr, "[SPU2] BlockTrans c%u mode=%x iop=%06x size=%x start=%06x\n", p0 & 1u, p1, p2, p3, p4);
            }
            return false;
        }
        case 0x8100: // BlockTransStatus(channel, flag): current IOP address, bit 24 = half being played
        {
            Adma &a = g.cores[p0 & 1u].adma;
            if (!a.active || a.size == 0u)
                return false;
            if (a.stallFrames != 0u)
                ++a.stallPolls;
            if (logOn())
            {
                static uint32_t n = 0;
                if ((++n % 200u) == 0u)
                {
                    std::vector<int16_t> ring(a.size / 2u);
                    const bool ok = runtime && runtime->readIopMemory(a.iopBase, ring.data(), a.size);
                    long long acc = 0;
                    int nz = 0;
                    for (int16_t x : ring) { acc += std::abs(x); nz += x != 0; }
                    std::fprintf(stderr, "[SPU2] ring ok=%d pos=%x mean=%lld nonzero=%d\n", ok, a.pos, acc / (long long)ring.size(), nz);
                    static int snap = 0;
                    char name[64];
                    std::snprintf(name, sizeof(name), "ring_%03d.bin", snap++);
                    if (FILE *f = std::fopen(name, "wb")) { std::fwrite(ring.data(), 1, a.size, f); std::fclose(f); }
                }
            }
            // While the mixer waits at a half boundary for fresh data, report the last sample of the previous half:
            // the game refills "the half that is not playing", so it must not believe the new half has started.
            // (Reporting the new half made it refill the other one and every underrun lasted the full 250 ms.)
            uint32_t pos = a.pos;
            if (a.stallFrames != 0u && a.size >= 0x400u) // still "inside" the previous chunk (last left sample)
                pos = (pos == 0u ? a.size : pos) - 0x202u;
            const uint32_t half = (a.loop && pos >= a.size / 2u) ? 1u : 0u;
            ret = (half << 24) | ((a.iopBase + pos) & 0xFFFFFFu);
            if (stallLogOn())
            {
                static uint32_t lastHalf = 2u;
                if (half != lastHalf)
                    std::fprintf(stderr, "[spu-stall] %.1f status sees h%u pos=%x\n", stallLogMs(), half, a.pos);
                lastHalf = half;
            }
            return true;
        }
        case 0x80B0:
        case 0x80C0:
        case 0x81C0: // ProcBatch(batch (EE), count, returns (EE))
        {
            for (uint32_t i = 0; i < p1 && i < 512u; ++i)
            {
                const uint8_t *b = getMemPtr(rdram, p0 + i * 8u);
                if (!b)
                    break;
                uint16_t func, entry;
                uint32_t value;
                std::memcpy(&func, b, 2);
                std::memcpy(&entry, b + 2, 2);
                std::memcpy(&value, b + 4, 4);
                uint32_t result = 0;
                switch (func)
                {
                case 1: setParam(entry, value); break;
                case 2: setSwitch(entry, value); break;
                case 3: setAddr(entry, value); break;
                case 0x10: result = getParam(entry); break;
                case 0x12: result = getSwitch(entry); break;
                case 0x13: result = getAddr(entry); break;
                default: break;
                }
                if (p2 != 0u && func >= 0x10u)
                    if (uint8_t *r = getMemPtr(rdram, p2 + i * 4u))
                        std::memcpy(r, &result, 4);
            }
            return false;
        }
        default:
            return false;
        }
    }
}
