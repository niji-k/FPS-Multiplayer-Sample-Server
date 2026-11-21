#include <zmq.hpp>
#include <zmq_addon.hpp>

#include <iterator>
#include <iostream>
#include <string>
#include <vector>

namespace
{
    constexpr int kPortRangeBegin = 10000;
    constexpr int kPortRangeEnd   = 19999; // inclusive

    // Binds `socket` to the first free TCP port in [first, kPortRangeEnd].
    // Returns the bound port, or -1 if every port in the range is taken.
    int BindToFirstFreePort(zmq::socket_t& socket, int first)
    {
        for (int port = first; port <= kPortRangeEnd; ++port)
        {
            try
            {
                socket.bind("tcp://*:" + std::to_string(port));
                return port;
            }
            catch (const zmq::error_t& e)
            {
                if (e.num() != EADDRINUSE && e.num() != EACCES)
                    throw;
            }
        }
        return -1;
    }

    std::string ToHex(const zmq::message_t& frame)
    {
        static const char digits[] = "0123456789abcdef";
        const auto* bytes = static_cast<const unsigned char*>(frame.data());
        std::string out;
        out.reserve(frame.size() * 2);
        for (size_t i = 0; i < frame.size(); ++i)
        {
            out += digits[bytes[i] >> 4];
            out += digits[bytes[i] & 0x0F];
        }
        return out;
    }
}

int main()
{
    zmq::context_t context{ 1 };

    // PUB: server -> clients pushes (e.g. res_enter_room_push, res_chat_push).
    zmq::socket_t publisher{ context, zmq::socket_type::pub };
    const int pubPort = BindToFirstFreePort(publisher, kPortRangeBegin);
    if (pubPort < 0)
    {
        std::cerr << "No free port in " << kPortRangeBegin << '-' << kPortRangeEnd << " for PUB socket.\n";
        return 1;
    }

    // ROUTER: clients -> server requests (e.g. req_join_room, req_chat).
    // PUB sockets are send-only, so incoming messages need their own socket.
    zmq::socket_t router{ context, zmq::socket_type::router };
    const int routerPort = BindToFirstFreePort(router, pubPort + 1);
    if (routerPort < 0)
    {
        std::cerr << "No free port in " << pubPort + 1 << '-' << kPortRangeEnd << " for ROUTER socket.\n";
        return 1;
    }

    std::cout << "PUB    bound on tcp://*:" << pubPort << '\n'
              << "ROUTER bound on tcp://*:" << routerPort << '\n'
              << "Waiting for messages..." << std::endl;

    while (true)
    {
        // A ROUTER prepends the sender's identity frame to every message.
        std::vector<zmq::message_t> frames;
        if (!zmq::recv_multipart(router, std::back_inserter(frames)))
            continue;

        std::cout << "Received " << frames.size() << " frame(s) from client [" << ToHex(frames[0]) << "]:\n";
        for (size_t i = 1; i < frames.size(); ++i)
            std::cout << "  [" << i << "] (" << frames[i].size() << " bytes) " << frames[i].to_string() << '\n';
        std::cout << std::flush;
    }
}
