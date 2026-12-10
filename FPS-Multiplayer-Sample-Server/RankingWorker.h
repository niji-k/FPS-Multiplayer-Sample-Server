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
//
// Ranking page reads (task S8, A78, A89) run on the same thread and connection: the main
// thread submits a RankingRead, and drains finished RankingAnswers once per loop, like the
// auth worker. Pending score writes go first, so a page includes every score the worker
// already has. Reads are answered during a write outage too (they fail fast: the
// connection is retried at most every 2 s). The read queue is bounded (kMaxQueuedReads).

#include "Config.h"
#include "Scoring.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace fps
{
    class Database;

    struct RankingRead
    {
        std::uint64_t ticket = 0;    // Echoed in the answer; the main thread matches it to a session.
        std::uint32_t accountId = 0; // The caller (for its own row).
        std::uint32_t offset = 0;
        std::uint32_t limit = 0;     // Already 1-kRankingPageMax.
    };

    struct RankingAnswer
    {
        std::uint64_t ticket = 0;
        std::uint32_t offset = 0;    // Of the read (ResRanking.offset echo).
        bool ok = false;             // False: DB down or error (RANKING_UNAVAILABLE).
        RankingPage page;
    };

    class RankingWorker
    {
    public:
        static constexpr std::int64_t kRetryDelayMs = 2000;
        static constexpr std::size_t kMaxQueuedReads = 256;

        // Starts the thread. Database::InitLibrary must have run (main does it first).
        explicit RankingWorker(const DbConfig& config);
        ~RankingWorker(); // Flushes once more (best effort), then joins the thread.
        RankingWorker(const RankingWorker&) = delete;
        RankingWorker& operator=(const RankingWorker&) = delete;

        // Queues score changes. Never blocks on the DB; there is no size limit (one entry
        // per account at most, however long the DB is down).
        void Add(const ScoreBook& deltas);

        // Queues a ranking page read. False if the queue is full (the read is not run).
        bool Read(RankingRead read);
        // Moves every finished answer into *out (appends). Never blocks on a read.
        void Drain(std::vector<RankingAnswer>* out);

    private:
        void Run(DbConfig config);
        // Writes *pending (taken from pending_); merges anything unwritten back into
        // pending_ and keeps *failing (one WARN per outage, INFO when it ends). False only
        // when stopping with scores not stored (logged as an ERROR).
        bool WriteScores(Database& db, ScoreBook* pending, bool stopping, bool* failing);

        std::mutex mutex_;
        std::condition_variable wake_;
        ScoreBook pending_;
        std::deque<RankingRead> reads_;
        std::vector<RankingAnswer> answers_;
        bool stop_ = false;
        std::thread thread_;
    };
}
