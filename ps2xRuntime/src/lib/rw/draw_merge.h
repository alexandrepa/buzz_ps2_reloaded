// buzz-native (V12, PS2X_GPU_MERGE=1): the pixels an open batch of the GPU backend covers, for regrouping draws by
// state without changing the image. Primitives on disjoint pixels commute (blending, depth, alpha and destination
// tests are per pixel), so a primitive may join an earlier batch of its state when it touches none of the batches
// drawn after that one.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace buzz::merge
{
    struct Rect // pixels [x0, x1) x [y0, y1) of the target
    {
        int x0, y0, x1, y1;
    };

    inline bool overlap(const Rect &a, const Rect &b)
    {
        return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
    }

    inline Rect enclose(const Rect &a, const Rect &b)
    {
        return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
    }

    inline int64_t area(const Rect &r)
    {
        return static_cast<int64_t>(r.x1 - r.x0) * (r.y1 - r.y0);
    }

    // a few rectangles enclosing every primitive of a batch: a primitive overlapping the last one grows it (a mesh's
    // triangles), another starts a new one; past kMaxRects the new one is merged where the enclosing area grows least
    struct Coverage
    {
        static constexpr size_t kMaxRects = 32;
        std::vector<Rect> rects;
        Rect bounds{0, 0, 0, 0};

        void clear() { rects.clear(); }

        bool touches(const Rect &r) const
        {
            if (rects.empty() || !overlap(bounds, r))
                return false;
            for (const Rect &q : rects)
                if (overlap(q, r))
                    return true;
            return false;
        }

        void add(const Rect &r)
        {
            bounds = rects.empty() ? r : enclose(bounds, r);
            if (!rects.empty() && overlap(rects.back(), r))
            {
                rects.back() = enclose(rects.back(), r);
                return;
            }
            if (rects.size() < kMaxRects)
            {
                rects.push_back(r);
                return;
            }
            size_t best = 0;
            int64_t growth = INT64_MAX;
            for (size_t i = 0; i < rects.size(); ++i)
            {
                const int64_t g = area(enclose(rects[i], r)) - area(rects[i]);
                if (g < growth)
                    growth = g, best = i;
            }
            rects[best] = enclose(rects[best], r);
        }
    };
}
