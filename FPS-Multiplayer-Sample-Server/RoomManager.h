#pragma once

// Room state, room requests (task S3), chat (task S5) and idle sessions (task S9).
// One client connection (ROUTER routing id) is one player (provisional identity, D2).
// Rooms are removed when their last member leaves; their chat history goes with them.
// A session that sends nothing for kSessionTimeoutMs is removed as if it had sent
// ReqLeaveRoom (decision A6). Clients ping every 2 s, which keeps them alive.

#include "Chat.h"
#include "Config.h"
#include "room.pb.h"

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace fps
{
    class Transport;

    class RoomManager
    {
    public:
        // Limits. Room names and display names are measured in UTF-8 bytes.
        static constexpr std::size_t   kMaxRoomNameBytes    = 32;
        static constexpr std::size_t   kMaxDisplayNameBytes = 16;
        static constexpr std::uint32_t kDefaultMaxPlayers   = 8;
        static constexpr std::uint32_t kMaxPlayersLimit     = 16;
        static constexpr std::size_t   kMaxMembers          = 32; // Players + spectators.
        static constexpr std::int64_t  kSessionTimeoutMs    = 10000;

        RoomManager(Transport& transport, const ChatConfig& chatConfig);

        // Records activity for a routing id. Call for every message it sends.
        // nowMs is a steady (monotonic) clock.
        void Touch(const std::string& routingId, std::int64_t nowMs);
        // Removes sessions idle for more than kSessionTimeoutMs: leaves their room
        // (leave push + list push, like ReqLeaveRoom) and frees the session.
        void RemoveIdleSessions(std::int64_t nowMs);

        void OnRoomList(const std::string& routingId, std::uint32_t requestId, const ReqRoomList& req);
        void OnCreateRoom(const std::string& routingId, std::uint32_t requestId, const ReqCreateRoom& req);
        void OnJoinRoom(const std::string& routingId, std::uint32_t requestId, const ReqJoinRoom& req);
        void OnLeaveRoom(const std::string& routingId, std::uint32_t requestId, const ReqLeaveRoom& req);
        void OnSetLobbyState(const std::string& routingId, std::uint32_t requestId, const ReqSetLobbyState& req);
        void OnChat(const std::string& routingId, std::uint32_t requestId, const ReqChat& req, std::int64_t nowMs);

    private:
        struct Session
        {
            std::uint32_t playerId = 0; // 0 until the first room or chat request.
            std::uint32_t roomId = 0;   // 0 = not in a room.
            std::int64_t lastSeenMs = 0;
            chat::RateLimiter chatLimiter; // Per player, so leaving and rejoining does not reset it.
        };

        struct Room
        {
            std::uint32_t id = 0;
            std::string name;
            std::uint32_t maxPlayers = 0;
            std::vector<PlayerInfo> members; // Join order.
            std::deque<ChatMessage> chatHistory; // Last chatConfig_.historySize, oldest first.
            std::uint32_t nextChatSeq = 1;

            std::uint32_t PlayerCount() const;
            int IndexOf(std::uint32_t playerId) const;
        };

        Session& SessionFor(const std::string& routingId);
        void FillRoomInfo(const Room& room, RoomInfo* out) const;
        void FillRoomList(google::protobuf::RepeatedPtrField<RoomSummary>* out) const;
        void PushRoomList();
        // Removes the member; publishes the leave push; removes the room if empty.
        void RemoveMember(Session& session);

        Transport& transport_;
        const ChatConfig chatConfig_;
        std::map<std::uint32_t, Room> rooms_;                  // Ordered by id = list order.
        std::unordered_map<std::string, Session> sessions_;   // Key: routing id.
        std::uint32_t nextRoomId_ = 1;
        std::uint32_t nextPlayerId_ = 1;
    };
}
