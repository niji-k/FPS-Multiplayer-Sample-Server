#include "RoomManager.h"

#include "Clock.h"
#include "Log.h"
#include "Text.h"
#include "Transport.h"
#include "envelope.pb.h"

#include <utility>
#include <vector>

namespace fps
{
    namespace
    {
        // Room names are shown to every client and logged: sanitized like chat and nicknames
        // (control chars -> spaces, trimmed), then 1-maxBytes bytes of valid UTF-8 (D25).
        bool NormalizeRoomName(const std::string& raw, std::size_t maxBytes, std::string* out)
        {
            std::string name = text::Sanitize(raw);
            if (name.empty() || name.size() > maxBytes || !text::IsValidUtf8(name))
                return false;
            *out = std::move(name);
            return true;
        }

        Envelope MakeReply(std::uint32_t requestId)
        {
            Envelope envelope;
            envelope.set_request_id(requestId);
            return envelope;
        }
    }

    // --- RoomManager ---

    RoomManager::RoomManager(Transport& transport, const ServerConfig& config, const MapData& map, AuthWorker& auth,
                             RankingWorker& ranking)
        : transport_(transport), auth_(auth), ranking_(ranking), chatConfig_(config.chat), sessionConfig_(config.session),
          game_(transport, config.match, config.game, map, [this] { roomListDirty_ = true; },
                [&ranking](const ScoreBook& score) { ranking.Add(score); })
    {
    }

    Room* RoomManager::RoomOf(const std::string& routingId, std::uint32_t* playerId)
    {
        auto session = sessions_.find(routingId);
        if (session == sessions_.end() || session->second.roomId == 0)
            return nullptr;
        auto room = rooms_.find(session->second.roomId);
        if (room == rooms_.end())
            return nullptr;
        *playerId = session->second.playerId;
        return &room->second;
    }

    void RoomManager::Tick(std::int64_t nowMs)
    {
        for (auto& entry : rooms_)
            game_.Tick(entry.second, nowMs);
        if (roomListDirty_)
        {
            roomListDirty_ = false;
            PushRoomList();
        }
    }

    void RoomManager::OnMove(const std::string& routingId, const ReqMove& req, std::int64_t nowMs)
    {
        std::uint32_t playerId = 0;
        if (Room* room = RoomOf(routingId, &playerId))
            game_.OnMove(*room, playerId, req, nowMs);
        // A fall below the kill height may have applied a pending role change.
        if (roomListDirty_)
        {
            roomListDirty_ = false;
            PushRoomList();
        }
    }

    void RoomManager::OnFire(const std::string& routingId, const ReqFire& req, std::int64_t nowMs)
    {
        std::uint32_t playerId = 0;
        if (Room* room = RoomOf(routingId, &playerId))
            game_.OnFire(*room, playerId, req, nowMs);
    }

    void RoomManager::OnReload(const std::string& routingId, std::int64_t nowMs)
    {
        std::uint32_t playerId = 0;
        if (Room* room = RoomOf(routingId, &playerId))
            game_.OnReload(*room, playerId, nowMs);
    }

    void RoomManager::OnRespawn(const std::string& routingId, std::int64_t nowMs)
    {
        std::uint32_t playerId = 0;
        if (Room* room = RoomOf(routingId, &playerId))
            game_.OnRespawn(*room, playerId, nowMs);
    }

    // Room and chat handlers run only for logged-in sessions (Dispatcher gate), so the
    // session exists (Touch) and has a player id and a nickname.
    RoomManager::Session& RoomManager::SessionFor(const std::string& routingId)
    {
        return sessions_[routingId];
    }

    void RoomManager::FillRoomInfo(const Room& room, RoomInfo* out) const
    {
        out->set_room_id(room.id);
        out->set_name(room.name);
        out->set_max_players(room.maxPlayers);
        for (const Member& member : room.members)
            *out->add_players() = member.info;
    }

    void RoomManager::FillRoomList(google::protobuf::RepeatedPtrField<RoomSummary>* out) const
    {
        for (const auto& entry : rooms_)
        {
            const Room& room = entry.second;
            RoomSummary* summary = out->Add();
            summary->set_room_id(room.id);
            summary->set_name(room.name);
            summary->set_member_count(static_cast<std::uint32_t>(room.members.size()));
            summary->set_player_count(room.PlayerCount());
            summary->set_max_players(room.maxPlayers);
        }
    }

    void RoomManager::PushRoomList()
    {
        Envelope push;
        FillRoomList(push.mutable_res_room_list_push()->mutable_rooms());
        transport_.Publish(Transport::kGlobalRoomId, push);
    }

