#include "AuthWorker.h"

#include "Database.h"
#include "Log.h"
#include "Password.h"

#include <utility>

namespace fps
{
    namespace
    {
        // Rows with a count outside this range are treated as damaged (a huge count would
        // stall the worker).
        constexpr std::uint32_t kMinStoredIterations = 1000;
        constexpr std::uint32_t kMaxStoredIterations = 10000000;

        AuthResult Register(Database& db, AuthJob& job, AuthOutcome* outcome)
        {
            if (!db.Connect())
            {
                LOG_WARN("db") << "register failed: " << db.LastError();
                return AUTH_UNAVAILABLE; // No hashing work while the DB is down.
            }
            unsigned char salt[password::kSaltBytes];
            unsigned char hash[password::kHashBytes];
            if (!password::RandomBytes(salt, sizeof salt)
                || !password::DeriveKey(job.password, salt, sizeof salt, password::kIterations, hash, sizeof hash))
            {
                LOG_ERROR("auth") << "register: hashing failed";
                return AUTH_UNAVAILABLE;
            }
            switch (db.InsertAccount(job.loginId, job.nickname, hash, salt, password::kIterations, &outcome->accountId))
            {
            case Database::Status::Ok:                return AUTH_OK;
            case Database::Status::DuplicateLoginId:  return AUTH_ID_TAKEN;
            case Database::Status::DuplicateNickname: return AUTH_NICKNAME_TAKEN;
            default:
                LOG_WARN("db") << "register failed: " << db.LastError();
                return AUTH_UNAVAILABLE;
            }
        }

        AuthResult Login(Database& db, AuthJob& job, AuthOutcome* outcome)
        {
            AccountRow row;
            const Database::Status status = db.FindAccount(job.loginId, &row);
            if (status == Database::Status::Error)
            {
                LOG_WARN("db") << "login lookup failed: " << db.LastError();
                return AUTH_UNAVAILABLE;
            }
            if (status == Database::Status::NotFound)
            {
                // Same work as a wrong password, so the reply time does not tell
                // whether the ID exists.
                unsigned char dummy[password::kHashBytes];
                password::DeriveKey(job.password, row.salt, sizeof row.salt, password::kIterations, dummy, sizeof dummy);
                return AUTH_BAD_CREDENTIALS;
            }
            if (row.iterations < kMinStoredIterations || row.iterations > kMaxStoredIterations)
            {
                LOG_ERROR("db") << "account " << row.accountId << " has an invalid pw_iterations (" << row.iterations << ")";
                return AUTH_UNAVAILABLE;
            }
            unsigned char hash[password::kHashBytes];
            if (!password::DeriveKey(job.password, row.salt, sizeof row.salt, row.iterations, hash, sizeof hash))
            {
                LOG_ERROR("auth") << "login: hashing failed";
                return AUTH_UNAVAILABLE;
            }
            if (!password::ConstantTimeEqual(hash, row.hash, sizeof hash))
                return AUTH_BAD_CREDENTIALS;
            outcome->accountId = row.accountId;
            outcome->nickname = row.nickname;
            return AUTH_OK;
        }
    }

    AuthWorker::AuthWorker(const DbConfig& config)
        : thread_(&AuthWorker::Run, this, config)
    {
    }

    AuthWorker::~AuthWorker()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            for (AuthJob& job : jobs_)
                password::Wipe(job.password);
            jobs_.clear();
        }
        wake_.notify_one();
        if (thread_.joinable())
            thread_.join();
    }

    bool AuthWorker::Submit(AuthJob job)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (jobs_.size() >= kMaxQueuedJobs)
            {
                password::Wipe(job.password);
                return false;
            }
            jobs_.push_back(std::move(job));
        }
        wake_.notify_one();
        return true;
    }

    void AuthWorker::Drain(std::vector<AuthOutcome>* out)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (AuthOutcome& outcome : done_)
            out->push_back(std::move(outcome));
        done_.clear();
    }

    void AuthWorker::Run(DbConfig config)
    {
        RunJobs(config);
        Database::EndThread();
    }

    void AuthWorker::RunJobs(DbConfig& config)
    {
        Database db(config, "auth");
        password::Wipe(config.password); // The Database keeps its own copy.
        // Connect at startup so a wrong DB setting shows in the log at once.
        if (!db.Connect())
            LOG_WARN("db") << "cannot connect to " << config.host << ':' << config.port << '/' << config.name << ": "
                           << db.LastError() << " (auth requests get AUTH_UNAVAILABLE until it works)";

        for (;;)
        {
            AuthJob job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
                if (stop_)
                    return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }

            AuthOutcome outcome;
            outcome.kind = job.kind;
            outcome.ticket = job.ticket;
            switch (job.kind)
            {
            case AuthJob::Kind::Register:
                outcome.result = Register(db, job, &outcome);
                break;
            case AuthJob::Kind::Login:
                outcome.result = Login(db, job, &outcome);
                break;
            case AuthJob::Kind::TouchLastLogin:
                if (db.TouchLastLogin(job.accountId) != Database::Status::Ok)
                    LOG_WARN("db") << "last_login_at update failed for account " << job.accountId << ": " << db.LastError();
                continue; // No result: nothing waits for it.
            }
            password::Wipe(job.password);

            std::lock_guard<std::mutex> lock(mutex_);
            done_.push_back(std::move(outcome));
        }
    }
}
