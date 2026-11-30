#include "Chat.h"

#include "Text.h"

#include <utility>

namespace fps
{
    namespace chat
    {
        ChatResult Sanitize(const std::string& raw, std::string* out)
        {
            std::string text = text::Sanitize(raw); // Control chars -> spaces, trimmed (shared with nicknames).
            if (text.empty())
                return CHAT_EMPTY;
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
