#include "Log.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>

namespace fps
{
    namespace
    {
        LogLevel g_level = LogLevel::Info;  // Set at startup, before the auth worker starts (S14).
        std::ofstream g_file;
        std::mutex g_writeMutex;            // The auth worker thread logs too (S14, A53).

        // "2026-11-27 16:05:09.123", local time.
        std::string Timestamp()
        {
            using namespace std::chrono;
            const system_clock::time_point now = system_clock::now();
            const std::time_t seconds = system_clock::to_time_t(now);
            const long long ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
            std::tm local{};
            localtime_s(&local, &seconds);
            char text[32];
            std::snprintf(text, sizeof(text), "%04d-%02d-%02d %02d:%02d:%02d.%03lld", local.tm_year + 1900,
                          local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec, ms);
            return text;
        }
    }

    namespace Logger
    {
        void SetLevel(LogLevel level) { g_level = level; }
        LogLevel Level() { return g_level; }

        bool ParseLevel(const std::string& text, LogLevel* level)
        {
            if (text == "debug")      *level = LogLevel::Debug;
            else if (text == "info")  *level = LogLevel::Info;
            else if (text == "warn")  *level = LogLevel::Warn;
            else if (text == "error") *level = LogLevel::Error;
            else return false;
            return true;
        }

        const char* LevelName(LogLevel level)
        {
            switch (level)
            {
            case LogLevel::Debug: return "DEBUG";
            case LogLevel::Info:  return "INFO ";
            case LogLevel::Warn:  return "WARN ";
            case LogLevel::Error: return "ERROR";
            }
            return "?    ";
        }

        bool OpenFile(const std::wstring& path)
        {
            if (g_file.is_open())
                g_file.close();
            // Binary: lines end in "\n" exactly as on the console. MSVC accepts wide paths.
            g_file.open(path.c_str(), std::ios::out | std::ios::app | std::ios::binary);
            return g_file.is_open();
        }

        void Write(LogLevel level, const char* tag, const std::string& message)
        {
            char prefix[64];
            std::snprintf(prefix, sizeof(prefix), " %s [%-5s] ", LevelName(level), tag);
            // Backstop (D25): a message never contains control characters, so no text from a
            // client can start a fake log line.
            std::string body = message;
            for (char& c : body)
            {
                const unsigned char u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7F)
                    c = ' ';
            }
            const std::string line = Timestamp() + prefix + body + "\n";
            std::lock_guard<std::mutex> lock(g_writeMutex);
            std::fwrite(line.data(), 1, line.size(), stdout);
            std::fflush(stdout);
            if (g_file.is_open())
            {
                g_file.write(line.data(), static_cast<std::streamsize>(line.size()));
                g_file.flush();
            }
        }
    }
}
