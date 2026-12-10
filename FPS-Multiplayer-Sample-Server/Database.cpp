#include "Database.h"

#include "Clock.h"
#include "Log.h"

// mysql.h includes windows.h (and winsock2.h when WIN32_LEAN_AND_MEAN is set).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "errmsg.h"
#include "mysql.h"
#include "mysqld_error.h"

#include <cstring>
#include <utility>

namespace fps
{
    namespace
    {
        const char* const kInsertSql =
            "INSERT INTO accounts (login_id, nickname, pw_hash, pw_salt, pw_iterations) VALUES (?, ?, ?, ?, ?)";
        const char* const kFindSql =
            "SELECT account_id, nickname, pw_hash, pw_salt, pw_iterations FROM accounts WHERE login_id = ?";
        const char* const kTouchSql =
            "UPDATE accounts SET last_login_at = CURRENT_TIMESTAMP WHERE account_id = ?";
        // Delta upsert (A77). A new row starts at 0, so its values are the deltas clamped to the
        // column ranges (done before binding); an existing row adds them in BIGINT and clamps.
        const char* const kRankSql =
            "INSERT INTO rankings (account_id, score, kills, deaths) VALUES (?, ?, ?, ?) "
            "ON DUPLICATE KEY UPDATE "
            "score = GREATEST(-2147483648, LEAST(2147483647, score + ?)), "
            "kills = LEAST(4294967295, kills + ?), "
            "deaths = LEAST(4294967295, deaths + ?)";
        // Ranking page (S8, A78). The order matches the index ix_score (score DESC, account_id).
        // Every rankings row has its account (FK, ON DELETE CASCADE), so the join drops none.
        const char* const kPageSql =
            "SELECT a.nickname, r.score, r.kills, r.deaths FROM rankings r "
            "JOIN accounts a ON a.account_id = r.account_id "
            "ORDER BY r.score DESC, r.account_id ASC LIMIT ? OFFSET ?";
        const char* const kCountSql = "SELECT COUNT(*) FROM rankings";
        const char* const kHigherSql = "SELECT COUNT(*) FROM rankings WHERE score > ?";
        const char* const kSelfSql =
            "SELECT a.nickname, r.score, r.kills, r.deaths FROM rankings r "
            "JOIN accounts a ON a.account_id = r.account_id WHERE r.account_id = ?";

        constexpr std::int64_t kMinScore = -2147483647LL - 1;
        constexpr std::int64_t kMaxScore = 2147483647LL;
        constexpr std::int64_t kMaxCount = 4294967295LL;

        inline std::int64_t Clamp(std::int64_t value, std::int64_t low, std::int64_t high)
        {
            return value < low ? low : value > high ? high : value;
        }

        // Nickname column: 16 characters of up to 4 bytes.
        constexpr std::size_t kNicknameBufferBytes = 64;

        bool IsConnectionError(unsigned int code)
        {
            return code == CR_SERVER_GONE_ERROR || code == CR_SERVER_LOST || code == CR_CONNECTION_ERROR
                || code == CR_CONN_HOST_ERROR || code == CR_SERVER_LOST_EXTENDED || code == CR_COMMANDS_OUT_OF_SYNC;
        }

        // Key name from an ER_DUP_ENTRY message: the text between the last "for key '" and the
        // final quote. Empty if the message does not have that shape.
        std::string DuplicateKeyName(const std::string& message)
        {
            static const std::string kMarker = "for key '";
            const std::size_t at = message.rfind(kMarker);
            if (at == std::string::npos || message.size() < at + kMarker.size() + 1 || message.back() != '\'')
                return std::string();
            const std::size_t begin = at + kMarker.size();
            return message.substr(begin, message.size() - 1 - begin);
        }

        void BindBuffer(MYSQL_BIND& bind, enum_field_types type, void* buffer, unsigned long capacity,
                        unsigned long* length)
        {
            std::memset(&bind, 0, sizeof bind);
            bind.buffer_type = type;
            bind.buffer = buffer;
            bind.buffer_length = capacity;
            bind.length = length;
        }

        // Input string parameter. *length must live until execute.
        void BindString(MYSQL_BIND& bind, const std::string& value, unsigned long* length)
        {
            *length = static_cast<unsigned long>(value.size());
            BindBuffer(bind, MYSQL_TYPE_STRING, const_cast<char*>(value.data()), *length, length);
        }

