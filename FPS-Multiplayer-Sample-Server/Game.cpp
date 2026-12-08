#include "Game.h"

#include "Clock.h"
#include "Collision.h"
#include "Log.h"
#include "Transport.h"
#include "envelope.pb.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace fps
{
    namespace
    {
        Float3 FromProto(const Vec3& v) { return { v.x(), v.y(), v.z() }; }

        void ToProto(Float3 v, Vec3* out)
        {
            out->set_x(v.x);
            out->set_y(v.y);
            out->set_z(v.z);
        }

        float HorizontalDistance(Float3 a, Float3 b)
        {
            return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z));
        }
    }

    Game::Game(Transport& transport, const MatchConfig& match, const GameplayConfig& game, const MapData& map,
               std::function<void()> onPlayerCountChanged, std::function<void(const ScoreBook&)> onScore)
        : transport_(transport), match_(match), game_(game), map_(map),
          onPlayerCountChanged_(std::move(onPlayerCountChanged)), onScore_(std::move(onScore)),
          random_(std::random_device{}())
    {
        scoreRules_.killPoints = game.killPoints;
        scoreRules_.deathPoints = game.deathPoints;
        bullets_.speed = static_cast<float>(game.bulletSpeed);
        bullets_.lifetimeSec = static_cast<float>(game.bulletLifetimeMs) / 1000.0f;
        bullets_.radius = static_cast<float>(game.bulletRadius);
        tickIntervalMs_ = std::max<std::int64_t>(1, (1000 + game.tickHz / 2) / game.tickHz);
        tickSeconds_ = static_cast<float>(tickIntervalMs_) / 1000.0f;
        snapshotIntervalMs_ = std::max<std::int64_t>(1, (1000 + game.snapshotHz / 2) / game.snapshotHz);
    }

    // --- Match loop (S6) ---

    void Game::BeginRoom(Room& room, std::int64_t nowMs)
    {
        EnterStarting(room, nowMs);
    }

    void Game::EnterStarting(Room& room, std::int64_t nowMs)
    {
        room.phase = PHASE_STARTING;
        room.phaseEndsMs = nowMs + match_.startingMs;
        room.results.clear();
        room.bullets.clear();
        for (Member& member : room.members)
        {
            member.kills = 0;
            member.deaths = 0;
            member.spawnedThisMatch = false;
            member.character.alive = false;
            member.character.awaitingRespawn = false;
            member.character.respawnAllowedAtMs = 0;
        }
        LOG_INFO("game") << "room " << room.id << ": STARTING";
        PublishMatchState(room, nowMs);
    }

    void Game::EnterOngoing(Room& room, std::int64_t nowMs)
    {
        room.phase = PHASE_ONGOING;
        room.phaseEndsMs = nowMs + match_.ongoingMs;
        room.nextSnapshotMs = nowMs;
        LOG_INFO("game") << "room " << room.id << ": ONGOING";
        PublishMatchState(room, nowMs);
        for (Member& member : room.members)
            if (member.info.role() == ROLE_PLAYER)
                Spawn(room, member, nowMs);
    }

    void Game::EnterFinished(Room& room, std::int64_t nowMs)
    {
        room.phase = PHASE_FINISHED;
        room.phaseEndsMs = nowMs + match_.finishedMs;
        room.bullets.clear();

        room.results.clear();
        for (const Member& member : room.members)
        {
            if (!member.spawnedThisMatch)
                continue;
            MatchResultEntry entry;
            entry.set_player_id(member.info.player_id());
            entry.set_display_name(member.info.display_name());
            entry.set_character_id(member.info.character_id());
            entry.set_kills(member.kills);
            entry.set_deaths(member.deaths);
            room.results.push_back(entry);
        }
        std::sort(room.results.begin(), room.results.end(), [](const MatchResultEntry& a, const MatchResultEntry& b) {
            if (a.kills() != b.kills())
                return a.kills() > b.kills();
            if (a.deaths() != b.deaths())
                return a.deaths() < b.deaths();
            return a.player_id() < b.player_id();
        });

        for (Member& member : room.members)
        {
            member.character.alive = false;
            member.character.awaitingRespawn = false;
        }
        LOG_INFO("game") << "room " << room.id << ": FINISHED (" << room.results.size() << " results)";
        PublishMatchState(room, nowMs);
        for (Member& member : room.members)
            ApplyPending(room, member);
    }

    void Game::PublishMatchState(const Room& room, std::int64_t nowMs)
    {
        Envelope push;
        ResMatchStatePush* state = push.mutable_res_match_state_push();
        state->set_room_id(room.id);
        FillMatchState(room, nowMs, state->mutable_state());
        transport_.Publish(room.id, push);
    }

    void Game::FillMatchState(const Room& room, std::int64_t nowMs, MatchState* out) const
    {
        out->set_phase(room.phase);
        out->set_remaining_ms(static_cast<std::uint32_t>(std::max<std::int64_t>(0, room.phaseEndsMs - nowMs)));
        out->set_sent_at_ms(WallClockMs()); // U8: lets clients order states (join reply vs push).
        if (room.phase == PHASE_FINISHED)
            for (const MatchResultEntry& entry : room.results)
                *out->add_results() = entry;
    }

    void Game::FillGameConfig(GameConfig* out) const
    {
        for (std::uint32_t id = 1; id <= kCharacterCount; ++id)
        {
            const CharacterConfig& c = *game_.Character(id);
            CharacterDef* def = out->add_characters();
            def->set_character_id(id);
            def->set_name(c.name);
            def->set_max_hp(c.maxHp);
            def->set_move_speed(static_cast<float>(c.moveSpeed));
            def->set_magazine(c.magazine);
            def->set_fire_interval_ms(static_cast<std::uint32_t>(c.fireIntervalMs));
            def->set_reload_ms(static_cast<std::uint32_t>(c.reloadMs));
            def->set_damage(c.damage);
        }
        out->set_bullet_speed(bullets_.speed);
        out->set_bullet_lifetime_ms(static_cast<std::uint32_t>(game_.bulletLifetimeMs));
        out->set_bullet_radius(bullets_.radius);
        out->set_respawn_ms(static_cast<std::uint32_t>(game_.respawnMs));
    }

    void Game::Tick(Room& room, std::int64_t nowMs)
    {
        if (nowMs >= room.phaseEndsMs)
        {
            switch (room.phase)
            {
            case PHASE_STARTING: EnterOngoing(room, nowMs); break;
            case PHASE_ONGOING: EnterFinished(room, nowMs); break;
            default: EnterStarting(room, nowMs); break;
            }
        }
        ++room.tick;
        if (room.phase != PHASE_ONGOING)
            return;

        for (Member& member : room.members)
        {
            CharacterState& c = member.character;
            if (c.alive && c.reloading && nowMs >= c.reloadDoneMs)
            {
                c.reloading = false;
                c.ammo = CharacterOf(c).magazine;
            }
        }
        StepBullets(room, nowMs);

        if (nowMs >= room.nextSnapshotMs)
        {
            PublishSnapshot(room);
            room.nextSnapshotMs += snapshotIntervalMs_;
            if (room.nextSnapshotMs <= nowMs)
                room.nextSnapshotMs = nowMs + snapshotIntervalMs_;
        }
    }

    // --- Lobby state and pending changes (A13) ---

    RoomResult Game::SetLobbyState(Room& room, Member& member, PlayerRole role, std::uint32_t characterId)
    {
        if (role != ROLE_PLAYER && role != ROLE_SPECTATOR)
            return ROOM_INVALID_CHARACTER; // Unknown role value from a newer client.
        if (role == ROLE_PLAYER && game_.Character(characterId) == nullptr)
            return ROOM_INVALID_CHARACTER;
        // A pending player -> spectator still holds its slot, so count roles as they are now.
        if (role == ROLE_PLAYER && member.info.role() != ROLE_PLAYER && room.PlayerCount() >= room.maxPlayers)
            return ROOM_PLAYERS_FULL;

        const std::uint32_t character = role == ROLE_PLAYER ? characterId : 0;
        PlayerInfo& info = member.info;
        if (member.character.alive)
        {
            // Applied when the character dies or ONGOING ends.
            const bool same = role == info.role() && character == info.character_id();
            info.set_has_pending_change(!same);
            info.set_pending_role(same ? ROLE_SPECTATOR : role);
            info.set_pending_character_id(same ? 0 : character);
            return ROOM_OK;
        }

        info.set_role(role);
        info.set_character_id(character);
        info.clear_has_pending_change();
        info.clear_pending_role();
        info.clear_pending_character_id();
        if (role != ROLE_PLAYER)
            member.character.awaitingRespawn = false;
        return ROOM_OK;
    }

    void Game::AfterLobbyStateChange(Room& room, std::uint32_t playerId, std::int64_t nowMs)
    {
        Member* member = room.Find(playerId);
        if (member == nullptr || room.phase != PHASE_ONGOING || member->info.role() != ROLE_PLAYER)
            return;
        CharacterState& c = member->character;
        if (c.alive || c.awaitingRespawn)
            return; // Alive, or a dead player who respawns with ReqRespawn (U7).
        // Was a spectator: spawn at once (A13), unless it died less than respawn_ms ago
        // (player -> spectator -> player); then it waits for ReqRespawn like any dead player.
        if (nowMs >= c.respawnAllowedAtMs)
            Spawn(room, *member, nowMs);
        else
            c.awaitingRespawn = true;
    }

    void Game::ApplyPending(Room& room, Member& member)
    {
        PlayerInfo& info = member.info;
        if (!info.has_pending_change())
            return;
        const std::uint32_t playersBefore = room.PlayerCount();
        info.set_role(info.pending_role());
        info.set_character_id(info.pending_role() == ROLE_PLAYER ? info.pending_character_id() : 0);
        info.clear_has_pending_change();
        info.clear_pending_role();
        info.clear_pending_character_id();
        LOG_INFO("game") << "player " << info.player_id() << " in room " << room.id << ": pending change applied ("
                          << (info.role() == ROLE_PLAYER ? "player, character " + std::to_string(info.character_id())
                                                         : std::string("spectator"))
                          << ")";

        Envelope push;
        ResLobbyStatePush* state = push.mutable_res_lobby_state_push();
        state->set_room_id(room.id);
        *state->mutable_player() = info;
        transport_.Publish(room.id, push);
        if (room.PlayerCount() != playersBefore && onPlayerCountChanged_)
            onPlayerCountChanged_();
    }

    // --- Characters (S7) ---

    const CharacterConfig& Game::CharacterOf(const CharacterState& character) const
    {
        const CharacterConfig* c = game_.Character(character.characterId);
        return c != nullptr ? *c : game_.characters[0];
    }

    void Game::Spawn(Room& room, Member& member, std::int64_t nowMs)
    {
        // The spawn point farthest from living enemies; a random one if nobody is alive.
        std::size_t chosen = std::uniform_int_distribution<std::size_t>(0, map_.spawns.size() - 1)(random_);
        float bestDistance = -1.0f;
        for (std::size_t i = 0; i < map_.spawns.size(); ++i)
        {
            float nearest = std::numeric_limits<float>::max();
            for (const Member& other : room.members)
                if (other.character.alive && other.info.player_id() != member.info.player_id())
                    nearest = std::min(nearest, Length(other.character.position - map_.spawns[i].position));
            if (nearest != std::numeric_limits<float>::max() && nearest > bestDistance)
            {
                bestDistance = nearest;
                chosen = i;
            }
        }
        const MapSpawn& spawn = map_.spawns[chosen];

        CharacterState& c = member.character;
        c = CharacterState();
        c.alive = true;
        c.characterId = member.info.character_id();
        const CharacterConfig& stats = CharacterOf(c);
        c.position = spawn.position;
        c.yaw = spawn.yawDeg;
        c.hp = stats.maxHp;
        c.ammo = stats.magazine;
        c.lastMoveMs = nowMs;
        member.spawnedThisMatch = true;

        Envelope push;
        ResSpawnPush* spawnPush = push.mutable_res_spawn_push();
        spawnPush->set_room_id(room.id);
        FillPlayerState(member, spawnPush->mutable_player());
        transport_.Publish(room.id, push);
        // Debug: one line per (re)spawn.
        LOG_DEBUG("game") << "room " << room.id << ": player " << member.info.player_id() << " spawned at spawn " << chosen + 1
                          << " (character " << c.characterId << ")";
    }

    void Game::Kill(Room& room, std::uint32_t victimId, std::uint32_t killerId, std::uint32_t killerAccountId,
                    std::int64_t nowMs)
    {
        Member* victim = room.Find(victimId);
        if (victim == nullptr || !victim->character.alive)
            return;
        victim->character.alive = false;
        victim->character.hp = 0;
        ++victim->deaths;
        // Match results count the kill only while the killer is in the room (A13)...
        Member* killer = killerId != 0 && killerId != victimId ? room.Find(killerId) : nullptr;
        if (killer != nullptr)
            ++killer->kills;
        // ... the ranking score always goes to the bullet owner's account (A76).
        ScoreBook score;
        ScoreDeath(scoreRules_, victim->accountId, killerId != victimId ? killerAccountId : 0, &score);
        if (onScore_)
            onScore_(score);

        // A pending change takes effect now (A13); the respawn uses the new state. No
        // automatic respawn: the victim sends ReqRespawn after respawn_ms (U7).
        const bool canRespawn = (victim->info.has_pending_change() ? victim->info.pending_role() : victim->info.role())
            == ROLE_PLAYER;
        victim->character.awaitingRespawn = canRespawn;
        victim->character.respawnAllowedAtMs = nowMs + game_.respawnMs;

        Envelope push;
        ResDeathPush* death = push.mutable_res_death_push();
        death->set_room_id(room.id);
        death->set_victim_id(victimId);
        death->set_killer_id(killerId);
        death->set_respawn_in_ms(canRespawn ? static_cast<std::uint32_t>(game_.respawnMs) : 0);
        death->set_can_respawn(canRespawn);
        transport_.Publish(room.id, push);
        LOG_INFO("game") << "room " << room.id << ": player " << victimId << " died (killer " << killerId
                         << "; score: account " << victim->accountId << " -" << scoreRules_.deathPoints
                         << (killerAccountId != 0 && killerAccountId != victim->accountId
                                 ? ", account " + std::to_string(killerAccountId) + " +" + std::to_string(scoreRules_.killPoints)
                                 : std::string())
                         << ")";

        ApplyPending(room, *victim);
    }

    void Game::FillPlayerState(const Member& member, PlayerState* out) const
    {
        const CharacterState& c = member.character;
        out->set_player_id(member.info.player_id());
        out->set_character_id(c.characterId);
        out->set_alive(c.alive);
        ToProto(c.position, out->mutable_position());
        out->set_yaw(c.yaw);
        out->set_pitch(c.pitch);
        ToProto(c.velocity, out->mutable_velocity());
        out->set_hp(c.hp);
        out->set_ammo(c.ammo);
        out->set_reloading(c.reloading);
    }

    void Game::PublishSnapshot(const Room& room)
    {
        Envelope push;
        ResSnapshotPush* snapshot = push.mutable_res_snapshot_push();
        for (const Member& member : room.members)
            if (member.character.alive)
                FillPlayerState(member, snapshot->add_players());
        if (snapshot->players_size() == 0)
            return; // Nothing to show; deaths were pushed already.
        snapshot->set_room_id(room.id);
        snapshot->set_tick(room.tick);
        transport_.Publish(room.id, push);
    }

    // --- Requests (S7) ---

    void Game::OnMove(Room& room, std::uint32_t playerId, const ReqMove& req, std::int64_t nowMs)
    {
        Member* member = room.Find(playerId);
        if (room.phase != PHASE_ONGOING || member == nullptr || !member->character.alive)
            return;
        CharacterState& c = member->character;

        const Float3 position = FromProto(req.position());
        const Float3 velocity = FromProto(req.velocity());
        if (!IsFinite(position) || !IsFinite(velocity) || !std::isfinite(req.yaw()) || !std::isfinite(req.pitch()))
            return;
        if (req.seq() != 0 && req.seq() <= c.lastMoveSeq)
            return; // Old or repeated.
        if (!map_.InsideForPose(position) || Length(velocity) > kMaxReportedSpeed)
            return;
        // No implausible jump since the last accepted pose (A12). The allowance grows with
        // time, so a client that was rejected catches up once enough time has passed.
        const float dt = static_cast<float>(nowMs - c.lastMoveMs) / 1000.0f;
        const float maxHorizontal = static_cast<float>(CharacterOf(c).moveSpeed) * kMoveSpeedSlack * dt + kMoveDistanceSlack;
        const float maxVertical = kMaxVerticalSpeed * dt + kMoveDistanceSlack;
        if (HorizontalDistance(position, c.position) > maxHorizontal || std::fabs(position.y - c.position.y) > maxVertical)
            return;

        c.position = position;
        c.velocity = velocity;
        c.yaw = req.yaw();
        c.pitch = std::max(-90.0f, std::min(90.0f, req.pitch()));
        c.lastMoveMs = nowMs;
        c.lastMoveSeq = req.seq();

        if (position.y < map_.boundsMin.y)
            Kill(room, playerId, 0, 0, nowMs); // Fell below the kill height: no killer, still a death (A76).
    }

    void Game::OnFire(Room& room, std::uint32_t playerId, const ReqFire& req, std::int64_t nowMs)
    {
        Member* member = room.Find(playerId);
        if (room.phase != PHASE_ONGOING || member == nullptr || !member->character.alive)
            return;
        CharacterState& c = member->character;
        const CharacterConfig& stats = CharacterOf(c);

        const Float3 origin = FromProto(req.origin());
        const Float3 direction = FromProto(req.direction());
        if (!IsFinite(origin) || !IsFinite(direction) || Length(direction) < 1e-3f)
            return;
        const Float3 eye = c.position + Float3(0.0f, kEyeHeight, 0.0f);
        if (Length(origin - eye) > kMaxFireOriginOffset)
        {
            // Debug: a bad client can trigger this on every ReqFire.
            LOG_DEBUG("game") << "room " << room.id << ": shot from player " << playerId << " dropped (origin too far from its pose)";
            return;
        }
        if (c.reloading)
            return;
        if (c.ammo <= 0)
        {
            c.reloading = true; // Firing with an empty magazine reloads (A16).
            c.reloadDoneMs = nowMs + stats.reloadMs;
            return;
        }
        if (c.hasFired && nowMs - c.lastFireMs < stats.fireIntervalMs - kFireIntervalToleranceMs)
            return;

        --c.ammo;
        c.lastFireMs = nowMs;
        c.hasFired = true;
        room.bullets.push_back(MakeBullet(room.nextBulletId++, playerId, req.shot_seq(), stats.damage, origin, direction, bullets_));
        room.bullets.back().ownerAccountId = member->accountId; // Kept if the shooter leaves (A76).
        const Bullet& bullet = room.bullets.back();

        Envelope push;
        ResBulletPush* shot = push.mutable_res_bullet_push();
        shot->set_room_id(room.id);
        shot->set_bullet_id(bullet.id);
        shot->set_owner_id(playerId);
        ToProto(bullet.position, shot->mutable_origin());
        ToProto(bullet.velocity, shot->mutable_velocity());
        shot->set_shot_seq(req.shot_seq());
        transport_.Publish(room.id, push);
    }

    void Game::OnReload(Room& room, std::uint32_t playerId, std::int64_t nowMs)
    {
        Member* member = room.Find(playerId);
        if (room.phase != PHASE_ONGOING || member == nullptr || !member->character.alive)
            return;
        CharacterState& c = member->character;
        const CharacterConfig& stats = CharacterOf(c);
        if (c.reloading || c.ammo >= stats.magazine)
            return;
        c.reloading = true;
        c.reloadDoneMs = nowMs + stats.reloadMs;
    }

    void Game::OnRespawn(Room& room, std::uint32_t playerId, std::int64_t nowMs)
    {
        Member* member = room.Find(playerId);
        const char* reason = nullptr;
        if (member == nullptr)
            return;
        if (room.phase != PHASE_ONGOING)
            reason = "not ONGOING";
        else if (member->info.role() != ROLE_PLAYER)
            reason = "not a player";
        else if (member->character.alive)
            reason = "alive";
        else if (nowMs < member->character.respawnAllowedAtMs)
            reason = "too early";
        if (reason != nullptr)
        {
            LOG_DEBUG("game") << "room " << room.id << ": respawn from player " << playerId << " ignored (" << reason << ")";
            return;
        }
        Spawn(room, *member, nowMs);
    }

    // --- Bullets (S7); flight and collision are in Bullets.cpp ---

    void Game::StepBullets(Room& room, std::int64_t nowMs)
    {
        std::vector<BulletTarget> targets;
        for (const Member& member : room.members)
            if (member.character.alive)
                targets.push_back({ member.info.player_id(), member.character.position });

        // Kill() below publishes and changes members, never room.bullets.
        std::vector<Bullet> flying;
        flying.reserve(room.bullets.size());
        for (Bullet& bullet : room.bullets)
        {
            const BulletStep step = StepBullet(bullet, tickSeconds_, map_, targets, bullets_);
            if (step.outcome == BulletStep::Flying)
            {
                flying.push_back(bullet);
                continue;
            }

            Envelope push;
            ResHitPush* hit = push.mutable_res_hit_push();
            hit->set_room_id(room.id);
            hit->set_bullet_id(bullet.id);
            ToProto(step.point, hit->mutable_point());
            Member* victim = step.outcome == BulletStep::HitPlayer ? room.Find(step.victimId) : nullptr;
            if (victim == nullptr || !victim->character.alive)
            {
                transport_.Publish(room.id, push);
                continue;
            }

            const std::int32_t damage = bullet.damage;
            CharacterState& vc = victim->character;
            vc.hp = std::max(0, vc.hp - damage);
            hit->set_victim_id(step.victimId);
            hit->set_damage(damage);
            hit->set_hp_after(vc.hp);
            transport_.Publish(room.id, push);

            if (vc.hp <= 0)
            {
                Kill(room, step.victimId, bullet.ownerId, bullet.ownerAccountId, nowMs);
                targets.erase(std::remove_if(targets.begin(), targets.end(),
                                             [&](const BulletTarget& t) { return t.playerId == step.victimId; }),
                              targets.end());
            }
        }
        room.bullets = std::move(flying);
    }
}
