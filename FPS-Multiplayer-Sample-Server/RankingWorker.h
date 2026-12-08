#pragma once

// Ranking worker thread (task S18, decisions D4, A77). Stores score changes in the MySQL
// rankings table, off the tick loop and apart from the auth worker: its own thread, its
// own connection, its own queue, so a burst of logins never delays or drops scores.
//
// The main thread calls Add for every death (Game -> RoomManager); Add only merges the
// deltas into a per-account book under a mutex. The worker takes the whole book and
// writes one delta upsert per account. While the DB is down (or the table is missing),
// the unwritten deltas are merged back and retried every kRetryDelayMs; one WARN per
// outage, one INFO when writes work again. A delta for an account that no longer exists
// is dropped with a WARN. On shutdown (destructor) the pending deltas get one last write
// attempt (best effort); anything still unwritten is logged as lost.

#include "Config.h"
#include "Scoring.h"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace fps
{
    class RankingWorker
    {
    public:
        static constexpr std::int64_t kRetryDelayMs = 2000;

        // Starts the thread. Database::InitLibrary must have run (main does it first).
        explicit RankingWorker(const DbConfig& config);
        ~RankingWorker(); // Flushes once more (best effort), then joins the thread.
        RankingWorker(const RankingWorker&) = delete;
        RankingWorker& operator=(const RankingWorker&) = delete;

        // Queues score changes. Never blocks on the DB; there is no size limit (one entry
        // per account at most, however long the DB is down).
        void Add(const ScoreBook& deltas);

    private:
        void Run(DbConfig config);

        std::mutex mutex_;
        std::condition_variable wake_;
        ScoreBook pending_;
        bool stop_ = false;
        std::thread thread_;
    };
}
