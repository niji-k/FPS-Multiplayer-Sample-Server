#pragma once

// Chat rules (task S5, decision A4) that do not depend on room state.
// RoomManager owns the state: history and seq per room, a rate limiter per session.
// The rate limit and history size come from server.cfg (S12, ChatConfig in Config.h).

#include "chat.pb.h"

#include <cstdint>
#include <deque>
#include <string>

namespace fps
{
    namespace chat
    {
        constexpr std::size_t kMaxTextBytes = 200;

        ChatResult Sanitize(const std::string& raw, std::string* out);

        class RateLimiter
        {
        public:
            bool TryAcquire(std::int64_t nowMs, std::size_t maxCount, std::int64_t windowMs);

        private:
            std::deque<std::int64_t> sentAtMs_; // Oldest first.
        };
    }
}
