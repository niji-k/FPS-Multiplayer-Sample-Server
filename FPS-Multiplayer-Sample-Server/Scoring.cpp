#include "Scoring.h"

namespace fps
{
    void ScoreBook::Add(std::uint32_t accountId, const ScoreDelta& delta)
    {
        if (accountId == 0 || delta.IsZero())
            return;
        ScoreDelta& entry = entries_[accountId];
        entry.score += delta.score;
        entry.kills += delta.kills;
        entry.deaths += delta.deaths;
    }

    void ScoreBook::Merge(const ScoreBook& other)
    {
        for (const auto& entry : other.entries_)
            Add(entry.first, entry.second);
    }

    const ScoreDelta* ScoreBook::Find(std::uint32_t accountId) const
    {
        const auto it = entries_.find(accountId);
        return it == entries_.end() ? nullptr : &it->second;
    }

    void ScoreDeath(const ScoreRules& rules, std::uint32_t victimAccountId, std::uint32_t killerAccountId,
                    ScoreBook* book)
    {
        ScoreDelta death;
        death.score = -rules.deathPoints;
        death.deaths = 1;
        book->Add(victimAccountId, death);
        if (killerAccountId == 0 || killerAccountId == victimAccountId)
            return;
        ScoreDelta kill;
        kill.score = rules.killPoints;
        kill.kills = 1;
        book->Add(killerAccountId, kill);
    }

    FlushStats FlushScores(ScoreBook* book, const std::function<ScoreWrite(std::uint32_t, const ScoreDelta&)>& write)
    {
        FlushStats stats;
        while (!book->Empty())
        {
            const auto first = book->Entries().begin();
            const std::uint32_t accountId = first->first;
            const ScoreWrite result = write(accountId, first->second);
            if (result == ScoreWrite::Retry)
                break;
            ++(result == ScoreWrite::Ok ? stats.written : stats.dropped);
            book->Remove(accountId);
        }
        return stats;
    }
}
