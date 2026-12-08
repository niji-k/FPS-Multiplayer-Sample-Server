#pragma once

// Bullet behaviour (task S7, decisions A12 and A14). Everything about how a bullet
// starts, flies, and ends lives here, so it can be changed in one place (the user will
// redesign bullets later). Game.cpp only applies the results (damage, deaths, pushes).
//
// Today: a slow sphere (game.bullet_radius) flying straight at game.bullet_speed, no
// gravity, from the shooter's eye. Each tick it sweeps from its old to its new position
// against the map boxes and the living players' capsules (never its owner); the first
// contact ends it. It also ends after game.bullet_lifetime_ms or when it leaves the map
// bounds. No lag compensation: players are tested at their latest reported poses.
// Standard library only.

#include "Geometry.h"
#include "Map.h"

#include <cstdint>
#include <vector>

namespace fps
{
    struct BulletSettings
    {
        float speed = 25.0f;     // m/s
        float lifetimeSec = 3.0f;
        float radius = 0.1f;
    };

    struct Bullet
    {
        std::uint32_t id = 0;
        std::uint32_t ownerId = 0;
        std::uint32_t ownerAccountId = 0; // Gets the kill points (S17, A76), even if the owner left. Set by Game.
        std::uint32_t shotSeq = 0;
        std::int32_t damage = 0;  // Set by the shooter's character when fired.
        Float3 position;
        Float3 velocity;
        float remainingSec = 0.0f;
    };

    // A living player a bullet can hit.
    struct BulletTarget
    {
        std::uint32_t playerId = 0;
        Float3 feet;
    };

    struct BulletStep
    {
        enum Outcome { Flying, HitMap, HitPlayer, Expired };
        Outcome outcome = Flying;
        Float3 point;                // Bullet centre where it stopped (not Flying).
        std::uint32_t victimId = 0;  // HitPlayer only.
    };

    // A new bullet. `direction` need not be normalized but must not be zero.
    Bullet MakeBullet(std::uint32_t id, std::uint32_t ownerId, std::uint32_t shotSeq, std::int32_t damage,
                      Float3 origin, Float3 direction, const BulletSettings& settings);

    // Moves the bullet by dtSec and reports how it ended, if it did.
    BulletStep StepBullet(Bullet& bullet, float dtSec, const MapData& map, const std::vector<BulletTarget>& targets,
                          const BulletSettings& settings);
}
