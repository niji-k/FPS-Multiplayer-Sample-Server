#include "Clock.h"
#include "Config.h"
#include "Dispatcher.h"
#include "Log.h"
#include "RoomManager.h"
#include "Transport.h"
#include "envelope.pb.h"

#include <zmq.hpp>
#include <zmq_addon.hpp>

// After zmq.hpp, which pulls in winsock2.h first.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <iterator>
#include <iostream>
#include <string>
#include <vector>

namespace
{
    constexpr int kPortRangeBegin = 10000;
    constexpr int kPortRangeEnd   = 19999; // inclusive

    // The loop wakes at least this often to remove idle sessions (S9).
    constexpr std::chrono::milliseconds kPollTimeout{ 1000 };
    constexpr std::int64_t kIdleSweepIntervalMs = 1000;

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

    std::string ToUtf8(const std::wstring& text)
    {
        if (text.empty())
            return std::string();
        const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                             nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &out[0], size, nullptr, nullptr);
        return out;
    }

    // server.cfg in the folder of the running exe.
    std::wstring DefaultConfigPath()
    {
        std::wstring path(MAX_PATH, L'\0');
        for (;;)
        {
            const DWORD length = GetModuleFileNameW(nullptr, &path[0], static_cast<DWORD>(path.size()));
            if (length == 0)
                return L"server.cfg";
            if (length < path.size())
            {
                path.resize(length);
                break;
            }
            path.resize(path.size() * 2);
        }
        const std::size_t slash = path.find_last_of(L"\\/");
        return (slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1)) + L"server.cfg";
    }

    // Reads server.cfg once (S12, A9). Never fails: problems fall back to defaults.
    fps::ServerConfig LoadServerConfig(const std::wstring& path)
    {
        fps::ServerConfig config;
        std::vector<std::string> warnings;
        if (fps::LoadConfigFile(path, ToUtf8(path), &config, &warnings))
            fps::Log() << "config: loaded " << ToUtf8(path);
        else
            fps::Log() << "config: " << ToUtf8(path) << " not found, using defaults";
        for (const std::string& warning : warnings)
            fps::Log() << "config warning: " << warning;
        for (const std::string& line : fps::DescribeConfig(config))
            fps::Log() << "config: " << line;
        return config;
    }
}

// Usage: FPS-Multiplayer-Sample-Server.exe [--config <path to server.cfg>]
int wmain(int argc, wchar_t** argv)
{
    GOOGLE_PROTOBUF_VERIFY_VERSION;

    std::wstring configPath = DefaultConfigPath();
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--config" && i + 1 < argc)
            configPath = argv[++i];
        else
        {
            std::cerr << "Unknown or incomplete argument: " << ToUtf8(arg) << '\n'
                      << "Usage: FPS-Multiplayer-Sample-Server.exe [--config <path to server.cfg>]\n";
            return 2;
        }
    }
    const fps::ServerConfig config = LoadServerConfig(configPath);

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
    fps::RoomManager rooms{ transport, config.chat };
    fps::Dispatcher dispatcher{ transport, rooms };

    // Single thread: wait for a request (or the poll timeout), handle it, and sweep
    // idle sessions on a timer, so the sweep also runs while messages keep arriving.
    zmq::pollitem_t items[] = { { router.handle(), 0, ZMQ_POLLIN, 0 } };
    std::int64_t lastSweepMs = fps::SteadyMs();
    while (true)
    {
        zmq::poll(items, 1, kPollTimeout);
        if (items[0].revents & ZMQ_POLLIN)
        {
            // A ROUTER prepends the sender's routing id frame to every message.
            std::vector<zmq::message_t> frames;
            if (zmq::recv_multipart(router, std::back_inserter(frames), zmq::recv_flags::dontwait))
                dispatcher.OnMessage(frames);
        }

        const std::int64_t nowMs = fps::SteadyMs();
        if (nowMs - lastSweepMs >= kIdleSweepIntervalMs)
        {
            rooms.RemoveIdleSessions(nowMs);
            lastSweepMs = nowMs;
        }
    }
}
