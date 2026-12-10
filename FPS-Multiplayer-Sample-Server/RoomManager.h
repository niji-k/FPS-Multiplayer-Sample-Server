#pragma once

// Room state, room requests (task S3), chat (task S5) and idle sessions (task S9).
// The match loop and gameplay of each room (tasks S6, S7) are in Game; RoomManager
// forwards lobby-state and gameplay requests to it and ticks every room.
// One client connection (ROUTER routing id) is one session. A session must log in
// (auth, S14, A71) before any room request; the login gives it a player id and the
// account's nickname, used as every display_name. One account is online on at most
// one connection: a second login asks first, then kicks the old one (D19).
// Register/login work (hashing, MySQL) runs on the AuthWorker thread; results are
// applied here, on the main thread, by ProcessAuthResults. Ranking page reads (S8) run on
// the RankingWorker thread; ProcessRankingResults answers them.
// Rooms are removed when their last member leaves; their chat history goes with them.
// A session that sends nothing for session.max_offline_ms (server.cfg, default 10 s, D26)
// is removed as if it had sent ReqLeaveRoom (decision A6) and logged out. Clients ping
// every 2 s, which keeps them alive.

#include "AuthWorker.h"
#include "Chat.h"
#include "Config.h"
#include "Game.h"
#include "RankingWorker.h"
#include "Room.h"
#include "auth.pb.h"
#include "gameplay.pb.h"
#include "ranking.pb.h"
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
        static constexpr std::uint32_t kDefaultMaxPlayers   = 8;
        static constexpr std::uint32_t kMaxPlayersLimit     = 16;
        static constexpr std::size_t   kMaxMembers          = 32; // Players + spectators.

        // Score changes from every death go to `ranking` (S18).
        RoomManager(Transport& transport, const ServerConfig& config, const MapData& map, AuthWorker& auth,
                    RankingWorker& ranking);

        std::int64_t TickIntervalMs() const { return game_.TickIntervalMs(); }
        // One game tick for every room (match phases, bullets, snapshots).
        void Tick(std::int64_t nowMs);

        // Records activity for a routing id. Call for every message it sends.
        // nowMs is a steady (monotonic) clock.
        void Touch(const std::string& routingId, std::int64_t nowMs);
        // Removes sessions idle for more than session.max_offline_ms: leaves their room
        // (leave push + list push, like ReqLeaveRoom), logs out and frees the session.
        void RemoveIdleSessions(std::int64_t nowMs);

        // Auth (S14). Only ping, register and login are allowed before login; the
        // Dispatcher checks IsLoggedIn for everything else (ERROR_NOT_AUTHENTICATED).
        bool IsLoggedIn(const std::string& routingId) const;
        void OnRegister(const std::string& routingId, std::uint32_t requestId, const ReqRegister& req);
        void OnLogin(const std::string& routingId, std::uint32_t requestId, const ReqLogin& req);
        void OnLogout(const std::string& routingId, std::uint32_t requestId, const ReqLogout& req);
        // Applies finished worker results (replies, logins, kicks). Call once per loop.
        void ProcessAuthResults();

        // Ranking page (S8, A78, A88-A89). Logged in only (Dispatcher). One read per session
        // at a time: another one gets RANKING_BUSY at once.
        void OnRanking(const std::string& routingId, std::uint32_t requestId, const ReqRanking& req);
        // Answers finished ranking reads from the RankingWorker. Call once per loop.
        void ProcessRankingResults();

        void OnRoomList(const std::string& routingId, std::uint32_t requestId, const ReqRoomList& req);
        void OnCreateRoom(const std::string& routingId, std::uint32_t requestId, const ReqCreateRoom& req);
        void OnJoinRoom(const std::string& routingId, std::uint32_t requestId, const ReqJoinRoom& req);
        void OnLeaveRoom(const std::string& routingId, std::uint32_t requestId, const ReqLeaveRoom& req);
        void OnSetLobbyState(const std::string& routingId, std::uint32_t requestId, const ReqSetLobbyState& req);
        void OnChat(const std::string& routingId, std::uint32_t requestId, const ReqChat& req, std::int64_t nowMs);
        // Fire-and-forget gameplay requests (no reply).
        void OnMove(const std::string& routingId, const ReqMove& req, std::int64_t nowMs);
        void OnFire(const std::string& routingId, const ReqFire& req, std::int64_t nowMs);
        void OnReload(const std::string& routingId, std::int64_t nowMs);
        void OnRespawn(const std::string& routingId, std::int64_t nowMs);

    private:
        struct Session
        {
            // Set at login, cleared at logout/kick. playerId != 0 <=> logged in.
            std::uint32_t playerId = 0;
            std::uint32_t accountId = 0;
            std::string nickname;
            std::uint32_t roomId = 0;   // 0 = not in a room.
            // A register/login with the worker: its ticket (0 = none) and request.
            std::uint64_t authTicket = 0;
            std::uint32_t authRequestId = 0;
            bool kickExisting = false;  // Of the pending login (D19).
            // A ranking read with the worker (S8): its ticket (0 = none) and request.
            std::uint64_t rankingTicket = 0;
            std::uint32_t rankingRequestId = 0;
            std::int64_t lastSeenMs = 0;
            chat::RateLimiter chatLimiter; // Per player, so leaving and rejoining does not reset it.
        };

        Session& SessionFor(const std::string& routingId);
        // Leaves the room (pushes as for ReqLeaveRoom) and clears the login.
        void LogOut(Session& session);
        void ApplyLogin(const std::string& routingId, Session& session, const AuthOutcome& outcome);
        // The room the routing id's session is in, or null.
        Room* RoomOf(const std::string& routingId, std::uint32_t* playerId);
        void FillRoomInfo(const Room& room, RoomInfo* out) const;
        void FillRoomList(google::protobuf::RepeatedPtrField<RoomSummary>* out) const;
        void PushRoomList();
        // Removes the member; publishes the leave push; removes the room if empty.
        void RemoveMember(Session& session);

        Transport& transport_;
        AuthWorker& auth_;
        RankingWorker& ranking_;
        const ChatConfig chatConfig_;
        const SessionConfig sessionConfig_;
        Game game_;
        bool roomListDirty_ = false; // Set by Game when a pending change alters a player count.
        std::map<std::uint32_t, Room> rooms_;                  // Ordered by id = list order.
        std::unordered_map<std::string, Session> sessions_;   // Key: routing id.
        std::unordered_map<std::uint32_t, std::string> online_; // account id -> routing id of its session.
        std::unordered_map<std::uint64_t, std::string> authTickets_; // ticket -> routing id (pending jobs).
        std::uint64_t nextAuthTicket_ = 1;
        std::unordered_map<std::uint64_t, std::string> rankingTickets_; // ticket -> routing id (pending reads).
        std::uint64_t nextRankingTicket_ = 1;
        std::uint32_t nextRoomId_ = 1;
        std::uint32_t nextPlayerId_ = 1;
    };
}
