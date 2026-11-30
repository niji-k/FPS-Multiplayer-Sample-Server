#include "AuthWorker.h"
#include "Clock.h"
#include "Config.h"
#include "Database.h"
#include "Dispatcher.h"
#include "Log.h"
#include "Map.h"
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

#include <algorithm>
#include <chrono>
#include <iterator>
#include <string>
#include <vector>

namespace
{
    constexpr int kPortRangeBegin = 10000;
    constexpr int kPortRangeEnd   = 19999; // inclusive

    // Idle sessions are removed at least this often (S9).
    constexpr std::int64_t kIdleSweepIntervalMs = 1000;
    // If the loop falls this far behind the tick schedule, it skips ahead instead of catching up.
    constexpr std::int64_t kMaxTickLagMs = 250;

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

    // The folder of the running exe, with a trailing separator.
    std::wstring ExeFolder()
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
        return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
    }

    std::wstring FolderOf(const std::wstring& path)
    {
        const std::size_t slash = path.find_last_of(L"\\/");
        return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
    }

    std::wstring FromUtf8(const std::string& text)
    {
        if (text.empty())
            return std::wstring();
        const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
        std::wstring out(static_cast<std::size_t>(size), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &out[0], size);
        return out;
    }

    bool FileExists(const std::wstring& path)
    {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
    }

    bool IsAbsolute(const std::wstring& file)
    {
        return (file.size() > 1 && file[1] == L':') || (!file.empty() && (file[0] == L'\\' || file[0] == L'/'));
    }

    // game.map_file: absolute, or relative to the config file's folder, else the exe's folder.
    std::wstring ResolveMapPath(const std::string& mapFile, const std::wstring& configPath)
    {
        const std::wstring file = FromUtf8(mapFile);
        if (IsAbsolute(file))
            return file;
        const std::wstring nextToConfig = FolderOf(configPath) + file;
        return FileExists(nextToConfig) ? nextToConfig : ExeFolder() + file;
    }

    // Loads the map (M1, A15). The server cannot run gameplay without one.
    bool LoadMap(const std::wstring& path, fps::MapData* map)
    {
        std::vector<std::string> errors;
        const bool ok = fps::LoadMapFile(path, ToUtf8(path), map, &errors);
        for (const std::string& error : errors)
            LOG_ERROR("map") << error;
        if (ok)
            LOG_INFO("map") << "loaded " << ToUtf8(path) << " (" << map->boxes.size() << " boxes, "
                            << map->spawns.size() << " spawns)";
        return ok;
    }

    // Applies log.level and log.file (S10). log.file: absolute, or relative to the config
    // file's folder. A file that cannot be opened leaves logging on the console only.
    void ApplyLogConfig(const fps::LogConfig& log, const std::wstring& configPath)
    {
        fps::LogLevel level = fps::LogLevel::Info;
        fps::Logger::ParseLevel(log.level, &level); // The config parser only accepts valid names.
        fps::Logger::SetLevel(level);
        if (log.file.empty())
            return;
        const std::wstring file = FromUtf8(log.file);
        const std::wstring path = IsAbsolute(file) ? file : FolderOf(configPath) + file;
        if (fps::Logger::OpenFile(path))
            LOG_ALWAYS("main") << "log file: " << ToUtf8(path) << " (level " << log.level << ")";
        else
            LOG_WARN("main") << "cannot open log file " << ToUtf8(path) << ", logging to the console only";
    }

    // The git-ignored local settings file (S13, A51): db.local.cfg next to the config
    // file, else next to the exe. Holds the DB credentials; the build copies
    // config\db.local.cfg next to the exe when it exists.
    std::wstring FindLocalConfig(const std::wstring& configPath)
    {
        const std::wstring nextToConfig = FolderOf(configPath) + L"db.local.cfg";
        return FileExists(nextToConfig) ? nextToConfig : ExeFolder() + L"db.local.cfg";
    }

    // Reads server.cfg, then db.local.cfg on top of it, once (S12, A9, A51). Never fails:
    // problems fall back to defaults. --db-name (tests) wins over both. The log settings
    // are applied first, so every config line below already honours them.
    fps::ServerConfig LoadServerConfig(const std::wstring& path, const std::string& dbNameOverride)
    {
        fps::ServerConfig config;
        std::vector<std::string> warnings;
        const bool found = fps::LoadConfigFile(path, ToUtf8(path), &config, &warnings);
        const std::wstring localPath = FindLocalConfig(path);
        const bool localFound = fps::LoadConfigFile(localPath, ToUtf8(localPath), &config, &warnings);
        if (!dbNameOverride.empty())
            config.db.name = dbNameOverride;
        ApplyLogConfig(config.log, path);
        if (found)
            LOG_INFO("cfg") << "loaded " << ToUtf8(path);
        else
            LOG_WARN("cfg") << ToUtf8(path) << " not found, using defaults";
        if (localFound)
            LOG_INFO("cfg") << "loaded " << ToUtf8(localPath);
        else
            LOG_WARN("cfg") << ToUtf8(localPath) << " not found (DB credentials; copy config/db.local.cfg.example)";
        if (!dbNameOverride.empty())
            LOG_INFO("cfg") << "db.name from --db-name: " << dbNameOverride;
        for (const std::string& warning : warnings)
            LOG_WARN("cfg") << warning;
        for (const std::string& line : fps::DescribeConfig(config))
            LOG_INFO("cfg") << line;
        return config;
    }
}

