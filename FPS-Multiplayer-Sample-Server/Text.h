#pragma once

// Text helpers shared by chat (S5) and auth (S14). Standard library only, so the
// test client can compile them.

#include <string>

namespace fps
{
    namespace text
    {
        // Control characters (0x00-0x1F, 0x7F) become spaces, then leading and trailing
        // spaces are trimmed (A4, A72). Bytes >= 0x80 are kept as they are.
        std::string Sanitize(const std::string& raw);

        // Strict UTF-8: no overlong forms, no surrogates (U+D800-DFFF), nothing above U+10FFFF.
        bool IsValidUtf8(const std::string& bytes);
    }
}
