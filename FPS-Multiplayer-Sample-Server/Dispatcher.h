#pragma once

// Incoming side of the server (task S2).
// Parses ROUTER messages [routing id][Envelope] and dispatches them by payload case.
// Envelope-level failures are answered with Envelope.error and no payload:
//   wrong frame count or unparsable bytes -> ERROR_MALFORMED   (request_id 0 if unparsable)
//   empty, unknown, or server-only case   -> ERROR_UNKNOWN_TYPE
//   request_id == 0 on a request          -> ERROR_BAD_REQUEST
//     (except ReqMove/ReqFire/ReqReload/ReqRespawn: fire-and-forget, any request_id, no reply)
//   not logged in (except ping, register, login) -> ERROR_NOT_AUTHENTICATED (S14, A71)
//     (gameplay input from a connection that is not logged in is dropped, no reply)
// Every message refreshes the sender's last-seen time (S9, RoomManager::Touch).

#include <zmq.hpp>

#include <vector>

namespace fps
{
    class RoomManager;
    class Transport;

    class Dispatcher
    {
    public:
        Dispatcher(Transport& transport, RoomManager& rooms);

        void OnMessage(std::vector<zmq::message_t>& frames);

    private:
        Transport& transport_;
        RoomManager& rooms_;
    };
}
