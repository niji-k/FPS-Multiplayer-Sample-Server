#pragma once

// Ranking score rules (task S17, decisions A75, A76). Scores belong to accounts, not to
// sessions or player ids: a player id is new on every login (A56), the account id is not.
//
// Every death costs game.death_points, with or without a killer. The account that fired
// the bullet gets game.kill_points and a kill, even if it left the room or logged out
// before the hit (the bullet keeps its owner's account id). A bullet never hits its own
// shooter; if an old bullet of the same account hits a new session of it (kicked and
// logged in again), the death still counts and the kill does not (A80). No floor:
// scores go below zero.
//
// A ScoreBook collects deltas per account. Game reports each death as one; the ranking
// worker (S18) merges them while they wait for MySQL. Standard library only, so the test
// client can compile this file.

#include <cstdint>
#include <functional>
#include <map>

namespace fps
{
    struct ScoreRules
    {
        std::int64_t killPoints = 10;  // game.kill_points
        std::int64_t deathPoints = 5;  // game.death_points
    };

    // Changes to one account's ranking row. score may be negative; kills and deaths never are.
    struct ScoreDelta
    {
        std::int64_t score = 0;
        std::int64_t kills = 0;
        std::int64_t deaths = 0;

        bool IsZero() const { return score == 0 && kills == 0 && deaths == 0; }
    };

    class ScoreBook
    {
    public:
        // Adds `delta` to the account's entry (account 0 = no account: ignored).
        void Add(std::uint32_t accountId, const ScoreDelta& delta);
        // Adds every entry of `other` to this book.
        void Merge(const ScoreBook& other);
        // Null if the account has no entry.
        const ScoreDelta* Find(std::uint32_t accountId) const;

        bool Empty() const { return entries_.empty(); }
        std::size_t Size() const { return entries_.size(); }
        const std::map<std::uint32_t, ScoreDelta>& Entries() const { return entries_; }
        void Clear() { entries_.clear(); }
        void Remove(std::uint32_t accountId) { entries_.erase(accountId); }

    private:
        std::map<std::uint32_t, ScoreDelta> entries_; // Account id order.
    };

    // One death (A76): the victim's account loses deathPoints and gains a death; the
    // killer's account, if any (not 0) and not the victim's own, gains killPoints and a kill.
    void ScoreDeath(const ScoreRules& rules, std::uint32_t victimAccountId, std::uint32_t killerAccountId,
                    ScoreBook* book);

    // Result of writing one account's delta (S18).
    enum class ScoreWrite
    {
        Ok,     // Stored.
        Retry,  // DB down or failing: keep this delta and every one not tried yet.
        Drop,   // Can never be stored (the account no longer exists): discard it.
    };

    struct FlushStats
    {
        std::size_t written = 0;
        std::size_t dropped = 0;
    };

    // Writes the book's entries in account order with `write`, removing each one that
    // was stored or dropped. Stops at the first Retry: that entry and the rest stay in
    // *book, so the caller can merge newer deltas into them and try again later (A77).
    FlushStats FlushScores(ScoreBook* book, const std::function<ScoreWrite(std::uint32_t, const ScoreDelta&)>& write);
}
