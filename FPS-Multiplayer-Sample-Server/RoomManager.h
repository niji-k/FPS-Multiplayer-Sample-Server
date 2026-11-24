#pragma once

// Room state and room requests (task S3).
// One client connection (ROUTER routing id) is one player (provisional identity, D2).
// Rooms are removed when their last member leaves.
// Known gap until S9: a client that disconnects without ReqLeaveRoom stays a member.

#include "room.pb.h"

#include <cstdint>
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

        explicit RoomManager(Transport& transport);

        void OnRoomList(const std::string& routingId, std::uint32_t requestId, const ReqRoomList& req);
        void OnCreateRoom(const std::string& routingId, std::uint32_t requestId, const ReqCreateRoom& req);
        void OnJoinRoom(const std::string& routingId, std::uint32_t requestId, const ReqJoinRoom& req);
        void OnLeaveRoom(const std::string& routingId, std::uint32_t requestId, const ReqLeaveRoom& req);
        void OnSetLobbyState(const std::string& routingId, std::uint32_t requestId, const ReqSetLobbyState& req);

    private:
        struct Session
        {
            std::uint32_t playerId = 0;
            std::uint32_t roomId = 0; // 0 = not in a room.
        };

        struct Room
        {
            std::uint32_t id = 0;
            std::string name;
            std::uint32_t maxPlayers = 0;
            std::vector<PlayerInfo> members; // Join order.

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
        std::map<std::uint32_t, Room> rooms_;                  // Ordered by id = list order.
        std::unordered_map<std::string, Session> sessions_;   // Key: routing id. Grows until S9.
        std::uint32_t nextRoomId_ = 1;
        std::uint32_t nextPlayerId_ = 1;
    };
}
