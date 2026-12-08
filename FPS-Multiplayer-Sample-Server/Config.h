#pragma once

// Server settings from server.cfg (task S12, decisions A4 amendment and A9; match and
// gameplay settings: tasks S6/S7, decisions A13 and A14).
// Read once at startup; no reload.
//
// Two files (task S16, decision A74): game.cfg holds every game.* and character.* key,
// server.cfg (and db.local.cfg) everything else. A key in the wrong file is a warning
// and is ignored. Both use the same format and parser.
//
// Format: one `key = value` per line. `#` starts a comment (whole line or after a
// value). Blank lines are ignored. Spaces around keys and values are trimmed.
// Unknown keys, lines without '=', and bad values are reported as warnings; a bad
// value keeps its default. A later line for the same key wins.
// Value kinds: integer (digits only), number (digits with an optional '.'), text,
// choice (one of a fixed list of words, exact match).
// Exception (S13, A51): db.password is read raw: everything after the first '=',
// trimmed, so it may contain '#'. It is never printed (DescribeConfig shows "(set)").
//
// This file and Config.cpp use only the standard library, so the test client can
// compile them to unit-check the parser.
// Names avoid the protobuf types in namespace fps (GameConfig, CharacterDef, ...).

#include <cstdint>
#include <istream>
#include <string>
#include <vector>

namespace fps
{
    struct ChatConfig
    {
        std::uint32_t rateLimitCount = 5;      // chat.rate_limit.count     (1-1000)
        std::int64_t rateLimitWindowMs = 5000; // chat.rate_limit.window_ms (1-3600000)
        std::uint32_t historySize = 20;        // chat.history_size         (0-1000; 0 = no history)
    };

    // Match loop phase durations (A13).
    struct MatchConfig
    {
        std::int64_t startingMs = 15000;  // match.starting_ms (100-3600000)
        std::int64_t ongoingMs = 180000;  // match.ongoing_ms  (100-3600000)
        std::int64_t finishedMs = 10000;  // match.finished_ms (100-3600000)
    };

    // One character's stats (A14). Keys: character.<id>.<field>, ids 1..kCharacterCount.
    struct CharacterConfig
    {
        std::string name;               // name             (text, 1-16 bytes)
        std::int32_t maxHp = 100;       // max_hp           (1-100000)
        double moveSpeed = 5.0;         // move_speed       (0.1-100 m/s)
        std::int32_t magazine = 12;     // magazine         (1-1000)
        std::int64_t fireIntervalMs = 250; // fire_interval_ms (1-60000)
        std::int64_t reloadMs = 1500;   // reload_ms        (0-60000)
        std::int32_t damage = 20;       // damage           (0-100000)
    };

    constexpr std::uint32_t kCharacterCount = 3;

    // Gameplay tuning (A14).
    struct GameplayConfig
    {
        double bulletSpeed = 25.0;           // game.bullet_speed       (0.1-1000 m/s)
        std::int64_t bulletLifetimeMs = 3000; // game.bullet_lifetime_ms (1-60000)
        double bulletRadius = 0.1;           // game.bullet_radius      (0.001-5 m)
        std::int64_t respawnMs = 0;          // game.respawn_ms         (0-60000; minimum wait before ReqRespawn, U7)
        std::uint32_t tickHz = 30;           // game.tick_hz            (1-240)
        std::uint32_t snapshotHz = 20;       // game.snapshot_hz        (1-240; at most one per tick)
        std::string mapFile = "arena.map";   // game.map_file           (text; relative = next to game.cfg, else next to the exe)
        // Ranking score per account (S17, A75, A76): never negative here; the key sets the sign.
        std::int32_t killPoints = 10;        // game.kill_points        (0-100000; added to the shooter's account)
        std::int32_t deathPoints = 5;        // game.death_points       (0-100000; subtracted from the victim's account)
        CharacterConfig characters[kCharacterCount] = {
            { "Capsule", 100, 5.0, 12, 250, 1500, 20 },
            { "Cube", 150, 4.0, 6, 500, 2000, 35 },
            { "Cone", 75, 6.0, 20, 120, 1800, 10 },
        };

        // Null for an unknown id. Ids are 1..kCharacterCount.
        const CharacterConfig* Character(std::uint32_t id) const
        {
            return id >= 1 && id <= kCharacterCount ? &characters[id - 1] : nullptr;
        }
    };

    // Logging (S10, A32-A39). Kept as text so this file stays free of Log.h.
    struct LogConfig
    {
        std::string level = "info"; // log.level (debug | info | warn | error)
        std::string file;           // log.file  (text, 0-1024 bytes; empty = console only;
                                    //            relative = next to the config file)
    };

    // MySQL connection (S13, A73, A51). The password belongs in the git-ignored local
    // file (config/db.local.cfg, read after server.cfg), never in a tracked file.
    struct DbConfig
    {
        std::string host = "127.0.0.1"; // db.host     (text, 1-255 bytes)
        std::uint32_t port = 3306;       // db.port     (1-65535)
        std::string user;                // db.user     (text, 0-64 bytes)
        std::string password;            // db.password (raw text, 0-256 bytes; never logged)
        std::string name = "fps";        // db.name     (text, 1-64 bytes; tests use fps_test via --db-name)
    };

    struct SessionConfig
    {
        std::uint32_t maxOfflineMs = 10000; // session.max_offline_ms (10000-180000; maximum wait before kicking session out)
    };

    // Which file a setting belongs in (A74), decided by the key prefix. Invalid: a key whose prefix
    // is assigned to no file (A87); DescribeConfig(config, ConfigFile::Invalid) lists such settings.
    enum class ConfigFile {
        Invalid, // this is not a valid setting file!
        Server,
        Game
    };

    // The file name used in warnings and the startup log: "server.cfg", "game.cfg" or "no config file".
    const char* ConfigFileName(ConfigFile file);

    struct ServerConfig
    {
        LogConfig log;
        DbConfig db;
        ChatConfig chat;
        MatchConfig match;
        GameplayConfig game;
        SessionConfig session;
    };

    // Applies the settings in `in` on top of *config. `file` says which keys belong
    // there; others warn and are ignored (A74). Problems are appended to *warnings as
    // "<sourceName>:<line>: <message>". Never throws for bad input.
    void ParseConfig(std::istream& in, const std::string& sourceName, ConfigFile file, ServerConfig* config,
                     std::vector<std::string>* warnings);

    // Opens `path` and parses it; warnings name the file as `sourceName`. Returns
    // false (config unchanged) if the file cannot be opened.
    bool LoadConfigFile(const std::wstring& path, const std::string& sourceName, ConfigFile file,
                        ServerConfig* config, std::vector<std::string>* warnings);

    // One line per setting of `file`, for the startup log. Secret values (db.password)
    // are shown as "(set)" or "(empty)", never as text.
    std::vector<std::string> DescribeConfig(const ServerConfig& config, ConfigFile file);
}
