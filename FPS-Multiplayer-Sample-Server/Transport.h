#pragma once

// Outgoing side of the server (task S4).
//   Reply:   ROUTER frames [routing id][Envelope] -> one client.
//   Publish: PUB frames    [topic][Envelope]      -> every subscriber of the topic.
// Topic = "R" + room id as 8 lowercase hex digits. Room 0 is the global topic.

#include <zmq.hpp>

#include <cstdint>
#include <string>

namespace fps
{
    class Envelope;

    class Transport
    {
    public:
        static constexpr std::uint32_t kGlobalRoomId = 0;

        Transport(zmq::socket_t& router, zmq::socket_t& publisher);

        // Sends to one client. Returns false if the client is gone or its queue is full.
        bool Reply(const std::string& routingId, const Envelope& envelope);

        // Sends to every subscriber of the room's topic.
        void Publish(std::uint32_t roomId, const Envelope& envelope);

        static std::string Topic(std::uint32_t roomId);

    private:
        zmq::socket_t& router_;
        zmq::socket_t& publisher_;
    };
}
