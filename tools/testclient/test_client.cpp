// End-to-end test client for the server (S2-S7, S9, S12, T1, T3). Build with build.bat.
// Usage (exit code 0 = all checks passed; run with no arguments for help):
//   test_client.exe <pub port> <router port>
//       Full suite against a server using the default config. About 30 s: the
//       rate-limit window (5 s) and the idle timeout (10 s) are real time.
//   test_client.exe <pub port> <router port> --limits <count> <window_ms> <history>
//       Chat limits against a server started with --config <a cfg with those values>,
//       e.g. limits.cfg here: --limits 2 2000 3
//   test_client.exe <pub port> <router port> --match <cfg>
//       Match loop and gameplay (S6, S7) against a server started with --config <cfg>,
//       e.g. match.cfg here (short phases, test map match.map). About 20 s.
//   test_client.exe --parser
//       Config, map, collision and bullet checks only (no server). These also run first
//       in every other mode.
// Runs from any folder. The offline checks read server.cfg and arena.map from the current
// folder, else from next to the exe (build.bat copies both from config\ there).
#include "Bullets.h"
#include "Clock.h"
#include "Collision.h"
#include "Config.h"
#include "Map.h"
#include "envelope.pb.h"

#include <zmq.hpp>
#include <zmq_addon.hpp>

// After zmq.hpp, which pulls in winsock2.h first.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <cstdio>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace fps;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static std::string g_pub, g_router;
// When true, Client::Push skips match and gameplay pushes (envelope fields 300-499).
static bool g_skipGamePushes = true;

static bool IsGamePush(const Envelope& env)
{
    const int type = static_cast<int>(env.payload_case());
    return type >= 300 && type <= 499;
}
static zmq::context_t g_ctx{ 1 };
static std::uint32_t g_nextReq = 1;

static void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

struct Client
{
    zmq::socket_t dealer{ g_ctx, zmq::socket_type::dealer };
    zmq::socket_t sub{ g_ctx, zmq::socket_type::sub };

    Client()
    {
        dealer.set(zmq::sockopt::rcvtimeo, 2000);
        dealer.set(zmq::sockopt::linger, 0);
        sub.set(zmq::sockopt::rcvtimeo, 500);
        sub.set(zmq::sockopt::linger, 0);
        dealer.connect(g_router);
        sub.connect(g_pub);
    }

    void Subscribe(const std::string& topic) { sub.set(zmq::sockopt::subscribe, topic); Sleep(200); }
    void Unsubscribe(const std::string& topic) { sub.set(zmq::sockopt::unsubscribe, topic); Sleep(100); }

    bool SendRaw(const std::string& bytes) { return dealer.send(zmq::buffer(bytes), zmq::send_flags::none).has_value(); }

    // Sends env (request_id set if 0 and setId) and returns the reply.
    Envelope Request(Envelope env, bool setId = true)
    {
        if (setId && env.request_id() == 0)
            env.set_request_id(g_nextReq++);
        SendRaw(env.SerializeAsString());
        return Recv();
    }

    Envelope Recv()
    {
        zmq::message_t msg;
        Envelope out;
        if (!dealer.recv(msg))
        {
            std::printf("  (timeout waiting for reply)\n");
            out.set_error(static_cast<ErrorCode>(999));
            return out;
        }
        if (!out.ParseFromArray(msg.data(), static_cast<int>(msg.size())))
            out.set_error(static_cast<ErrorCode>(998));
        return out;
    }

    // Returns false on timeout.
    bool Push(std::string& topic, Envelope& env)
    {
        for (;;)
        {
            std::vector<zmq::message_t> frames;
            if (!zmq::recv_multipart(sub, std::back_inserter(frames)) || frames.size() != 2)
                return false;
            topic = frames[0].to_string();
            if (!env.ParseFromArray(frames[1].data(), static_cast<int>(frames[1].size())))
                return false;
            if (!(g_skipGamePushes && IsGamePush(env)))
                return true;
        }
    }

    bool NoPush()
    {
        std::string t; Envelope e;
        return !Push(t, e);
    }
};

static Envelope Ping(std::uint64_t t) { Envelope e; e.mutable_req_ping()->set_client_time_ms(t); return e; }
static Envelope Create(const std::string& room, const std::string& name, std::uint32_t maxPlayers)
{
    Envelope e; auto* r = e.mutable_req_create_room();
    r->set_room_name(room); r->set_display_name(name); r->set_max_players(maxPlayers); return e;
}
static Envelope Join(std::uint32_t id, const std::string& name)
{
    Envelope e; auto* r = e.mutable_req_join_room(); r->set_room_id(id); r->set_display_name(name); return e;
}
static Envelope Leave() { Envelope e; e.mutable_req_leave_room(); return e; }
static Envelope State(PlayerRole role, std::uint32_t ch)
{
    Envelope e; auto* r = e.mutable_req_set_lobby_state(); r->set_role(role); r->set_character_id(ch); return e;
}
static Envelope List() { Envelope e; e.mutable_req_room_list(); return e; }
static Envelope Chat(const std::string& text) { Envelope e; e.mutable_req_chat()->set_text(text); return e; }

static std::string RoomTopic(std::uint32_t roomId)
{
    char buf[16];
    std::snprintf(buf, sizeof buf, "R%08x", roomId);
    return buf;
}

static long long MsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

// Waits for the next push of the given case on the given topic, skipping others.
static bool WaitPush(Client& client, Envelope::PayloadCase type, const std::string& topic, Envelope& out)
{
    for (int i = 0; i < 50; ++i)
    {
        std::string t;
        if (!client.Push(t, out))
            return false;
        if (t == topic && out.payload_case() == type)
            return true;
    }
    return false;
}

static void Drain(Client& client)
{
    std::string t; Envelope e;
    while (client.Push(t, e)) {}
}

// The server drops sessions idle for 10 s (S9); long tests ping to stay alive.
static void KeepAlive(std::initializer_list<Client*> clients)
{
    for (Client* client : clients)
        client->Request(Ping(1));
}

