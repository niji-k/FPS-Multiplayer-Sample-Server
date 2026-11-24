#include "Dispatcher.h"
#include "RoomManager.h"
#include "Transport.h"
#include "envelope.pb.h"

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
}

int main()
{
    GOOGLE_PROTOBUF_VERIFY_VERSION;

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
    // Report unroutable replies (client gone) as errors instead of dropping them silently.
    router.set(zmq::sockopt::router_mandatory, 1);
    const int routerPort = BindToFirstFreePort(router, pubPort + 1);
    if (routerPort < 0)
    {
        std::cerr << "No free port in " << pubPort + 1 << '-' << kPortRangeEnd << " for ROUTER socket.\n";
        return 1;
    }

    std::cout << "PUB    bound on tcp://*:" << pubPort << '\n'
              << "ROUTER bound on tcp://*:" << routerPort << '\n'
              << "Waiting for messages..." << std::endl;

    fps::Transport transport{ router, publisher };
    fps::RoomManager rooms{ transport };
    fps::Dispatcher dispatcher{ transport, rooms };

    while (true)
    {
        // A ROUTER prepends the sender's routing id frame to every message.
        std::vector<zmq::message_t> frames;
        if (!zmq::recv_multipart(router, std::back_inserter(frames)))
            continue;
        dispatcher.OnMessage(frames);
    }
}
