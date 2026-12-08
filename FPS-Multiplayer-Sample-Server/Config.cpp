#include "Config.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <locale>
#include <sstream>
#include <utility>

namespace fps
{
    namespace
    {
        std::string Trim(const std::string& s)
        {
            const char* spaces = " \t\r\n";
            const std::size_t first = s.find_first_not_of(spaces);
            if (first == std::string::npos)
                return std::string();
            const std::size_t last = s.find_last_not_of(spaces);
            return s.substr(first, last - first + 1);
        }

        // Strict decimal integer in [minValue, maxValue]: digits only, no sign,
        // no trailing text. Returns false on anything else.
        bool ParseInt(const std::string& text, std::int64_t minValue, std::int64_t maxValue, std::int64_t* out)
        {
            if (text.empty() || text.size() > 12)
                return false;
            std::int64_t value = 0;
            for (char c : text)
            {
                if (c < '0' || c > '9')
                    return false;
                value = value * 10 + (c - '0');
            }
            if (value < minValue || value > maxValue)
                return false;
            *out = value;
            return true;
        }

        // Strict non-negative decimal number: digits with at most one '.', at least one
        // digit, no sign, no exponent, no trailing text; then checked against the range.
        bool ParseNumber(const std::string& text, double minValue, double maxValue, double* out)
        {
            if (text.empty() || text.size() > 20)
                return false;
            int dots = 0, digits = 0;
            for (char c : text)
            {
                if (c == '.')
                    ++dots;
                else if (c >= '0' && c <= '9')
                    ++digits;
                else
                    return false;
            }
            if (dots > 1 || digits == 0)
                return false;
            std::istringstream in(text);
            in.imbue(std::locale::classic());
            double value = 0.0;
            in >> value;
            if (in.fail() || value < minValue || value > maxValue)
                return false;
            *out = value;
            return true;
        }

        enum class Kind { Integer, Number, Text, Choice };

        struct Setting
        {
            std::string key;
            Kind kind;
            double minValue; // Integer/Number: value range. Text: length range in bytes.
            double maxValue;
            std::function<void(ServerConfig&, std::int64_t, double, const std::string&)> set;
            std::function<std::string(const ServerConfig&)> get;
            std::vector<std::string> choices; // Choice: the allowed words (exact match).
            bool secret = false; // Raw value ('#' is not a comment) and never printed (A51).
        };

        std::string FormatNumber(double value)
        {
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out << value;
            return out.str();
        }

        Setting IntSetting(const std::string& key, std::int64_t minValue, std::int64_t maxValue,
                           std::function<void(ServerConfig&, std::int64_t)> set,
                           std::function<std::int64_t(const ServerConfig&)> get)
        {
            return { key, Kind::Integer, static_cast<double>(minValue), static_cast<double>(maxValue),
                     [set](ServerConfig& c, std::int64_t i, double, const std::string&) { set(c, i); },
                     [get](const ServerConfig& c) { return std::to_string(get(c)); } };
        }

        Setting NumberSetting(const std::string& key, double minValue, double maxValue,
                              std::function<void(ServerConfig&, double)> set,
                              std::function<double(const ServerConfig&)> get)
        {
            return { key, Kind::Number, minValue, maxValue,
                     [set](ServerConfig& c, std::int64_t, double d, const std::string&) { set(c, d); },
                     [get](const ServerConfig& c) { return FormatNumber(get(c)); } };
        }

        Setting TextSetting(const std::string& key, std::size_t minBytes, std::size_t maxBytes,
                            std::function<void(ServerConfig&, const std::string&)> set,
                            std::function<std::string(const ServerConfig&)> get)
        {
            return { key, Kind::Text, static_cast<double>(minBytes), static_cast<double>(maxBytes),
                     [set](ServerConfig& c, std::int64_t, double, const std::string& s) { set(c, s); },
                     get };
        }

        // A password: raw value, never printed.
        Setting SecretSetting(const std::string& key, std::size_t maxBytes,
                              std::function<void(ServerConfig&, const std::string&)> set,
                              std::function<std::string(const ServerConfig&)> get)
        {
            Setting setting = TextSetting(key, 0, maxBytes, std::move(set), std::move(get));
            setting.secret = true;
            return setting;
        }

        Setting ChoiceSetting(const std::string& key, std::vector<std::string> choices,
                              std::function<void(ServerConfig&, const std::string&)> set,
                              std::function<std::string(const ServerConfig&)> get)
        {
            return { key, Kind::Choice, 0.0, 0.0,
                     [set](ServerConfig& c, std::int64_t, double, const std::string& s) { set(c, s); },
                     get, std::move(choices) };
        }

