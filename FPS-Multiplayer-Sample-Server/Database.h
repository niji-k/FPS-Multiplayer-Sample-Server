#pragma once

// MySQL access for accounts (task S13, decisions D21, D22, A73). libmysql C API,
// prepared statements only (no SQL is built from input).
// Used only by the auth worker thread (AuthWorker): one connection, not thread-safe.
// The connection is opened on first use and reopened after a connection error
// (at most one attempt per kReconnectDelayMs while the server is down).

#include "Config.h"
#include "Password.h"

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
        enum class Status { Ok, NotFound, DuplicateLoginId, DuplicateNickname, Error };

        static constexpr std::int64_t kReconnectDelayMs = 2000;

        // Call once on the main thread before any Database is used (mysql_library_init).
        static bool InitLibrary();
        // Call at the end of a thread that used a Database (mysql_thread_end).
        static void EndThread();

        explicit Database(const DbConfig& config);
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

        // The last error, for the log. MySQL's text; never contains the DB password.
        const std::string& LastError() const { return lastError_; }

    private:
        void Close();
        bool Prepare(MYSQL_STMT** stmt, const char* sql);
        // Records the statement's error. Closes the connection if it was a connection error.
        void Fail(MYSQL_STMT* stmt);

        DbConfig config_;
        MYSQL* conn_ = nullptr;
        MYSQL_STMT* insert_ = nullptr;
        MYSQL_STMT* find_ = nullptr;
        MYSQL_STMT* touch_ = nullptr;
        std::int64_t nextConnectMs_ = 0;
        std::string lastError_;
    };
}
