#pragma once

// Server settings from server.cfg (task S12, decisions A4 amendment and A9).
// Read once at startup; no reload.
//
// Format: one `key = value` per line. `#` starts a comment (whole line or after a
// value). Blank lines are ignored. Spaces around keys and values are trimmed.
// Unknown keys, lines without '=', and bad values are reported as warnings; a bad
// value keeps its default. A later line for the same key wins.
//
// This file and Config.cpp use only the standard library, so the test client can
// compile them to unit-check the parser.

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

    struct ServerConfig
    {
        ChatConfig chat;
    };

    // Applies the settings in `in` on top of *config. Problems are appended to
    // *warnings as "<sourceName>:<line>: <message>". Never throws for bad input.
    void ParseConfig(std::istream& in, const std::string& sourceName, ServerConfig* config,
                     std::vector<std::string>* warnings);

    // Opens `path` and parses it; warnings name the file as `sourceName`. Returns
    // false (config unchanged) if the file cannot be opened.
    bool LoadConfigFile(const std::wstring& path, const std::string& sourceName, ServerConfig* config,
                        std::vector<std::string>* warnings);

    // One line per setting, for the startup log.
    std::vector<std::string> DescribeConfig(const ServerConfig& config);
}
