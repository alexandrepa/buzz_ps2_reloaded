// buzz-native: OpenGL calls counted per entry point (PS2X_GL_COUNT=1), to see what a mobile driver is asked per frame;
// PS2X_GL_COUNT=2 also times each call (where the driver blocks).
// The loaders of gs_gpu_backend.cpp and rw_render.cpp wrap each pointer they load; GSGpuBackend prints "[gl-count]" per second
// with its per-second statistics (PS2X_GL_COUNT implies PS2X_GS_GPU_STATS). Off: the pointers stay the driver's.
#ifndef PS2_GL_COUNT_H
#define PS2_GL_COUNT_H

#include <chrono>
#include <cstdint>

namespace buzz::glcount
{
    bool enabled();
    uint32_t slot(const char *name); // the counter of an entry point, by name
    void add(uint32_t slot);
    bool timed();
    void addTime(uint32_t slot, uint64_t ns);
    struct Timer
    {
        uint32_t slot;
        std::chrono::steady_clock::time_point start;
        ~Timer()
        {
            addTime(slot, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                    std::chrono::steady_clock::now() - start).count()));
        }
    };
    void report(double seconds);     // calls per second since the last report, the most frequent first

    namespace
    {
        template <typename F, int Id>
        struct Wrap;
        template <typename R, typename... A, int Id>
        struct Wrap<R (*)(A...), Id>
        {
            static inline R (*orig)(A...) = nullptr;
            static inline uint32_t counter = 0;
            static R call(A... a)
            {
                add(counter);
                if (!timed())
                    return orig(a...);
                Timer timer{counter, std::chrono::steady_clock::now()};
                return orig(a...);
            }
        };
        template <int Id, typename F>
        F wrap(F f, const char *name)
        {
            if (!f || !enabled())
                return f;
            Wrap<F, Id>::orig = f;
            Wrap<F, Id>::counter = slot(name);
            return &Wrap<F, Id>::call;
        }
    }
}

#endif