        // Every known setting, in the order DescribeConfig prints them.
        // New setting: a field in Config.h and one row here.
        const std::vector<Setting>& Settings()
        {
            static const std::vector<Setting> settings = [] {
                std::vector<Setting> s;
                s.push_back(ChoiceSetting("log.level", { "debug", "info", "warn", "error" },
                    [](ServerConfig& c, const std::string& v) { c.log.level = v; },
                    [](const ServerConfig& c) { return c.log.level; }));
                s.push_back(TextSetting("log.file", 0, 1024,
                    [](ServerConfig& c, const std::string& v) { c.log.file = v; },
                    [](const ServerConfig& c) { return c.log.file; }));

                s.push_back(TextSetting("db.host", 1, 255,
                    [](ServerConfig& c, const std::string& v) { c.db.host = v; },
                    [](const ServerConfig& c) { return c.db.host; }));
                s.push_back(IntSetting("db.port", 1, 65535,
                    [](ServerConfig& c, std::int64_t v) { c.db.port = static_cast<std::uint32_t>(v); },
                    [](const ServerConfig& c) { return static_cast<std::int64_t>(c.db.port); }));
                s.push_back(TextSetting("db.user", 0, 64,
                    [](ServerConfig& c, const std::string& v) { c.db.user = v; },
                    [](const ServerConfig& c) { return c.db.user; }));
                s.push_back(SecretSetting("db.password", 256,
                    [](ServerConfig& c, const std::string& v) { c.db.password = v; },
                    [](const ServerConfig& c) { return c.db.password; }));
                s.push_back(TextSetting("db.name", 1, 64,
                    [](ServerConfig& c, const std::string& v) { c.db.name = v; },
                    [](const ServerConfig& c) { return c.db.name; }));

                s.push_back(IntSetting("chat.rate_limit.count", 1, 1000,
                    [](ServerConfig& c, std::int64_t v) { c.chat.rateLimitCount = static_cast<std::uint32_t>(v); },
                    [](const ServerConfig& c) { return static_cast<std::int64_t>(c.chat.rateLimitCount); }));
                s.push_back(IntSetting("chat.rate_limit.window_ms", 1, 3600000,
                    [](ServerConfig& c, std::int64_t v) { c.chat.rateLimitWindowMs = v; },
                    [](const ServerConfig& c) { return c.chat.rateLimitWindowMs; }));
                s.push_back(IntSetting("chat.history_size", 0, 1000,
                    [](ServerConfig& c, std::int64_t v) { c.chat.historySize = static_cast<std::uint32_t>(v); },
                    [](const ServerConfig& c) { return static_cast<std::int64_t>(c.chat.historySize); }));

                s.push_back(IntSetting("match.starting_ms", 100, 3600000,
                    [](ServerConfig& c, std::int64_t v) { c.match.startingMs = v; },
                    [](const ServerConfig& c) { return c.match.startingMs; }));
                s.push_back(IntSetting("match.ongoing_ms", 100, 3600000,
                    [](ServerConfig& c, std::int64_t v) { c.match.ongoingMs = v; },
                    [](const ServerConfig& c) { return c.match.ongoingMs; }));
                s.push_back(IntSetting("match.finished_ms", 100, 3600000,
                    [](ServerConfig& c, std::int64_t v) { c.match.finishedMs = v; },
                    [](const ServerConfig& c) { return c.match.finishedMs; }));

                s.push_back(NumberSetting("game.bullet_speed", 0.1, 1000.0,
                    [](ServerConfig& c, double v) { c.game.bulletSpeed = v; },
                    [](const ServerConfig& c) { return c.game.bulletSpeed; }));
                s.push_back(IntSetting("game.bullet_lifetime_ms", 1, 60000,
                    [](ServerConfig& c, std::int64_t v) { c.game.bulletLifetimeMs = v; },
                    [](const ServerConfig& c) { return c.game.bulletLifetimeMs; }));
                s.push_back(NumberSetting("game.bullet_radius", 0.001, 5.0,
                    [](ServerConfig& c, double v) { c.game.bulletRadius = v; },
                    [](const ServerConfig& c) { return c.game.bulletRadius; }));
                s.push_back(IntSetting("game.respawn_ms", 0, 60000,
                    [](ServerConfig& c, std::int64_t v) { c.game.respawnMs = v; },
                    [](const ServerConfig& c) { return c.game.respawnMs; }));
                s.push_back(IntSetting("game.tick_hz", 1, 240,
                    [](ServerConfig& c, std::int64_t v) { c.game.tickHz = static_cast<std::uint32_t>(v); },
                    [](const ServerConfig& c) { return static_cast<std::int64_t>(c.game.tickHz); }));
                s.push_back(IntSetting("game.snapshot_hz", 1, 240,
                    [](ServerConfig& c, std::int64_t v) { c.game.snapshotHz = static_cast<std::uint32_t>(v); },
                    [](const ServerConfig& c) { return static_cast<std::int64_t>(c.game.snapshotHz); }));
                s.push_back(TextSetting("game.map_file", 1, 1024,
                    [](ServerConfig& c, const std::string& v) { c.game.mapFile = v; },
                    [](const ServerConfig& c) { return c.game.mapFile; }));
                s.push_back(IntSetting("game.kill_points", 0, 100000,
                    [](ServerConfig& c, std::int64_t v) { c.game.killPoints = static_cast<std::int32_t>(v); },
                    [](const ServerConfig& c) { return static_cast<std::int64_t>(c.game.killPoints); }));
                s.push_back(IntSetting("game.death_points", 0, 100000,
                    [](ServerConfig& c, std::int64_t v) { c.game.deathPoints = static_cast<std::int32_t>(v); },
                    [](const ServerConfig& c) { return static_cast<std::int64_t>(c.game.deathPoints); }));

                s.push_back(IntSetting("session.max_offline_ms", 10 * 1000, 180 * 1000,
                    [](ServerConfig& c, std::int64_t v) { c.session.maxOfflineMs = static_cast<std::uint32_t>(v); },
                    [](const ServerConfig& c) { return static_cast<std::int64_t>(c.session.maxOfflineMs); }));

                for (std::uint32_t id = 1; id <= kCharacterCount; ++id)
                {
                    const std::size_t i = id - 1;
                    const std::string prefix = "character." + std::to_string(id) + ".";
                    s.push_back(TextSetting(prefix + "name", 1, 16,
                        [i](ServerConfig& c, const std::string& v) { c.game.characters[i].name = v; },
                        [i](const ServerConfig& c) { return c.game.characters[i].name; }));
                    s.push_back(IntSetting(prefix + "max_hp", 1, 100000,
                        [i](ServerConfig& c, std::int64_t v) { c.game.characters[i].maxHp = static_cast<std::int32_t>(v); },
                        [i](const ServerConfig& c) { return static_cast<std::int64_t>(c.game.characters[i].maxHp); }));
                    s.push_back(NumberSetting(prefix + "move_speed", 0.1, 100.0,
                        [i](ServerConfig& c, double v) { c.game.characters[i].moveSpeed = v; },
                        [i](const ServerConfig& c) { return c.game.characters[i].moveSpeed; }));
                    s.push_back(IntSetting(prefix + "magazine", 1, 1000,
                        [i](ServerConfig& c, std::int64_t v) { c.game.characters[i].magazine = static_cast<std::int32_t>(v); },
                        [i](const ServerConfig& c) { return static_cast<std::int64_t>(c.game.characters[i].magazine); }));
                    s.push_back(IntSetting(prefix + "fire_interval_ms", 1, 60000,
                        [i](ServerConfig& c, std::int64_t v) { c.game.characters[i].fireIntervalMs = v; },
                        [i](const ServerConfig& c) { return c.game.characters[i].fireIntervalMs; }));
                    s.push_back(IntSetting(prefix + "reload_ms", 0, 60000,
                        [i](ServerConfig& c, std::int64_t v) { c.game.characters[i].reloadMs = v; },
                        [i](const ServerConfig& c) { return c.game.characters[i].reloadMs; }));
                    s.push_back(IntSetting(prefix + "damage", 0, 100000,
                        [i](ServerConfig& c, std::int64_t v) { c.game.characters[i].damage = static_cast<std::int32_t>(v); },
                        [i](const ServerConfig& c) { return static_cast<std::int64_t>(c.game.characters[i].damage); }));
                }
                return s;
            }();
            return settings;
        }

