#pragma once

// MySQL access for accounts (task S13, decisions D21, D22, A73) and rankings (task S18,
// A77). libmysql C API, prepared statements only (no SQL is built from input).
// One Database is one connection, used by one thread only (not thread-safe): the auth
// worker and the ranking worker each have their own (A77).
// The connection is opened on first use and reopened after a connection error
// (at most one attempt per kReconnectDelayMs while the server is down). Each statement
// is prepared on its first use, so a missing table only fails the statements that use
// it (S18: the rankings table may be added after the server is set up).

#include "Config.h"
#include "Password.h"
#include "Scoring.h"

#include <cstdint>
#include <string>

struct MYSQL;
struct MYSQL_STMT;

namespace fps
{
    struct AccountRow
    {
        std::uint32_t accountId = 0;
        std::string nickname;
        unsigned char hash[password::kHashBytes] = {};
        unsigned char salt[password::kSaltBytes] = {};
        std::uint32_t iterations = 0;
    };

    class Database
    {
    public:
        // NotFound: FindAccount found no row; AddToRanking's account does not exist (any more).
        enum class Status { Ok, NotFound, DuplicateLoginId, DuplicateNickname, Error };

        static constexpr std::int64_t kReconnectDelayMs = 2000;

        // Call once on the main thread before any Database is used (mysql_library_init).
        static bool InitLibrary();
        // Call at the end of a thread that used a Database (mysql_thread_end).
        static void EndThread();

        // `purpose` names the connection in the log ("auth", "ranking").
        Database(const DbConfig& config, const char* purpose);
        ~Database();
        Database(const Database&) = delete;
        Database& operator=(const Database&) = delete;

        // Connects if needed. False if the server cannot be reached (see LastError).
        bool Connect();

        Status InsertAccount(const std::string& loginId, const std::string& nickname,
                             const unsigned char* hash, const unsigned char* salt, std::uint32_t iterations,
                             std::uint32_t* accountId);
        Status FindAccount(const std::string& loginId, AccountRow* out);
        Status TouchLastLogin(std::uint32_t accountId);
        // Adds a delta to the account's rankings row, creating it if needed (S18, A77). The
        // totals are clamped to the column ranges (score: INT, kills/deaths: INT UNSIGNED).
        Status AddToRanking(std::uint32_t accountId, const ScoreDelta& delta);
        // Prepares the ranking statement now, so a missing table shows at startup.
        bool CheckRanking();
        // The ranking page (S8, A78, A89): `limit` rows from entry `offset` (0-based) in the
        // order score desc, account id asc; the total; and `accountId`'s own row, if it has
        // one. Read in one read-only transaction (one snapshot), so the three agree.
        Status ReadRanking(std::uint32_t accountId, std::uint32_t offset, std::uint32_t limit, RankingPage* out);

        // The last error, for the log. MySQL's text; never contains the DB password.
        const std::string& LastError() const { return lastError_; }

    private:
        void Close();
        bool Prepare(MYSQL_STMT** stmt, const char* sql);
        // Connects if needed and prepares *stmt if it is not yet. False on failure (LastError).
        bool Ready(MYSQL_STMT** stmt, const char* sql);
        // Records the statement's error. Closes the connection if it was a connection error.
        void Fail(MYSQL_STMT* stmt);
        // Ranking reads (S8). Each runs one prepared SELECT and frees its result.
        Status ReadRankingRows(MYSQL_STMT* stmt, std::vector<RankingRow>* out);
        Status ReadCount(MYSQL_STMT* stmt, std::uint32_t* out);

        DbConfig config_;
        const char* purpose_;
        MYSQL* conn_ = nullptr;
        MYSQL_STMT* insert_ = nullptr;
        MYSQL_STMT* find_ = nullptr;
        MYSQL_STMT* touch_ = nullptr;
        MYSQL_STMT* rank_ = nullptr;
        MYSQL_STMT* page_ = nullptr;   // Ranking page rows (S8).
        MYSQL_STMT* count_ = nullptr;  // Rows in rankings.
        MYSQL_STMT* higher_ = nullptr; // Rows with a higher score.
        MYSQL_STMT* self_ = nullptr;   // One account's row.
        std::int64_t nextConnectMs_ = 0;
        std::string lastError_;
    };
}
