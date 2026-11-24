#include "Dispatcher.h"

#include "Log.h"
#include "RoomManager.h"
#include "Transport.h"
#include "envelope.pb.h"

#include <chrono>
#include <string>

namespace fps
{
    namespace
    {
        std::uint64_t NowMs()
        {
            using namespace std::chrono;
            return static_cast<std::uint64_t>(
                duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
        }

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

        // Clients use DEALER, so exactly one payload frame follows the routing id.
        Envelope envelope;
        if (frames.size() != 2 || !envelope.ParseFromArray(frames[1].data(), static_cast<int>(frames[1].size())))
        {
            Log() << "malformed message from [" << HexId(routingId) << "] (" << frames.size() << " frames)";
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
        case Envelope::kReqRoomList:
        case Envelope::kReqCreateRoom:
        case Envelope::kReqJoinRoom:
        case Envelope::kReqLeaveRoom:
        case Envelope::kReqSetLobbyState:
            break;
        default:
            Log() << "unknown type " << static_cast<int>(type) << " from [" << HexId(routingId) << "]";
            ReplyError(transport_, routingId, requestId, ERROR_UNKNOWN_TYPE);
            return;
        }

        if (requestId == 0)
        {
            Log() << "request_id 0 (type " << static_cast<int>(type) << ") from [" << HexId(routingId) << "]";
            ReplyError(transport_, routingId, 0, ERROR_BAD_REQUEST);
            return;
        }

        switch (type)
        {
        case Envelope::kReqPing:
        {
            Envelope reply;
            reply.set_request_id(requestId);
            ResPing* res = reply.mutable_res_ping();
            res->set_client_time_ms(envelope.req_ping().client_time_ms());
            res->set_server_time_ms(NowMs());
            transport_.Reply(routingId, reply);
            break;
        }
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
        default:
            break; // Filtered above.
        }
    }
}