        bool StartsWith(const std::string& text, const char* prefix)
        {
            return text.compare(0, std::strlen(prefix), prefix) == 0;
        }

        // Which file a key belongs in (A74, A87). Every prefix is listed: a key with a prefix
        // not listed here is Invalid, never silently server.cfg. The test client checks that
        // no row of Settings() is Invalid, so a new prefix must be added here.
        ConfigFile FileOf(const std::string& key)
        {
            static const char* const serverPrefixes[] = { "log.", "db.", "chat.", "match.", "session." };
            static const char* const gamePrefixes[] = { "game.", "character." };
            for (const char* prefix : serverPrefixes)
                if (StartsWith(key, prefix))
                    return ConfigFile::Server;
            for (const char* prefix : gamePrefixes)
                if (StartsWith(key, prefix))
                    return ConfigFile::Game;
            return ConfigFile::Invalid;
        }

        std::string Expected(const Setting& setting)
        {
            std::ostringstream out;
            out.imbue(std::locale::classic());
            switch (setting.kind)
            {
            case Kind::Integer:
                out << "an integer " << static_cast<std::int64_t>(setting.minValue) << "-"
                    << static_cast<std::int64_t>(setting.maxValue);
                break;
            case Kind::Number:
                out << "a number " << setting.minValue << "-" << setting.maxValue;
                break;
            case Kind::Text:
                out << "text of " << static_cast<std::int64_t>(setting.minValue) << "-"
                    << static_cast<std::int64_t>(setting.maxValue) << " bytes";
                break;
            case Kind::Choice:
                out << "one of";
                for (std::size_t i = 0; i < setting.choices.size(); ++i)
                    out << (i == 0 ? " " : ", ") << setting.choices[i];
                break;
            }
            return out.str();
        }
    }

