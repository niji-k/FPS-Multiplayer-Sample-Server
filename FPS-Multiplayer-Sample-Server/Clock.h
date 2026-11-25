#pragma once

// Clock helpers.
//   WallClockMs: Unix time in ms, for timestamps sent to clients.
//   SteadyMs:    monotonic ms, for timeouts and rate limits (unaffected by clock changes).

#include <chrono>
#include <cstdint>

namespace fps
{
    inline std::int64_t WallClockMs()
    {
        using namespace std::chrono;
        return static_cast<std::int64_t>(
            duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
    }

    inline std::int64_t SteadyMs()
    {
        using namespace std::chrono;
        return static_cast<std::int64_t>(
            duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
    }
}
