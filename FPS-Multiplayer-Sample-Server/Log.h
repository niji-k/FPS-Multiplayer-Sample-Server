#pragma once

// Server logger (task S10, decisions A32-A39). Hand-written. Lines from the auth worker
// thread (S14) are serialized by a mutex in Write (A53); set the level and file before it starts.
//
// Line format:  2026-11-27 16:05:09.123 INFO  [room ] player 3 joined room 2
//               local time to the ms, level, module tag (padded to 5), message.
//
// Usage:   LOG_INFO("room") << "player " << id << " joined room " << roomId;
//          The macro checks the level first: a disabled line costs one compare and
//          formats nothing, so LOG_DEBUG is fine in request handlers.
//          LOG_ALWAYS ignores the level (startup banner: the port lines).
//
// Output:  every line goes to stdout and, if log.file is set, is appended to that
//          file. Both are flushed per line (low volume; nothing logs per tick or per
//          move request at info level).

#include <sstream>
#include <string>

namespace fps
{
    enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

    namespace Logger
    {
        // Lines below `level` are dropped. Default: Info.
        void SetLevel(LogLevel level);
        LogLevel Level();
        inline bool Enabled(LogLevel level) { return static_cast<int>(level) >= static_cast<int>(Level()); }

        // "debug", "info", "warn", "error" (lowercase, as in server.cfg). Returns false otherwise.
        bool ParseLevel(const std::string& text, LogLevel* level);
        const char* LevelName(LogLevel level);

        // Appends to `path` (created if missing). Returns false if it cannot be opened;
        // logging then continues on the console only. A second call replaces the file.
        bool OpenFile(const std::wstring& path);

        // Writes one formatted line (no level check).
        void Write(LogLevel level, const char* tag, const std::string& message);
    }

    // One log line, written when the statement ends.
    class LogLine
    {
    public:
        LogLine(LogLevel level, const char* tag) : level_(level), tag_(tag) {}
        LogLine(const LogLine&) = delete;
        LogLine& operator=(const LogLine&) = delete;
        ~LogLine() { Logger::Write(level_, tag_, stream_.str()); }

        template <typename T>
        LogLine& operator<<(const T& value)
        {
            stream_ << value;
            return *this;
        }

    private:
        LogLevel level_;
        const char* tag_;
        std::ostringstream stream_;
    };

    // Routing ids are binary; print them as hex.
    inline std::string HexId(const std::string& bytes)
    {
        static const char digits[] = "0123456789abcdef";
        std::string out;
        out.reserve(bytes.size() * 2);
        for (unsigned char c : bytes)
        {
            out += digits[c >> 4];
            out += digits[c & 0x0F];
        }
        return out;
    }
}

// The if/else form skips formatting when the level is off and stays safe inside an
// unbraced if/else at the call site.
#define FPS_LOG(level, tag) \
    if (!::fps::Logger::Enabled(level)) {} else ::fps::LogLine((level), (tag))

#define LOG_DEBUG(tag) FPS_LOG(::fps::LogLevel::Debug, tag)
#define LOG_INFO(tag)  FPS_LOG(::fps::LogLevel::Info, tag)
#define LOG_WARN(tag)  FPS_LOG(::fps::LogLevel::Warn, tag)
#define LOG_ERROR(tag) FPS_LOG(::fps::LogLevel::Error, tag)
// Always written, whatever log.level says. Logged as INFO.
#define LOG_ALWAYS(tag) ::fps::LogLine(::fps::LogLevel::Info, (tag))
