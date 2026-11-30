#pragma once

// Password hashing (task S13, decision A73): PBKDF2-HMAC-SHA256 through Windows CNG
// (bcrypt.dll, part of Windows; no extra package). Slow on purpose (about 50 ms at
// 100 000 iterations): call it only on the auth worker thread, never on the tick loop.

#include <cstddef>
#include <cstdint>
#include <string>

namespace fps
{
    namespace password
    {
        constexpr std::size_t   kSaltBytes  = 16;
        constexpr std::size_t   kHashBytes  = 32;
        constexpr std::uint32_t kIterations = 100000; // For new hashes; each row stores its own count.

        // Cryptographically random bytes (BCryptGenRandom, system RNG). False on failure.
        bool RandomBytes(unsigned char* out, std::size_t count);

        // PBKDF2-HMAC-SHA256(password, salt, iterations) -> out[outBytes]. False on failure.
        bool DeriveKey(const std::string& password, const unsigned char* salt, std::size_t saltBytes,
                       std::uint32_t iterations, unsigned char* out, std::size_t outBytes);

        // Compares in time that depends only on `count`, not on where the bytes differ.
        bool ConstantTimeEqual(const unsigned char* a, const unsigned char* b, std::size_t count);

        // Overwrites a string's bytes (passwords) before it is freed.
        void Wipe(std::string& secret);
    }
}