    const char* ConfigFileName(ConfigFile file)
    {
        switch (file)
        {
        case ConfigFile::Server:
            return "server.cfg";
        case ConfigFile::Game:
            return "game.cfg";
        default:
            return "no config file";
        }
    }

    void ParseConfig(std::istream& in, const std::string& sourceName, ConfigFile file, ServerConfig* config,
                     std::vector<std::string>* warnings)
    {
        std::string line;
        int lineNumber = 0;
        while (std::getline(in, line))
        {
            ++lineNumber;
            const std::string rawLine = line; // For secret settings: '#' is part of the value.
            const std::size_t hash = line.find('#');
            if (hash != std::string::npos)
                line.erase(hash);
            line = Trim(line);
            if (line.empty())
                continue;

            const std::string where = sourceName + ":" + std::to_string(lineNumber) + ": ";
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos)
            {
                warnings->push_back(where + "ignored, expected 'key = value': " + line);
                continue;
            }
            const std::string key = Trim(line.substr(0, eq));
            const std::string valueText = Trim(line.substr(eq + 1));

            const Setting* setting = nullptr;
            for (const Setting& s : Settings())
                if (key == s.key)
                    setting = &s;
            if (setting == nullptr)
            {
                warnings->push_back(where + "unknown key '" + key + "', ignored");
                continue;
            }
            if (FileOf(key) == ConfigFile::Invalid)
            {
                // A settings row whose prefix FileOf does not list (a server bug, caught by the test client).
                warnings->push_back(where + "'" + key + "' has no config file assigned, ignored");
                continue;
            }
            if (FileOf(key) != file)
            {
                warnings->push_back(where + "'" + key + "' belongs in " + ConfigFileName(FileOf(key)) + ", ignored");
                continue;
            }

            // The key came before any '#', so the raw line has the same '=' first.
            const std::string value = setting->secret ? Trim(rawLine.substr(rawLine.find('=') + 1)) : valueText;

            std::int64_t intValue = 0;
            double numberValue = 0.0;
            bool ok = false;
            switch (setting->kind)
            {
            case Kind::Integer:
                ok = ParseInt(valueText, static_cast<std::int64_t>(setting->minValue),
                              static_cast<std::int64_t>(setting->maxValue), &intValue);
                break;
            case Kind::Number:
                ok = ParseNumber(valueText, setting->minValue, setting->maxValue, &numberValue);
                break;
            case Kind::Text:
                ok = value.size() >= static_cast<std::size_t>(setting->minValue)
                    && value.size() <= static_cast<std::size_t>(setting->maxValue);
                break;
            case Kind::Choice:
                for (const std::string& choice : setting->choices)
                    ok = ok || valueText == choice;
                break;
            }
            if (!ok)
            {
                warnings->push_back(where + "bad value '" + (setting->secret ? std::string("(hidden)") : valueText)
                                    + "' for " + key + " (expected " + Expected(*setting) + "), keeping the default");
                continue;
            }
            setting->set(*config, intValue, numberValue, value);
        }
    }

    bool LoadConfigFile(const std::wstring& path, const std::string& sourceName, ConfigFile file,
                        ServerConfig* config, std::vector<std::string>* warnings)
    {
        // MSVC's ifstream accepts wide paths, so non-ASCII folders work.
        std::ifstream in(path.c_str());
        if (!in)
            return false;
        ParseConfig(in, sourceName, file, config, warnings);
        return true;
    }

    std::vector<std::string> DescribeConfig(const ServerConfig& config, ConfigFile file)
    {
        std::vector<std::string> lines;
        for (const Setting& setting : Settings())
            if (FileOf(setting.key) == file)
            {
                if (setting.secret)
                {
                    lines.push_back(
                        setting.key + 
                        " = " + 
                        (setting.get(config).empty() ? "(empty)" : "(set)")
                    );
                }
                else 
                {
                    lines.push_back(setting.key + " = " + setting.get(config));
                }

            }
        return lines;
    }
}
