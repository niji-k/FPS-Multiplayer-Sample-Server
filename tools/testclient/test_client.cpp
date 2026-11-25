// End-to-end test client for the server (S2-S5, S9, S12). Build with build.bat.
// Usage (exit code 0 = all checks passed; run with no arguments for help):
//   test_client.exe <pub port> <router port>
//       Full suite against a server using the default config. About 30 s: the
//       rate-limit window (5 s) and the idle timeout (10 s) are real time.
//   test_client.exe <pub port> <router port> --limits <count> <window_ms> <history>
//       Chat limits against a server started with --config <a cfg with those values>,
//       e.g. limits.cfg here: --limits 2 2000 3
//   test_client.exe --parser
//       Config parser checks only. These also run first in every other mode.
// Runs from any folder. The parser checks read server.cfg from the current folder,
// else from next to the exe (build.bat copies config\server.cfg there).
#include "Config.h"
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
#include <initializer_list>
#include <memory>
#include <cstdio>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace fps;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static std::string g_pub, g_router;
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
        std::vector<zmq::message_t> frames;
        if (!zmq::recv_multipart(sub, std::back_inserter(frames)) || frames.size() != 2)
            return false;
        topic = frames[0].to_string();
        return env.ParseFromArray(frames[1].data(), static_cast<int>(frames[1].size()));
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
    CHECK(a.Request(State(ROLE_PLAYER, 5)).res_set_lobby_state().you().character_id() == 5);
    CHECK(b.Push(topic, push) && push.res_lobby_state_push().player().character_id() == 5);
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

// server.cfg in the current folder if it exists, else next to this exe.
static std::wstring FindServerCfg()
{
    const DWORD attributes = GetFileAttributesW(L"server.cfg");
    if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        return L"server.cfg";

    std::wstring path(MAX_PATH, L'\0');
    for (;;)
    {
        const DWORD length = GetModuleFileNameW(nullptr, &path[0], static_cast<DWORD>(path.size()));
        if (length == 0)
            return L"server.cfg";
        if (length < path.size())
        {
            path.resize(length);
            break;
        }
        path.resize(path.size() * 2);
    }
    const std::size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1)) + L"server.cfg";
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
    const std::wstring samplePath = FindServerCfg();
    std::printf("  sample config: %ls\n", samplePath.c_str());
    CHECK(LoadConfigFile(samplePath, "server.cfg", &sample, &w) && w.empty());
    CHECK(sample.chat.rateLimitCount == 5 && sample.chat.rateLimitWindowMs == 5000 && sample.chat.historySize == 20);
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
                "  test_client --parser                       config parser checks only (no server)\n");
    return 2;
}

int main(int argc, char** argv)
{
    RunParserChecks();
    if (argc == 2 && std::string(argv[1]) == "--parser")
    {
        std::printf("passed %d, failed %d\n", g_pass, g_fail);
        return g_fail == 0 ? 0 : 1;
    }
    if (argc != 3 && !(argc == 7 && std::string(argv[3]) == "--limits"))
        return Usage();
    g_pub = std::string("tcp://127.0.0.1:") + argv[1];
    g_router = std::string("tcp://127.0.0.1:") + argv[2];

    if (argc == 7)
        RunLimitsSuite(static_cast<std::uint32_t>(std::stoul(argv[4])), std::stoll(argv[5]),
                       static_cast<std::uint32_t>(std::stoul(argv[6])));
    else
        RunDefaultSuite();

    std::printf("passed %d, failed %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

