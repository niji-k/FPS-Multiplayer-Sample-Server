// RoomManager: register, login, logout and kick (task S14, decisions D2, D19, A71-A73, A50-A59).
// Input checks run here (cheap). Hashing and MySQL run on the AuthWorker thread; their
// results come back through ProcessAuthResults, still on the main thread.

#include "RoomManager.h"

#include "AuthRules.h"
#include "Log.h"
#include "Transport.h"
#include "envelope.pb.h"

#include <utility>
#include <vector>

namespace fps
{
    namespace
    {
        Envelope MakeAuthReply(std::uint32_t requestId)
        {
            Envelope envelope;
            envelope.set_request_id(requestId);
            return envelope;
        }

        // A second register/login from the same connection while one is in progress (A55).
        void ReplyBusy(Transport& transport, const std::string& routingId, std::uint32_t requestId)
        {
            Envelope reply = MakeAuthReply(requestId);
            reply.set_error(ERROR_BAD_REQUEST);
            transport.Reply(routingId, reply);
        }
    }

    bool RoomManager::IsLoggedIn(const std::string& routingId) const
    {
        auto it = sessions_.find(routingId);
        return it != sessions_.end() && it->second.playerId != 0;
    }

    void RoomManager::OnRegister(const std::string& routingId, std::uint32_t requestId, const ReqRegister& req)
    {
        Session& session = sessions_[routingId];
        if (session.authTicket != 0)
        {
            ReplyBusy(transport_, routingId, requestId);
            return;
        }

        AuthJob job;
        job.kind = AuthJob::Kind::Register;
        AuthResult result = AUTH_OK;
        if (!auth::NormalizeLoginId(req.login_id(), &job.loginId))
            result = AUTH_INVALID_ID;
        else if (!auth::ValidPassword(req.password()))
            result = AUTH_INVALID_PASSWORD;
        else if (!auth::NormalizeNickname(req.nickname(), &job.nickname))
            result = AUTH_INVALID_NICKNAME;

        if (result == AUTH_OK)
        {
            job.ticket = nextAuthTicket_++;
            job.password = req.password();
            const std::uint64_t ticket = job.ticket;
            if (auth_.Submit(std::move(job)))
            {
                session.authTicket = ticket;
                session.authRequestId = requestId;
                authTickets_[ticket] = routingId;
                return; // Answered in ProcessAuthResults.
            }
            LOG_WARN("auth") << "auth queue full, register from [" << HexId(routingId) << "] refused";
            result = AUTH_UNAVAILABLE;
        }

        LOG_DEBUG("auth") << "register from [" << HexId(routingId) << "]: " << AuthResult_Name(result);
        Envelope reply = MakeAuthReply(requestId);
        reply.mutable_res_register()->set_result(result);
        transport_.Reply(routingId, reply);
    }

    void RoomManager::OnLogin(const std::string& routingId, std::uint32_t requestId, const ReqLogin& req)
    {
        Session& session = sessions_[routingId];
        if (session.authTicket != 0)
        {
            ReplyBusy(transport_, routingId, requestId);
            return;
        }

        AuthJob job;
        job.kind = AuthJob::Kind::Login;
        AuthResult result = AUTH_OK;
        if (session.playerId != 0)
            result = AUTH_ALREADY_LOGGED_IN;
        // A malformed ID or password cannot match an account: say so without a lookup (A52).
        else if (!auth::NormalizeLoginId(req.login_id(), &job.loginId))
            result = AUTH_INVALID_ID;
        else if (!auth::ValidPassword(req.password()))
            result = AUTH_INVALID_PASSWORD;

        if (result == AUTH_OK)
        {
            job.ticket = nextAuthTicket_++;
            job.password = req.password();
            const std::uint64_t ticket = job.ticket;
            if (auth_.Submit(std::move(job)))
            {
                session.authTicket = ticket;
                session.authRequestId = requestId;
                session.kickExisting = req.kick_existing();
                authTickets_[ticket] = routingId;
                return; // Answered in ProcessAuthResults.
            }
            LOG_WARN("auth") << "auth queue full, login from [" << HexId(routingId) << "] refused";
            result = AUTH_UNAVAILABLE;
        }

        LOG_DEBUG("auth") << "login from [" << HexId(routingId) << "]: " << AuthResult_Name(result);
        Envelope reply = MakeAuthReply(requestId);
        reply.mutable_res_login()->set_result(result);
        transport_.Reply(routingId, reply);
    }

