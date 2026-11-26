#pragma once

// Swept-sphere collision for bullets (task S7). Standard library only.
// Each test moves a sphere of `radius` from p0 to p1 and returns the first contact as
// a fraction t of the way (0..1). A sphere that already overlaps at p0 hits at t = 0.

#include "Geometry.h"
#include "Map.h"

namespace fps
{
    // Player collision shape (decision A14): capsule above the feet position.
    constexpr float kPlayerRadius = 0.4f;
    constexpr float kPlayerHeight = 1.8f;
    constexpr float kEyeHeight = 1.6f;

    // Against an oriented box. The box is grown by `radius` on each side (its corners
    // become square instead of rounded: a few mm of error for bullets, which is fine).
    bool SweepSphereBox(const MapBox& box, Float3 p0, Float3 p1, float radius, float* t);

    // Against a player capsule standing at `feet` (kPlayerRadius, kPlayerHeight).
    bool SweepSphereCapsule(Float3 feet, Float3 p0, Float3 p1, float radius, float* t);

    // Against every box of the map; the earliest contact wins.
    bool SweepSphereMap(const MapData& map, Float3 p0, Float3 p1, float radius, float* t);
}