    void RoomManager::RemoveMember(Session& session)
    {
        auto it = rooms_.find(session.roomId);
        session.roomId = 0;
        if (it == rooms_.end())
            return;

        Room& room = it->second;
        const int index = room.IndexOf(session.playerId);
        if (index >= 0)
            room.members.erase(room.members.begin() + index);

        Envelope push;
        ResLeaveRoomPush* leave = push.mutable_res_leave_room_push();
        leave->set_room_id(room.id);
        leave->set_player_id(session.playerId);
        transport_.Publish(room.id, push);

        LOG_INFO("room") << "player " << session.playerId << " left room " << room.id;
        if (room.members.empty())
        {
            LOG_INFO("room") << "room " << room.id << " removed (empty)";
            rooms_.erase(it);
        }
    }

    void RoomManager::Touch(const std::string& routingId, std::int64_t nowMs)
    {
        sessions_[routingId].lastSeenMs = nowMs;
    }

    void RoomManager::RemoveIdleSessions(std::int64_t nowMs)
    {
        std::vector<std::string> idle;
        for (const auto& entry : sessions_)
            if (nowMs - entry.second.lastSeenMs > sessionConfig_.maxOfflineMs)
                idle.push_back(entry.first);

        for (const std::string& routingId : idle)
        {
            Session& session = sessions_[routingId];
            LOG_INFO("room") << "session [" << HexId(routingId) << "] timed out (player " << session.playerId << ")";
            LogOut(session); // Leaves the room like ReqLeaveRoom; a pending auth result is dropped later.
            sessions_.erase(routingId);
        }
    }

    void RoomManager::OnRoomList(const std::string& routingId, std::uint32_t requestId, const ReqRoomList&)
    {
        Envelope reply = MakeReply(requestId);
        FillRoomList(reply.mutable_res_room_list()->mutable_rooms());
        transport_.Reply(routingId, reply);
    }

    void RoomManager::OnCreateRoom(const std::string& routingId, std::uint32_t requestId, const ReqCreateRoom& req)
    {
        Session& session = SessionFor(routingId);
        Envelope reply = MakeReply(requestId);
        ResCreateRoom* res = reply.mutable_res_create_room();

        const std::uint32_t maxPlayers = req.max_players() == 0 ? kDefaultMaxPlayers : req.max_players();
        std::string roomName;
        if (session.roomId != 0)
            res->set_result(ROOM_ALREADY_IN_ROOM);
        else if (!NormalizeRoomName(req.room_name(), kMaxRoomNameBytes, &roomName))
            res->set_result(ROOM_INVALID_ROOM_NAME);
        else if (maxPlayers > kMaxPlayersLimit)
            res->set_result(ROOM_INVALID_MAX_PLAYERS);
        else
        {
            Room& room = rooms_[nextRoomId_];
            room.id = nextRoomId_++;
            room.name = std::move(roomName);
            room.maxPlayers = maxPlayers;

            Member member;
            member.info.set_player_id(session.playerId);
            member.info.set_display_name(session.nickname); // D2: the account's nickname, never the login ID.
            member.info.set_role(ROLE_SPECTATOR);
            member.accountId = session.accountId; // Ranking score (S17).
            room.members.push_back(member);
            session.roomId = room.id;
            LOG_INFO("room") << "player " << session.playerId << " created room " << room.id << " \"" << room.name << "\"";
            const std::int64_t nowMs = SteadyMs();
            game_.BeginRoom(room, nowMs); // STARTING; nobody is subscribed yet, the reply carries it.

            res->set_result(ROOM_OK);
            FillRoomInfo(room, res->mutable_room());
            res->set_your_player_id(session.playerId);
            game_.FillMatchState(room, nowMs, res->mutable_match());
            game_.FillGameConfig(res->mutable_game());
        }

        transport_.Reply(routingId, reply);
        if (res->result() == ROOM_OK)
        {
            // The creator is the only member, so no room push is needed.
            PushRoomList();
        }
    }

    void RoomManager::OnJoinRoom(const std::string& routingId, std::uint32_t requestId, const ReqJoinRoom& req)
    {
        Session& session = SessionFor(routingId);
        Envelope reply = MakeReply(requestId);
        ResJoinRoom* res = reply.mutable_res_join_room();

        auto it = rooms_.find(req.room_id());
        if (session.roomId != 0)
            res->set_result(ROOM_ALREADY_IN_ROOM);
        else if (it == rooms_.end())
            res->set_result(ROOM_NOT_FOUND);
        else if (it->second.members.size() >= kMaxMembers)
            res->set_result(ROOM_FULL);
        else
        {
            Room& room = it->second;
            Member member;
            member.info.set_player_id(session.playerId);
            member.info.set_display_name(session.nickname);
            member.info.set_role(ROLE_SPECTATOR);
            member.accountId = session.accountId;
            room.members.push_back(member);
            session.roomId = room.id;

            res->set_result(ROOM_OK);
            FillRoomInfo(room, res->mutable_room());
            res->set_your_player_id(session.playerId);
            for (const ChatMessage& message : room.chatHistory)
                *res->add_recent_chat() = message;
            game_.FillMatchState(room, SteadyMs(), res->mutable_match());
            game_.FillGameConfig(res->mutable_game());
            LOG_INFO("room") << "player " << session.playerId << " joined room " << room.id;

            transport_.Reply(routingId, reply);

            Envelope push;
            ResEnterRoomPush* enter = push.mutable_res_enter_room_push();
            enter->set_room_id(room.id);
            *enter->mutable_player() = member.info;
            transport_.Publish(room.id, push);
            PushRoomList();
            return;
        }

        transport_.Reply(routingId, reply);
    }