// Usage: FPS-Multiplayer-Sample-Server.exe [--config <path to server.cfg>] [--db-name <database>]
// The map (game.map_file, default arena.map) is read next to the config file, else next to the exe.
// db.local.cfg (DB credentials) is read next to the config file, else next to the exe.
// --db-name overrides db.name (the test suites use fps_test).
int wmain(int argc, wchar_t** argv)
{
    GOOGLE_PROTOBUF_VERIFY_VERSION;

    std::wstring configPath = ExeFolder() + L"server.cfg";
    std::string dbName;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--config" && i + 1 < argc)
            configPath = argv[++i];
        else if (arg == L"--db-name" && i + 1 < argc && !std::wstring(argv[i + 1]).empty())
            dbName = ToUtf8(argv[++i]);
        else
        {
            LOG_ERROR("main") << "unknown or incomplete argument: " << ToUtf8(arg)
                              << ". Usage: FPS-Multiplayer-Sample-Server.exe [--config <path to server.cfg>]"
                              << " [--db-name <database>]";
            return 2;
        }
    }
    const fps::ServerConfig config = LoadServerConfig(configPath, dbName);
    fps::MapData map;
    if (!LoadMap(ResolveMapPath(config.game.mapFile, configPath), &map))
    {
        LOG_ERROR("main") << "cannot start without a valid map (game.map_file)";
        return 1;
    }

    // MySQL client library: initialized once here, before the auth worker thread uses it.
    if (!fps::Database::InitLibrary())
    {
        LOG_ERROR("main") << "cannot initialize the MySQL client library (libmysql.dll)";
        return 1;
    }

    zmq::context_t context{ 1 };

    // PUB: server -> clients pushes (e.g. res_enter_room_push, res_chat_push).
    zmq::socket_t publisher{ context, zmq::socket_type::pub };
    const int pubPort = BindToFirstFreePort(publisher, kPortRangeBegin);
    if (pubPort < 0)
    {
        LOG_ERROR("net") << "no free port in " << kPortRangeBegin << '-' << kPortRangeEnd << " for the PUB socket";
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
        LOG_ERROR("net") << "no free port in " << pubPort + 1 << '-' << kPortRangeEnd << " for the ROUTER socket";
        return 1;
    }

    // Agents and tests read the ports from these two lines: keep the text after the tag
    // ("PUB    bound on tcp://*:<port>", "ROUTER bound on tcp://*:<port>"). Always printed.
    LOG_ALWAYS("net") << "PUB    bound on tcp://*:" << pubPort;
    LOG_ALWAYS("net") << "ROUTER bound on tcp://*:" << routerPort;
    LOG_ALWAYS("main") << "waiting for messages (tick " << config.game.tickHz << " Hz)";

    fps::Transport transport{ router, publisher };
    // Hashing and DB calls run on this worker thread (A73); it connects to MySQL now.
    fps::AuthWorker auth{ config.db };
    fps::RoomManager rooms{ transport, config, map, auth };
    fps::Dispatcher dispatcher{ transport, rooms };

    // Single thread: wait for a request or the next game tick (S7), handle it, run the
    // tick when it is due, and sweep idle sessions on a timer. Ticks and the sweep also
    // run while messages keep arriving, because the time is checked after every message.
    zmq::pollitem_t items[] = { { router.handle(), 0, ZMQ_POLLIN, 0 } };
    const std::int64_t tickIntervalMs = rooms.TickIntervalMs();
    std::int64_t lastSweepMs = fps::SteadyMs();
    std::int64_t nextTickMs = lastSweepMs + tickIntervalMs;
    while (true)
    {
        const std::int64_t waitMs = std::max<std::int64_t>(0, nextTickMs - fps::SteadyMs());
        zmq::poll(items, 1, std::chrono::milliseconds(waitMs));
        if (items[0].revents & ZMQ_POLLIN)
        {
            // A ROUTER prepends the sender's routing id frame to every message.
            std::vector<zmq::message_t> frames;
            if (zmq::recv_multipart(router, std::back_inserter(frames), zmq::recv_flags::dontwait))
                dispatcher.OnMessage(frames);
        }
        // Finished register/login work from the auth worker (replies at most one wait late).
        rooms.ProcessAuthResults();

        const std::int64_t nowMs = fps::SteadyMs();
        if (nowMs >= nextTickMs)
        {
            rooms.Tick(nowMs);
            nextTickMs += tickIntervalMs;
            if (nowMs - nextTickMs > kMaxTickLagMs)
                nextTickMs = nowMs + tickIntervalMs;
        }
        if (nowMs - lastSweepMs >= kIdleSweepIntervalMs)
        {
            rooms.RemoveIdleSessions(nowMs);
            lastSweepMs = nowMs;
        }
    }
}
