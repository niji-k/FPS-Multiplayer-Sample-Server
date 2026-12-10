// RoomManager: the ranking page (task S8, decisions A78, A88, A89).
// The read runs on the RankingWorker thread (never the tick loop); its answer comes back
// through ProcessRankingResults, still on the main thread.

#include "RoomManager.h"

#include "Log.h"
#include "Transport.h"
#include "envelope.pb.h"

#include <utility>
#include <vector>

namespace fps
{
    namespace
    {
        void FillEntry(const RankingRow& row, RankingEntry* out)
        {
            out->set_rank(row.rank);
            out->set_nickname(row.nickname);
            out->set_score(row.score);
            out->set_kills(row.kills);
            out->set_deaths(row.deaths);
        }

        void ReplyResult(Transport& transport, const std::string& routingId, std::uint32_t requestId,
                         RankingResult result)
        {
            Envelope reply;
            reply.set_request_id(requestId);
            reply.mutable_res_ranking()->set_result(result);
            transport.Reply(routingId, reply);
        }
    }

    void RoomManager::OnRanking(const std::string& routingId, std::uint32_t requestId, const ReqRanking& req)
    {
        Session& session = sessions_[routingId];
        if (session.rankingTicket != 0)
        {
            // A89: the first read is still answered; this one is refused at once.
            LOG_DEBUG("rank") << "ranking request from player " << session.playerId << ": busy";
            ReplyResult(transport_, routingId, requestId, RANKING_BUSY);
            return;
        }

        RankingRead read;
        read.ticket = nextRankingTicket_++;
        read.accountId = session.accountId;
        read.offset = req.offset();
        read.limit = RankingPageLimit(req.limit());
        const std::uint64_t ticket = read.ticket;
        if (!ranking_.Read(std::move(read)))
        {
            LOG_WARN("rank") << "ranking queue full, request from player " << session.playerId << " refused";
            ReplyResult(transport_, routingId, requestId, RANKING_UNAVAILABLE);
            return;
        }
        session.rankingTicket = ticket;
        session.rankingRequestId = requestId;
        rankingTickets_[ticket] = routingId;
    }

    void RoomManager::ProcessRankingResults()
    {
        std::vector<RankingAnswer> answers;
        ranking_.Drain(&answers);
        for (const RankingAnswer& answer : answers)
        {
            auto ticket = rankingTickets_.find(answer.ticket);
            if (ticket == rankingTickets_.end())
                continue;
            const std::string routingId = ticket->second;
            rankingTickets_.erase(ticket);
            auto it = sessions_.find(routingId);
            if (it == sessions_.end() || it->second.rankingTicket != answer.ticket)
            {
                // The session timed out while the worker read: nobody to answer.
                LOG_DEBUG("rank") << "ranking answer for [" << HexId(routingId) << "] dropped (session gone)";
                continue;
            }
            Session& session = it->second;
            session.rankingTicket = 0;

            Envelope reply;
            reply.set_request_id(session.rankingRequestId);
            ResRanking* res = reply.mutable_res_ranking();
            if (!answer.ok)
                res->set_result(RANKING_UNAVAILABLE);
            else
            {
                res->set_result(RANKING_OK);
                for (const RankingRow& row : answer.page.entries)
                    FillEntry(row, res->add_entries());
                res->set_total_players(answer.page.totalPlayers);
                res->set_offset(answer.offset);
                if (answer.page.hasSelf)
                    FillEntry(answer.page.self, res->mutable_self());
            }
            transport_.Reply(routingId, reply);
        }
    }
}