    void RoomManager::OnLogout(const std::string& routingId, std::uint32_t requestId, const ReqLogout&)
    {
        Session& session = sessions_[routingId];
        LOG_INFO("auth") << "account " << session.accountId << " logged out (player " << session.playerId << ")";
        LogOut(session);
        Envelope reply = MakeAuthReply(requestId);
        reply.mutable_res_logout();
        transport_.Reply(routingId, reply);
    }

    void RoomManager::LogOut(Session& session)
    {
        if (session.roomId != 0)
        {
            RemoveMember(session);
            PushRoomList();
        }
        if (session.accountId != 0)
            online_.erase(session.accountId);
        session.playerId = 0;
        session.accountId = 0;
        session.nickname.clear();
    }

    void RoomManager::ProcessAuthResults()
    {
        std::vector<AuthOutcome> outcomes;
        auth_.Drain(&outcomes);
        for (const AuthOutcome& outcome : outcomes)
        {
            auto ticket = authTickets_.find(outcome.ticket);
            if (ticket == authTickets_.end())
                continue;
            const std::string routingId = ticket->second;
            authTickets_.erase(ticket);
            auto it = sessions_.find(routingId);
            if (it == sessions_.end() || it->second.authTicket != outcome.ticket)
            {
                // The session timed out while the worker was busy: nobody to answer.
                LOG_DEBUG("auth") << "auth result for [" << HexId(routingId) << "] dropped (session gone)";
                continue;
            }
            Session& session = it->second;
            session.authTicket = 0;

            if (outcome.kind == AuthJob::Kind::Register)
            {
                if (outcome.result == AUTH_OK)
                    LOG_INFO("auth") << "account " << outcome.accountId << " registered";
                else
                    LOG_DEBUG("auth") << "register from [" << HexId(routingId) << "]: " << AuthResult_Name(outcome.result);
                Envelope reply = MakeAuthReply(session.authRequestId);
                reply.mutable_res_register()->set_result(outcome.result);
                transport_.Reply(routingId, reply);
            }
            else
                ApplyLogin(routingId, session, outcome);
        }
    }

    void RoomManager::ApplyLogin(const std::string& routingId, Session& session, const AuthOutcome& outcome)
    {
        Envelope reply = MakeAuthReply(session.authRequestId);
        ResLogin* res = reply.mutable_res_login();
        res->set_result(outcome.result);
        if (outcome.result == AUTH_OK && session.playerId != 0)
            res->set_result(AUTH_ALREADY_LOGGED_IN); // Cannot happen: login is refused while logged in.

        auto online = online_.find(outcome.accountId);
        if (res->result() == AUTH_OK && online != online_.end())
        {
            if (!session.kickExisting)
                res->set_result(AUTH_ALREADY_ONLINE); // D19: the client asks the user, then retries.
            else
            {
                // D19/A71: the old session leaves its room like ReqLeaveRoom, is logged out and
                // told so through ROUTER (it is per connection, not per room).
                const std::string oldRoutingId = online->second;
                auto old = sessions_.find(oldRoutingId);
                if (old != sessions_.end())
                {
                    LOG_INFO("auth") << "account " << outcome.accountId << " logged in elsewhere: player "
                                     << old->second.playerId << " [" << HexId(oldRoutingId) << "] kicked";
                    LogOut(old->second);
                    Envelope kicked;
                    kicked.mutable_res_kicked_push();
                    transport_.Reply(oldRoutingId, kicked);
                }
                online_.erase(outcome.accountId);
            }
        }

        if (res->result() != AUTH_OK)
        {
            LOG_DEBUG("auth") << "login from [" << HexId(routingId) << "]: " << AuthResult_Name(res->result());
            transport_.Reply(routingId, reply);
            return;
        }

        session.accountId = outcome.accountId;
        session.nickname = outcome.nickname;
        session.playerId = nextPlayerId_++;
        online_[outcome.accountId] = routingId;
        res->set_nickname(outcome.nickname);
        transport_.Reply(routingId, reply);
        LOG_INFO("auth") << "account " << outcome.accountId << " logged in as player " << session.playerId
                         << " [" << HexId(routingId) << "]";

        AuthJob touch;
        touch.kind = AuthJob::Kind::TouchLastLogin;
        touch.accountId = outcome.accountId;
        if (!auth_.Submit(std::move(touch)))
            LOG_WARN("auth") << "auth queue full, last_login_at of account " << outcome.accountId << " not updated";
    }
}
