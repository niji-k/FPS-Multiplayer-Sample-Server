#include "Dispatcher.h"

#include "Clock.h"
#include "Log.h"
#include "RoomManager.h"
#include "Transport.h"
#include "envelope.pb.h"

#include <string>

// winerror.h (windows.h) defines ERROR_NOT_AUTHENTICATED as 1244L; the protobuf ErrorCode
// value of the same name is 5 (P8). Drop the macro so the enum value is used (A58).
#ifdef ERROR_NOT_AUTHENTICATED
#undef ERROR_NOT_AUTHENTICATED
#endif
static_assert(fps::ERROR_NOT_AUTHENTICATED == 5, "ErrorCode::ERROR_NOT_AUTHENTICATED must be the protobuf value");

namespace fps
{
    namespace
    {
        void ReplyError(Transport& transport, const std::string& routingId, std::uint32_t requestId, ErrorCode error)
        {
            Envelope reply;
            reply.set_request_id(requestId);
            reply.set_error(error);
            transport.Reply(routingId, reply);
        }
    }

    Dispatcher::Dispatcher(Transport& transport, RoomManager& rooms)
        : transport_(transport), rooms_(rooms)
    {
    }

    void Dispatcher::OnMessage(std::vector<zmq::message_t>& frames)
    {
        if (frames.empty())
            return;
        const std::string routingId = frames[0].to_string();
        const std::int64_t nowMs = SteadyMs();
        // Any message, even a malformed one, shows the client is alive (S9).
        rooms_.Touch(routingId, nowMs);

        // Clients use DEALER, so exactly one payload frame follows the routing id.
        Envelope envelope;
        if (frames.size() != 2 || !envelope.ParseFromArray(frames[1].data(), static_cast<int>(frames[1].size())))
        {
            LOG_WARN("net") << "malformed message from [" << HexId(routingId) << "] (" << frames.size() << " frames)";
            ReplyError(transport_, routingId, 0, ERROR_MALFORMED);
            return;
        }

        const std::uint32_t requestId = envelope.request_id();
        const Envelope::PayloadCase type = envelope.payload_case();

        // Only req_* cases are valid from a client. Everything else, including
        // PAYLOAD_NOT_SET (empty, or a case this server does not know), is unknown.
        switch (type)
        {
        case Envelope::kReqPing:
        case Envelope::kReqRegister:
        case Envelope::kReqLogin:
        case Envelope::kReqLogout:
        case Envelope::kReqRoomList:
        case Envelope::kReqCreateRoom:
        case Envelope::kReqJoinRoom:
        case Envelope::kReqLeaveRoom:
        case Envelope::kReqSetLobbyState:
        case Envelope::kReqChat:
        case Envelope::kReqRanking:
        case Envelope::kReqMove:
        case Envelope::kReqFire:
        case Envelope::kReqReload:
        case Envelope::kReqRespawn:
            break;
        default:
            LOG_WARN("net") << "unknown type " << static_cast<int>(type) << " from [" << HexId(routingId) << "]";
            ReplyError(transport_, routingId, requestId, ERROR_UNKNOWN_TYPE);
            return;
        }

        // Gameplay input is fire-and-forget (A16): any request_id, never a reply. Without a
        // login there is no room, so RoomManager ignores it.
        switch (type)
        {
        case Envelope::kReqMove:
            rooms_.OnMove(routingId, envelope.req_move(), nowMs);
            return;
        case Envelope::kReqFire:
            rooms_.OnFire(routingId, envelope.req_fire(), nowMs);
            return;
        case Envelope::kReqReload:
            rooms_.OnReload(routingId, nowMs);
            return;
        case Envelope::kReqRespawn:
            rooms_.OnRespawn(routingId, nowMs);
            return;
        default:
            break;
        }

        if (requestId == 0)
        {
            LOG_WARN("net") << "request_id 0 (type " << static_cast<int>(type) << ") from [" << HexId(routingId) << "]";
            ReplyError(transport_, routingId, 0, ERROR_BAD_REQUEST);
            return;
        }

        // Login gate (A71): before login only ping, register and login are accepted.
        const bool open = type == Envelope::kReqPing || type == Envelope::kReqRegister || type == Envelope::kReqLogin;
        if (!open && !rooms_.IsLoggedIn(routingId))
        {
            LOG_DEBUG("net") << "type " << static_cast<int>(type) << " before login from [" << HexId(routingId) << "]";
            ReplyError(transport_, routingId, requestId, ERROR_NOT_AUTHENTICATED);
            return;
        }

        // Debug only, and never for the gameplay requests above (they arrive per frame).
        LOG_DEBUG("net") << "request type " << static_cast<int>(type) << " id " << requestId
                         << " from [" << HexId(routingId) << "]";

        switch (type)
        {
        case Envelope::kReqPing:
        {
            Envelope reply;
            reply.set_request_id(requestId);
            ResPing* res = reply.mutable_res_ping();
            res->set_client_time_ms(envelope.req_ping().client_time_ms());
            res->set_server_time_ms(static_cast<std::uint64_t>(WallClockMs()));
            transport_.Reply(routingId, reply);
            break;
        }
        case Envelope::kReqRegister:
            rooms_.OnRegister(routingId, requestId, envelope.req_register());
            break;
        case Envelope::kReqLogin:
            rooms_.OnLogin(routingId, requestId, envelope.req_login());
            break;
        case Envelope::kReqLogout:
            rooms_.OnLogout(routingId, requestId, envelope.req_logout());
            break;
        case Envelope::kReqRoomList:
            rooms_.OnRoomList(routingId, requestId, envelope.req_room_list());
            break;
        case Envelope::kReqCreateRoom:
            rooms_.OnCreateRoom(routingId, requestId, envelope.req_create_room());
            break;
        case Envelope::kReqJoinRoom:
            rooms_.OnJoinRoom(routingId, requestId, envelope.req_join_room());
            break;
        case Envelope::kReqLeaveRoom:
            rooms_.OnLeaveRoom(routingId, requestId, envelope.req_leave_room());
            break;
        case Envelope::kReqSetLobbyState:
            rooms_.OnSetLobbyState(routingId, requestId, envelope.req_set_lobby_state());
            break;
        case Envelope::kReqChat:
            rooms_.OnChat(routingId, requestId, envelope.req_chat(), nowMs);
            break;
        case Envelope::kReqRanking:
            rooms_.OnRanking(routingId, requestId, envelope.req_ranking());
            break;
        default:
            break; // Filtered above.
        }
    }
}
