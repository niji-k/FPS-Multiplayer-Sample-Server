#include "Collision.h"

#include <algorithm>
#include <cmath>

namespace fps
{
    namespace
    {
        constexpr float kEpsilon = 1e-6f;

        // Ray p0 + s*u (u unit) against a sphere; first s in [0, maxS].
        bool RaySphere(Float3 p0, Float3 u, float maxS, Float3 centre, float r, float* s)
        {
            const Float3 oc = p0 - centre;
            const float b = Dot(oc, u);
            const float c = Dot(oc, oc) - r * r;
            const float h = b * b - c;
            if (h < 0.0f)
                return false;
            const float hit = -b - std::sqrt(h);
            if (hit < 0.0f || hit > maxS)
                return false;
            *s = hit;
            return true;
        }
    }

    bool SweepSphereBox(const MapBox& box, Float3 p0, Float3 p1, float radius, float* t)
    {
        const Float3 a = box.rotation.ToLocal(p0 - box.centre);
        const Float3 b = box.rotation.ToLocal(p1 - box.centre);
        const float start[3] = { a.x, a.y, a.z };
        const float delta[3] = { b.x - a.x, b.y - a.y, b.z - a.z };
        const float half[3] = { box.size.x * 0.5f + radius, box.size.y * 0.5f + radius, box.size.z * 0.5f + radius };

        // Slab test on the segment, t in [0, 1].
        float tMin = 0.0f, tMax = 1.0f;
        for (int i = 0; i < 3; ++i)
        {
            if (std::fabs(delta[i]) < kEpsilon)
            {
                if (start[i] < -half[i] || start[i] > half[i])
                    return false;
                continue;
            }
            float t1 = (-half[i] - start[i]) / delta[i];
            float t2 = (half[i] - start[i]) / delta[i];
            if (t1 > t2)
                std::swap(t1, t2);
            tMin = std::max(tMin, t1);
            tMax = std::min(tMax, t2);
            if (tMin > tMax)
                return false;
        }
        *t = tMin;
        return true;
    }

    bool SweepSphereCapsule(Float3 feet, Float3 p0, Float3 p1, float radius, float* t)
    {
        const float r = kPlayerRadius + radius;
        // The capsule's axis is vertical: from the lower sphere centre to the upper one.
        const Float3 low = feet + Float3(0.0f, kPlayerRadius, 0.0f);
        const Float3 high = feet + Float3(0.0f, kPlayerHeight - kPlayerRadius, 0.0f);

        // Already overlapping at the start.
        const Float3 nearest(low.x, std::min(std::max(p0.y, low.y), high.y), low.z);
        if (Length(p0 - nearest) <= r)
        {
            *t = 0.0f;
            return true;
        }

        const Float3 d = p1 - p0;
        const float length = Length(d);
        if (length < kEpsilon)
            return false;
        const Float3 u = d * (1.0f / length);

        float best = length + 1.0f;
        float s = 0.0f;

        // Side of the cylinder: solve in the XZ plane, then check the height.
        const float ox = p0.x - low.x, oz = p0.z - low.z;
        const float qa = u.x * u.x + u.z * u.z;
        if (qa > kEpsilon)
        {
            const float qb = ox * u.x + oz * u.z;
            const float qc = ox * ox + oz * oz - r * r;
            const float h = qb * qb - qa * qc;
            if (h >= 0.0f)
            {
                const float hit = (-qb - std::sqrt(h)) / qa;
                const float y = p0.y + hit * u.y;
                if (hit >= 0.0f && hit <= length && y >= low.y && y <= high.y)
                    best = std::min(best, hit);
            }
        }
        // End caps.
        if (RaySphere(p0, u, length, low, r, &s))
            best = std::min(best, s);
        if (RaySphere(p0, u, length, high, r, &s))
            best = std::min(best, s);

        if (best > length)
            return false;
        *t = best / length;
        return true;
    }

    bool SweepSphereMap(const MapData& map, Float3 p0, Float3 p1, float radius, float* t)
    {
        bool hit = false;
        float best = 2.0f;
        for (const MapBox& box : map.boxes)
        {
            float boxT = 0.0f;
            if (SweepSphereBox(box, p0, p1, radius, &boxT) && boxT < best)
            {
                best = boxT;
                hit = true;
            }
        }
        if (hit)
            *t = best;
        return hit;
    }
}
