#include "RoomManager.h"

#include "Clock.h"
#include "Log.h"
#include "Transport.h"
#include "envelope.pb.h"

#include <vector>

namespace fps
{
    namespace
    {
        bool ValidName(const std::string& name, std::size_t maxBytes)
        {
            return !name.empty() && name.size() <= maxBytes
                && name.find_first_not_of(" \t\r\n") != std::string::npos;
        }

        Envelope MakeReply(std::uint32_t requestId)
        {
            Envelope envelope;
            envelope.set_request_id(requestId);
            return envelope;
        }
    }

    // --- Room ---

    std::uint32_t RoomManager::Room::PlayerCount() const
    {
        std::uint32_t count = 0;
        for (const PlayerInfo& member : members)
            if (member.role() == ROLE_PLAYER)
                ++count;
        return count;
    }

    int RoomManager::Room::IndexOf(std::uint32_t playerId) const
    {
        for (std::size_t i = 0; i < members.size(); ++i)
            if (members[i].player_id() == playerId)
                return static_cast<int>(i);
        return -1;
    }

    // --- RoomManager ---

    RoomManager::RoomManager(Transport& transport, const ChatConfig& chatConfig)
        : transport_(transport), chatConfig_(chatConfig)
    {
    }

    RoomManager::Session& RoomManager::SessionFor(const std::string& routingId)
    {
        Session& session = sessions_[routingId];
        if (session.playerId == 0)
            session.playerId = nextPlayerId_++;
        return session;
    }

    void RoomManager::FillRoomInfo(const Room& room, RoomInfo* out) const
    {
        out->set_room_id(room.id);
        out->set_name(room.name);
        out->set_max_players(room.maxPlayers);
        for (const PlayerInfo& member : room.members)
            *out->add_players() = member;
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

        Log() << "player " << session.playerId << " left room " << room.id;
        if (room.members.empty())
        {
            Log() << "room " << room.id << " removed (empty)";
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
            if (nowMs - entry.second.lastSeenMs > kSessionTimeoutMs)
                idle.push_back(entry.first);

        for (const std::string& routingId : idle)
        {
            Session& session = sessions_[routingId];
            Log() << "session [" << HexId(routingId) << "] timed out (player " << session.playerId << ")";
            if (session.roomId != 0)
            {
                RemoveMember(session);
                PushRoomList();
            }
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
        if (session.roomId != 0)
            res->set_result(ROOM_ALREADY_IN_ROOM);
        else if (!ValidName(req.room_name(), kMaxRoomNameBytes))
            res->set_result(ROOM_INVALID_ROOM_NAME);
        else if (!ValidName(req.display_name(), kMaxDisplayNameBytes))
            res->set_result(ROOM_INVALID_DISPLAY_NAME);
        else if (maxPlayers > kMaxPlayersLimit)
            res->set_result(ROOM_INVALID_MAX_PLAYERS);
        else
        {
            Room& room = rooms_[nextRoomId_];
            room.id = nextRoomId_++;
            room.name = req.room_name();
            room.maxPlayers = maxPlayers;

            PlayerInfo member;
            member.set_player_id(session.playerId);
            member.set_display_name(req.display_name());
            member.set_role(ROLE_SPECTATOR);
            room.members.push_back(member);
            session.roomId = room.id;

            res->set_result(ROOM_OK);
            FillRoomInfo(room, res->mutable_room());
            res->set_your_player_id(session.playerId);
            Log() << "player " << session.playerId << " created room " << room.id << " \"" << room.name << "\"";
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
        else if (!ValidName(req.display_name(), kMaxDisplayNameBytes))
            res->set_result(ROOM_INVALID_DISPLAY_NAME);
        else
        {
            Room& room = it->second;
            PlayerInfo member;
            member.set_player_id(session.playerId);
            member.set_display_name(req.display_name());
            member.set_role(ROLE_SPECTATOR);
            room.members.push_back(member);
            session.roomId = room.id;

            res->set_result(ROOM_OK);
            FillRoomInfo(room, res->mutable_room());
            res->set_your_player_id(session.playerId);
            for (const ChatMessage& message : room.chatHistory)
                *res->add_recent_chat() = message;
            Log() << "player " << session.playerId << " joined room " << room.id;

            transport_.Reply(routingId, reply);

            Envelope push;
            ResEnterRoomPush* enter = push.mutable_res_enter_room_push();
            enter->set_room_id(room.id);
            *enter->mutable_player() = member;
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
        PlayerInfo& member = room.members[index];
        const std::uint32_t playersBefore = room.PlayerCount();

        if (req.role() != ROLE_PLAYER && req.role() != ROLE_SPECTATOR)
            res->set_result(ROOM_INVALID_CHARACTER); // Unknown role value from a newer client.
        else if (req.role() == ROLE_PLAYER && req.character_id() == 0)
            res->set_result(ROOM_INVALID_CHARACTER);
        else if (req.role() == ROLE_PLAYER && member.role() != ROLE_PLAYER && playersBefore >= room.maxPlayers)
            res->set_result(ROOM_PLAYERS_FULL);
        else
        {
            member.set_role(req.role());
            member.set_character_id(req.role() == ROLE_PLAYER ? req.character_id() : 0);
            res->set_result(ROOM_OK);
        }
        *res->mutable_you() = member;
        transport_.Reply(routingId, reply);

        if (res->result() != ROOM_OK)
            return;

        Log() << "player " << member.player_id() << " in room " << room.id << " is now "
              << (member.role() == ROLE_PLAYER ? "player, character " : "spectator")
              << (member.role() == ROLE_PLAYER ? std::to_string(member.character_id()) : std::string());

        Envelope push;
        ResLobbyStatePush* state = push.mutable_res_lobby_state_push();
        state->set_room_id(room.id);
        *state->mutable_player() = member;
        transport_.Publish(room.id, push);

        if (room.PlayerCount() != playersBefore)
            PushRoomList();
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
            Log() << "chat from player " << session.playerId << " rejected (" << ChatResult_Name(res->result()) << ")";
            transport_.Reply(routingId, reply);
            return;
        }

        Room& room = it->second;
        ChatMessage* message = res->mutable_message();
        message->set_seq(room.nextChatSeq++);
        message->set_player_id(session.playerId);
        message->set_display_name(room.members[index].display_name());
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
        Log() << "chat in room " << room.id << " #" << message->seq() << " from player " << session.playerId
              << " (" << message->text().size() << " bytes)";
    }
}
