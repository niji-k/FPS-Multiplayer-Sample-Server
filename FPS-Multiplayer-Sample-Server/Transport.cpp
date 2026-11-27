#include "Transport.h"

#include "Log.h"
#include "envelope.pb.h"

namespace fps
{
    Transport::Transport(zmq::socket_t& router, zmq::socket_t& publisher)
        : router_(router), publisher_(publisher)
    {
    }

    bool Transport::Reply(const std::string& routingId, const Envelope& envelope)
    {
        const std::string body = envelope.SerializeAsString();
        try
        {
            // With ZMQ_ROUTER_MANDATORY (set in main), an unknown peer fails with
            // EHOSTUNREACH instead of being dropped silently. dontwait: never block
            // the loop on one slow client.
            if (!router_.send(zmq::buffer(routingId), zmq::send_flags::sndmore | zmq::send_flags::dontwait))
            {
                LOG_WARN("net") << "reply dropped (queue full) to [" << HexId(routingId) << "]";
                return false;
            }
            router_.send(zmq::buffer(body), zmq::send_flags::none);
            return true;
        }
        catch (const zmq::error_t& e)
        {
            if (e.num() != EHOSTUNREACH)
                throw;
            LOG_WARN("net") << "reply dropped (client gone) to [" << HexId(routingId) << "]";
            return false;
        }
    }

    void Transport::Publish(std::uint32_t roomId, const Envelope& envelope)
    {
        const std::string topic = Topic(roomId);
        const std::string body = envelope.SerializeAsString();
        // PUB never blocks: it drops for subscribers whose queue is full.
        publisher_.send(zmq::buffer(topic), zmq::send_flags::sndmore);
        publisher_.send(zmq::buffer(body), zmq::send_flags::none);
    }

    std::string Transport::Topic(std::uint32_t roomId)
    {
        static const char digits[] = "0123456789abcdef";
        std::string topic(9, '0');
        topic[0] = 'R';
        for (int i = 8; i >= 1; --i)
        {
            topic[i] = digits[roomId & 0xF];
            roomId >>= 4;
        }
        return topic;
    }
}
