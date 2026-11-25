#include "Config.h"

#include <fstream>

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

        struct Setting
        {
            const char* key;
            std::int64_t minValue;
            std::int64_t maxValue;
        };

        const Setting kSettings[] = {
            { "chat.rate_limit.count", 1, 1000 },
            { "chat.rate_limit.window_ms", 1, 3600000 },
            { "chat.history_size", 0, 1000 },
        };

        void Apply(const std::string& key, std::int64_t value, ServerConfig* config)
        {
            if (key == "chat.rate_limit.count")
                config->chat.rateLimitCount = static_cast<std::uint32_t>(value);
            else if (key == "chat.rate_limit.window_ms")
                config->chat.rateLimitWindowMs = value;
            else if (key == "chat.history_size")
                config->chat.historySize = static_cast<std::uint32_t>(value);
        }
    }

    void ParseConfig(std::istream& in, const std::string& sourceName, ServerConfig* config,
                     std::vector<std::string>* warnings)
    {
        std::string line;
        int lineNumber = 0;
        while (std::getline(in, line))
        {
            ++lineNumber;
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
            for (const Setting& s : kSettings)
                if (key == s.key)
                    setting = &s;
            if (setting == nullptr)
            {
                warnings->push_back(where + "unknown key '" + key + "', ignored");
                continue;
            }

            std::int64_t value = 0;
            if (!ParseInt(valueText, setting->minValue, setting->maxValue, &value))
            {
                warnings->push_back(where + "bad value '" + valueText + "' for " + key + " (expected an integer "
                                    + std::to_string(setting->minValue) + "-" + std::to_string(setting->maxValue)
                                    + "), keeping the default");
                continue;
            }
            Apply(key, value, config);
        }
    }

    bool LoadConfigFile(const std::wstring& path, const std::string& sourceName, ServerConfig* config,
                        std::vector<std::string>* warnings)
    {
        // MSVC's ifstream accepts wide paths, so non-ASCII folders work.
        std::ifstream in(path.c_str());
        if (!in)
            return false;
        ParseConfig(in, sourceName, config, warnings);
        return true;
    }

    std::vector<std::string> DescribeConfig(const ServerConfig& config)
    {
        return {
            "chat.rate_limit.count = " + std::to_string(config.chat.rateLimitCount),
            "chat.rate_limit.window_ms = " + std::to_string(config.chat.rateLimitWindowMs),
            "chat.history_size = " + std::to_string(config.chat.historySize),
        };
    }
}