static void RunDefaultSuite()
{
    Client a, b, c;
    Sleep(200);

    std::printf("[S2] ping, errors\n");
    {
        Envelope r = a.Request(Ping(12345));
        CHECK(r.payload_case() == Envelope::kResPing);
        CHECK(r.request_id() == g_nextReq - 1);
        CHECK(r.res_ping().client_time_ms() == 12345);
        CHECK(r.res_ping().server_time_ms() > 0);
        CHECK(r.error() == ERROR_NONE);

        a.SendRaw(std::string("\xff\xff\xff garbage", 12));
        r = a.Recv();
        CHECK(r.error() == ERROR_MALFORMED);
        CHECK(r.request_id() == 0);
        CHECK(r.payload_case() == Envelope::PAYLOAD_NOT_SET);

        Envelope empty; empty.set_request_id(77);
        r = a.Request(empty, false);
        CHECK(r.error() == ERROR_UNKNOWN_TYPE);
        CHECK(r.request_id() == 77);

        Envelope serverOnly; serverOnly.mutable_res_ping();
        r = a.Request(serverOnly);
        CHECK(r.error() == ERROR_UNKNOWN_TYPE);

        Envelope noId = Ping(1);
        r = a.Request(noId, false);
        CHECK(r.error() == ERROR_BAD_REQUEST);

        // Unknown future field number 1999 inside the oneof range: varint field.
        std::string future = std::string("\x08\x09", 2) + std::string("\xf8\x7c\x01", 3); // request_id=9, field 1999 = 1
        a.SendRaw(future);
        r = a.Recv();
        CHECK(r.error() == ERROR_UNKNOWN_TYPE);
        CHECK(r.request_id() == 9);
    }

    std::printf("[S3/S4] rooms\n");
    a.Subscribe("R00000000");
    b.Subscribe("R00000000");
    std::string topic; Envelope push;

    // Validation failures.
    CHECK(a.Request(Create("", "alice", 0)).res_create_room().result() == ROOM_INVALID_ROOM_NAME);
    CHECK(a.Request(Create("   ", "alice", 0)).res_create_room().result() == ROOM_INVALID_ROOM_NAME);
    CHECK(a.Request(Create(std::string(33, 'x'), "alice", 0)).res_create_room().result() == ROOM_INVALID_ROOM_NAME);
    CHECK(a.Request(Create("Alpha", "", 0)).res_create_room().result() == ROOM_INVALID_DISPLAY_NAME);
    CHECK(a.Request(Create("Alpha", std::string(17, 'n'), 0)).res_create_room().result() == ROOM_INVALID_DISPLAY_NAME);
    CHECK(a.Request(Create("Alpha", "alice", 17)).res_create_room().result() == ROOM_INVALID_MAX_PLAYERS);
    CHECK(a.NoPush());
    CHECK(c.Request(Join(999, "carol")).res_join_room().result() == ROOM_NOT_FOUND);
    CHECK(c.Request(Leave()).res_leave_room().result() == ROOM_NOT_IN_ROOM);
    CHECK(c.Request(State(ROLE_PLAYER, 1)).res_set_lobby_state().result() == ROOM_NOT_IN_ROOM);
    CHECK(c.Request(List()).res_room_list().rooms_size() == 0);

    // A creates "Alpha" with max_players 1.
    Envelope r = a.Request(Create("Alpha", "alice", 1));
    const ResCreateRoom& cr = r.res_create_room();
    CHECK(cr.result() == ROOM_OK);
    const std::uint32_t roomId = cr.room().room_id();
    const std::uint32_t aliceId = cr.your_player_id();
    CHECK(roomId != 0 && aliceId != 0);
    CHECK(cr.room().name() == "Alpha");
    CHECK(cr.room().max_players() == 1);
    CHECK(cr.room().players_size() == 1);
    CHECK(cr.room().players(0).role() == ROLE_SPECTATOR);
    // S6/S7: a new room starts in STARTING; the reply carries the game config (defaults).
    CHECK(cr.match().phase() == PHASE_STARTING);
    CHECK(std::llabs(cr.match().sent_at_ms() - WallClockMs()) < 5000); // U8: server wall clock, Unix ms.
    const std::int64_t createdStamp = cr.match().sent_at_ms(); // cr points into r, which is reused below.
    CHECK(cr.match().remaining_ms() > 14000 && cr.match().remaining_ms() <= 15000 && cr.match().results_size() == 0);
    CHECK(cr.game().characters_size() == 3 && cr.game().bullet_speed() == 25.0f && cr.game().respawn_ms() == 0);
    CHECK(cr.game().characters_size() == 3 && cr.game().characters(1).character_id() == 2
          && cr.game().characters(1).name() == "Cube" && cr.game().characters(1).max_hp() == 150
          && cr.game().characters(1).magazine() == 6 && cr.game().characters(1).damage() == 35);
    CHECK(a.Push(topic, push) && topic == "R00000000" && push.res_room_list_push().rooms_size() == 1);
    CHECK(b.Push(topic, push) && push.res_room_list_push().rooms(0).member_count() == 1);
    CHECK(a.Request(Create("Beta", "alice", 0)).res_create_room().result() == ROOM_ALREADY_IN_ROOM);

    char roomTopic[16];
    std::snprintf(roomTopic, sizeof roomTopic, "R%08x", roomId);
    a.Subscribe(roomTopic);
    b.Subscribe(roomTopic);

    // B joins.
    r = b.Request(Join(roomId, "bob"));
    CHECK(r.res_join_room().result() == ROOM_OK);
    const std::uint32_t bobId = r.res_join_room().your_player_id();
    CHECK(bobId != 0 && bobId != aliceId);
    CHECK(r.res_join_room().room().players_size() == 2);
    CHECK(r.res_join_room().match().phase() == PHASE_STARTING);
    CHECK(r.res_join_room().match().sent_at_ms() >= createdStamp
          && std::llabs(r.res_join_room().match().sent_at_ms() - WallClockMs()) < 5000);
    CHECK(r.res_join_room().game().characters_size() == 3);
    CHECK(a.Push(topic, push) && topic == roomTopic && push.payload_case() == Envelope::kResEnterRoomPush
          && push.res_enter_room_push().player().player_id() == bobId
          && push.res_enter_room_push().player().display_name() == "bob");
    CHECK(a.Push(topic, push) && topic == "R00000000" && push.res_room_list_push().rooms(0).member_count() == 2);
    CHECK(b.Request(Join(roomId, "bob")).res_join_room().result() == ROOM_ALREADY_IN_ROOM);
    // B was subscribed before joining, so it also got its own enter push, then the list push.
    CHECK(b.Push(topic, push) && push.res_enter_room_push().player().player_id() == bobId);
    CHECK(b.Push(topic, push) && topic == "R00000000");
    CHECK(b.NoPush());

    // Room list by request.
    r = c.Request(List());
    CHECK(r.res_room_list().rooms_size() == 1 && r.res_room_list().rooms(0).room_id() == roomId);

    // Lobby state.
    r = a.Request(State(ROLE_PLAYER, 0));
    CHECK(r.res_set_lobby_state().result() == ROOM_INVALID_CHARACTER);
    r = a.Request(State(ROLE_PLAYER, 3));
    CHECK(r.res_set_lobby_state().result() == ROOM_OK);
    CHECK(r.res_set_lobby_state().you().role() == ROLE_PLAYER && r.res_set_lobby_state().you().character_id() == 3);
    CHECK(b.Push(topic, push) && topic == roomTopic && push.res_lobby_state_push().player().player_id() == aliceId
          && push.res_lobby_state_push().player().character_id() == 3);
    CHECK(b.Push(topic, push) && topic == "R00000000" && push.res_room_list_push().rooms(0).player_count() == 1);
    // Changing character: no list push (player count unchanged).
    CHECK(a.Request(State(ROLE_PLAYER, 2)).res_set_lobby_state().you().character_id() == 2);
    CHECK(b.Push(topic, push) && push.res_lobby_state_push().player().character_id() == 2);
    // Character ids are 1-3 (A14). In STARTING, changes apply at once (no pending state).
    r = a.Request(State(ROLE_PLAYER, 4));
    CHECK(r.res_set_lobby_state().result() == ROOM_INVALID_CHARACTER && r.res_set_lobby_state().you().character_id() == 2);
    CHECK(!r.res_set_lobby_state().you().has_pending_change());
    // Room has max_players 1: Bob cannot become a player.
    r = b.Request(State(ROLE_PLAYER, 2));
    CHECK(r.res_set_lobby_state().result() == ROOM_PLAYERS_FULL);
    CHECK(r.res_set_lobby_state().you().role() == ROLE_SPECTATOR);
    // Unknown role value.
    CHECK(b.Request(State(static_cast<PlayerRole>(7), 2)).res_set_lobby_state().result() == ROOM_INVALID_CHARACTER);
    // Alice back to spectator: character cleared.
    r = a.Request(State(ROLE_SPECTATOR, 9));
    CHECK(r.res_set_lobby_state().you().role() == ROLE_SPECTATOR && r.res_set_lobby_state().you().character_id() == 0);
    CHECK(b.Request(State(ROLE_PLAYER, 2)).res_set_lobby_state().result() == ROOM_OK);

    // Drain pushes on A and B.
    while (a.Push(topic, push)) {}
    while (b.Push(topic, push)) {}

    // B leaves.
    CHECK(b.Request(Leave()).res_leave_room().result() == ROOM_OK);
    CHECK(a.Push(topic, push) && topic == roomTopic && push.res_leave_room_push().player_id() == bobId);
    CHECK(a.Push(topic, push) && topic == "R00000000" && push.res_room_list_push().rooms(0).member_count() == 1
          && push.res_room_list_push().rooms(0).player_count() == 0);
    b.Unsubscribe(roomTopic);
    while (b.Push(topic, push)) {}

    // A leaves: room removed.
    CHECK(a.Request(Leave()).res_leave_room().result() == ROOM_OK);
    CHECK(b.Push(topic, push) && topic == "R00000000" && push.res_room_list_push().rooms_size() == 0);
    CHECK(c.Request(List()).res_room_list().rooms_size() == 0);
    CHECK(c.Request(Join(roomId, "carol")).res_join_room().result() == ROOM_NOT_FOUND);

    // Ids are not reused: a new room gets a new id; the same connection keeps its player id.
    r = a.Request(Create("Gamma", "alice2", 0));
    CHECK(r.res_create_room().room().room_id() > roomId);
    CHECK(r.res_create_room().your_player_id() == aliceId);
    CHECK(r.res_create_room().room().max_players() == 8);
    CHECK(a.Request(Leave()).res_leave_room().result() == ROOM_OK);

    KeepAlive({ &a, &b, &c });

    std::printf("[S5] chat\n");
    // Global list pushes are not needed from here on; room topics only.
    a.Unsubscribe("R00000000");
    b.Unsubscribe("R00000000");
    Drain(a); Drain(b);

    CHECK(c.Request(Chat("hi")).res_chat().result() == CHAT_NOT_IN_ROOM);

    r = a.Request(Create("Chat", "alice", 0));
    const std::uint32_t chatRoom = r.res_create_room().room().room_id();
    const std::string chatTopic = RoomTopic(chatRoom);
    a.Subscribe(chatTopic);
    b.Subscribe(chatTopic);
    r = b.Request(Join(chatRoom, "bob"));
    CHECK(r.res_join_room().result() == ROOM_OK && r.res_join_room().recent_chat_size() == 0);
    Drain(a); Drain(b);

    // OK: the reply carries the stored message; both members (incl. the sender) get the push.
    r = a.Request(Chat("  hello  "));
    CHECK(r.res_chat().result() == CHAT_OK);
    CHECK(r.res_chat().message().seq() == 1 && r.res_chat().message().text() == "hello");
    CHECK(r.res_chat().message().player_id() == aliceId && r.res_chat().message().display_name() == "alice");
    CHECK(r.res_chat().message().sent_at_ms() > 0);
    CHECK(WaitPush(a, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().room_id() == chatRoom
          && push.res_chat_push().message().seq() == 1 && push.res_chat_push().message().text() == "hello");
    CHECK(WaitPush(b, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().message().seq() == 1
          && push.res_chat_push().message().player_id() == aliceId);

    // Seq increases per room, across senders; pushes arrive in seq order.
    r = b.Request(Chat("hi alice"));
    CHECK(r.res_chat().result() == CHAT_OK && r.res_chat().message().seq() == 2
          && r.res_chat().message().display_name() == "bob");
    CHECK(a.Request(Chat("third")).res_chat().message().seq() == 3);
    CHECK(WaitPush(b, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().message().seq() == 2);
    CHECK(WaitPush(b, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().message().seq() == 3);
    Drain(a);

    // Rejected: empty, whitespace or control-only, too long. No push, no seq used.
    CHECK(a.Request(Chat("")).res_chat().result() == CHAT_EMPTY);
    CHECK(a.Request(Chat("    ")).res_chat().result() == CHAT_EMPTY);
    CHECK(a.Request(Chat("\t\r\n\x01")).res_chat().result() == CHAT_EMPTY);
    r = a.Request(Chat(std::string(201, 'x')));
    CHECK(r.res_chat().result() == CHAT_TOO_LONG && !r.res_chat().has_message());
    CHECK(b.NoPush());
    // 200 bytes is the limit, measured after trimming. Multi-byte UTF-8 is kept as is.
    r = b.Request(Chat("  " + std::string(200, 'y') + "  "));
    CHECK(r.res_chat().result() == CHAT_OK && r.res_chat().message().text().size() == 200 && r.res_chat().message().seq() == 4);
    const std::string hangul = "\xec\x95\x88\xeb\x85\x95"; // Two Hangul syllables, 6 bytes.
    CHECK(b.Request(Chat(hangul)).res_chat().message().text() == hangul);
    // Control characters become spaces (inner ones stay as spaces, edges are trimmed).
    r = b.Request(Chat("\x02" "a\x01" "b\x7f" "c\td\n"));
    CHECK(r.res_chat().result() == CHAT_OK && r.res_chat().message().text() == "a b c d" && r.res_chat().message().seq() == 6);
    CHECK(WaitPush(a, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().message().seq() == 4);
    CHECK(WaitPush(a, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().message().seq() == 5);
    CHECK(WaitPush(a, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().message().text() == "a b c d");
    Drain(b);

    // History on join: carol sees seq 1..6, oldest first.
    c.Subscribe(chatTopic);
    r = c.Request(Join(chatRoom, "carol"));
    const std::uint32_t carolId = r.res_join_room().your_player_id();
    CHECK(r.res_join_room().result() == ROOM_OK && r.res_join_room().recent_chat_size() == 6);
    CHECK(r.res_join_room().recent_chat_size() == 6 && r.res_join_room().recent_chat(0).seq() == 1 && r.res_join_room().recent_chat(0).text() == "hello");
    CHECK(r.res_join_room().recent_chat_size() == 6 && r.res_join_room().recent_chat(5).seq() == 6 && r.res_join_room().recent_chat(5).text() == "a b c d");
    Drain(a); Drain(b); Drain(c);

    // Rate limit: 5 per 5 s per player. Rejected attempts do not count.
    bool fiveOk = true;
    for (int i = 0; i < 5; ++i)
        fiveOk = c.Request(Chat("spam " + std::to_string(i))).res_chat().result() == CHAT_OK && fiveOk;
    CHECK(fiveOk); // seq 7..11
    const auto limitedAt = std::chrono::steady_clock::now();
    CHECK(c.Request(Chat("spam 5")).res_chat().result() == CHAT_RATE_LIMITED);
    CHECK(c.Request(Chat("spam 6")).res_chat().result() == CHAT_RATE_LIMITED);
    CHECK(a.Request(Chat("others are not limited")).res_chat().result() == CHAT_OK); // seq 12
    int carolPushes = 0;
    while (WaitPush(b, Envelope::kResChatPush, chatTopic, push))
        if (push.res_chat_push().message().player_id() == carolId)
            ++carolPushes;
    CHECK(carolPushes == 5);
    // Leaving and rejoining does not reset the window.
    CHECK(c.Request(Leave()).res_leave_room().result() == ROOM_OK);
    CHECK(c.Request(Join(chatRoom, "carol")).res_join_room().result() == ROOM_OK);
    CHECK(c.Request(Chat("rejoined")).res_chat().result() == CHAT_RATE_LIMITED);
    // After the window slides, carol can chat again.
    const long long waitMs = 5100 - MsSince(limitedAt);
    if (waitMs > 0)
        Sleep(static_cast<int>(waitMs));
    r = c.Request(Chat("back"));
    CHECK(r.res_chat().result() == CHAT_OK && r.res_chat().message().seq() == 13);
    KeepAlive({ &a, &b });
    Drain(a); Drain(b); Drain(c);

    // History keeps only the last 20 (5 extra members x 5 messages = 25 more).
    {
        std::vector<std::unique_ptr<Client>> extras;
        for (int i = 0; i < 5; ++i)
        {
            extras.emplace_back(new Client());
            CHECK(extras.back()->Request(Join(chatRoom, "extra" + std::to_string(i))).res_join_room().result() == ROOM_OK);
        }
        bool allOk = true;
        for (auto& extra : extras)
            for (int i = 0; i < 5; ++i)
                allOk = extra->Request(Chat("fill")).res_chat().result() == CHAT_OK && allOk;
        CHECK(allOk); // seq 14..38
        CHECK(c.Request(Leave()).res_leave_room().result() == ROOM_OK);
        r = c.Request(Join(chatRoom, "carol"));
        const ResJoinRoom& jr = r.res_join_room();
        CHECK(jr.result() == ROOM_OK && jr.recent_chat_size() == 20);
        CHECK(jr.recent_chat_size() == 20 && jr.recent_chat(0).seq() == 19 && jr.recent_chat(19).seq() == 38);
        bool ordered = true;
        for (int i = 1; i < jr.recent_chat_size(); ++i)
            ordered = ordered && jr.recent_chat(i).seq() == jr.recent_chat(i - 1).seq() + 1;
        CHECK(ordered);
        for (auto& extra : extras)
            CHECK(extra->Request(Leave()).res_leave_room().result() == ROOM_OK);
    }
    KeepAlive({ &a, &b, &c });

    // History is dropped with the room: everyone leaves, the room is gone, and a
    // new room starts with no history and seq 1.
    CHECK(a.Request(Leave()).res_leave_room().result() == ROOM_OK);
    CHECK(b.Request(Leave()).res_leave_room().result() == ROOM_OK);
    CHECK(c.Request(Leave()).res_leave_room().result() == ROOM_OK);
    CHECK(c.Request(Join(chatRoom, "carol")).res_join_room().result() == ROOM_NOT_FOUND);
    CHECK(c.Request(Chat("anyone?")).res_chat().result() == CHAT_NOT_IN_ROOM);
    r = a.Request(Create("Chat", "alice", 0));
    const std::uint32_t chatRoom2 = r.res_create_room().room().room_id();
    CHECK(chatRoom2 != chatRoom);
    r = b.Request(Join(chatRoom2, "bob"));
    CHECK(r.res_join_room().result() == ROOM_OK && r.res_join_room().recent_chat_size() == 0);
    CHECK(a.Request(Chat("fresh")).res_chat().message().seq() == 1);
    CHECK(a.Request(Leave()).res_leave_room().result() == ROOM_OK);
    CHECK(b.Request(Leave()).res_leave_room().result() == ROOM_OK);
    a.Unsubscribe(chatTopic);
    b.Unsubscribe(chatTopic);
    c.Unsubscribe(chatTopic);

    std::printf("[S9] idle timeout (about 10 s)\n");
    {
        Client d;
        r = d.Request(Create("Ghost", "dave", 0));
        const std::uint32_t ghostRoom = r.res_create_room().room().room_id();
        const std::uint32_t daveId = r.res_create_room().your_player_id();
        const auto daveLastSeen = std::chrono::steady_clock::now();
        const std::string ghostTopic = RoomTopic(ghostRoom);
        a.Subscribe(ghostTopic);
        a.Subscribe("R00000000");
        CHECK(a.Request(Join(ghostRoom, "alice")).res_join_room().result() == ROOM_OK);
        Drain(a);

        // Dave goes silent. Alice keeps pinging, like the real client (every 2 s).
        bool gotLeave = false, gotList = false;
        long long leaveAfterMs = 0;
        while (!gotList && MsSince(daveLastSeen) < 16000)
        {
            KeepAlive({ &a, &b, &c });
            std::string t;
            while (!gotList && a.Push(t, push))
            {
                if (t == ghostTopic && push.payload_case() == Envelope::kResLeaveRoomPush
                    && push.res_leave_room_push().player_id() == daveId && push.res_leave_room_push().room_id() == ghostRoom)
                {
                    gotLeave = true;
                    leaveAfterMs = MsSince(daveLastSeen);
                }
                else if (gotLeave && t == "R00000000" && push.payload_case() == Envelope::kResRoomListPush)
                {
                    gotList = push.res_room_list_push().rooms_size() == 1
                        && push.res_room_list_push().rooms(0).room_id() == ghostRoom
                        && push.res_room_list_push().rooms(0).member_count() == 1;
                }
            }
        }
        std::printf("  leave push %lld ms after dave's last message\n", leaveAfterMs);
        CHECK(gotLeave);
        CHECK(gotList);
        CHECK(leaveAfterMs >= 9500 && leaveAfterMs <= 13000);
        // Alice (active) stayed; the room is hers alone now.
        r = a.Request(List());
        CHECK(r.res_room_list().rooms_size() == 1 && r.res_room_list().rooms(0).member_count() == 1);
        // Dave's session was freed: talking again makes a new player with no room.
        CHECK(d.Request(Chat("am I here?")).res_chat().result() == CHAT_NOT_IN_ROOM);
        r = d.Request(Create("Ghost2", "dave", 0));
        CHECK(r.res_create_room().result() == ROOM_OK && r.res_create_room().your_player_id() != daveId);
        CHECK(d.Request(Leave()).res_leave_room().result() == ROOM_OK);
        CHECK(a.Request(Leave()).res_leave_room().result() == ROOM_OK);
    }

}

// --- S12: config parser unit checks (no server needed) ---

// `name` in the current folder if it exists, else next to this exe.
static std::wstring FindNextToExe(const std::wstring& name)
{
    const DWORD attributes = GetFileAttributesW(name.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        return name;

    std::wstring path(MAX_PATH, L'\0');
    for (;;)
    {
        const DWORD length = GetModuleFileNameW(nullptr, &path[0], static_cast<DWORD>(path.size()));
        if (length == 0)
            return name;
        if (length < path.size())
        {
            path.resize(length);
            break;
        }
        path.resize(path.size() * 2);
    }
    const std::size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1)) + name;
}

static ServerConfig Parse(const std::string& text, std::vector<std::string>* warnings)
{
    ServerConfig config;
    std::istringstream in(text);
    ParseConfig(in, "test.cfg", &config, warnings);
    return config;
}

static void RunParserChecks()
{
    std::printf("[S12] config parser\n");
    const ChatConfig defaults;
    CHECK(defaults.rateLimitCount == 5 && defaults.rateLimitWindowMs == 5000 && defaults.historySize == 20);

    std::vector<std::string> w;
    ServerConfig c = Parse("", &w);
    CHECK(w.empty() && c.chat.rateLimitCount == 5 && c.chat.rateLimitWindowMs == 5000 && c.chat.historySize == 20);

    // Comments, blank lines, inline comments, spaces, tabs, CRLF.
    w.clear();
    c = Parse("# full-line comment\r\n\r\n   \r\n  chat.rate_limit.count = 7   # inline\r\n"
              "\tchat.history_size=0\r\n#chat.rate_limit.window_ms = 1\r\n", &w);
    CHECK(w.empty());
    CHECK(c.chat.rateLimitCount == 7 && c.chat.historySize == 0 && c.chat.rateLimitWindowMs == 5000);

    // Bad values keep their defaults, one warning each, with the line number.
    w.clear();
    c = Parse("chat.rate_limit.count = abc\n"
              "chat.rate_limit.count = -1\n"
              "chat.rate_limit.count = 0\n"
              "chat.rate_limit.count = 1001\n"
              "chat.rate_limit.window_ms = 12.5\n"
              "chat.rate_limit.window_ms = 99999999999999999999\n"
              "chat.history_size = 5 extra\n"
              "chat.history_size =\n", &w);
    CHECK(w.size() == 8);
    CHECK(c.chat.rateLimitCount == 5 && c.chat.rateLimitWindowMs == 5000 && c.chat.historySize == 20);
    CHECK(!w.empty() && w[0].find("test.cfg:1:") == 0 && w[0].find("bad value") != std::string::npos);
    CHECK(w.size() == 8 && w[7].find("test.cfg:8:") == 0);

    // Unknown keys and lines without '=' warn; valid lines around them still apply.
    w.clear();
    c = Parse("chat.rate_limit.count = 3\nchat.colour = red\nnot a setting\nchat.history_size = 4\n", &w);
    CHECK(w.size() == 2 && w[0].find("unknown key 'chat.colour'") != std::string::npos
          && w[1].find("test.cfg:3:") == 0);
    CHECK(c.chat.rateLimitCount == 3 && c.chat.historySize == 4);

    // Limits are inclusive; a later line for the same key wins.
    w.clear();
    c = Parse("chat.rate_limit.count = 1\nchat.rate_limit.window_ms = 3600000\nchat.history_size = 1000\n"
              "chat.rate_limit.count = 1000\n", &w);
    CHECK(w.empty() && c.chat.rateLimitCount == 1000 && c.chat.rateLimitWindowMs == 3600000 && c.chat.historySize == 1000);

    // A missing file reports false and leaves the config unchanged.
    w.clear();
    ServerConfig missing;
    missing.chat.historySize = 9;
    CHECK(!LoadConfigFile(L"no_such_dir\\no_such.cfg", "no_such.cfg", &missing, &w) && w.empty() && missing.chat.historySize == 9);

    // The sample config (build.bat copies config\server.cfg next to this exe) parses
    // cleanly and matches the defaults.
    w.clear();
    ServerConfig sample;
    const std::wstring samplePath = FindNextToExe(L"server.cfg");
    std::printf("  sample config: %ls\n", samplePath.c_str());
    CHECK(LoadConfigFile(samplePath, "server.cfg", &sample, &w) && w.empty());
    CHECK(sample.chat.rateLimitCount == 5 && sample.chat.rateLimitWindowMs == 5000 && sample.chat.historySize == 20);
    CHECK(DescribeConfig(sample) == DescribeConfig(ServerConfig())); // Every setting, incl. match/game/characters.
}

// --- S6/S7/M1: match and game settings, map, collision, bullets (no server needed) ---

static bool Near(float a, float b, float tolerance = 0.01f) { return std::fabs(a - b) <= tolerance; }

static void RunGameConfigChecks()
{
    std::printf("[S6/S7] match and game settings\n");
    const ServerConfig d;
    CHECK(d.match.startingMs == 15000 && d.match.ongoingMs == 180000 && d.match.finishedMs == 10000);
    CHECK(d.game.bulletSpeed == 25.0 && d.game.bulletLifetimeMs == 3000 && d.game.bulletRadius == 0.1
          && d.game.respawnMs == 0 && d.game.tickHz == 30 && d.game.snapshotHz == 20 && d.game.mapFile == "arena.map");
    const CharacterConfig* c1 = d.game.Character(1);
    const CharacterConfig* c2 = d.game.Character(2);
    const CharacterConfig* c3 = d.game.Character(3);
    CHECK(c1 && c1->name == "Capsule" && c1->maxHp == 100 && c1->moveSpeed == 5.0 && c1->magazine == 12
          && c1->fireIntervalMs == 250 && c1->reloadMs == 1500 && c1->damage == 20);
    CHECK(c2 && c2->name == "Cube" && c2->maxHp == 150 && c2->moveSpeed == 4.0 && c2->magazine == 6
          && c2->fireIntervalMs == 500 && c2->reloadMs == 2000 && c2->damage == 35);
    CHECK(c3 && c3->name == "Cone" && c3->maxHp == 75 && c3->moveSpeed == 6.0 && c3->magazine == 20
          && c3->fireIntervalMs == 120 && c3->reloadMs == 1800 && c3->damage == 10);
    CHECK(d.game.Character(0) == nullptr && d.game.Character(4) == nullptr);

    // Numbers, text (spaces inside are kept), character keys.
    std::vector<std::string> w;
    ServerConfig c = Parse("match.starting_ms = 1500\ngame.bullet_speed = 12.5\ngame.bullet_radius=.25\n"
                           "game.map_file = maps/test arena.map  # comment\ncharacter.2.name = Big Cube\n"
                           "character.3.move_speed = 7\ncharacter.1.damage = 0\ngame.respawn_ms = 2500\n", &w);
    CHECK(w.empty());
    CHECK(c.match.startingMs == 1500 && c.game.bulletSpeed == 12.5 && c.game.bulletRadius == 0.25
          && c.game.mapFile == "maps/test arena.map" && c.game.respawnMs == 2500);
    CHECK(c.game.characters[1].name == "Big Cube" && c.game.characters[2].moveSpeed == 7.0 && c.game.characters[0].damage == 0);

    // Bad values keep their defaults, one warning each.
    w.clear();
    c = Parse("game.bullet_speed = -1\ngame.bullet_speed = 1e3\ngame.bullet_speed = 1.2.3\ngame.bullet_speed = .\n"
              "game.bullet_speed = 1001\ngame.bullet_radius = 0\ncharacter.1.name =\ncharacter.1.name = 12345678901234567\n"
              "character.4.name = Ghost\nmatch.ongoing_ms = 99\ngame.tick_hz = 0\ncharacter.2.max_hp = 1.5\n", &w);
    CHECK(w.size() == 12);
    CHECK(c.game.bulletSpeed == 25.0 && c.game.bulletRadius == 0.1 && c.game.characters[0].name == "Capsule"
          && c.match.ongoingMs == 180000 && c.game.tickHz == 30 && c.game.characters[1].maxHp == 150);
    CHECK(w.size() == 12 && w[0].find("expected a number 0.1-1000") != std::string::npos
          && w[6].find("expected text of 1-16 bytes") != std::string::npos
          && w[8].find("unknown key 'character.4.name'") != std::string::npos
          && w[11].find("test.cfg:12:") == 0);

    // S10: log settings. Defaults, every level, a file path; bad levels keep the default.
    CHECK(d.log.level == "info" && d.log.file.empty());
    const char* levels[] = { "debug", "info", "warn", "error" };
    for (const char* level : levels)
    {
        w.clear();
        c = Parse(std::string("log.level = ") + level + "\n", &w);
        CHECK(w.empty() && c.log.level == level);
    }
    w.clear();
    c = Parse("log.file = logs/server log.txt  # comment\n", &w);
    CHECK(w.empty() && c.log.file == "logs/server log.txt");
    w.clear();
    c = Parse("log.file = x.log\nlog.file =\n", &w); // Empty is allowed: back to console only.
    CHECK(w.empty() && c.log.file.empty());
    w.clear();
    c = Parse("log.level = INFO\nlog.level = verbose\nlog.level =\nlog.level = warn extra\n", &w);
    CHECK(w.size() == 4 && c.log.level == "info");
    CHECK(w.size() == 4 && w[0].find("expected one of debug, info, warn, error") != std::string::npos
          && w[3].find("test.cfg:4:") == 0);

    // Every setting is printed at startup.
    CHECK(DescribeConfig(d).size() == 15 + 7 * kCharacterCount);
}

static MapBox MakeBox(Float3 centre, Float3 size, float yaw, float pitch)
{
    MapBox box;
    box.centre = centre;
    box.size = size;
    box.yawDeg = yaw;
    box.pitchDeg = pitch;
    box.rotation = Rotation::FromYawPitch(yaw, pitch);
    return box;
}

static bool ParseMapText(const std::string& text, MapData* map, std::vector<std::string>* errors)
{
    std::istringstream in(text);
    return ParseMap(in, "t.map", map, errors);
}

static void RunMapChecks()
{
    std::printf("[M1] map parser and arena.map\n");
    std::vector<std::string> e;
    MapData m;
    CHECK(ParseMapText("bounds -1 -2 -3  4 5 6\n# comment\n  box 0 0.5 0  1 2 3  90 -20  # ramp\r\nspawn 1 0 1 45\n", &m, &e)
          && e.empty());
    CHECK(m.boxes.size() == 1 && m.spawns.size() == 1 && m.boundsMin.y == -2.0f && m.boundsMax.z == 6.0f);
    CHECK(m.boxes.size() == 1 && m.boxes[0].size.z == 3.0f && m.boxes[0].yawDeg == 90.0f && m.boxes[0].pitchDeg == -20.0f);
    CHECK(m.spawns.size() == 1 && m.spawns[0].yawDeg == 45.0f);

    // Any bad line fails the whole map, with the line number.
    const char* bad[] = {
        "bounds -1 -1 -1 1 1 1\nwall 0 0 0 1 1 1 0 0\nspawn 0 0 0 0\n",       // unknown keyword
        "bounds -1 -1 -1 1 1 1\nbox 0 0 0 1 1 1 0\nspawn 0 0 0 0\n",          // 7 numbers
        "bounds -1 -1 -1 1 1 1\nbox 0 0 0 1 1 1 0 0 0\nspawn 0 0 0 0\n",      // 9 numbers
        "bounds -1 -1 -1 1 1 1\nbox 0 0 0 1 x 1 0 0\nspawn 0 0 0 0\n",        // not a number
        "bounds -1 -1 -1 1 1 1\nbox 0 0 0 1 0 1 0 0\nspawn 0 0 0 0\n",        // zero size
        "bounds -1 -1 -1 1 1 1\nbox 0 0 0 1 1 1 0 0\n",                       // no spawn
        "box 0 0 0 1 1 1 0 0\nspawn 0 0 0 0\n",                               // no bounds
        "bounds -1 -1 -1 1 1 1\nspawn 5 0 0 0\n",                             // spawn outside
        "bounds -1 -1 -1 1 1 1\nspawn 0 -2 0 0\n",                            // spawn below the kill height
        "bounds 1 -1 -1 -1 1 1\nspawn 0 0 0 0\n",                             // min > max
        "bounds -1 -1 -1 1 1 1\nbounds -1 -1 -1 1 1 1\nspawn 0 0 0 0\n",      // two bounds
        "bounds -1 -1 -1 1 1 1\nbox 0 0 0 1 1 1 nan 0\nspawn 0 0 0 0\n",      // not finite
    };
    bool allRejected = true;
    for (const char* text : bad)
    {
        e.clear();
        MapData rejected;
        allRejected = !ParseMapText(text, &rejected, &e) && !e.empty() && allRejected;
    }
    CHECK(allRejected);
    e.clear();
    CHECK(!ParseMapText(bad[0], &m, &e) && !e.empty() && e[0].find("t.map:2:") == 0);

    // The shipped arena (A15): about 40 x 40 m, floor, walls, 2-3 raised platforms,
    // ramps of at most 30 degrees, 8+ spawns that are clear of every box and stand on something.
    MapData arena;
    e.clear();
    const std::wstring arenaPath = FindNextToExe(L"arena.map");
    std::printf("  arena map: %ls\n", arenaPath.c_str());
    CHECK(LoadMapFile(arenaPath, "arena.map", &arena, &e) && e.empty());
    for (const std::string& error : e)
        std::printf("  %s\n", error.c_str());
    CHECK(arena.boundsMax.x - arena.boundsMin.x == 40.0f && arena.boundsMax.z - arena.boundsMin.z == 40.0f);
    CHECK(arena.spawns.size() >= 8);
    int ramps = 0, platforms = 0;
    bool rampsGentle = true;
    for (const MapBox& box : arena.boxes)
    {
        if (box.pitchDeg != 0.0f)
        {
            ++ramps;
            rampsGentle = rampsGentle && std::fabs(box.pitchDeg) <= 30.0f;
        }
        else if (box.centre.y + box.size.y * 0.5f >= 1.5f && box.size.x >= 4.0f && box.size.z >= 4.0f && box.size.y < 4.0f)
            ++platforms;
    }
    CHECK(ramps >= 2 && rampsGentle);
    CHECK(platforms >= 2 && platforms <= 3);
    bool spawnsClear = true, spawnsGrounded = true, spawnsApart = true;
    for (std::size_t i = 0; i < arena.spawns.size(); ++i)
    {
        const Float3 feet = arena.spawns[i].position;
        bool grounded = false;
        for (const MapBox& box : arena.boxes)
        {
            float t = 0.0f;
            // The capsule (radius 0.4) swept from its lower to its upper sphere touches nothing.
            if (SweepSphereBox(box, feet + Float3(0, kPlayerRadius + 0.01f, 0),
                               feet + Float3(0, kPlayerHeight - kPlayerRadius, 0), kPlayerRadius, &t))
                spawnsClear = false;
            // Something is at most 0.2 m below the feet.
            if (SweepSphereBox(box, feet, feet - Float3(0, 0.2f, 0), 0.0f, &t))
                grounded = true;
        }
        spawnsGrounded = spawnsGrounded && grounded;
        for (std::size_t j = i + 1; j < arena.spawns.size(); ++j)
            spawnsApart = spawnsApart && Length(arena.spawns[j].position - feet) >= 5.0f;
    }
    CHECK(spawnsClear);
    CHECK(spawnsGrounded);
    CHECK(spawnsApart);
}

static void RunCollisionChecks()
{
    std::printf("[S7] collision and bullets\n");
    float t = -1.0f;

    // Axis-aligned wall: faces at z = 4.5 and 5.5, x from -2 to 2. Bullet radius 0.1.
    const MapBox wall = MakeBox({ 0, 1, 5 }, { 4, 2, 1 }, 0, 0);
    CHECK(SweepSphereBox(wall, { 0, 1, 0 }, { 0, 1, 10 }, 0.1f, &t) && Near(t, 0.44f));
    CHECK(!SweepSphereBox(wall, { 0, 1, 0 }, { 0, 1, 4 }, 0.1f, &t));           // stops short
    CHECK(!SweepSphereBox(wall, { 2.2f, 1, 0 }, { 2.2f, 1, 10 }, 0.1f, &t));    // passes beside
    CHECK(SweepSphereBox(wall, { 0, 1, 5 }, { 0, 1, 6 }, 0.1f, &t) && t == 0.0f); // starts inside
    // Yaw 90: the same box is thin along X (x -0.5..0.5) and long along Z (3..7).
    const MapBox turned = MakeBox({ 0, 1, 5 }, { 4, 2, 1 }, 90, 0);
    CHECK(SweepSphereBox(turned, { -3, 1, 6.5f }, { 3, 1, 6.5f }, 0.1f, &t) && Near(t, 0.4f));
    CHECK(!SweepSphereBox(wall, { -3, 1, 6.5f }, { 3, 1, 6.5f }, 0.1f, &t));
    // Pitch -30: a ramp rising toward +Z. Vertical rays land on its top surface
    // (higher at z = +1 than at z = -1).
    const MapBox ramp = MakeBox({ 0, 0, 0 }, { 2, 0.2f, 4 }, 0, -30);
    CHECK(SweepSphereBox(ramp, { 0, 5, 1 }, { 0, -5, 1 }, 0.0f, &t) && Near(t, 0.4307f, 0.002f));
    CHECK(SweepSphereBox(ramp, { 0, 5, -1 }, { 0, -5, -1 }, 0.0f, &t) && Near(t, 0.5462f, 0.002f));
    // Yaw 90 + pitch -30: the ramp rises toward +X instead.
    const MapBox rampEast = MakeBox({ 0, 0, 0 }, { 2, 0.2f, 4 }, 90, -30);
    CHECK(SweepSphereBox(rampEast, { 1, 5, 0 }, { 1, -5, 0 }, 0.0f, &t) && Near(t, 0.4307f, 0.002f));

    // Player capsule at the origin: radius 0.4 + bullet 0.1, height 1.8.
    const Float3 feet(0, 0, 0);
    CHECK(SweepSphereCapsule(feet, { -5, 1, 0 }, { 5, 1, 0 }, 0.1f, &t) && Near(t, 0.45f));        // side
    CHECK(!SweepSphereCapsule(feet, { -5, 2.5f, 0 }, { 5, 2.5f, 0 }, 0.1f, &t));                   // over the head
    CHECK(SweepSphereCapsule(feet, { -5, 1.85f, 0 }, { 5, 1.85f, 0 }, 0.1f, &t) && Near(t, 0.4782f, 0.002f)); // top cap
    CHECK(SweepSphereCapsule(feet, { 0, 5, 0 }, { 0, 0, 0 }, 0.1f, &t) && Near(t, 0.62f));        // straight down
    CHECK(SweepSphereCapsule(feet, { 0, 1, 0 }, { 0, 1, 5 }, 0.1f, &t) && t == 0.0f);              // starts inside
    CHECK(!SweepSphereCapsule(feet, { -5, 1, 0.6f }, { 5, 1, 0.6f }, 0.1f, &t));                   // beside
    CHECK(!SweepSphereCapsule(feet, { -5, 1, 0 }, { -1, 1, 0 }, 0.1f, &t));                        // stops short

    // Bullets: straight flight at the configured speed, the nearest contact wins, never the owner.
    MapData open;
    open.boundsMin = { -50, -10, -50 };
    open.boundsMax = { 50, 30, 50 };
    open.boxes.push_back(MakeBox({ 0, 1, 5 }, { 4, 2, 1 }, 0, 0)); // wall face at z = 4.5
    BulletSettings settings;
    settings.speed = 25.0f;
    settings.lifetimeSec = 0.25f;
    settings.radius = 0.1f;
    Bullet b = MakeBullet(7, 1, 3, 20, { 0, 1, 0 }, { 0, 0, 2 }, settings);
    CHECK(b.id == 7 && b.ownerId == 1 && b.shotSeq == 3 && b.damage == 20 && Near(b.velocity.z, 25.0f) && b.velocity.x == 0.0f);
    std::vector<BulletTarget> targets;
    BulletStep step = StepBullet(b, 0.1f, open, targets, settings);
    CHECK(step.outcome == BulletStep::Flying && Near(b.position.z, 2.5f));
    step = StepBullet(b, 0.1f, open, targets, settings);
    CHECK(step.outcome == BulletStep::HitMap && Near(step.point.z, 4.4f) && step.victimId == 0);
    // A player in front of the wall is hit first; the owner standing in the way is not.
    b = MakeBullet(8, 1, 0, 20, { 0, 1, 0 }, { 0, 0, 1 }, settings);
    targets.push_back({ 1, { 0, 0, 1 } });
    targets.push_back({ 2, { 0, 0, 3 } });
    step = StepBullet(b, 0.2f, open, targets, settings);
    CHECK(step.outcome == BulletStep::HitPlayer && step.victimId == 2 && Near(step.point.z, 2.5f));
    // Behind the wall: the wall wins.
    targets.back().feet = { 0, 0, 5.8f };
    b = MakeBullet(9, 1, 0, 20, { 0, 1, 0 }, { 0, 0, 1 }, settings);
    step = StepBullet(b, 0.25f, open, targets, settings);
    CHECK(step.outcome == BulletStep::HitMap);
    // Lifetime: 0.25 s, then it expires where it is.
    b = MakeBullet(10, 1, 0, 20, { 0, 1, 0 }, { 1, 0, 0 }, settings);
    targets.clear();
    int steps = 0;
    do
    {
        step = StepBullet(b, 0.1f, open, targets, settings);
        ++steps;
    } while (step.outcome == BulletStep::Flying && steps < 10);
    CHECK(step.outcome == BulletStep::Expired && steps == 3 && Near(step.point.x, 6.25f));
    // Leaving the bounds ends it too.
    b = MakeBullet(11, 1, 0, 20, { 49, 1, 0 }, { 1, 0, 0 }, settings);
    step = StepBullet(b, 0.1f, open, targets, settings);
    CHECK(step.outcome == BulletStep::Expired);
}

// --- T3: match loop and gameplay against a server started with match.cfg (S6, S7) ---

static std::vector<Client*> g_keepAlive;
static std::chrono::steady_clock::time_point g_lastKeepAlive;
static std::map<int, int> g_seen; // Pushes received per payload case (reset by the suite).

static void TickKeepAlive()
{
    if (MsSince(g_lastKeepAlive) < 2000)
        return;
    g_lastKeepAlive = std::chrono::steady_clock::now();
    for (Client* client : g_keepAlive)
        client->Request(Ping(1));
}

// Waits up to timeoutMs for a push of `type` that matches `pred`; other pushes are skipped
// (and counted in g_seen).
static bool Expect(Client& client, Envelope::PayloadCase type, int timeoutMs, Envelope& out,
                   const std::function<bool(const Envelope&)>& pred = nullptr)
{
    const auto start = std::chrono::steady_clock::now();
    while (MsSince(start) < timeoutMs)
    {
        TickKeepAlive();
        std::string topic;
        if (!client.Push(topic, out))
            continue;
        ++g_seen[static_cast<int>(out.payload_case())];
        if (out.payload_case() == type && (!pred || pred(out)))
            return true;
    }
    return false;
}

static bool NoneOf(Client& client, Envelope::PayloadCase type, int ms)
{
    Envelope e;
    return !Expect(client, type, ms, e);
}

// Discards pushes already queued (counted in g_seen).
static void Flush(Client& client)
{
    client.sub.set(zmq::sockopt::rcvtimeo, 0);
    std::string topic;
    Envelope e;
    while (client.Push(topic, e))
        ++g_seen[static_cast<int>(e.payload_case())];
    client.sub.set(zmq::sockopt::rcvtimeo, 500);
}

// The player's state in the first snapshot sent after now. Make sure the server has handled
// earlier fire-and-forget input first (e.g. with a ping from the same client).
static bool SnapshotOf(Client& client, std::uint32_t playerId, PlayerState* out)
{
    Flush(client);
    Envelope e;
    while (Expect(client, Envelope::kResSnapshotPush, 1500, e))
        for (const PlayerState& player : e.res_snapshot_push().players())
            if (player.player_id() == playerId)
            {
                *out = player;
                return true;
            }
    return false;
}

static Float3 ToFloat3(const Vec3& v) { return { v.x(), v.y(), v.z() }; }

static void SetVec3(Vec3* out, Float3 v)
{
    out->set_x(v.x);
    out->set_y(v.y);
    out->set_z(v.z);
}

static Envelope Move(Float3 position, float yaw, std::uint32_t seq, std::uint32_t requestId = 0)
{
    Envelope e;
    e.set_request_id(requestId);
    ReqMove* move = e.mutable_req_move();
    SetVec3(move->mutable_position(), position);
    move->set_yaw(yaw);
    move->set_pitch(10.0f);
    SetVec3(move->mutable_velocity(), { 0, 0, 0 });
    move->set_seq(seq);
    return e;
}

static Envelope Fire(Float3 origin, Float3 direction, std::uint32_t shotSeq)
{
    Envelope e;
    ReqFire* fire = e.mutable_req_fire();
    SetVec3(fire->mutable_origin(), origin);
    SetVec3(fire->mutable_direction(), direction);
    fire->set_shot_seq(shotSeq);
    return e;
}

static Envelope Reload() { Envelope e; e.mutable_req_reload(); return e; }
static Envelope Respawn() { Envelope e; e.mutable_req_respawn(); return e; }

// Sends a fire-and-forget request, then a ping, so the server has handled it on return.
static void SendInput(Client& client, const Envelope& env)
{
    client.SendRaw(env.SerializeAsString());
    client.Request(Ping(2));
}

static bool IsSpawnPoint(const MapData& map, const Vec3& p)
{
    for (const MapSpawn& spawn : map.spawns)
        if (Length(spawn.position - ToFloat3(p)) < 0.01f)
            return true;
    return false;
}

static std::wstring FolderOf(const std::wstring& path)
{
    const std::size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
}

// U8: every MatchState carries sent_at_ms (server wall clock, Unix ms). The test runs on
// the server's machine, so it must be near this clock, and it never goes down in a room.
static std::int64_t g_lastMatchStamp = 0;

static bool StampOk(const MatchState& state)
{
    const bool ok = state.sent_at_ms() >= g_lastMatchStamp && std::llabs(state.sent_at_ms() - WallClockMs()) < 2000;
    if (ok)
        g_lastMatchStamp = state.sent_at_ms();
    else
        std::printf("  sent_at_ms %lld, previous %lld, local clock %lld\n", static_cast<long long>(state.sent_at_ms()),
                    static_cast<long long>(g_lastMatchStamp), static_cast<long long>(WallClockMs()));
    return ok;
}

static void RunMatchSuite(const std::string& cfgArg)
{
    const std::wstring cfgPath(cfgArg.begin(), cfgArg.end()); // ASCII paths only (test tool).
    ServerConfig cfg;
    std::vector<std::string> warnings;
    std::printf("[S6/S7] match loop and gameplay (config %s)\n", cfgArg.c_str());
    CHECK(LoadConfigFile(cfgPath, cfgArg, &cfg, &warnings) && warnings.empty());
    const MatchConfig& mc = cfg.match;
    const GameplayConfig& gc = cfg.game;
    MapData map;
    std::vector<std::string> errors;
    const std::wstring mapPath = FolderOf(cfgPath) + std::wstring(gc.mapFile.begin(), gc.mapFile.end());
    CHECK(LoadMapFile(mapPath, gc.mapFile, &map, &errors) && map.spawns.size() == 2);
    if (g_fail != 0)
        return;
    const std::int32_t damage1 = gc.characters[0].damage;
    const std::int32_t maxHp1 = gc.characters[0].maxHp;
    const std::int32_t magazine1 = gc.characters[0].magazine;
    const int fireWaitMs = static_cast<int>(gc.characters[0].fireIntervalMs) + 30;

    g_skipGamePushes = false;
    Client a, b, c, d, o, e; // alice, bob, carol, dave: players at some point; olive: observer; erin: late joiner.
    g_keepAlive = { &a, &b, &c, &d, &o, &e };
    g_lastKeepAlive = std::chrono::steady_clock::now();
    Sleep(200);
    Envelope r, push;

    // --- STARTING ---
    r = a.Request(Create("Match", "alice", 3));
    const ResCreateRoom cr = r.res_create_room();
    const auto createdAt = std::chrono::steady_clock::now();
    CHECK(cr.result() == ROOM_OK);
    const std::uint32_t roomId = cr.room().room_id();
    const std::uint32_t aliceId = cr.your_player_id();
    const std::string topic = RoomTopic(roomId);
    CHECK(cr.match().phase() == PHASE_STARTING);
    g_lastMatchStamp = 0;
    CHECK(StampOk(cr.match()));
    CHECK(cr.match().remaining_ms() <= mc.startingMs && cr.match().remaining_ms() + 500 > mc.startingMs);
    CHECK(cr.game().characters_size() == 3 && cr.game().characters(0).damage() == damage1
          && cr.game().characters(0).magazine() == magazine1 && cr.game().characters(2).max_hp() == gc.characters[2].maxHp);
    CHECK(cr.game().bullet_speed() == static_cast<float>(gc.bulletSpeed) && cr.game().respawn_ms() == gc.respawnMs
          && cr.game().bullet_lifetime_ms() == gc.bulletLifetimeMs && cr.game().bullet_radius() == static_cast<float>(gc.bulletRadius));

    a.Subscribe(topic);
    o.Subscribe(topic);
    b.Subscribe(topic);
    c.Subscribe(topic);
    d.Subscribe(topic);
    r = b.Request(Join(roomId, "bob"));
    const std::uint32_t bobId = r.res_join_room().your_player_id();
    CHECK(r.res_join_room().result() == ROOM_OK && r.res_join_room().match().phase() == PHASE_STARTING
          && r.res_join_room().game().characters_size() == 3);
    CHECK(StampOk(r.res_join_room().match()));
    r = c.Request(Join(roomId, "carol"));
    const std::uint32_t carolId = r.res_join_room().your_player_id();
    CHECK(StampOk(r.res_join_room().match()));
    r = d.Request(Join(roomId, "dave"));
    const std::uint32_t daveId = r.res_join_room().your_player_id();
    CHECK(StampOk(r.res_join_room().match()));
    r = o.Request(Join(roomId, "olive"));
    CHECK(r.res_join_room().result() == ROOM_OK && StampOk(r.res_join_room().match()));
    CHECK(carolId != 0 && daveId != 0);

    // Lobby changes in STARTING apply at once; character ids are 1-3.
    CHECK(a.Request(State(ROLE_PLAYER, 4)).res_set_lobby_state().result() == ROOM_INVALID_CHARACTER);
    r = a.Request(State(ROLE_PLAYER, 1));
    CHECK(r.res_set_lobby_state().result() == ROOM_OK && r.res_set_lobby_state().you().role() == ROLE_PLAYER
          && r.res_set_lobby_state().you().character_id() == 1 && !r.res_set_lobby_state().you().has_pending_change());
    CHECK(b.Request(State(ROLE_PLAYER, 1)).res_set_lobby_state().result() == ROOM_OK);
    // Gameplay input outside ONGOING is ignored.
    g_seen.clear();
    SendInput(a, Fire({ 0, 1.6f, 0 }, { 0, 0, 1 }, 99));
    SendInput(a, Respawn());
    CHECK(NoneOf(o, Envelope::kResBulletPush, 300) && g_seen[Envelope::kResSnapshotPush] == 0
          && g_seen[Envelope::kResSpawnPush] == 0);

    // --- ONGOING: phase push, then one spawn push per player ---
    CHECK(Expect(o, Envelope::kResMatchStatePush, static_cast<int>(mc.startingMs) + 1000, push));
    const auto ongoingAt = std::chrono::steady_clock::now();
    const MatchState ongoing = push.res_match_state_push().state();
    std::printf("  ONGOING %lld ms after create\n", MsSince(createdAt));
    CHECK(push.res_match_state_push().room_id() == roomId && ongoing.phase() == PHASE_ONGOING);
    CHECK(StampOk(ongoing));
    // The stamps are taken when each state is built: STARTING lasted starting_ms (+ up to a tick).
    CHECK(ongoing.sent_at_ms() - cr.match().sent_at_ms() + 100 >= mc.startingMs
          && ongoing.sent_at_ms() - cr.match().sent_at_ms() <= mc.startingMs + 300);
    CHECK(ongoing.remaining_ms() <= mc.ongoingMs && ongoing.remaining_ms() + 500 > mc.ongoingMs);
    CHECK(MsSince(createdAt) + 200 >= mc.startingMs);
    std::map<std::uint32_t, PlayerState> spawned;
    for (int i = 0; i < 2; ++i)
        if (Expect(o, Envelope::kResSpawnPush, 1000, push))
            spawned[push.res_spawn_push().player().player_id()] = push.res_spawn_push().player();
    CHECK(spawned.size() == 2 && spawned.count(aliceId) == 1 && spawned.count(bobId) == 1);
    if (spawned.size() != 2 || spawned.count(aliceId) != 1 || spawned.count(bobId) != 1)
        return;
    const PlayerState sa = spawned[aliceId], sb = spawned[bobId];
    CHECK(sa.alive() && sa.hp() == maxHp1 && sa.ammo() == magazine1 && sa.character_id() == 1 && !sa.reloading());
    CHECK(IsSpawnPoint(map, sa.position()) && IsSpawnPoint(map, sb.position())
          && Length(ToFloat3(sa.position()) - ToFloat3(sb.position())) > 5.0f);

    // Snapshots at about snapshot_hz, with both living players.
    {
        int count = 0;
        bool bothAlways = true;
        const auto start = std::chrono::steady_clock::now();
        while (MsSince(start) < 1000)
            if (Expect(o, Envelope::kResSnapshotPush, static_cast<int>(1000 - std::min<long long>(1000, MsSince(start))), push))
            {
                ++count;
                bothAlways = bothAlways && push.res_snapshot_push().players_size() == 2 && push.res_snapshot_push().room_id() == roomId;
            }
        std::printf("  %d snapshots in 1 s (snapshot_hz %u)\n", count, gc.snapshotHz);
        CHECK(count >= static_cast<int>(gc.snapshotHz) * 7 / 10 && count <= static_cast<int>(gc.snapshotHz) * 13 / 10);
        CHECK(bothAlways);
    }

    // --- Movement (client-authoritative, sanity-checked) ---
    const Float3 pa = ToFloat3(sa.position());
    const Float3 pb = ToFloat3(sb.position());
    std::uint32_t seq = 0;
    PlayerState st;
    // Fire-and-forget: no reply, whatever the request_id. The next reply is the ping's.
    a.SendRaw(Move(pa + Float3(0.3f, 0, 0), 90.0f, ++seq).SerializeAsString());
    a.SendRaw(Move(pa + Float3(0.3f, 0, 0), 90.0f, seq, 500).SerializeAsString());
    r = a.Request(Ping(42));
    CHECK(r.payload_case() == Envelope::kResPing && r.res_ping().client_time_ms() == 42 && r.error() == ERROR_NONE);
    CHECK(SnapshotOf(o, aliceId, &st) && Near(st.position().x(), pa.x + 0.3f) && st.yaw() == 90.0f && st.pitch() == 10.0f);
    // Ignored: an implausible jump, a pose outside the bounds, NaN, an old seq.
    a.SendRaw(Move(pa + Float3(10, 0, 0), 0.0f, ++seq).SerializeAsString());
    a.SendRaw(Move({ map.boundsMax.x + 1.0f, 0, pa.z }, 0.0f, ++seq).SerializeAsString());
    a.SendRaw(Move({ std::nanf(""), 0, 0 }, 0.0f, ++seq).SerializeAsString());
    SendInput(a, Move(pa + Float3(0.6f, 0, 0), 0.0f, 1));
    CHECK(SnapshotOf(o, aliceId, &st) && Near(st.position().x(), pa.x + 0.3f) && st.yaw() == 90.0f);
    // Back to the spawn point, so the shots below start from a known place.
    SendInput(a, Move(pa, 0.0f, ++seq));
    CHECK(SnapshotOf(o, aliceId, &st) && Near(st.position().x(), pa.x) && st.yaw() == 0.0f);

    // --- Shooting: slow bullets, damage, fire interval ---
    const Float3 eyeA = pa + Float3(0, kEyeHeight, 0);
    const Float3 atBob = pb + Float3(0, 1.0f, 0) - eyeA;
    std::uint32_t shot = 0;
    g_seen.clear();
    a.SendRaw(Fire(eyeA, atBob, ++shot).SerializeAsString());  // shot 1
    a.SendRaw(Fire(eyeA, atBob, ++shot).SerializeAsString());  // shot 2: inside the fire interval, dropped
    auto lastShot = std::chrono::steady_clock::now();
    CHECK(Expect(o, Envelope::kResBulletPush, 1000, push));
    const ResBulletPush bullet1 = push.res_bullet_push();
    const auto firedAt = std::chrono::steady_clock::now();
    CHECK(bullet1.owner_id() == aliceId && bullet1.shot_seq() == 1 && bullet1.bullet_id() != 0
          && Near(Length(ToFloat3(bullet1.velocity())), static_cast<float>(gc.bulletSpeed), 0.01f)
          && Length(ToFloat3(bullet1.origin()) - eyeA) < 0.01f);
    CHECK(Expect(o, Envelope::kResHitPush, 2000, push, [&](const Envelope& x) { return x.res_hit_push().bullet_id() == bullet1.bullet_id(); }));
    const long long flightMs = MsSince(firedAt);
    std::printf("  bullet flight %lld ms over %.1f m\n", flightMs, Length(atBob));
    CHECK(push.res_hit_push().victim_id() == bobId && push.res_hit_push().damage() == damage1
          && push.res_hit_push().hp_after() == maxHp1 - damage1);
    CHECK(flightMs >= 250); // Not hitscan: ~9.5 m at 25 m/s.
    CHECK(g_seen[Envelope::kResBulletPush] == 1);
    a.Request(Ping(3));
    CHECK(SnapshotOf(o, aliceId, &st) && st.ammo() == magazine1 - 1 && !st.reloading());
    CHECK(SnapshotOf(o, bobId, &st) && st.hp() == maxHp1 - damage1);

    // --- Pending change, kill, manual respawn as the new character (U7) ---
    r = b.Request(State(ROLE_PLAYER, 3));
    const PlayerInfo& bobInfo = r.res_set_lobby_state().you();
    CHECK(r.res_set_lobby_state().result() == ROOM_OK && bobInfo.role() == ROLE_PLAYER && bobInfo.character_id() == 1
          && bobInfo.has_pending_change() && bobInfo.pending_role() == ROLE_PLAYER && bobInfo.pending_character_id() == 3);
    CHECK(Expect(o, Envelope::kResLobbyStatePush, 1000, push, [&](const Envelope& x) { return x.res_lobby_state_push().player().player_id() == bobId; })
          && push.res_lobby_state_push().player().has_pending_change() && push.res_lobby_state_push().player().pending_character_id() == 3);
    while (MsSince(lastShot) < fireWaitMs)
        Sleep(10);
    a.SendRaw(Fire(eyeA, atBob, ++shot).SerializeAsString()); // shot 3
    lastShot = std::chrono::steady_clock::now();
    CHECK(Expect(o, Envelope::kResHitPush, 2000, push, [&](const Envelope& x) { return x.res_hit_push().victim_id() == bobId; })
          && push.res_hit_push().hp_after() == 0);
    CHECK(Expect(o, Envelope::kResDeathPush, 1000, push) && push.res_death_push().victim_id() == bobId
          && push.res_death_push().killer_id() == aliceId && push.res_death_push().respawn_in_ms() == gc.respawnMs
          && push.res_death_push().can_respawn());
    const auto bobDiedAt = std::chrono::steady_clock::now();
    CHECK(Expect(o, Envelope::kResLobbyStatePush, 1000, push, [&](const Envelope& x) { return x.res_lobby_state_push().player().player_id() == bobId; }));
    CHECK(push.res_lobby_state_push().player().character_id() == 3 && push.res_lobby_state_push().player().role() == ROLE_PLAYER
          && !push.res_lobby_state_push().player().has_pending_change());
    // Dead players cannot shoot. ReqRespawn before respawn_ms is ignored, and nothing
    // respawns on its own: no spawn push until well after the minimum wait.
    g_seen.clear();
    b.SendRaw(Fire(pb + Float3(0, kEyeHeight, 0), { 0, 0, 1 }, 1).SerializeAsString());
    SendInput(b, Respawn());
    CHECK(NoneOf(o, Envelope::kResSpawnPush, static_cast<int>(gc.respawnMs) + 500));
    CHECK(g_seen[Envelope::kResBulletPush] == 0);
    CHECK(MsSince(bobDiedAt) >= gc.respawnMs);
    // ReqRespawn after the wait: spawns, as the character from the applied pending change.
    b.SendRaw(Respawn().SerializeAsString());
    CHECK(Expect(o, Envelope::kResSpawnPush, 1000, push,
                 [&](const Envelope& x) { return x.res_spawn_push().player().player_id() == bobId; }));
    CHECK(push.res_spawn_push().player().character_id() == 3 && push.res_spawn_push().player().hp() == gc.characters[2].maxHp
          && push.res_spawn_push().player().ammo() == gc.characters[2].magazine && push.res_spawn_push().player().alive());
    // ReqRespawn while alive is ignored (no second spawn, Bob keeps his HP state).
    g_seen.clear();
    SendInput(b, Respawn());
    SendInput(a, Respawn());
    CHECK(NoneOf(o, Envelope::kResSpawnPush, 300));

    // --- Map hits, empty magazine, reload, expiry ---
    // Alice has 1 round left: into the floor (top y = 0), so the bullet stops at y = radius.
    while (MsSince(lastShot) < fireWaitMs)
        Sleep(10);
    a.SendRaw(Fire(eyeA, { 0, -1, 1 }, ++shot).SerializeAsString());
    lastShot = std::chrono::steady_clock::now();
    CHECK(Expect(o, Envelope::kResBulletPush, 1000, push) && push.res_bullet_push().owner_id() == aliceId);
    std::uint32_t bulletId = push.res_bullet_push().bullet_id();
    CHECK(Expect(o, Envelope::kResHitPush, 1000, push, [&](const Envelope& x) { return x.res_hit_push().bullet_id() == bulletId; })
          && push.res_hit_push().victim_id() == 0 && push.res_hit_push().damage() == 0
          && Near(push.res_hit_push().point().y(), static_cast<float>(gc.bulletRadius), 0.02f));
    // Empty: the next shot fires nothing and starts the reload.
    while (MsSince(lastShot) < fireWaitMs)
        Sleep(10);
    g_seen.clear();
    SendInput(a, Fire(eyeA, { 1, 0, 0 }, ++shot));
    CHECK(SnapshotOf(o, aliceId, &st) && st.ammo() == 0 && st.reloading());
    CHECK(g_seen[Envelope::kResBulletPush] == 0);
    Sleep(static_cast<int>(gc.characters[0].reloadMs) + 100);
    CHECK(SnapshotOf(o, aliceId, &st) && st.ammo() == magazine1 && !st.reloading());
    // ReqReload with a full magazine does nothing.
    SendInput(a, Reload());
    CHECK(SnapshotOf(o, aliceId, &st) && !st.reloading());
    // Straight up: it leaves the bounds (max y) and expires there.
    a.SendRaw(Fire(eyeA, { 0, 1, 0 }, ++shot).SerializeAsString());
    lastShot = std::chrono::steady_clock::now();
    CHECK(Expect(o, Envelope::kResBulletPush, 1000, push));
    bulletId = push.res_bullet_push().bullet_id();
    CHECK(Expect(o, Envelope::kResHitPush, 2500, push, [&](const Envelope& x) { return x.res_hit_push().bullet_id() == bulletId; })
          && push.res_hit_push().victim_id() == 0 && push.res_hit_push().point().y() > map.boundsMax.y);
    // East: the thin wall rotated by yaw 90 stops it at x = 4.9 - radius (unrotated: x = 1.9).
    while (MsSince(lastShot) < fireWaitMs)
        Sleep(10);
    a.SendRaw(Fire(eyeA, { 1, 0, 0 }, ++shot).SerializeAsString());
    lastShot = std::chrono::steady_clock::now();
    CHECK(Expect(o, Envelope::kResBulletPush, 1000, push));
    bulletId = push.res_bullet_push().bullet_id();
    CHECK(Expect(o, Envelope::kResHitPush, 1000, push, [&](const Envelope& x) { return x.res_hit_push().bullet_id() == bulletId; })
          && push.res_hit_push().victim_id() == 0 && Near(push.res_hit_push().point().x(), 4.9f - static_cast<float>(gc.bulletRadius), 0.02f));
    // ReqReload after a shot: reloading. A shot whose origin is far from the pose is dropped.
    SendInput(a, Reload());
    CHECK(SnapshotOf(o, aliceId, &st) && st.reloading() && st.ammo() == magazine1 - 2);
    Sleep(static_cast<int>(gc.characters[0].reloadMs) + 100);
    g_seen.clear();
    SendInput(a, Fire(eyeA + Float3(5, 0, 0), { 1, 0, 0 }, ++shot));
    CHECK(NoneOf(o, Envelope::kResBulletPush, 300));

    // --- Kill height: falling below the map's min y is a death with no killer ---
    for (int i = 1; i <= 5; ++i)
    {
        Sleep(60);
        a.SendRaw(Move(pa - Float3(0, 1.5f * i, 0), 0.0f, ++seq).SerializeAsString());
    }
    CHECK(Expect(o, Envelope::kResDeathPush, 1500, push) && push.res_death_push().victim_id() == aliceId
          && push.res_death_push().killer_id() == 0 && push.res_death_push().respawn_in_ms() == gc.respawnMs
          && push.res_death_push().can_respawn());
    Sleep(static_cast<int>(gc.respawnMs) + 100);
    a.SendRaw(Respawn().SerializeAsString());
    CHECK(Expect(o, Envelope::kResSpawnPush, 1000, push,
                 [&](const Envelope& x) { return x.res_spawn_push().player().player_id() == aliceId; })
          && push.res_spawn_push().player().hp() == maxHp1);

    // --- Joining play mid-match, max_players, pending spectator, leaving ---
    r = c.Request(State(ROLE_PLAYER, 2));
    CHECK(r.res_set_lobby_state().result() == ROOM_OK && !r.res_set_lobby_state().you().has_pending_change());
    CHECK(Expect(o, Envelope::kResSpawnPush, 1000, push, [&](const Envelope& x) { return x.res_spawn_push().player().player_id() == carolId; })
          && push.res_spawn_push().player().character_id() == 2 && push.res_spawn_push().player().hp() == gc.characters[1].maxHp);
    CHECK(d.Request(State(ROLE_PLAYER, 1)).res_set_lobby_state().result() == ROOM_PLAYERS_FULL); // 3 of 3
    r = a.Request(State(ROLE_SPECTATOR, 0));
    const PlayerInfo& aliceInfo = r.res_set_lobby_state().you();
    CHECK(r.res_set_lobby_state().result() == ROOM_OK && aliceInfo.role() == ROLE_PLAYER && aliceInfo.has_pending_change()
          && aliceInfo.pending_role() == ROLE_SPECTATOR && aliceInfo.pending_character_id() == 0);
    CHECK(d.Request(State(ROLE_PLAYER, 1)).res_set_lobby_state().result() == ROOM_PLAYERS_FULL); // slot still held
    // Carol (alive) asks to spectate, then falls: she dies as a spectator, so she cannot respawn.
    const Float3 pc = ToFloat3(push.res_spawn_push().player().position());
    CHECK(c.Request(State(ROLE_SPECTATOR, 0)).res_set_lobby_state().you().has_pending_change());
    for (int i = 1; i <= 5; ++i)
    {
        Sleep(60);
        c.SendRaw(Move(pc - Float3(0, 1.5f * i, 0), 0.0f, static_cast<std::uint32_t>(i)).SerializeAsString());
    }
    CHECK(Expect(o, Envelope::kResDeathPush, 1500, push) && push.res_death_push().victim_id() == carolId
          && !push.res_death_push().can_respawn() && push.res_death_push().respawn_in_ms() == 0);
    const auto carolDiedAt = std::chrono::steady_clock::now();
    CHECK(Expect(o, Envelope::kResLobbyStatePush, 1000, push, [&](const Envelope& x) { return x.res_lobby_state_push().player().player_id() == carolId; })
          && push.res_lobby_state_push().player().role() == ROLE_SPECTATOR);
    g_seen.clear();
    SendInput(c, Respawn()); // a spectator: ignored
    // Back to player right after dying: no spawn at once (that would skip respawn_ms); she uses ReqRespawn.
    r = c.Request(State(ROLE_PLAYER, 2));
    CHECK(r.res_set_lobby_state().result() == ROOM_OK && MsSince(carolDiedAt) + 200 < gc.respawnMs);
    CHECK(NoneOf(o, Envelope::kResSpawnPush, 200) && g_seen[Envelope::kResSpawnPush] == 0);
    while (MsSince(carolDiedAt) < gc.respawnMs + 100)
        Sleep(10);
    c.SendRaw(Respawn().SerializeAsString());
    CHECK(Expect(o, Envelope::kResSpawnPush, 1000, push, [&](const Envelope& x) { return x.res_spawn_push().player().player_id() == carolId; })
          && push.res_spawn_push().player().character_id() == 2);
    CHECK(c.Request(Leave()).res_leave_room().result() == ROOM_OK); // no results entry for carol
    r = d.Request(State(ROLE_PLAYER, 1));
    CHECK(r.res_set_lobby_state().result() == ROOM_OK);
    CHECK(Expect(o, Envelope::kResSpawnPush, 1000, push, [&](const Envelope& x) { return x.res_spawn_push().player().player_id() == daveId; }));
    // A late joiner sees the running match.
    r = e.Request(Join(roomId, "erin"));
    CHECK(r.res_join_room().result() == ROOM_OK && r.res_join_room().match().phase() == PHASE_ONGOING
          && r.res_join_room().match().remaining_ms() < mc.ongoingMs && r.res_join_room().game().characters_size() == 3);
    CHECK(StampOk(r.res_join_room().match()));
    CHECK(e.Request(Leave()).res_leave_room().result() == ROOM_OK);
    std::printf("  ONGOING checks done %lld ms into the match\n", MsSince(ongoingAt));

    // --- FINISHED: results, pending changes applied, no gameplay ---
    const int untilFinished = static_cast<int>(mc.ongoingMs - std::min<long long>(mc.ongoingMs, MsSince(ongoingAt))) + 1500;
    CHECK(Expect(o, Envelope::kResMatchStatePush, untilFinished, push));
    const auto finishedAt = std::chrono::steady_clock::now();
    const MatchState finished = push.res_match_state_push().state();
    CHECK(finished.phase() == PHASE_FINISHED && StampOk(finished));
    CHECK(MsSince(ongoingAt) + 200 >= mc.ongoingMs);
    // alice 1 kill 1 death; dave 0/0; bob 0/1. Not carol (left), olive or erin (never spawned).
    CHECK(finished.results_size() == 3);
    if (finished.results_size() == 3)
    {
        const MatchResultEntry& r0 = finished.results(0);
        const MatchResultEntry& r1 = finished.results(1);
        const MatchResultEntry& r2 = finished.results(2);
        CHECK(r0.player_id() == aliceId && r0.display_name() == "alice" && r0.kills() == 1 && r0.deaths() == 1
              && r0.character_id() == 1 && r0.score() == 0 && r0.rank() == 0);
        CHECK(r1.player_id() == daveId && r1.kills() == 0 && r1.deaths() == 0 && r1.character_id() == 1);
        CHECK(r2.player_id() == bobId && r2.kills() == 0 && r2.deaths() == 1 && r2.character_id() == 3);
    }
    CHECK(Expect(o, Envelope::kResLobbyStatePush, 1000, push, [&](const Envelope& x) { return x.res_lobby_state_push().player().player_id() == aliceId; })
          && push.res_lobby_state_push().player().role() == ROLE_SPECTATOR && !push.res_lobby_state_push().player().has_pending_change());
    g_seen.clear();
    b.SendRaw(Fire({ 0, 1.6f, 0 }, { 0, 0, 1 }, 2).SerializeAsString());
    b.SendRaw(Respawn().SerializeAsString());
    CHECK(NoneOf(o, Envelope::kResSnapshotPush, 600));
    CHECK(g_seen[Envelope::kResBulletPush] == 0 && g_seen[Envelope::kResSpawnPush] == 0);
    r = e.Request(Join(roomId, "erin"));
    CHECK(r.res_join_room().match().phase() == PHASE_FINISHED && r.res_join_room().match().results_size() == 3);
    CHECK(StampOk(r.res_join_room().match())); // A join reply during FINISHED is stamped when built, after the push.
    CHECK(e.Request(Leave()).res_leave_room().result() == ROOM_OK);

    // --- STARTING again: results cleared, changes apply at once ---
    CHECK(Expect(o, Envelope::kResMatchStatePush, static_cast<int>(mc.finishedMs) + 1000, push));
    const MatchState again = push.res_match_state_push().state();
    CHECK(again.phase() == PHASE_STARTING && again.results_size() == 0 && StampOk(again));
    CHECK(MsSince(finishedAt) + 200 >= mc.finishedMs);
    r = b.Request(State(ROLE_PLAYER, 2));
    CHECK(r.res_set_lobby_state().result() == ROOM_OK && r.res_set_lobby_state().you().character_id() == 2
          && !r.res_set_lobby_state().you().has_pending_change());
    b.SendRaw(Respawn().SerializeAsString());
    CHECK(NoneOf(o, Envelope::kResSpawnPush, 500));

    for (Client* client : { &a, &b, &d, &o })
        client->Request(Leave());
    g_keepAlive.clear();
    g_skipGamePushes = true;
}


// --- S12: run against a server started with a custom config ---

static void RunLimitsSuite(std::uint32_t count, std::int64_t windowMs, std::uint32_t history)
{
    std::printf("[S12] custom limits: count %u, window %lld ms, history %u\n", count, static_cast<long long>(windowMs), history);
    Client a;
    Sleep(200);
    Envelope r = a.Request(Create("Limits", "alice", 0));
    CHECK(r.res_create_room().result() == ROOM_OK);
    const std::uint32_t roomId = r.res_create_room().room().room_id();

    // Exactly `count` accepted, then limited.
    std::uint32_t sent = 0;
    bool allOk = true;
    for (std::uint32_t i = 0; i < count; ++i)
        allOk = a.Request(Chat("msg " + std::to_string(++sent))).res_chat().result() == CHAT_OK && allOk;
    CHECK(allOk);
    const auto limitedAt = std::chrono::steady_clock::now();
    CHECK(a.Request(Chat("over")).res_chat().result() == CHAT_RATE_LIMITED);
    // Still limited just before the window ends (if the window is long enough to tell).
    if (windowMs >= 1000)
    {
        Sleep(static_cast<int>(windowMs - 500 - MsSince(limitedAt)));
        CHECK(a.Request(Chat("still over")).res_chat().result() == CHAT_RATE_LIMITED);
    }
    // Free again after the window.
    while (MsSince(limitedAt) < windowMs + 100)
    {
        Sleep(static_cast<int>(std::min<long long>(1000, windowMs + 100 - MsSince(limitedAt))));
        a.Request(Ping(1));
    }
    r = a.Request(Chat("msg " + std::to_string(++sent)));
    CHECK(r.res_chat().result() == CHAT_OK && r.res_chat().message().seq() == sent);

    // History: send until more than `history` messages exist, from extra members
    // (each may send `count` before being limited), then a joiner gets the last `history`.
    std::vector<std::unique_ptr<Client>> extras;
    while (sent < history + 2 && extras.size() < 100)
    {
        extras.emplace_back(new Client());
        Client& extra = *extras.back();
        CHECK(extra.Request(Join(roomId, "extra")).res_join_room().result() == ROOM_OK);
        for (std::uint32_t i = 0; i < count && sent < history + 2; ++i)
            allOk = extra.Request(Chat("msg " + std::to_string(++sent))).res_chat().result() == CHAT_OK && allOk;
    }
    CHECK(allOk);
    Client joiner;
    r = joiner.Request(Join(roomId, "joiner"));
    const ResJoinRoom& jr = r.res_join_room();
    CHECK(jr.result() == ROOM_OK && jr.recent_chat_size() == static_cast<int>(history));
    if (history > 0)
        CHECK(jr.recent_chat_size() == static_cast<int>(history)
              && jr.recent_chat(0).seq() == sent - history + 1 && jr.recent_chat(static_cast<int>(history) - 1).seq() == sent
              && jr.recent_chat(static_cast<int>(history) - 1).text() == "msg " + std::to_string(sent));

    joiner.Request(Leave());
    for (auto& extra : extras)
        extra->Request(Leave());
    CHECK(a.Request(Leave()).res_leave_room().result() == ROOM_OK);
}

static int Usage()
{
    std::printf("usage:\n"
                "  test_client <pub port> <router port>       full suite (server with the default config)\n"
                "  test_client <pub port> <router port> --limits <count> <window_ms> <history>\n"
                "                                             chat limits of a server started with a custom config\n"
                "  test_client <pub port> <router port> --match <cfg>\n"
                "                                             match loop and gameplay of a server started with --config <cfg>\n"
                "  test_client --parser                       config, map, collision and bullet checks only (no server)\n");
    return 2;
}

int main(int argc, char** argv)
{
    RunParserChecks();
    RunGameConfigChecks();
    RunMapChecks();
    RunCollisionChecks();
    if (argc == 2 && std::string(argv[1]) == "--parser")
    {
        std::printf("passed %d, failed %d\n", g_pass, g_fail);
        return g_fail == 0 ? 0 : 1;
    }
    const bool limits = argc == 7 && std::string(argv[3]) == "--limits";
    const bool match = argc == 5 && std::string(argv[3]) == "--match";
    if (argc != 3 && !limits && !match)
        return Usage();
    g_pub = std::string("tcp://127.0.0.1:") + argv[1];
    g_router = std::string("tcp://127.0.0.1:") + argv[2];

    if (match)
        RunMatchSuite(argv[4]);
    else if (limits)
        RunLimitsSuite(static_cast<std::uint32_t>(std::stoul(argv[4])), std::stoll(argv[5]),
                       static_cast<std::uint32_t>(std::stoul(argv[6])));
    else
        RunDefaultSuite();

    std::printf("passed %d, failed %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

