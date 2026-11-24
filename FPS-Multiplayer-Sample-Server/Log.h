#pragma once

// Minimal line logger. Placeholder until S10 (logging).
// Usage: Log() << "text " << value;   // prints one line on destruction.

#include <iostream>
#include <sstream>
#include <string>

namespace fps
{
    class Log
    {
    public:
        Log() = default;
        Log(const Log&) = delete;
        Log& operator=(const Log&) = delete;
        ~Log() { std::cout << stream_.str() << std::endl; }

        template <typename T>
        Log& operator<<(const T& value)
        {
            stream_ << value;
            return *this;
        }

    private:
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