        void BindUInt(MYSQL_BIND& bind, std::uint32_t* value)
        {
            std::memset(&bind, 0, sizeof bind);
            bind.buffer_type = MYSQL_TYPE_LONG;
            bind.buffer = value;
            bind.is_unsigned = true;
        }

        void BindInt64(MYSQL_BIND& bind, std::int64_t* value)
        {
            std::memset(&bind, 0, sizeof bind);
            bind.buffer_type = MYSQL_TYPE_LONGLONG;
            bind.buffer = value;
        }

        void BindInt32(MYSQL_BIND& bind, std::int32_t* value)
        {
            std::memset(&bind, 0, sizeof bind);
            bind.buffer_type = MYSQL_TYPE_LONG;
            bind.buffer = value;
        }
    }

    bool Database::InitLibrary()
    {
        return mysql_library_init(0, nullptr, nullptr) == 0;
    }

    void Database::EndThread()
    {
        mysql_thread_end();
    }

    Database::Database(const DbConfig& config, const char* purpose) : config_(config), purpose_(purpose)
    {
    }

    Database::~Database()
    {
        Close();
    }

    void Database::Close()
    {
        MYSQL_STMT** statements[] = { &insert_, &find_, &touch_, &rank_, &page_, &count_, &higher_, &self_ };
        for (MYSQL_STMT** stmt : statements)
        {
            if (*stmt != nullptr)
                mysql_stmt_close(*stmt);
            *stmt = nullptr;
        }
        if (conn_ != nullptr)
            mysql_close(conn_);
        conn_ = nullptr;
    }

    bool Database::Prepare(MYSQL_STMT** stmt, const char* sql)
    {
        *stmt = mysql_stmt_init(conn_);
        if (*stmt == nullptr)
        {
            lastError_ = "mysql_stmt_init failed";
            return false;
        }
        if (mysql_stmt_prepare(*stmt, sql, static_cast<unsigned long>(std::strlen(sql))) != 0)
        {
            lastError_ = std::string("prepare failed: ") + std::to_string(mysql_stmt_errno(*stmt)) + ' '
                         + mysql_stmt_error(*stmt);
            return false;
        }
        return true;
    }

    bool Database::Ready(MYSQL_STMT** stmt, const char* sql)
    {
        if (!Connect())
            return false;
        if (*stmt != nullptr)
            return true;
        if (Prepare(stmt, sql))
            return true;
        const unsigned int code = *stmt != nullptr ? mysql_stmt_errno(*stmt) : 0;
        if (*stmt != nullptr)
            mysql_stmt_close(*stmt);
        *stmt = nullptr; // Prepared again on the next use (e.g. once the table exists).
        if (IsConnectionError(code))
        {
            LOG_WARN("db") << purpose_ << " connection lost: " << lastError_;
            Close();
            nextConnectMs_ = 0;
        }
        return false;
    }

    bool Database::Connect()
    {
        if (conn_ != nullptr)
            return true;
        const std::int64_t nowMs = SteadyMs();
        if (nowMs < nextConnectMs_)
            return false; // lastError_ still says why the last attempt failed.
        nextConnectMs_ = nowMs + kReconnectDelayMs;

        conn_ = mysql_init(nullptr);
        if (conn_ == nullptr)
        {
            lastError_ = "mysql_init failed";
            return false;
        }
        const unsigned int connectTimeoutS = 3, ioTimeoutS = 5;
        mysql_options(conn_, MYSQL_SET_CHARSET_NAME, "utf8mb4");
        mysql_options(conn_, MYSQL_OPT_CONNECT_TIMEOUT, &connectTimeoutS);
        mysql_options(conn_, MYSQL_OPT_READ_TIMEOUT, &ioTimeoutS);
        mysql_options(conn_, MYSQL_OPT_WRITE_TIMEOUT, &ioTimeoutS);
        if (mysql_real_connect(conn_, config_.host.c_str(), config_.user.c_str(), config_.password.c_str(),
                               config_.name.c_str(), config_.port, nullptr, 0) == nullptr)
        {
            lastError_ = std::to_string(mysql_errno(conn_)) + ' ' + mysql_error(conn_);
            Close();
            return false;
        }
        LOG_INFO("db") << purpose_ << " connection: connected to " << config_.host << ':' << config_.port << '/' << config_.name
                       << " (MySQL " << mysql_get_server_info(conn_) << ')';
        return true;
    }

