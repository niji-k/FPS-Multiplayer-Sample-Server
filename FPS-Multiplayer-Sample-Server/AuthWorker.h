#pragma once

// Auth worker thread (tasks S13, S14, decision A73). Password hashing (PBKDF2, ~50 ms)
// and every MySQL call run here, so the tick loop never waits on them.
//
// The main thread submits jobs and, once per loop, drains finished results; it applies
// them (session state, replies) itself. The worker never touches sessions or sockets.
// Jobs run one at a time, in order. The queue is bounded (kMaxQueuedJobs): Submit
// returns false when full, and the caller answers AUTH_UNAVAILABLE.

#include "Config.h"
#include "auth.pb.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fps
{
    struct AuthJob
    {
        enum class Kind { Register, Login, TouchLastLogin };

        Kind kind = Kind::Login;
        std::uint64_t ticket = 0;   // Echoed in the result; the main thread matches it to a session.
        std::string loginId;        // Normalized (lowercase). Register, Login.
        std::string password;       // Register, Login. Wiped by the worker after use.
        std::string nickname;       // Normalized. Register.
        std::uint32_t accountId = 0; // TouchLastLogin.
    };

    struct AuthOutcome
    {
        AuthJob::Kind kind = AuthJob::Kind::Login;
        std::uint64_t ticket = 0;
        AuthResult result = AUTH_UNAVAILABLE;
        std::uint32_t accountId = 0; // Set on AUTH_OK: the new account (Register), the matched one (Login).
        std::string nickname;        // Login: set on AUTH_OK.
    };

    class AuthWorker
    {
    public:
        static constexpr std::size_t kMaxQueuedJobs = 256;

        // Starts the thread. Database::InitLibrary must have run (main does it first).
        explicit AuthWorker(const DbConfig& config);
        ~AuthWorker(); // Finishes the current job, drops the rest, joins the thread.
        AuthWorker(const AuthWorker&) = delete;
        AuthWorker& operator=(const AuthWorker&) = delete;

        // Queues a job. False if the queue is full (the job is not run).
        bool Submit(AuthJob job);

        // Moves every finished result into *out (appends). Never blocks on a job.
        void Drain(std::vector<AuthOutcome>* out);

    private:
        void Run(DbConfig config);
        void RunJobs(DbConfig& config); // Until stop_. The Database is closed when it returns.

        std::mutex mutex_;
        std::condition_variable wake_;
        std::deque<AuthJob> jobs_;
        std::vector<AuthOutcome> done_;
        bool stop_ = false;
        std::thread thread_;
    };
}
