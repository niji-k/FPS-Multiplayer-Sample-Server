#include "Bullets.h"

#include "Collision.h"

#include <algorithm>

namespace fps
{
    Bullet MakeBullet(std::uint32_t id, std::uint32_t ownerId, std::uint32_t shotSeq, std::int32_t damage,
                      Float3 origin, Float3 direction, const BulletSettings& settings)
    {
        Bullet bullet;
        bullet.id = id;
        bullet.ownerId = ownerId;
        bullet.shotSeq = shotSeq;
        bullet.damage = damage;
        bullet.position = origin;
        bullet.velocity = direction * (settings.speed / Length(direction));
        bullet.remainingSec = settings.lifetimeSec;
        return bullet;
    }

    BulletStep StepBullet(Bullet& bullet, float dtSec, const MapData& map, const std::vector<BulletTarget>& targets,
                          const BulletSettings& settings)
    {
        const float flight = std::min(dtSec, bullet.remainingSec);
        const Float3 from = bullet.position;
        const Float3 to = from + bullet.velocity * flight;
        bullet.remainingSec -= flight;

        BulletStep step;
        float best = 2.0f;
        float t = 0.0f;
        if (SweepSphereMap(map, from, to, settings.radius, &t))
        {
            best = t;
            step.outcome = BulletStep::HitMap;
        }
        for (const BulletTarget& target : targets)
        {
            if (target.playerId == bullet.ownerId)
                continue;
            if (SweepSphereCapsule(target.feet, from, to, settings.radius, &t) && t < best)
            {
                best = t;
                step.outcome = BulletStep::HitPlayer;
                step.victimId = target.playerId;
            }
        }

        if (step.outcome != BulletStep::Flying)
        {
            step.point = from + (to - from) * best;
            bullet.position = step.point;
            return step;
        }

        bullet.position = to;
        const bool outside = to.x < map.boundsMin.x || to.y < map.boundsMin.y || to.z < map.boundsMin.z
            || to.x > map.boundsMax.x || to.y > map.boundsMax.y || to.z > map.boundsMax.z;
        if (bullet.remainingSec <= 0.0f || outside)
        {
            step.outcome = BulletStep::Expired;
            step.point = to;
        }
        return step;
    }
}
