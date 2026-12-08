#include "RankingWorker.h"

#include "Database.h"
#include "Log.h"
#include "Password.h"

#include <chrono>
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

            bool failing = false; // In an outage: the WARN was logged, the INFO comes when it ends.
            for (;;)
            {
                ScoreBook batch;
                bool stopping = false;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (failing)
                        wake_.wait_for(lock, std::chrono::milliseconds(kRetryDelayMs), [this] { return stop_; });
                    else
                        wake_.wait(lock, [this] { return stop_ || !pending_.Empty(); });
                    stopping = stop_;
                    std::swap(batch, pending_);
                }
                if (batch.Empty())
                {
                    if (stopping)
                        break;
                    continue;
                }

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
                    if (failing)
                        LOG_INFO("rank") << "rankings writes work again; pending score changes stored";
                    failing = false;
                    if (stopping)
                        break;
                    continue;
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
                    break;
                }
                if (!failing)
                    LOG_WARN("rank") << "cannot store score changes: " << db.LastError() << " (" << waiting
                                     << " accounts kept in memory, retrying every " << kRetryDelayMs << " ms)";
                failing = true;
            }
        } // Closes the connection before the thread ends.
        Database::EndThread();
    }
}
