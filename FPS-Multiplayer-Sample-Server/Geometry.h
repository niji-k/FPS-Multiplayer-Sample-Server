#pragma once

// Small 3D math for gameplay (task S7). Standard library only.
// Axes and rotations follow Unity (decision A15): Y up, yaw about +Y (0 faces +Z,
// 90 faces +X), pitch about the local X axis (positive tips +Z down).

#include <cmath>

namespace fps
{
    struct Float3
    {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;

        Float3() = default;
        Float3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
    };

    inline Float3 operator+(Float3 a, Float3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
    inline Float3 operator-(Float3 a, Float3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
    inline Float3 operator*(Float3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
    inline float Dot(Float3 a, Float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    inline float Length(Float3 a) { return std::sqrt(Dot(a, a)); }
    inline bool IsFinite(Float3 a) { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }

    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

    // Rotation of a box (A15): yaw about Y, then pitch about the box's local X.
    // Same as Unity's Quaternion.Euler(pitch, yaw, 0).
    struct Rotation
    {
        // Columns: the box's local X, Y, Z axes in world space.
        Float3 axisX, axisY, axisZ;

        static Rotation FromYawPitch(float yawDeg, float pitchDeg)
        {
            const float cy = std::cos(yawDeg * kDegToRad), sy = std::sin(yawDeg * kDegToRad);
            const float cp = std::cos(pitchDeg * kDegToRad), sp = std::sin(pitchDeg * kDegToRad);
            // Pitch about X: (x, y, z) -> (x, y cp - z sp, y sp + z cp); then yaw about Y:
            // (x, y, z) -> (x cy + z sy, y, -x sy + z cy).
            Rotation r;
            r.axisX = { cy, 0.0f, -sy };
            r.axisY = { sp * sy, cp, sp * cy };
            r.axisZ = { cp * sy, -sp, cp * cy };
            return r;
        }

        Float3 ToLocal(Float3 world) const { return { Dot(world, axisX), Dot(world, axisY), Dot(world, axisZ) }; }
        Float3 ToWorld(Float3 local) const { return axisX * local.x + axisY * local.y + axisZ * local.z; }
    };
}