    void Database::Fail(MYSQL_STMT* stmt)
    {
        const unsigned int code = mysql_stmt_errno(stmt);
        lastError_ = std::to_string(code) + ' ' + mysql_stmt_error(stmt);
        if (IsConnectionError(code))
        {
            LOG_WARN("db") << purpose_ << " connection lost: " << lastError_;
            Close();
            nextConnectMs_ = 0; // Reconnect at once on the next request.
        }
    }

    Database::Status Database::InsertAccount(const std::string& loginId, const std::string& nickname,
                                             const unsigned char* hash, const unsigned char* salt, std::uint32_t iterations,
                                             std::uint32_t* accountId)
    {
        if (!Ready(&insert_, kInsertSql))
            return Status::Error;
        MYSQL_BIND params[5];
        unsigned long idLength = 0, nickLength = 0;
        unsigned long hashLength = password::kHashBytes, saltLength = password::kSaltBytes;
        BindString(params[0], loginId, &idLength);
        BindString(params[1], nickname, &nickLength);
        BindBuffer(params[2], MYSQL_TYPE_BLOB, const_cast<unsigned char*>(hash), hashLength, &hashLength);
        BindBuffer(params[3], MYSQL_TYPE_BLOB, const_cast<unsigned char*>(salt), saltLength, &saltLength);
        BindUInt(params[4], &iterations);
        if (mysql_stmt_bind_param(insert_, params) != 0 || mysql_stmt_execute(insert_) != 0)
        {
            if (mysql_stmt_errno(insert_) == ER_DUP_ENTRY)
            {
                // "Duplicate entry '<value>' for key 'accounts.uq_nickname'". The value is client
                // data and may contain anything, so only the key name after the last "for key '"
                // counts, and it must match exactly (D25).
                const std::string key = DuplicateKeyName(mysql_stmt_error(insert_));
                if (key == "accounts.uq_nickname")
                    return Status::DuplicateNickname;
                if (key == "accounts.uq_login_id")
                    return Status::DuplicateLoginId;
                lastError_ = std::string("unexpected duplicate key: ") + mysql_stmt_error(insert_);
                LOG_WARN("db") << "register: duplicate on an unknown key '" << key << "'";
                return Status::Error;
            }
            Fail(insert_);
            return Status::Error;
        }
        *accountId = static_cast<std::uint32_t>(mysql_stmt_insert_id(insert_));
        return Status::Ok;
    }

    Database::Status Database::FindAccount(const std::string& loginId, AccountRow* out)
    {
        if (!Ready(&find_, kFindSql))
            return Status::Error;
        MYSQL_BIND param[1];
        unsigned long idLength = 0;
        BindString(param[0], loginId, &idLength);

        char nickname[kNicknameBufferBytes] = {};
        unsigned long nickLength = 0, hashLength = 0, saltLength = 0;
        std::uint32_t accountId = 0, iterations = 0;
        MYSQL_BIND result[5];
        BindUInt(result[0], &accountId);
        BindBuffer(result[1], MYSQL_TYPE_STRING, nickname, sizeof nickname, &nickLength);
        BindBuffer(result[2], MYSQL_TYPE_BLOB, out->hash, password::kHashBytes, &hashLength);
        BindBuffer(result[3], MYSQL_TYPE_BLOB, out->salt, password::kSaltBytes, &saltLength);
        BindUInt(result[4], &iterations);

        if (mysql_stmt_bind_param(find_, param) != 0 || mysql_stmt_execute(find_) != 0
            || mysql_stmt_bind_result(find_, result) != 0)
        {
            Fail(find_);
            return Status::Error;
        }
        const int fetched = mysql_stmt_fetch(find_);
        Status status = Status::Ok;
        if (fetched == MYSQL_NO_DATA)
            status = Status::NotFound;
        else if (fetched == 1)
        {
            Fail(find_); // May close the connection, which frees the statement.
            if (find_ != nullptr)
            {
                mysql_stmt_free_result(find_);
                mysql_stmt_reset(find_);
            }
            return Status::Error;
        }
        else if (fetched == MYSQL_DATA_TRUNCATED || hashLength != password::kHashBytes
                 || saltLength != password::kSaltBytes || nickLength > sizeof nickname)
        {
            lastError_ = "account row does not match the schema (sizes)";
            status = Status::Error;
        }
        else
        {
            out->accountId = accountId;
            out->nickname.assign(nickname, nickLength);
            out->iterations = iterations;
        }
        mysql_stmt_free_result(find_);
        mysql_stmt_reset(find_);
        return status;
    }

