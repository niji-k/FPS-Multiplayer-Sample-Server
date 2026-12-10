#include "RankingWorker.h"

#include "Database.h"
#include "Log.h"
#include "Password.h"

#include <chrono>
#include <string>
#include <utility>

namespace fps
{
    RankingWorker::RankingWorker(const DbConfig& config)
        : thread_(&RankingWorker::Run, this, config)
    {
    }

    RankingWorker::~RankingWorker()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        if (thread_.joinable())
            thread_.join();
    }

    void RankingWorker::Add(const ScoreBook& deltas)
    {
        if (deltas.Empty())
            return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.Merge(deltas);
        }
        wake_.notify_one();
    }

    void RankingWorker::Run(DbConfig config)
    {
        {
            Database db(config, "ranking");
            password::Wipe(config.password); // The Database keeps its own copy.
            // Connect and prepare at startup, so a wrong setting or a missing table shows at once.
            if (!db.CheckRanking())
                LOG_WARN("rank") << "rankings table not usable: " << db.LastError()
                                 << " (scores are kept in memory and retried; run db/schema.sql if the table is missing)";

            bool failing = false;     // Writes in an outage: the WARN was logged, the INFO comes when it ends.
            bool readFailing = false; // The same for page reads (S8).
            for (;;)
            {
                ScoreBook batch;
                std::deque<RankingRead> reads;
                bool stopping = false;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    // While writes fail, retry them every kRetryDelayMs, but answer reads at once.
                    if (failing)
                        wake_.wait_for(lock, std::chrono::milliseconds(kRetryDelayMs),
                                       [this] { return stop_ || !reads_.empty(); });
                    else
                        wake_.wait(lock, [this] { return stop_ || !reads_.empty() || !pending_.Empty(); });
                    stopping = stop_;
                    std::swap(batch, pending_);
                    if (!stopping)
                        std::swap(reads, reads_); // On shutdown nobody waits for an answer.
                }

                if (!batch.Empty() && !WriteScores(db, &batch, stopping, &failing))
                    break; // Stopping with scores not stored (logged).
                if (stopping)
                    break;

                for (const RankingRead& read : reads)
                {
                    RankingAnswer answer;
                    answer.ticket = read.ticket;
                    answer.offset = read.offset;
                    answer.ok = db.ReadRanking(read.accountId, read.offset, read.limit, &answer.page)
                                == Database::Status::Ok;
                    if (answer.ok && readFailing)
                        LOG_INFO("rank") << "ranking reads work again";
                    else if (!answer.ok && !readFailing)
                        LOG_WARN("rank") << "cannot read the ranking: " << db.LastError()
                                         << " (answered RANKING_UNAVAILABLE until it works again)";
                    readFailing = !answer.ok;
                    LOG_DEBUG("rank") << "ranking read for account " << read.accountId << " (offset " << read.offset
                                      << ", limit " << read.limit << "): "
                                      << (answer.ok ? std::to_string(answer.page.entries.size()) + " entries"
                                                    : std::string("failed"));
                    std::lock_guard<std::mutex> lock(mutex_);
                    answers_.push_back(std::move(answer));
                }
            }
        } // Closes the connection before the thread ends.
        Database::EndThread();
    }

    bool RankingWorker::WriteScores(Database& db, ScoreBook* pending, bool stopping, bool* failing)
    {
        ScoreBook& batch = *pending;
        const std::size_t accounts = batch.Size();
        const FlushStats stats = FlushScores(&batch, [&](std::uint32_t accountId, const ScoreDelta& delta) {
            switch (db.AddToRanking(accountId, delta))
            {
            case Database::Status::Ok:
                return ScoreWrite::Ok;
            case Database::Status::NotFound:
                LOG_WARN("rank") << "account " << accountId << " no longer exists, its score change ("
                                 << delta.score << ") is dropped";
                return ScoreWrite::Drop;
            default:
                return ScoreWrite::Retry;
            }
        });
        // Debug: one line per batch (a batch is one or more deaths).
        LOG_DEBUG("rank") << "wrote " << stats.written << " of " << accounts << " accounts' score changes";

        if (batch.Empty())
        {
            if (*failing)
                LOG_INFO("rank") << "rankings writes work again; pending score changes stored";
            *failing = false;
            return true;
        }

        // Not written: merge back under any newer deltas and retry later (A77).
        std::size_t waiting = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.Merge(batch);
            waiting = pending_.Size();
        }
        if (stopping)
        {
            LOG_ERROR("rank") << "shutting down with " << waiting << " accounts' score changes not stored: "
                              << db.LastError();
            return false;
        }
        if (!*failing)
            LOG_WARN("rank") << "cannot store score changes: " << db.LastError() << " (" << waiting
                             << " accounts kept in memory, retrying every " << kRetryDelayMs << " ms)";
        *failing = true;
        return true;
    }

    bool RankingWorker::Read(RankingRead read)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (reads_.size() >= kMaxQueuedReads)
                return false;
            reads_.push_back(std::move(read));
        }
        wake_.notify_one();
        return true;
    }

    void RankingWorker::Drain(std::vector<RankingAnswer>* out)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (RankingAnswer& answer : answers_)
            out->push_back(std::move(answer));
        answers_.clear();
    }
}
