#include "Password.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#pragma comment(lib, "bcrypt.lib")

namespace fps
{
    namespace password
    {
        bool RandomBytes(unsigned char* out, std::size_t count)
        {
            return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out, static_cast<ULONG>(count), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
        }

        bool DeriveKey(const std::string& password, const unsigned char* salt, std::size_t saltBytes,
                       std::uint32_t iterations, unsigned char* out, std::size_t outBytes)
        {
            if (iterations == 0)
                return false;
            BCRYPT_ALG_HANDLE algorithm = nullptr;
            if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                                            BCRYPT_ALG_HANDLE_HMAC_FLAG)))
                return false;
            // CNG takes non-const buffers but does not write to the password or the salt.
            const NTSTATUS status = BCryptDeriveKeyPBKDF2(
                algorithm,
                reinterpret_cast<PUCHAR>(const_cast<char*>(password.data())), static_cast<ULONG>(password.size()),
                const_cast<PUCHAR>(salt), static_cast<ULONG>(saltBytes),
                iterations, out, static_cast<ULONG>(outBytes), 0);
            BCryptCloseAlgorithmProvider(algorithm, 0);
            return BCRYPT_SUCCESS(status);
        }

        bool ConstantTimeEqual(const unsigned char* a, const unsigned char* b, std::size_t count)
        {
            unsigned char diff = 0;
            for (std::size_t i = 0; i < count; ++i)
                diff |= static_cast<unsigned char>(a[i] ^ b[i]);
            return diff == 0;
        }

        void Wipe(std::string& secret)
        {
            if (!secret.empty())
                SecureZeroMemory(&secret[0], secret.size());
            secret.clear();
        }
    }
}
