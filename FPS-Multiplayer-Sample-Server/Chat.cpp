#include "Chat.h"

#include <utility>

namespace fps
{
    namespace chat
    {
        ChatResult Sanitize(const std::string& raw, std::string* out)
        {
            std::string text = raw;
            for (char& c : text)
            {
                const unsigned char u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7F)
                    c = ' ';
            }

            const std::size_t first = text.find_first_not_of(' ');
            if (first == std::string::npos)
                return CHAT_EMPTY;
            const std::size_t last = text.find_last_not_of(' ');
            text = text.substr(first, last - first + 1);

            if (text.size() > kMaxTextBytes)
                return CHAT_TOO_LONG;
            *out = std::move(text);
            return CHAT_OK;
        }

        bool RateLimiter::TryAcquire(std::int64_t nowMs, std::size_t maxCount, std::int64_t windowMs)
        {
            while (!sentAtMs_.empty() && nowMs - sentAtMs_.front() >= windowMs)
                sentAtMs_.pop_front();
            if (sentAtMs_.size() >= maxCount)
                return false;
            sentAtMs_.push_back(nowMs);
            return true;
        }
    }
}