    void RoomManager::OnLeaveRoom(const std::string& routingId, std::uint32_t requestId, const ReqLeaveRoom&)
    {
        Session& session = SessionFor(routingId);
        Envelope reply = MakeReply(requestId);
        ResLeaveRoom* res = reply.mutable_res_leave_room();

        if (session.roomId == 0)
        {
            res->set_result(ROOM_NOT_IN_ROOM);
            transport_.Reply(routingId, reply);
            return;
        }

        res->set_result(ROOM_OK);
        transport_.Reply(routingId, reply);
        RemoveMember(session);
        PushRoomList();
    }

    void RoomManager::OnSetLobbyState(const std::string& routingId, std::uint32_t requestId, const ReqSetLobbyState& req)
    {
        Session& session = SessionFor(routingId);
        Envelope reply = MakeReply(requestId);
        ResSetLobbyState* res = reply.mutable_res_set_lobby_state();

        auto it = rooms_.find(session.roomId);
        const int index = it == rooms_.end() ? -1 : it->second.IndexOf(session.playerId);
        if (index < 0)
        {
            res->set_result(ROOM_NOT_IN_ROOM);
            transport_.Reply(routingId, reply);
            return;
        }

        Room& room = it->second;
        Member& member = room.members[index];
        const std::uint32_t playersBefore = room.PlayerCount();
        res->set_result(game_.SetLobbyState(room, member, req.role(), req.character_id()));
        *res->mutable_you() = member.info;
        transport_.Reply(routingId, reply);

        if (res->result() != ROOM_OK)
            return;

        const PlayerInfo& info = member.info;
        LOG_INFO("room") << "player " << info.player_id() << " in room " << room.id << " is now "
              << (info.role() == ROLE_PLAYER ? "player, character " + std::to_string(info.character_id())
                                             : std::string("spectator"))
              << (info.has_pending_change()
                      ? (info.pending_role() == ROLE_PLAYER
                             ? " (pending: player, character " + std::to_string(info.pending_character_id()) + ")"
                             : std::string(" (pending: spectator)"))
                      : std::string());

        Envelope push;
        ResLobbyStatePush* state = push.mutable_res_lobby_state_push();
        state->set_room_id(room.id);
        *state->mutable_player() = info;
        transport_.Publish(room.id, push);

        if (room.PlayerCount() != playersBefore)
            PushRoomList();
        game_.AfterLobbyStateChange(room, info.player_id(), SteadyMs());
    }

    void RoomManager::OnChat(const std::string& routingId, std::uint32_t requestId, const ReqChat& req, std::int64_t nowMs)
    {
        Session& session = SessionFor(routingId);
        Envelope reply = MakeReply(requestId);
        ResChat* res = reply.mutable_res_chat();

        auto it = rooms_.find(session.roomId);
        const int index = it == rooms_.end() ? -1 : it->second.IndexOf(session.playerId);
        std::string text;
        if (index < 0)
            res->set_result(CHAT_NOT_IN_ROOM);
        else
            res->set_result(chat::Sanitize(req.text(), &text));
        // Only valid messages count against the rate limit.
        if (res->result() == CHAT_OK && !session.chatLimiter.TryAcquire(nowMs, chatConfig_.rateLimitCount, chatConfig_.rateLimitWindowMs))
            res->set_result(CHAT_RATE_LIMITED);

        if (res->result() != CHAT_OK)
        {
            LOG_DEBUG("chat") << "chat from player " << session.playerId << " rejected (" << ChatResult_Name(res->result()) << ")";
            transport_.Reply(routingId, reply);
            return;
        }

        Room& room = it->second;
        ChatMessage* message = res->mutable_message();
        message->set_seq(room.nextChatSeq++);
        message->set_player_id(session.playerId);
        message->set_display_name(room.members[index].info.display_name());
        message->set_text(text);
        message->set_sent_at_ms(WallClockMs());

        room.chatHistory.push_back(*message);
        while (room.chatHistory.size() > chatConfig_.historySize)
            room.chatHistory.pop_front();

        transport_.Reply(routingId, reply);

        Envelope push;
        ResChatPush* chatPush = push.mutable_res_chat_push();
        chatPush->set_room_id(room.id);
        *chatPush->mutable_message() = *message;
        transport_.Publish(room.id, push);
        LOG_INFO("chat") << "chat in room " << room.id << " #" << message->seq() << " from player " << session.playerId
              << " (" << message->text().size() << " bytes)";
    }
}