    Database::Status Database::TouchLastLogin(std::uint32_t accountId)
    {
        if (!Ready(&touch_, kTouchSql))
            return Status::Error;
        MYSQL_BIND param[1];
        BindUInt(param[0], &accountId);
        if (mysql_stmt_bind_param(touch_, param) != 0 || mysql_stmt_execute(touch_) != 0)
        {
            Fail(touch_);
            return Status::Error;
        }
        return Status::Ok;
    }

    bool Database::CheckRanking()
    {
        return Ready(&rank_, kRankSql);
    }

    Database::Status Database::AddToRanking(std::uint32_t accountId, const ScoreDelta& delta)
    {
        if (!Ready(&rank_, kRankSql))
            return Status::Error;
        // Insert values: a new row is 0 + delta, clamped. Update values: the raw deltas.
        std::int64_t newScore = Clamp(delta.score, kMinScore, kMaxScore);
        std::int64_t newKills = Clamp(delta.kills, 0, kMaxCount);
        std::int64_t newDeaths = Clamp(delta.deaths, 0, kMaxCount);
        std::int64_t addScore = delta.score, addKills = delta.kills, addDeaths = delta.deaths;
        MYSQL_BIND params[7];
        BindUInt(params[0], &accountId);
        BindInt64(params[1], &newScore);
        BindInt64(params[2], &newKills);
        BindInt64(params[3], &newDeaths);
        BindInt64(params[4], &addScore);
        BindInt64(params[5], &addKills);
        BindInt64(params[6], &addDeaths);
        if (mysql_stmt_bind_param(rank_, params) != 0 || mysql_stmt_execute(rank_) != 0)
        {
            if (mysql_stmt_errno(rank_) == ER_NO_REFERENCED_ROW_2)
            {
                lastError_ = std::string("no such account: ") + mysql_stmt_error(rank_);
                return Status::NotFound; // The account was deleted: the row can never be written.
            }
            Fail(rank_);
            return Status::Error;
        }
        return Status::Ok;
    }

    Database::Status Database::ReadRankingRows(MYSQL_STMT* stmt, std::vector<RankingRow>* out)
    {
        char nickname[kNicknameBufferBytes] = {};
        unsigned long nickLength = 0;
        std::int32_t score = 0;
        std::uint32_t kills = 0, deaths = 0;
        MYSQL_BIND result[4];
        BindBuffer(result[0], MYSQL_TYPE_STRING, nickname, sizeof nickname, &nickLength);
        BindInt32(result[1], &score);
        BindUInt(result[2], &kills);
        BindUInt(result[3], &deaths);
        if (mysql_stmt_execute(stmt) != 0 || mysql_stmt_bind_result(stmt, result) != 0)
        {
            Fail(stmt);
            return Status::Error;
        }
        Status status = Status::Ok;
        for (;;)
        {
            const int fetched = mysql_stmt_fetch(stmt);
            if (fetched == MYSQL_NO_DATA)
                break;
            if (fetched == 1)
            {
                Fail(stmt); // May close the connection, which frees the statement.
                status = Status::Error;
                break;
            }
            if (fetched == MYSQL_DATA_TRUNCATED || nickLength > sizeof nickname)
            {
                lastError_ = "ranking row does not match the schema (sizes)";
                status = Status::Error;
                break;
            }
            RankingRow row;
            row.nickname.assign(nickname, nickLength);
            row.score = score;
            row.kills = kills;
            row.deaths = deaths;
            out->push_back(std::move(row));
        }
        if (conn_ != nullptr)
        {
            mysql_stmt_free_result(stmt);
            mysql_stmt_reset(stmt);
        }
        return status;
    }

