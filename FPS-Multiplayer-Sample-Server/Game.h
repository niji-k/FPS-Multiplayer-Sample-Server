#pragma once

// Match loop (task S6, decision A13) and gameplay (task S7, decisions A12 and A14).
//
// Every room loops STARTING -> ONGOING -> FINISHED -> STARTING from its creation.
// RoomManager owns membership and chat; it forwards lobby-state and gameplay requests
// here and calls Tick for every room at game.tick_hz.
//
//   STARTING  No characters. Kills/deaths reset when it begins. Lobby changes apply at once.
//   ONGOING   Every player spawns. Spectators who become players spawn at once. A player
//             with a live character who changes role/character gets a pending change,
//             applied on death (or when ONGOING ends). Dead players respawn when they
//             send ReqRespawn (U7), at least game.respawn_ms after death, at the spawn
//             point farthest from living enemies. There is no automatic respawn.
//   FINISHED  Characters despawn, bullets vanish, pending changes apply. Results: every
//             member who spawned this match, by kills desc, deaths asc, player_id asc.
//
// Movement is client-authoritative with sanity checks; combat is server-authoritative.
// Bullet flight and collision live in Bullets.cpp.
// Ranking score (S17, A76): every death is reported to onScore as a ScoreBook (Scoring.h):
// the victim's account loses game.death_points, the account that fired the bullet gains
// game.kill_points. Per-match kills/deaths (results) are separate and unchanged.

#include "Bullets.h"
#include "Config.h"
#include "Map.h"
#include "Room.h"
#include "Scoring.h"
#include "gameplay.pb.h"

#include <cstdint>
#include <functional>
#include <random>

namespace fps
{
    class Transport;

    class Game
    {
    public:
        // Sanity limits for client input (A12).
        static constexpr float kMoveSpeedSlack = 1.5f;      // Horizontal: move_speed * this * dt ...
        static constexpr float kMoveDistanceSlack = 0.5f;   // ... + this many meters.
        static constexpr float kMaxVerticalSpeed = 30.0f;   // Vertical: this * dt + kMoveDistanceSlack.
        static constexpr float kMaxReportedSpeed = 100.0f;  // ReqMove.velocity length.
        static constexpr float kMaxFireOriginOffset = 1.5f; // ReqFire.origin vs the server's eye position.
        static constexpr std::int64_t kFireIntervalToleranceMs = 20; // Network jitter allowance.

        // onPlayerCountChanged: called when Game changes a member's role (pending change
        // applied), so the owner can push the lobby list. onScore: called once per death
        // with the score changes (S17); it must not block (the tick loop calls it).
        Game(Transport& transport, const MatchConfig& match, const GameplayConfig& game, const MapData& map,
             std::function<void()> onPlayerCountChanged, std::function<void(const ScoreBook&)> onScore);

        std::int64_t TickIntervalMs() const { return tickIntervalMs_; }

        // A new room: starts in STARTING.
        void BeginRoom(Room& room, std::int64_t nowMs);
        // One tick for one room: phase changes, reloads, bullets, snapshots.
        void Tick(Room& room, std::int64_t nowMs);

        // ReqSetLobbyState after the membership check. On ROOM_OK the member's PlayerInfo
        // is updated (applied, or pending while the character is alive). The caller replies
        // and publishes ResLobbyStatePush, then calls AfterLobbyStateChange.
        RoomResult SetLobbyState(Room& room, Member& member, PlayerRole role, std::uint32_t characterId);
        // Spawns the member if the change made it a player during ONGOING with no character.
        void AfterLobbyStateChange(Room& room, std::uint32_t playerId, std::int64_t nowMs);

        // Fire-and-forget gameplay requests. Invalid ones are dropped.
        void OnMove(Room& room, std::uint32_t playerId, const ReqMove& req, std::int64_t nowMs);
        void OnFire(Room& room, std::uint32_t playerId, const ReqFire& req, std::int64_t nowMs);
        void OnReload(Room& room, std::uint32_t playerId, std::int64_t nowMs);
        void OnRespawn(Room& room, std::uint32_t playerId, std::int64_t nowMs);

        // Every MatchState the server sends is built here (pushes and create/join replies);
        // sent_at_ms is the wall clock at that moment (U8).
        void FillMatchState(const Room& room, std::int64_t nowMs, MatchState* out) const;
        void FillGameConfig(GameConfig* out) const;

    private:
        void EnterStarting(Room& room, std::int64_t nowMs);
        void EnterOngoing(Room& room, std::int64_t nowMs);
        void EnterFinished(Room& room, std::int64_t nowMs);
        void PublishMatchState(const Room& room, std::int64_t nowMs);

        void Spawn(Room& room, Member& member, std::int64_t nowMs);
        // killerAccountId: the bullet owner's account (0 = no killer); scored even if that
        // player is no longer in the room (A76).
        void Kill(Room& room, std::uint32_t victimId, std::uint32_t killerId, std::uint32_t killerAccountId,
                  std::int64_t nowMs);
        // Applies a pending change, if any, and publishes the lobby state.
        void ApplyPending(Room& room, Member& member);
        void StepBullets(Room& room, std::int64_t nowMs);
        void PublishSnapshot(const Room& room);

        void FillPlayerState(const Member& member, PlayerState* out) const;
        const CharacterConfig& CharacterOf(const CharacterState& character) const;

        Transport& transport_;
        const MatchConfig match_;
        const GameplayConfig game_;
        const MapData& map_;
        const std::function<void()> onPlayerCountChanged_;
        const std::function<void(const ScoreBook&)> onScore_;
        ScoreRules scoreRules_;
        BulletSettings bullets_;
        std::int64_t tickIntervalMs_;
        float tickSeconds_;
        std::int64_t snapshotIntervalMs_;
        std::mt19937 random_;
    };
}
