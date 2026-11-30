#include "AuthRules.h"

#include "Text.h"

#include <utility>

namespace fps
{
    namespace auth
    {
        bool NormalizeLoginId(const std::string& raw, std::string* out)
        {
            if (raw.size() < kMinLoginIdChars || raw.size() > kMaxLoginIdChars)
                return false;
            std::string id = raw;
            for (char& c : id)
            {
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
                const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                if (!ok)
                    return false;
            }
            *out = std::move(id);
            return true;
        }

        bool ValidPassword(const std::string& password)
        {
            if (password.size() < kMinPasswordChars || password.size() > kMaxPasswordChars)
                return false;
            for (const char c : password)
            {
                const unsigned char b = static_cast<unsigned char>(c);
                if (b < 0x20 || b > 0x7E)
                    return false;
            }
            return true;
        }

        bool NormalizeNickname(const std::string& raw, std::string* out)
        {
            std::string nickname = text::Sanitize(raw);
            if (nickname.empty() || nickname.size() > kMaxNicknameBytes || !text::IsValidUtf8(nickname))
                return false;
            *out = std::move(nickname);
            return true;
        }
    }
}
