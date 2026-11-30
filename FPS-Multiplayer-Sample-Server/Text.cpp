#include "Text.h"

#include <cstdint>

namespace fps
{
    namespace text
    {
        std::string Sanitize(const std::string& raw)
        {
            std::string out = raw;
            for (char& c : out)
            {
                const unsigned char u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7F)
                    c = ' ';
            }
            const std::size_t first = out.find_first_not_of(' ');
            if (first == std::string::npos)
                return std::string();
            const std::size_t last = out.find_last_not_of(' ');
            return out.substr(first, last - first + 1);
        }

        bool IsValidUtf8(const std::string& bytes)
        {
            const std::size_t size = bytes.size();
            std::size_t i = 0;
            while (i < size)
            {
                const unsigned char lead = static_cast<unsigned char>(bytes[i]);
                std::size_t extra = 0;
                std::uint32_t code = 0, minCode = 0;
                if (lead < 0x80)      { ++i; continue; }
                else if (lead < 0xC2) return false; // Continuation byte, or an overlong 2-byte lead.
                else if (lead < 0xE0) { extra = 1; code = lead & 0x1F; minCode = 0x80; }
                else if (lead < 0xF0) { extra = 2; code = lead & 0x0F; minCode = 0x800; }
                else if (lead < 0xF5) { extra = 3; code = lead & 0x07; minCode = 0x10000; }
                else return false;
                if (i + extra >= size)
                    return false; // Truncated.
                for (std::size_t k = 1; k <= extra; ++k)
                {
                    const unsigned char next = static_cast<unsigned char>(bytes[i + k]);
                    if ((next & 0xC0) != 0x80)
                        return false;
                    code = (code << 6) | (next & 0x3F);
                }
                if (code < minCode || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
                    return false;
                i += extra + 1;
            }
            return true;
        }
    }
}
