#pragma once

// Account input rules (task S14, decision A72). Standard library only, so the test
// client can compile them. Checked on the main thread before any DB or hashing work.

#include <cstddef>
#include <string>

namespace fps
{
    namespace auth
    {
        constexpr std::size_t kMinLoginIdChars   = 4;
        constexpr std::size_t kMaxLoginIdChars   = 16;
        constexpr std::size_t kMinPasswordChars  = 8;
        constexpr std::size_t kMaxPasswordChars  = 64;
        constexpr std::size_t kMaxNicknameBytes  = 16;

        // Lowercases ASCII letters, then requires 4-16 characters of a-z 0-9 _.
        // On success *out is the normalized ID (as stored in the DB).
        bool NormalizeLoginId(const std::string& raw, std::string* out);

        // 8-64 characters of printable ASCII 0x20-0x7E (D23): letters, digits, symbols, space.
        bool ValidPassword(const std::string& password);

        // Sanitized like chat (control chars -> spaces, trimmed), then 1-16 bytes of valid
        // UTF-8. On success *out is the nickname to store and show.
        bool NormalizeNickname(const std::string& raw, std::string* out);
    }
}