    Database::Status Database::ReadCount(MYSQL_STMT* stmt, std::uint32_t* out)
    {
        std::int64_t count = 0;
        MYSQL_BIND result[1];
        BindInt64(result[0], &count);
        if (mysql_stmt_execute(stmt) != 0 || mysql_stmt_bind_result(stmt, result) != 0)
        {
            Fail(stmt);
            return Status::Error;
        }
        const int fetched = mysql_stmt_fetch(stmt);
        Status status = Status::Ok;
        if (fetched == 1)
        {
            Fail(stmt);
            status = Status::Error;
        }
        else if (fetched != 0)
        {
            lastError_ = "COUNT(*) returned no row";
            status = Status::Error;
        }
        else
            *out = static_cast<std::uint32_t>(Clamp(count, 0, kMaxCount));
        if (conn_ != nullptr)
        {
            mysql_stmt_free_result(stmt);
            mysql_stmt_reset(stmt);
        }
        return status;
    }

    Database::Status Database::ReadRanking(std::uint32_t accountId, std::uint32_t offset, std::uint32_t limit,
                                           RankingPage* out)
    {
        *out = RankingPage();
        // Prepare everything before the transaction starts (a failed prepare may close the connection).
        if (!Ready(&page_, kPageSql) || !Ready(&count_, kCountSql) || !Ready(&higher_, kHigherSql)
            || !Ready(&self_, kSelfSql))
            return Status::Error;

        // Runs a statement without parameters or results. False on failure (LastError).
        auto run = [this](const char* sql) {
            if (mysql_query(conn_, sql) == 0)
                return true;
            const unsigned int code = mysql_errno(conn_);
            lastError_ = std::to_string(code) + ' ' + mysql_error(conn_);
            if (IsConnectionError(code))
            {
                LOG_WARN("db") << purpose_ << " connection lost: " << lastError_;
                Close();
                nextConnectMs_ = 0;
            }
            return false;
        };

        // One snapshot for the page, the total and the caller's row (A89).
        if (!run("START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY"))
            return Status::Error;

        Status status = Status::Ok;
        MYSQL_BIND pageParams[2];
        BindUInt(pageParams[0], &limit);
        BindUInt(pageParams[1], &offset);
        if (mysql_stmt_bind_param(page_, pageParams) != 0)
        {
            Fail(page_);
            status = Status::Error;
        }
        if (status == Status::Ok)
            status = ReadRankingRows(page_, &out->entries);
        if (status == Status::Ok)
            status = ReadCount(count_, &out->totalPlayers);

        std::int32_t higherThan = 0;
        MYSQL_BIND higherParam[1];
        BindInt32(higherParam[0], &higherThan);
        if (status == Status::Ok && !out->entries.empty())
        {
            higherThan = out->entries.front().score;
            std::uint32_t higher = 0;
            if (mysql_stmt_bind_param(higher_, higherParam) != 0)
            {
                Fail(higher_);
                status = Status::Error;
            }
            else
                status = ReadCount(higher_, &higher);
            if (status == Status::Ok)
                AssignRanks(&out->entries, offset, higher);
        }

        if (status == Status::Ok)
        {
            std::vector<RankingRow> self;
            MYSQL_BIND selfParam[1];
            BindUInt(selfParam[0], &accountId);
            if (mysql_stmt_bind_param(self_, selfParam) != 0)
            {
                Fail(self_);
                status = Status::Error;
            }
            else
                status = ReadRankingRows(self_, &self);
            if (status == Status::Ok && !self.empty())
            {
                higherThan = self.front().score;
                std::uint32_t higher = 0;
                if (mysql_stmt_bind_param(higher_, higherParam) != 0)
                {
                    Fail(higher_);
                    status = Status::Error;
                }
                else
                    status = ReadCount(higher_, &higher);
                if (status == Status::Ok)
                {
                    out->hasSelf = true;
                    out->self = self.front();
                    out->self.rank = higher + 1;
                }
            }
        }

        // Always end the transaction: the score writes on this connection must commit on
        // their own again (autocommit). If even that fails, drop the connection.
        if (conn_ != nullptr && !run("ROLLBACK") && conn_ != nullptr)
        {
            LOG_WARN("db") << purpose_ << " connection: ending the ranking read failed (" << lastError_
                           << "), reconnecting";
            Close();
            nextConnectMs_ = 0;
            status = Status::Error;
        }
        if (status != Status::Ok)
            *out = RankingPage();
        return status;
    }
}
