#pragma once

// Room data shared by RoomManager (membership, chat) and Game (match loop, gameplay).

#include "Bullets.h"
#include "Geometry.h"
#include "chat.pb.h"
#include "match.pb.h"
#include "room.pb.h"

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace fps
{
    // A member's character during ONGOING (task S7).
    struct CharacterState
    {
        bool alive = false;
        std::uint32_t characterId = 0;  // Character of the current (or last) life.
        Float3 position;                // Feet.
        Float3 velocity;
        float yaw = 0.0f;
        float pitch = 0.0f;
        std::int32_t hp = 0;
        std::int32_t ammo = 0;
        bool reloading = false;
        std::int64_t reloadDoneMs = 0;
        std::int64_t lastFireMs = 0;
        bool hasFired = false;           // lastFireMs is valid.
        std::int64_t lastMoveMs = 0;     // Time of the last accepted pose (or the spawn).
        std::uint32_t lastMoveSeq = 0;
        bool awaitingRespawn = false;        // Died as a player this ONGOING; spawns only on ReqRespawn (U7).
        std::int64_t respawnAllowedAtMs = 0; // Death time + game.respawn_ms.
    };

    struct Member
    {
        PlayerInfo info;  // Role, character, pending change (as sent to clients).
        std::uint32_t accountId = 0; // Ranking score goes to the account (S17, A76), never shown to clients.
        // Per match; reset when STARTING begins.
        std::uint32_t kills = 0;
        std::uint32_t deaths = 0;
        bool spawnedThisMatch = false;
        CharacterState character;
    };

    struct Room
    {
        std::uint32_t id = 0;
        std::string name;
        std::uint32_t maxPlayers = 0;
        std::vector<Member> members;          // Join order.
        std::deque<ChatMessage> chatHistory;  // Last chat.history_size messages, oldest first.
        std::uint32_t nextChatSeq = 1;

        // Match loop (task S6).
        MatchPhase phase = PHASE_UNSPECIFIED;
        std::int64_t phaseEndsMs = 0;          // Steady clock.
        std::vector<MatchResultEntry> results; // Set when FINISHED begins.

        // Gameplay (task S7).
        std::uint32_t tick = 0;
        std::int64_t nextSnapshotMs = 0;
        std::vector<Bullet> bullets;
        std::uint32_t nextBulletId = 1;

        std::uint32_t PlayerCount() const
        {
            std::uint32_t count = 0;
            for (const Member& member : members)
                if (member.info.role() == ROLE_PLAYER)
                    ++count;
            return count;
        }

        Member* Find(std::uint32_t playerId)
        {
            for (Member& member : members)
                if (member.info.player_id() == playerId)
                    return &member;
            return nullptr;
        }

        int IndexOf(std::uint32_t playerId) const
        {
            for (std::size_t i = 0; i < members.size(); ++i)
                if (members[i].info.player_id() == playerId)
                    return static_cast<int>(i);
            return -1;
        }
    };
}
