// End-to-end test client for the server (S2-S7, S9, S12, T1, T3). Build with build.bat.
// Usage (exit code 0 = all checks passed; run with no arguments for help):
//   test_client.exe <pub port> <router port>
//       Full suite against a server using the default config. About 30 s: the
//       rate-limit window (5 s) and the idle timeout (10 s) are real time.
//   test_client.exe <pub port> <router port> --limits <count> <window_ms> <history>
//       Chat limits against a server started with --config <a cfg with those values>,
//       e.g. limits.cfg here: --limits 2 2000 3
//   test_client.exe <pub port> <router port> --match <cfg> <game cfg>
//       Match loop and gameplay (S6, S7) against a server started with --config <cfg>
//       --game-config <game cfg>, e.g. match.cfg and match_game.cfg here (short phases,
//       test map match.map). About 20 s.
//   test_client.exe --parser
//       Config, map, collision, bullet, account-rule and PBKDF2 checks only (no server). These
//       also run first in every other mode.
// Auth (S14): every server mode logs its clients in first and needs MySQL. Start the server
// with --db-name fps_test (the test database, db/test_schema.sql) and DB credentials in
// config/db.local.cfg. Accounts are new per run (t<6 hex>_<name>) and never deleted (A57).
// Rankings (S18): the match mode also reads its accounts' rankings rows from fps_test
// itself, with the credentials in config/db.local.cfg (never printed; A81).
// The default mode also runs the [S14] auth checks (gate, register, login, kick, logout).
// Runs from any folder. The offline checks read server.cfg, game.cfg and arena.map from the
// current folder, else from next to the exe (build.bat copies them from config\ there).
#include "Bullets.h"
#include "Clock.h"
#include "Collision.h"
#include "Config.h"
#include "AuthRules.h"
#include "Map.h"
#include "Password.h"
#include "Scoring.h"
#include "Text.h"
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
// S18: the test client reads its accounts' rankings rows from fps_test (A81).
#include "mysql.h"

// winerror.h (windows.h) defines ERROR_NOT_AUTHENTICATED as 1244L; the protobuf ErrorCode
// value of the same name is 5 (P8). Drop the macro so the enum value is used (A58).
#ifdef ERROR_NOT_AUTHENTICATED
#undef ERROR_NOT_AUTHENTICATED
#endif
static_assert(fps::ERROR_NOT_AUTHENTICATED == 5, "ErrorCode::ERROR_NOT_AUTHENTICATED must be the protobuf value");
#include <google/protobuf/stubs/logging.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <cstdio>
#include <iterator>
#include <map>
#include <random>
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

// --- S14: test accounts. Every suite logs its clients in first (P8: no request works before).
// Accounts are new per run: ID t<run>_<name>, nickname <name>-<run> (run = 6 random hex digits),
// so runs never collide. They are written to the test database: start the server with
// --db-name fps_test (A57). Nothing is deleted; empty it with
// DELETE FROM fps_test.rankings; DELETE FROM fps_test.accounts; (see db/test_schema.sql).
static std::string g_run;
static const char* const kTestPassword = "test pass #1"; // Spaces and '#' are fine in passwords.
static std::string TestId(const std::string& name) { return "t" + g_run + "_" + name; }
static std::string TestNick(const std::string& name) { return name + "-" + g_run; }
// D23: passwords are 8-64 characters of printable ASCII 0x20-0x7E.
static const std::string kAllSymbols = " !\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~"; // space + 32 symbols
static const std::string kPrintable64 = "Aa0 ~!" + std::string(58, 'z');
static const std::string kBadCharPasswords[] = { // each is 8+ bytes of valid UTF-8, so it parses
    "password\xea\xb0\x80",      // Hangul syllable
    "password\xf0\x9f\x98\x80",  // emoji
    "pass\tword",                // tab
    "pass\x7f" "word",           // DEL
    "caf\xc3\xa9pass",           // U+00E9 (Latin-1 range letter)
};
static std::string Upper(std::string text)
{
    for (char& c : text)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    return text;
}
static Envelope RegisterReq(const std::string& id, const std::string& password, const std::string& nickname)
{
    Envelope e; auto* r = e.mutable_req_register();
    r->set_login_id(id); r->set_password(password); r->set_nickname(nickname); return e;
}
static Envelope LoginReq(const std::string& id, const std::string& password, bool kick = false)
{
    Envelope e; auto* r = e.mutable_req_login();
    r->set_login_id(id); r->set_password(password); r->set_kick_existing(kick); return e;
}
static Envelope Logout() { Envelope e; e.mutable_req_logout(); return e; }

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

    std::string nick; // Nickname of the logged-in test account (= display_name).

    // Registers (if `create`) and logs in the test account `name`. False (with a line) on failure.
    bool LogIn(const std::string& name, bool create = true)
    {
        if (create)
        {
            const Envelope r = Request(RegisterReq(TestId(name), kTestPassword, TestNick(name)));
            if (r.res_register().result() != AUTH_OK)
            {
                std::printf("  register %s: error %d, %s\n", name.c_str(), static_cast<int>(r.error()),
                            AuthResult_Name(r.res_register().result()).c_str());
                return false;
            }
        }
        const Envelope r = Request(LoginReq(TestId(name), kTestPassword));
        if (r.res_login().result() != AUTH_OK)
        {
            std::printf("  login %s: error %d, %s\n", name.c_str(), static_cast<int>(r.error()),
                        AuthResult_Name(r.res_login().result()).c_str());
            return false;
        }
        nick = r.res_login().nickname();
        return nick == TestNick(name);
    }
};

// Logs every client in; on failure the suite cannot run (no DB, or not the test DB).
static bool LogInAll(std::initializer_list<std::pair<Client*, const char*>> clients)
{
    for (const auto& entry : clients)
        if (!entry.first->LogIn(entry.second))
        {
            ++g_fail;
            std::printf("FAIL: cannot log in test accounts. Is MySQL up, config\\db.local.cfg filled in, "
                        "fps_test created (db\\test_schema.sql) and the server started with --db-name fps_test?\n");
            return false;
        }
    return true;
}

static Envelope Ping(std::uint64_t t) { Envelope e; e.mutable_req_ping()->set_client_time_ms(t); return e; }
// P8: no display name; the server uses the logged-in account's nickname.
static Envelope Create(const std::string& room, std::uint32_t maxPlayers)
{
    Envelope e; auto* r = e.mutable_req_create_room();
    r->set_room_name(room); r->set_max_players(maxPlayers); return e;
}
static Envelope Join(std::uint32_t id)
{
    Envelope e; e.mutable_req_join_room()->set_room_id(id); return e;
}
static Envelope Leave() { Envelope e; e.mutable_req_leave_room(); return e; }
static Envelope State(PlayerRole role, std::uint32_t ch)
{
    Envelope e; auto* r = e.mutable_req_set_lobby_state(); r->set_role(role); r->set_character_id(ch); return e;
}
static Envelope List() { Envelope e; e.mutable_req_room_list(); return e; }
static Envelope Chat(const std::string& text) { Envelope e; e.mutable_req_chat()->set_text(text); return e; }
static Envelope RankingReq(std::uint32_t offset, std::uint32_t limit)
{
    Envelope e;
    e.mutable_req_ranking()->set_offset(offset);
    e.mutable_req_ranking()->set_limit(limit);
    return e;
}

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

// --- S14: register, login, gate, kick, logout (D2, D19, A70-A72) ---
static void RunAuthChecks()
{
    std::printf("[S14] auth\n");
    Client x, y, z;
    Sleep(200);
    const std::string pw = kTestPassword;
    Envelope r;

    // Gate (A71): before login only ping, register and login. Others: ERROR_NOT_AUTHENTICATED,
    // same request_id, no payload. Gameplay input is dropped without a reply.
    CHECK(x.Request(Ping(5)).payload_case() == Envelope::kResPing);
    r = x.Request(List());
    CHECK(r.error() == ERROR_NOT_AUTHENTICATED && r.payload_case() == Envelope::PAYLOAD_NOT_SET && r.request_id() == g_nextReq - 1);
    CHECK(x.Request(Create("Nope", 0)).error() == ERROR_NOT_AUTHENTICATED);
    CHECK(x.Request(Join(1)).error() == ERROR_NOT_AUTHENTICATED);
    CHECK(x.Request(Leave()).error() == ERROR_NOT_AUTHENTICATED);
    CHECK(x.Request(State(ROLE_PLAYER, 1)).error() == ERROR_NOT_AUTHENTICATED);
    CHECK(x.Request(Chat("hi")).error() == ERROR_NOT_AUTHENTICATED);
    CHECK(x.Request(Logout()).error() == ERROR_NOT_AUTHENTICATED);
    r = x.Request(RankingReq(0, 0)); // S8: the ranking page needs a login too.
    CHECK(r.error() == ERROR_NOT_AUTHENTICATED && r.payload_case() == Envelope::PAYLOAD_NOT_SET);
    Envelope reload; reload.mutable_req_reload();
    x.SendRaw(reload.SerializeAsString());
    r = x.Request(Ping(6)); // The next reply is the ping's: the reload got none.
    CHECK(r.payload_case() == Envelope::kResPing && r.res_ping().client_time_ms() == 6);
    Envelope noId = RegisterReq(TestId("noid"), pw, TestNick("noid"));
    CHECK(x.Request(noId, false).error() == ERROR_BAD_REQUEST); // request_id 0 is still checked first.

    // Register validation (A72), answered without the DB.
    auto reg = [&](const std::string& id, const std::string& password, const std::string& nickname) {
        return x.Request(RegisterReq(id, password, nickname)).res_register().result();
    };
    const std::string okId = TestId("v"), okNick = TestNick("v");
    CHECK(reg("abc", pw, okNick) == AUTH_INVALID_ID);                 // 3 characters
    CHECK(reg(std::string(17, 'a'), pw, okNick) == AUTH_INVALID_ID);
    CHECK(reg("bad-id" + g_run, pw, okNick) == AUTH_INVALID_ID);      // '-' not allowed
    CHECK(reg("bad id" + g_run, pw, okNick) == AUTH_INVALID_ID);
    CHECK(reg("", pw, okNick) == AUTH_INVALID_ID);
    CHECK(reg(okId, "seven77", okNick) == AUTH_INVALID_PASSWORD);      // 7 characters
    CHECK(reg(okId, std::string(65, 'p'), okNick) == AUTH_INVALID_PASSWORD);
    for (const std::string& bad : kBadCharPasswords)                   // D23: printable ASCII only
        CHECK(reg(okId, bad, okNick) == AUTH_INVALID_PASSWORD);
    CHECK(reg(okId, pw, "") == AUTH_INVALID_NICKNAME);
    CHECK(reg(okId, pw, " \t\x01 ") == AUTH_INVALID_NICKNAME);        // empty after sanitizing
    CHECK(reg(okId, pw, std::string(17, 'n')) == AUTH_INVALID_NICKNAME);
    // Invalid UTF-8 in a proto3 string fails the Envelope parse itself (ERROR_MALFORMED,
    // request_id 0); the server's own UTF-8 check (AUTH_INVALID_NICKNAME) is a second line.
    {
        google::protobuf::LogSilencer quiet; // protobuf logs the bad string on both sides.
        const char* badNicks[] = { "bad\xff", "\xc0\xaf", "\xed\xa0\x80" }; // not UTF-8, overlong, surrogate
        for (const char* bad : badNicks)
        {
            r = x.Request(RegisterReq(okId, pw, bad + g_run));
            CHECK(r.error() == ERROR_MALFORMED && r.request_id() == 0 && r.payload_case() == Envelope::PAYLOAD_NOT_SET);
        }
    }

    // Register OK: the ID is lowercased, the nickname sanitized; 8 and 64 byte passwords.
    const std::string xid = TestId("xavier"), xnick = TestNick("xavier");
    CHECK(reg(Upper(xid), pw, "  " + xnick + "\t") == AUTH_OK);
    CHECK(reg(TestId("p8"), "12345678", TestNick("p8")) == AUTH_OK);
    CHECK(reg(TestId("p64"), std::string(64, '#'), TestNick("p64")) == AUTH_OK);
    CHECK(reg(TestId("sym"), kAllSymbols, TestNick("sym")) == AUTH_OK); // D23: space and every symbol
    CHECK(reg(TestId("p64b"), kPrintable64, TestNick("p64b")) == AUTH_OK);
    const std::string hangul = "\xea\xb0\x80\xeb\x82\x98\xeb\x8b\xa4"; // 3 Hangul syllables, 9 bytes
    CHECK(reg(TestId("ko"), pw, hangul + g_run) == AUTH_OK);         // 15 bytes of UTF-8
    // Unique ID and nickname, ignoring case (D22). Nicknames are accent-sensitive (as_ci).
    CHECK(reg(xid, pw, TestNick("x2")) == AUTH_ID_TAKEN);
    CHECK(reg(Upper(xid), pw, TestNick("x3")) == AUTH_ID_TAKEN);
    CHECK(reg(TestId("x4"), pw, Upper(xnick)) == AUTH_NICKNAME_TAKEN);
    // D25 (R1): MySQL's duplicate message quotes the value, so an ID containing "uq_nickname"
    // must still be reported by its key name (AUTH_ID_TAKEN, not AUTH_NICKNAME_TAKEN).
    const std::string keyLikeId = "uq_nickname" + g_run.substr(0, 5); // 16 characters
    CHECK(reg(keyLikeId, pw, TestNick("uq1")) == AUTH_OK);
    CHECK(reg(keyLikeId, pw, TestNick("uq2")) == AUTH_ID_TAKEN);
    CHECK(reg(TestId("jose"), pw, "jose-" + g_run) == AUTH_OK);
    CHECK(reg(TestId("jose2"), pw, "jos\xc3\xa9-" + g_run) == AUTH_OK); // "josé" differs from "jose"
    CHECK(reg(TestId("jose3"), pw, "JOS\xc3\x89-" + g_run) == AUTH_NICKNAME_TAKEN); // "JOSÉ" = "josé"
    // Registering does not log in.
    CHECK(x.Request(List()).error() == ERROR_NOT_AUTHENTICATED);

    // Login failures. Bad formats are answered without a lookup (A52).
    auto login = [&](Client& client, const std::string& id, const std::string& password, bool kick) {
        return client.Request(LoginReq(id, password, kick)).res_login().result();
    };
    CHECK(login(x, TestId("nobody"), pw, false) == AUTH_BAD_CREDENTIALS);
    CHECK(login(x, xid, "wrong password", false) == AUTH_BAD_CREDENTIALS);
    CHECK(login(x, "x", pw, false) == AUTH_INVALID_ID);
    CHECK(login(x, xid, "short", false) == AUTH_INVALID_PASSWORD);
    for (const std::string& bad : kBadCharPasswords) // D23, answered without a lookup
        CHECK(login(x, xid, bad, false) == AUTH_INVALID_PASSWORD);
    {
        Client w; // Printable passwords log in: 8 characters, all symbols, 64 mixed.
        CHECK(login(w, TestId("p8"), "12345678", false) == AUTH_OK);
        CHECK(w.Request(Logout()).payload_case() == Envelope::kResLogout);
        CHECK(login(w, TestId("sym"), kAllSymbols, false) == AUTH_OK);
        CHECK(w.Request(Logout()).payload_case() == Envelope::kResLogout);
        CHECK(login(w, TestId("p64b"), kPrintable64, false) == AUTH_OK);
        CHECK(w.Request(Logout()).payload_case() == Envelope::kResLogout);
    }
    CHECK(x.Request(List()).error() == ERROR_NOT_AUTHENTICATED);

    // Login OK (ID case does not matter); the reply carries the nickname, never the ID.
    r = x.Request(LoginReq(Upper(xid), pw));
    CHECK(r.res_login().result() == AUTH_OK && r.res_login().nickname() == xnick);
    CHECK(r.SerializeAsString().find(xid) == std::string::npos);
    CHECK(x.Request(List()).payload_case() == Envelope::kResRoomList);
    CHECK(login(x, xid, pw, false) == AUTH_ALREADY_LOGGED_IN);
    CHECK(login(x, TestId("p8"), "12345678", false) == AUTH_ALREADY_LOGGED_IN);
    // Registering while logged in is allowed (A54).
    CHECK(reg(TestId("x5"), pw, TestNick("x5")) == AUTH_OK);

    // z: another account, owns a room; x joins it.
    CHECK(z.LogIn("zed"));
    // D25 (R2): room names are sanitized like chat (control chars -> spaces, trimmed).
    r = z.Request(Create(" \tKick\r\nRoom\x7f ", 0));
    CHECK(r.res_create_room().result() == ROOM_OK && r.res_create_room().room().name() == "Kick  Room");
    const std::uint32_t kickRoom = r.res_create_room().room().room_id();
    {
        bool listed = false;
        const Envelope list = z.Request(List());
        for (const RoomSummary& room : list.res_room_list().rooms())
            listed = listed || (room.room_id() == kickRoom && room.name() == "Kick  Room");
        CHECK(listed);
    }
    const std::string kickTopic = RoomTopic(kickRoom);
    z.Subscribe(kickTopic);
    r = x.Request(Join(kickRoom));
    const std::uint32_t xPlayer = r.res_join_room().your_player_id();
    CHECK(r.res_join_room().result() == ROOM_OK && xPlayer != 0);
    Envelope push;
    CHECK(WaitPush(z, Envelope::kResEnterRoomPush, kickTopic, push) && push.res_enter_room_push().player().display_name() == xnick);
    CHECK(push.SerializeAsString().find(xid) == std::string::npos); // The login ID never reaches others.

    // One request at a time per connection (A55): a second login while the first is with the
    // worker gets ERROR_BAD_REQUEST at once; the first is answered after it.
    {
        Envelope first = LoginReq(xid, pw);
        first.set_request_id(g_nextReq++);
        Envelope second = LoginReq(xid, pw);
        second.set_request_id(g_nextReq++);
        y.SendRaw(first.SerializeAsString());
        y.SendRaw(second.SerializeAsString());
        const Envelope r1 = y.Recv();
        const Envelope r2 = y.Recv();
        CHECK(r1.request_id() == second.request_id() && r1.error() == ERROR_BAD_REQUEST);
        // D19: online on x, so the first login asks instead of logging in.
        CHECK(r2.request_id() == first.request_id() && r2.res_login().result() == AUTH_ALREADY_ONLINE
              && r2.res_login().nickname().empty());
    }
    // A kick needs the right password; a wrong one kicks nobody.
    CHECK(login(y, xid, "wrong password", true) == AUTH_BAD_CREDENTIALS);
    CHECK(z.NoPush());
    CHECK(x.Request(Ping(7)).payload_case() == Envelope::kResPing); // x got nothing but this reply.

    // Kick (D19, A71): y takes over. x leaves the room like ReqLeaveRoom, gets ResKickedPush
    // through ROUTER (request_id 0) and is logged out. y is a new player.
    r = y.Request(LoginReq(xid, pw, true));
    CHECK(r.res_login().result() == AUTH_OK && r.res_login().nickname() == xnick);
    r = x.Recv();
    CHECK(r.payload_case() == Envelope::kResKickedPush && r.request_id() == 0 && r.error() == ERROR_NONE);
    CHECK(WaitPush(z, Envelope::kResLeaveRoomPush, kickTopic, push) && push.res_leave_room_push().player_id() == xPlayer);
    CHECK(x.Request(List()).error() == ERROR_NOT_AUTHENTICATED);
    r = y.Request(Join(kickRoom));
    CHECK(r.res_join_room().result() == ROOM_OK && r.res_join_room().your_player_id() != xPlayer
          && r.res_join_room().room().players_size() == 2);
    CHECK(WaitPush(z, Envelope::kResEnterRoomPush, kickTopic, push) && push.res_enter_room_push().player().display_name() == xnick);

    // Logout: leaves the room (push), then nothing but ping/register/login works.
    r = y.Request(Logout());
    CHECK(r.payload_case() == Envelope::kResLogout && r.error() == ERROR_NONE);
    CHECK(WaitPush(z, Envelope::kResLeaveRoomPush, kickTopic, push));
    CHECK(y.Request(List()).error() == ERROR_NOT_AUTHENTICATED);
    // The account is offline now: a plain login works on any connection; kick_existing with
    // nobody to kick is just a login.
    CHECK(login(x, xid, pw, false) == AUTH_OK);
    CHECK(x.Request(Logout()).payload_case() == Envelope::kResLogout);
    CHECK(login(y, xid, pw, true) == AUTH_OK);
    CHECK(y.Request(Logout()).payload_case() == Envelope::kResLogout);
    CHECK(z.Request(Leave()).res_leave_room().result() == ROOM_OK);
    CHECK(z.Request(Logout()).payload_case() == Envelope::kResLogout);
    z.Unsubscribe(kickTopic);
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

    RunAuthChecks();
    if (!LogInAll({ { &a, "alice" }, { &b, "bob" }, { &c, "carol" } }))
        return;

    std::printf("[S3/S4] rooms\n");
    a.Subscribe("R00000000");
    b.Subscribe("R00000000");
    std::string topic; Envelope push;

    // Validation failures.
    CHECK(a.Request(Create("", 0)).res_create_room().result() == ROOM_INVALID_ROOM_NAME);
    CHECK(a.Request(Create("   ", 0)).res_create_room().result() == ROOM_INVALID_ROOM_NAME);
    CHECK(a.Request(Create("\t\r\n \x01\x7f", 0)).res_create_room().result() == ROOM_INVALID_ROOM_NAME); // D25: empty after sanitizing
    CHECK(a.Request(Create(std::string(33, 'x'), 0)).res_create_room().result() == ROOM_INVALID_ROOM_NAME);
    CHECK(a.Request(Create("Alpha", 17)).res_create_room().result() == ROOM_INVALID_MAX_PLAYERS);
    CHECK(a.NoPush());
    CHECK(c.Request(Join(999)).res_join_room().result() == ROOM_NOT_FOUND);
    CHECK(c.Request(Leave()).res_leave_room().result() == ROOM_NOT_IN_ROOM);
    CHECK(c.Request(State(ROLE_PLAYER, 1)).res_set_lobby_state().result() == ROOM_NOT_IN_ROOM);
    CHECK(c.Request(List()).res_room_list().rooms_size() == 0);

    // A creates "Alpha" with max_players 1.
    Envelope r = a.Request(Create("Alpha", 1));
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
    CHECK(a.Request(Create("Beta", 0)).res_create_room().result() == ROOM_ALREADY_IN_ROOM);

    char roomTopic[16];
    std::snprintf(roomTopic, sizeof roomTopic, "R%08x", roomId);
    a.Subscribe(roomTopic);
    b.Subscribe(roomTopic);

    // B joins.
    r = b.Request(Join(roomId));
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
          && push.res_enter_room_push().player().display_name() == b.nick);
    CHECK(a.Push(topic, push) && topic == "R00000000" && push.res_room_list_push().rooms(0).member_count() == 2);
    CHECK(b.Request(Join(roomId)).res_join_room().result() == ROOM_ALREADY_IN_ROOM);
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
    CHECK(c.Request(Join(roomId)).res_join_room().result() == ROOM_NOT_FOUND);

    // Ids are not reused: a new room gets a new id; the same connection keeps its player id.
    r = a.Request(Create("Gamma", 0));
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

    r = a.Request(Create("Chat", 0));
    const std::uint32_t chatRoom = r.res_create_room().room().room_id();
    const std::string chatTopic = RoomTopic(chatRoom);
    a.Subscribe(chatTopic);
    b.Subscribe(chatTopic);
    r = b.Request(Join(chatRoom));
    CHECK(r.res_join_room().result() == ROOM_OK && r.res_join_room().recent_chat_size() == 0);
    Drain(a); Drain(b);

    // OK: the reply carries the stored message; both members (incl. the sender) get the push.
    r = a.Request(Chat("  hello  "));
    CHECK(r.res_chat().result() == CHAT_OK);
    CHECK(r.res_chat().message().seq() == 1 && r.res_chat().message().text() == "hello");
    CHECK(r.res_chat().message().player_id() == aliceId && r.res_chat().message().display_name() == a.nick);
    CHECK(r.res_chat().message().sent_at_ms() > 0);
    CHECK(WaitPush(a, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().room_id() == chatRoom
          && push.res_chat_push().message().seq() == 1 && push.res_chat_push().message().text() == "hello");
    CHECK(WaitPush(b, Envelope::kResChatPush, chatTopic, push) && push.res_chat_push().message().seq() == 1
          && push.res_chat_push().message().player_id() == aliceId);

    // Seq increases per room, across senders; pushes arrive in seq order.
    r = b.Request(Chat("hi alice"));
    CHECK(r.res_chat().result() == CHAT_OK && r.res_chat().message().seq() == 2
          && r.res_chat().message().display_name() == b.nick);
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
    r = c.Request(Join(chatRoom));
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
    CHECK(c.Request(Join(chatRoom)).res_join_room().result() == ROOM_OK);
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
            CHECK(extras.back()->LogIn("extra" + std::to_string(i)));
            CHECK(extras.back()->Request(Join(chatRoom)).res_join_room().result() == ROOM_OK);
        }
        bool allOk = true;
        for (auto& extra : extras)
            for (int i = 0; i < 5; ++i)
                allOk = extra->Request(Chat("fill")).res_chat().result() == CHAT_OK && allOk;
        CHECK(allOk); // seq 14..38
        CHECK(c.Request(Leave()).res_leave_room().result() == ROOM_OK);
        r = c.Request(Join(chatRoom));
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
    CHECK(c.Request(Join(chatRoom)).res_join_room().result() == ROOM_NOT_FOUND);
    CHECK(c.Request(Chat("anyone?")).res_chat().result() == CHAT_NOT_IN_ROOM);
    r = a.Request(Create("Chat", 0));
    const std::uint32_t chatRoom2 = r.res_create_room().room().room_id();
    CHECK(chatRoom2 != chatRoom);
    r = b.Request(Join(chatRoom2));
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
        CHECK(d.LogIn("dave"));
        r = d.Request(Create("Ghost", 0));
        const std::uint32_t ghostRoom = r.res_create_room().room().room_id();
        const std::uint32_t daveId = r.res_create_room().your_player_id();
        const auto daveLastSeen = std::chrono::steady_clock::now();
        const std::string ghostTopic = RoomTopic(ghostRoom);
        a.Subscribe(ghostTopic);
        a.Subscribe("R00000000");
        CHECK(a.Request(Join(ghostRoom)).res_join_room().result() == ROOM_OK);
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
        // Dave's session was freed and logged out (S14, A71): requests need a login again. The
        // account is offline, so the login needs no kick, and it gets a new player id.
        r = d.Request(Chat("am I here?"));
        CHECK(r.error() == ERROR_NOT_AUTHENTICATED && r.payload_case() == Envelope::PAYLOAD_NOT_SET);
        CHECK(d.LogIn("dave", false));
        CHECK(d.Request(Chat("am I here?")).res_chat().result() == CHAT_NOT_IN_ROOM);
        r = d.Request(Create("Ghost2", 0));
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

// Parses `text` as server.cfg (Parse) or game.cfg (ParseGame) content (S16, A74).
static ServerConfig Parse(const std::string& text, std::vector<std::string>* warnings,
                          ConfigFile file = ConfigFile::Server)
{
    ServerConfig config;
    std::istringstream in(text);
    ParseConfig(in, "test.cfg", file, &config, warnings);
    return config;
}

static ServerConfig ParseGame(const std::string& text, std::vector<std::string>* warnings)
{
    return Parse(text, warnings, ConfigFile::Game);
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
    CHECK(!LoadConfigFile(L"no_such_dir\\no_such.cfg", "no_such.cfg", ConfigFile::Server, &missing, &w) && w.empty()
          && missing.chat.historySize == 9);

    // S16 (A74): game.* and character.* keys belong in game.cfg, everything else in
    // server.cfg. A key in the wrong file warns and is ignored; valid lines still apply.
    w.clear();
    c = Parse("chat.history_size = 4\ngame.tick_hz = 5\ncharacter.1.damage = 1\ngame.colour = red\n", &w);
    CHECK(w.size() == 3 && c.chat.historySize == 4 && c.game.tickHz == 30 && c.game.characters[0].damage == 20);
    CHECK(w.size() == 3 && w[0] == "test.cfg:2: 'game.tick_hz' belongs in game.cfg, ignored"
          && w[1] == "test.cfg:3: 'character.1.damage' belongs in game.cfg, ignored"
          && w[2].find("unknown key 'game.colour'") != std::string::npos);
    w.clear();
    c = ParseGame("game.tick_hz = 5\nchat.history_size = 4\nmatch.ongoing_ms = 1000\nlog.level = debug\n"
                  "db.password = x\nsession.max_offline_ms = 20000\ncharacter.1.damage = 1\n", &w);
    CHECK(w.size() == 5 && c.game.tickHz == 5 && c.game.characters[0].damage == 1 && c.chat.historySize == 20
          && c.match.ongoingMs == 180000 && c.log.level == "info" && c.db.password.empty() && c.session.maxOfflineMs == 10000);
    CHECK(w.size() == 5 && w[0] == "test.cfg:2: 'chat.history_size' belongs in server.cfg, ignored"
          && w[3].find("test.cfg:5: 'db.password' belongs in server.cfg") == 0
          && w[4].find("test.cfg:6:") == 0);

    // The sample configs (build.bat copies config\server.cfg and config\game.cfg next to
    // this exe) parse cleanly as their own kind and match the defaults.
    w.clear();
    ServerConfig sample;
    const std::wstring samplePath = FindNextToExe(L"server.cfg");
    std::printf("  sample config: %ls\n", samplePath.c_str());
    CHECK(LoadConfigFile(samplePath, "server.cfg", ConfigFile::Server, &sample, &w) && w.empty());
    CHECK(sample.chat.rateLimitCount == 5 && sample.chat.rateLimitWindowMs == 5000 && sample.chat.historySize == 20);
    const std::wstring gameSamplePath = FindNextToExe(L"game.cfg");
    std::printf("  sample game config: %ls\n", gameSamplePath.c_str());
    CHECK(LoadConfigFile(gameSamplePath, "game.cfg", ConfigFile::Game, &sample, &w) && w.empty());
    for (const ConfigFile file : { ConfigFile::Server, ConfigFile::Game })
        CHECK(DescribeConfig(sample, file) == DescribeConfig(ServerConfig(), file)); // Every setting, incl. characters.
    // Each sample holds only its own kind of key: read as the other kind, every line warns.
    ServerConfig crossed;
    w.clear();
    CHECK(LoadConfigFile(samplePath, "server.cfg", ConfigFile::Game, &crossed, &w) && w.size() == 12
          && DescribeConfig(crossed, ConfigFile::Server) == DescribeConfig(ServerConfig(), ConfigFile::Server));
    w.clear();
    CHECK(LoadConfigFile(gameSamplePath, "game.cfg", ConfigFile::Server, &crossed, &w)
          && w.size() == DescribeConfig(ServerConfig(), ConfigFile::Game).size()
          && DescribeConfig(crossed, ConfigFile::Game) == DescribeConfig(ServerConfig(), ConfigFile::Game));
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

    // Numbers, text (spaces inside are kept), character keys. Match keys are in server.cfg,
    // game and character keys in game.cfg (A74).
    std::vector<std::string> w;
    ServerConfig c = Parse("match.starting_ms = 1500\n", &w);
    CHECK(w.empty() && c.match.startingMs == 1500);
    c = ParseGame("game.bullet_speed = 12.5\ngame.bullet_radius=.25\n"
                  "game.map_file = maps/test arena.map  # comment\ncharacter.2.name = Big Cube\n"
                  "character.3.move_speed = 7\ncharacter.1.damage = 0\ngame.respawn_ms = 2500\n", &w);
    CHECK(w.empty());
    CHECK(c.game.bulletSpeed == 12.5 && c.game.bulletRadius == 0.25
          && c.game.mapFile == "maps/test arena.map" && c.game.respawnMs == 2500);
    CHECK(c.game.characters[1].name == "Big Cube" && c.game.characters[2].moveSpeed == 7.0 && c.game.characters[0].damage == 0);

    // Bad values keep their defaults, one warning each.
    w.clear();
    c = ParseGame("game.bullet_speed = -1\ngame.bullet_speed = 1e3\ngame.bullet_speed = 1.2.3\ngame.bullet_speed = .\n"
                  "game.bullet_speed = 1001\ngame.bullet_radius = 0\ncharacter.1.name =\ncharacter.1.name = 12345678901234567\n"
                  "character.4.name = Ghost\ngame.tick_hz = 0\ncharacter.2.max_hp = 1.5\n", &w);
    CHECK(w.size() == 11);
    CHECK(c.game.bulletSpeed == 25.0 && c.game.bulletRadius == 0.1 && c.game.characters[0].name == "Capsule"
          && c.game.tickHz == 30 && c.game.characters[1].maxHp == 150);
    CHECK(w.size() == 11 && w[0].find("expected a number 0.1-1000") != std::string::npos
          && w[6].find("expected text of 1-16 bytes") != std::string::npos
          && w[8].find("unknown key 'character.4.name'") != std::string::npos
          && w[10].find("test.cfg:11:") == 0);
    w.clear();
    c = Parse("match.ongoing_ms = 99\n", &w);
    CHECK(w.size() == 1 && c.match.ongoingMs == 180000);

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

    // S13: db settings. Defaults; db.password is raw ('#' kept) and never printed (A51).
    CHECK(d.db.host == "127.0.0.1" && d.db.port == 3306 && d.db.user.empty() && d.db.password.empty() && d.db.name == "fps");
    w.clear();
    c = Parse("db.host = db.example  # comment\ndb.port = 3307\ndb.user = game\ndb.password =  p#ss word # not a comment  \n"
              "db.name = fps_test\n# db.password = commented out\n", &w);
    CHECK(w.empty() && c.db.host == "db.example" && c.db.port == 3307 && c.db.user == "game"
          && c.db.password == "p#ss word # not a comment" && c.db.name == "fps_test");
    bool hidden = true, shown = false;
    for (const std::string& line : DescribeConfig(c, ConfigFile::Server))
    {
        hidden = hidden && line.find("p#ss") == std::string::npos;
        shown = shown || line == "db.password = (set)";
    }
    CHECK(hidden && shown);
    bool empty = false;
    for (const std::string& line : DescribeConfig(d, ConfigFile::Server))
        empty = empty || line == "db.password = (empty)";
    CHECK(empty);
    w.clear();
    c = Parse("db.port = 0\ndb.port = 65536\ndb.name =\ndb.host =\ndb.password = " + std::string(257, 's') + "\n", &w);
    CHECK(w.size() == 5 && c.db.port == 3306 && c.db.name == "fps" && c.db.host == "127.0.0.1" && c.db.password.empty());
    CHECK(w.size() == 5 && w[4].find("(hidden)") != std::string::npos && w[4].find("sss") == std::string::npos);
    w.clear();
    c = Parse("db.password = first\ndb.password =\n", &w); // A later empty value wins.
    CHECK(w.empty() && c.db.password.empty());

    // S17: score points (game.cfg, A75): integers 0-100000; the key fixes the sign.
    CHECK(d.game.killPoints == 10 && d.game.deathPoints == 5);
    w.clear();
    c = ParseGame("game.kill_points = 0\ngame.death_points = 100000\n", &w);
    CHECK(w.empty() && c.game.killPoints == 0 && c.game.deathPoints == 100000);
    w.clear();
    c = ParseGame("game.kill_points = -1\ngame.kill_points = 100001\ngame.death_points = 2.5\ngame.death_points = -5\n", &w);
    CHECK(w.size() == 4 && c.game.killPoints == 10 && c.game.deathPoints == 5);
    CHECK(w.size() == 4 && w[0].find("expected an integer 0-100000") != std::string::npos);
    w.clear();
    c = Parse("game.kill_points = 50\n", &w);
    CHECK(w.size() == 1 && w[0].find("belongs in game.cfg") != std::string::npos && c.game.killPoints == 10);

    // Every setting is printed at startup, each with its own file (S16): server.cfg has
    // log 2, db 5, chat 3, match 3, session 1; game.cfg has game 9 (S17: + 2 points) and 7
    // per character.
    CHECK(DescribeConfig(d, ConfigFile::Server).size() == 14);
    CHECK(DescribeConfig(d, ConfigFile::Game).size() == 9 + 7 * kCharacterCount);
    bool split = true;
    for (const std::string& line : DescribeConfig(d, ConfigFile::Server))
        split = split && line.compare(0, 5, "game.") != 0 && line.compare(0, 10, "character.") != 0;
    for (const std::string& line : DescribeConfig(d, ConfigFile::Game))
        split = split && (line.compare(0, 5, "game.") == 0 || line.compare(0, 10, "character.") == 0);
    CHECK(split);

    // Every setting has a file (A87): a row whose key prefix FileOf does not list would be
    // ConfigFile::Invalid and could never be set from any file.
    const std::vector<std::string> unassigned = DescribeConfig(d, ConfigFile::Invalid);
    for (const std::string& line : unassigned)
        std::printf("  setting without a config file: %s\n", line.c_str());
    CHECK(unassigned.empty());
    CHECK(std::string(ConfigFileName(ConfigFile::Server)) == "server.cfg"
          && std::string(ConfigFileName(ConfigFile::Game)) == "game.cfg"
          && std::string(ConfigFileName(ConfigFile::Invalid)) == "no config file");
}

// --- S17: ranking score rules (no server needed) ---

static void RunScoringChecks()
{
    std::printf("[S17] scoring rules\n");
    const ScoreRules rules; // The game.cfg defaults: +10 per kill, -5 per death.
    CHECK(rules.killPoints == 10 && rules.deathPoints == 5);

    // A kill: the victim loses death points and gains a death, the killer gains points and a kill.
    ScoreBook book;
    ScoreDeath(rules, 1, 2, &book);
    const ScoreDelta* victim = book.Find(1);
    const ScoreDelta* killer = book.Find(2);
    CHECK(book.Size() == 2 && victim && victim->score == -5 && victim->kills == 0 && victim->deaths == 1);
    CHECK(killer && killer->score == 10 && killer->kills == 1 && killer->deaths == 0);
    // A death without a killer (falling) still costs points (A76).
    ScoreDeath(rules, 1, 0, &book);
    CHECK(book.Size() == 2 && book.Find(1)->score == -10 && book.Find(1)->deaths == 2 && book.Find(1)->kills == 0);
    // No floor: below zero.
    ScoreBook negative;
    for (int i = 0; i < 3; ++i)
        ScoreDeath(rules, 7, 0, &negative);
    CHECK(negative.Size() == 1 && negative.Find(7)->score == -15 && negative.Find(7)->deaths == 3);
    // An old bullet of the same account hitting its new session (kicked, logged in again): a
    // death, no kill (A80).
    ScoreBook self;
    ScoreDeath(rules, 3, 3, &self);
    CHECK(self.Size() == 1 && self.Find(3)->score == -5 && self.Find(3)->kills == 0 && self.Find(3)->deaths == 1);
    // Account 0 (no account) is never scored.
    ScoreBook none;
    ScoreDeath(rules, 0, 0, &none);
    CHECK(none.Empty());
    ScoreDeath(rules, 0, 4, &none);
    CHECK(none.Size() == 1 && none.Find(4)->score == 10 && none.Find(4)->kills == 1);
    // Points come from game.cfg; zero kill points still count the kill.
    ScoreRules custom;
    custom.killPoints = 0;
    custom.deathPoints = 100000;
    ScoreBook big;
    ScoreDeath(custom, 5, 6, &big);
    CHECK(big.Find(5)->score == -100000 && big.Find(6)->score == 0 && big.Find(6)->kills == 1);
    // Merging adds per account (the ranking worker merges deltas while the DB is down).
    ScoreBook merged;
    merged.Merge(book);
    merged.Merge(negative);
    merged.Merge(book);
    CHECK(merged.Size() == 3 && merged.Find(1)->score == -20 && merged.Find(1)->deaths == 4
          && merged.Find(2)->score == 20 && merged.Find(2)->kills == 2 && merged.Find(7)->score == -15);
    merged.Add(9, ScoreDelta()); // A zero delta adds no entry.
    CHECK(merged.Size() == 3 && merged.Find(9) == nullptr);
}

// --- S18: writing pending scores with retries (no server needed) ---

static std::vector<fps::RankingRow> RowsWithScores(std::initializer_list<std::int32_t> scores)
{
    std::vector<fps::RankingRow> rows;
    for (std::int32_t score : scores)
    {
        fps::RankingRow row;
        row.score = score;
        rows.push_back(row);
    }
    return rows;
}

static bool RanksAre(const std::vector<fps::RankingRow>& rows, std::initializer_list<std::uint32_t> ranks)
{
    if (rows.size() != ranks.size())
        return false;
    std::size_t i = 0;
    for (std::uint32_t rank : ranks)
        if (rows[i++].rank != rank)
            return false;
    return true;
}

// S8 (A78, A88): page size and shared ranks, without a server.
static void RunRankChecks()
{
    std::printf("[S8] ranking page ranks and limits\n");
    CHECK(RankingPageLimit(0) == 50 && RankingPageLimit(1) == 1 && RankingPageLimit(50) == 50
          && RankingPageLimit(51) == 50 && RankingPageLimit(4000000000u) == 50);

    // A78's example: 30, 20, 20, 10 -> 1, 2, 2, 4.
    std::vector<fps::RankingRow> rows = RowsWithScores({ 30, 20, 20, 10 });
    AssignRanks(&rows, 0, 0);
    CHECK(RanksAre(rows, { 1, 2, 2, 4 }));
    // A page that starts inside a tie: the whole order is 30, 20, 20, | 20, 20, 10, 10, 5 (offset 3).
    // One account (30) is above the first row, so it is rank 2 like the two 20s before the page.
    rows = RowsWithScores({ 20, 20, 10, 10, 5 });
    AssignRanks(&rows, 3, 1);
    CHECK(RanksAre(rows, { 2, 2, 6, 6, 8 }));
    // Negative scores and a page where all are tied.
    rows = RowsWithScores({ -3, -6, -6 });
    AssignRanks(&rows, 0, 0);
    CHECK(RanksAre(rows, { 1, 2, 2 }));
    rows = RowsWithScores({ 0, 0, 0 });
    AssignRanks(&rows, 7, 2);
    CHECK(RanksAre(rows, { 3, 3, 3 }));
    rows.clear();
    AssignRanks(&rows, 5, 0);
    CHECK(rows.empty());
}

static void RunFlushChecks()
{
    std::printf("[S18] pending score writes\n");
    const ScoreRules rules;
    ScoreBook pending;
    ScoreDeath(rules, 10, 11, &pending); // 10: -5/0/1, 11: +10/1/0
    ScoreDeath(rules, 12, 0, &pending);  // 12: -5/0/1

    // A fake table: what reached the DB per account. `down` makes every write fail.
    std::map<std::uint32_t, ScoreDelta> stored;
    bool down = true;
    int calls = 0;
    auto write = [&](std::uint32_t accountId, const ScoreDelta& delta) {
        ++calls;
        if (accountId == 99)
            return ScoreWrite::Drop; // e.g. the account was deleted
        if (down)
            return ScoreWrite::Retry;
        stored[accountId].score += delta.score;
        stored[accountId].kills += delta.kills;
        stored[accountId].deaths += delta.deaths;
        return ScoreWrite::Ok;
    };

    // DB down: the first write fails, nothing is removed, nothing more is tried.
    FlushStats stats = FlushScores(&pending, write);
    CHECK(stats.written == 0 && stats.dropped == 0 && calls == 1 && pending.Size() == 3 && stored.empty());
    // New deaths while down merge into the waiting deltas (one entry per account).
    ScoreBook later;
    ScoreDeath(rules, 11, 10, &later);   // 11 dies to 10
    ScoreDeath(rules, 11, 0, &later);    // and falls
    later.Add(99, ScoreDelta{ 4, 1, 0 }); // an account that no longer exists
    pending.Merge(later);
    CHECK(pending.Size() == 4 && pending.Find(10)->score == 5 && pending.Find(10)->kills == 1
          && pending.Find(11)->score == 0 && pending.Find(11)->kills == 1 && pending.Find(11)->deaths == 2);
    // DB back: everything is written once, with the merged totals; the dropped one is gone too.
    down = false;
    calls = 0;
    stats = FlushScores(&pending, write);
    CHECK(stats.written == 3 && stats.dropped == 1 && calls == 4 && pending.Empty());
    CHECK(stored[10].score == 5 && stored[10].kills == 1 && stored[10].deaths == 1);
    CHECK(stored[11].score == 0 && stored[11].kills == 1 && stored[11].deaths == 2);
    CHECK(stored[12].score == -5 && stored[12].deaths == 1 && stored.count(99) == 0);
    // A failure in the middle keeps the failed entry and the rest, in account order.
    ScoreBook partial;
    for (std::uint32_t id = 1; id <= 4; ++id)
        partial.Add(id, ScoreDelta{ -1, 0, 1 });
    int left = 2;
    stats = FlushScores(&partial, [&](std::uint32_t, const ScoreDelta&) { return left-- > 0 ? ScoreWrite::Ok : ScoreWrite::Retry; });
    CHECK(stats.written == 2 && partial.Size() == 2 && partial.Find(3) != nullptr && partial.Find(4) != nullptr);
    // An empty book writes nothing.
    ScoreBook empty;
    calls = 0;
    stats = FlushScores(&empty, write);
    CHECK(stats.written == 0 && calls == 0);
}

// --- S13/S14: account rules, UTF-8, PBKDF2 (no server needed) ---

static std::string Hex(const unsigned char* bytes, std::size_t count)
{
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < count; ++i)
    {
        out += digits[bytes[i] >> 4];
        out += digits[bytes[i] & 0x0F];
    }
    return out;
}

static void RunAuthRuleChecks()
{
    std::printf("[S13/S14] account rules and hashing\n");
    std::string out;
    // Login IDs (A72): 4-16 of a-z 0-9 _, lowercased first.
    CHECK(auth::NormalizeLoginId("Abc_09", &out) && out == "abc_09");
    CHECK(auth::NormalizeLoginId("abcd", &out) && auth::NormalizeLoginId(std::string(16, 'z'), &out));
    const char* badIds[] = { "", "abc", "abc-d", "abc d", "abc.d", "\xc3\xa9t\xc3\xa9", "abcd\n" };
    bool allBad = true;
    for (const char* id : badIds)
        allBad = allBad && !auth::NormalizeLoginId(id, &out);
    CHECK(allBad && !auth::NormalizeLoginId(std::string(17, 'a'), &out));
    // Passwords (D23): 8-64 characters of printable ASCII 0x20-0x7E.
    CHECK(auth::ValidPassword("12345678") && auth::ValidPassword(std::string(64, '~')) && auth::ValidPassword(std::string(8, ' ')));
    CHECK(auth::ValidPassword(kAllSymbols) && kAllSymbols.size() == 33 && auth::ValidPassword(kPrintable64) && kPrintable64.size() == 64);
    CHECK(!auth::ValidPassword(std::string(64, '\0')) && !auth::ValidPassword("p\xc3\xa4ss w#rd") && !auth::ValidPassword("1234567\x1f"));
    {
        bool allBadRejected = true;
        for (const std::string& bad : kBadCharPasswords)
            allBadRejected = allBadRejected && !auth::ValidPassword(bad);
        CHECK(allBadRejected);
    }
    CHECK(!auth::ValidPassword("1234567") && !auth::ValidPassword(std::string(65, 'x')) && !auth::ValidPassword(""));
    // Nicknames: sanitized like chat, then 1-16 bytes of valid UTF-8.
    CHECK(auth::NormalizeNickname("  a\tb\x01" "c  ", &out) && out == "a b c");
    CHECK(auth::NormalizeNickname(std::string(16, 'n'), &out) && !auth::NormalizeNickname(std::string(17, 'n'), &out));
    CHECK(auth::NormalizeNickname("\xea\xb0\x80\xea\xb0\x80\xea\xb0\x80\xea\xb0\x80\xea\xb0\x80x", &out)); // 16 bytes
    CHECK(!auth::NormalizeNickname("\xea\xb0\x80\xea\xb0\x80\xea\xb0\x80\xea\xb0\x80\xea\xb0\x80xy", &out)); // 17
    CHECK(!auth::NormalizeNickname("", &out) && !auth::NormalizeNickname(" \t\r\n\x7f ", &out));
    // UTF-8 (strict).
    CHECK(text::IsValidUtf8("") && text::IsValidUtf8("plain") && text::IsValidUtf8("\xc3\xa9\xea\xb0\x80\xf0\x9f\x98\x80"));
    CHECK(text::IsValidUtf8("\xf4\x8f\xbf\xbf")); // U+10FFFF
    const char* badUtf8[] = { "\x80", "\xc3", "\xc0\x80", "\xc1\xbf", "\xe0\x80\x80", "\xed\xa0\x80", "\xf0\x80\x80\x80",
                              "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xff", "a\xe2\x82", "\xe2\x28\xa1" };
    bool allInvalid = true;
    for (const char* bytes : badUtf8)
        allInvalid = allInvalid && !text::IsValidUtf8(bytes);
    CHECK(allInvalid);
    CHECK(text::Sanitize("\x01 x \x7f") == "x" && text::Sanitize("   ").empty());

    // PBKDF2-HMAC-SHA256 known answers (RFC 7914 section 11 and the common "password"/"salt" set).
    unsigned char key[64];
    const unsigned char* salt = reinterpret_cast<const unsigned char*>("salt");
    CHECK(password::DeriveKey("password", salt, 4, 1, key, 32)
          && Hex(key, 32) == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
    CHECK(password::DeriveKey("password", salt, 4, 4096, key, 32)
          && Hex(key, 32) == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
    CHECK(password::DeriveKey("passwd", salt, 4, 1, key, 64)
          && Hex(key, 64) == "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
                             "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
    CHECK(!password::DeriveKey("password", salt, 4, 0, key, 32)); // 0 iterations is refused.
    // Salts are random; equality is exact.
    unsigned char s1[password::kSaltBytes], s2[password::kSaltBytes];
    CHECK(password::RandomBytes(s1, sizeof s1) && password::RandomBytes(s2, sizeof s2) && !password::ConstantTimeEqual(s1, s2, sizeof s1));
    CHECK(password::ConstantTimeEqual(s1, s1, sizeof s1));
    // Cost of one hash at the stored iteration count (A73): the worker does one or two per request.
    const auto start = std::chrono::steady_clock::now();
    CHECK(password::DeriveKey("password", s1, sizeof s1, password::kIterations, key, password::kHashBytes));
    std::printf("  PBKDF2 %u iterations: %lld ms\n", password::kIterations, MsSince(start));
    std::string secret = "secret";
    password::Wipe(secret);
    CHECK(secret.empty());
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

// --- S18: rankings rows in fps_test, read with the test client's own connection (A81) ---

static MYSQL* g_db = nullptr;

// Connects to fps_test with the host, port, user and password of config\db.local.cfg (found
// from the current folder or the exe: ..\..\config\). The password is never printed.
static bool OpenTestDb()
{
    if (g_db != nullptr)
        return true;
    std::wstring path = L"..\\..\\config\\db.local.cfg";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        path = FindNextToExe(L"..\\..\\config\\db.local.cfg");
    ServerConfig cfg;
    std::vector<std::string> warnings;
    if (!LoadConfigFile(path, "db.local.cfg", ConfigFile::Server, &cfg, &warnings))
    {
        std::printf("  cannot read %ls (DB credentials)\n", path.c_str());
        return false;
    }
    g_db = mysql_init(nullptr);
    const unsigned int timeoutS = 5;
    mysql_options(g_db, MYSQL_SET_CHARSET_NAME, "utf8mb4");
    mysql_options(g_db, MYSQL_OPT_CONNECT_TIMEOUT, &timeoutS);
    if (mysql_real_connect(g_db, cfg.db.host.c_str(), cfg.db.user.c_str(), cfg.db.password.c_str(), "fps_test",
                           cfg.db.port, nullptr, 0) == nullptr)
    {
        std::printf("  cannot connect to fps_test: %u %s\n", mysql_errno(g_db), mysql_error(g_db));
        mysql_close(g_db);
        g_db = nullptr;
        return false;
    }
    return true;
}

struct DbRankingRow
{
    long long score = 0, kills = 0, deaths = 0;
};

// 1 = row found, 0 = no row, -1 = error (printed).
static int ReadRanking(const std::string& loginId, DbRankingRow* out)
{
    static const char* const kSql =
        "SELECT r.score, r.kills, r.deaths FROM rankings r JOIN accounts a ON a.account_id = r.account_id "
        "WHERE a.login_id = ?";
    MYSQL_STMT* stmt = mysql_stmt_init(g_db);
    MYSQL_BIND param[1] = {}, result[3] = {};
    unsigned long idLength = static_cast<unsigned long>(loginId.size());
    param[0].buffer_type = MYSQL_TYPE_STRING;
    param[0].buffer = const_cast<char*>(loginId.data());
    param[0].buffer_length = idLength;
    param[0].length = &idLength;
    long long* fields[3] = { &out->score, &out->kills, &out->deaths };
    for (int i = 0; i < 3; ++i)
    {
        result[i].buffer_type = MYSQL_TYPE_LONGLONG;
        result[i].buffer = fields[i];
    }
    int found = -1;
    if (stmt != nullptr && mysql_stmt_prepare(stmt, kSql, static_cast<unsigned long>(std::strlen(kSql))) == 0
        && mysql_stmt_bind_param(stmt, param) == 0 && mysql_stmt_execute(stmt) == 0
        && mysql_stmt_bind_result(stmt, result) == 0)
    {
        const int fetched = mysql_stmt_fetch(stmt);
        found = fetched == 0 ? 1 : fetched == MYSQL_NO_DATA ? 0 : -1;
    }
    if (found < 0)
        std::printf("  rankings query failed: %s\n", stmt != nullptr ? mysql_stmt_error(stmt) : "mysql_stmt_init");
    if (stmt != nullptr)
        mysql_stmt_close(stmt);
    return found;
}

// Waits up to timeoutMs for the account's row to equal the expected totals (the server
// writes on its own thread, a moment after each death). expectRow false: no row at all.
static bool RankingIs(const std::string& name, bool expectRow, long long score, long long kills, long long deaths,
                      int timeoutMs = 3000)
{
    const auto start = std::chrono::steady_clock::now();
    DbRankingRow row;
    int found = -1;
    for (;;)
    {
        row = DbRankingRow();
        found = ReadRanking(TestId(name), &row);
        const bool match = expectRow ? found == 1 && row.score == score && row.kills == kills && row.deaths == deaths
                                     : found == 0;
        if (match)
            return true;
        if (found < 0 || MsSince(start) >= timeoutMs)
            break;
        Sleep(100);
    }
    std::printf("  rankings %s: %s score %lld kills %lld deaths %lld; expected %s %lld/%lld/%lld\n", name.c_str(),
                found == 1 ? "row" : found == 0 ? "no row" : "error", row.score, row.kills, row.deaths,
                expectRow ? "row" : "no row", score, kills, deaths);
    return false;
}

// One BIGINT from fps_test: `sql` returns one row with one number; params are BIGINT
// (numbers) or one string (`text`, bound after them). -1 on error (printed).
static long long DbNumber(const char* sql, std::initializer_list<long long> numbers, const std::string* text = nullptr)
{
    MYSQL_STMT* stmt = mysql_stmt_init(g_db);
    std::vector<long long> values(numbers);
    std::vector<MYSQL_BIND> params(values.size() + (text != nullptr ? 1 : 0));
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        std::memset(&params[i], 0, sizeof params[i]);
        params[i].buffer_type = MYSQL_TYPE_LONGLONG;
        params[i].buffer = &values[i];
    }
    unsigned long textLength = text != nullptr ? static_cast<unsigned long>(text->size()) : 0;
    if (text != nullptr)
    {
        MYSQL_BIND& p = params.back();
        std::memset(&p, 0, sizeof p);
        p.buffer_type = MYSQL_TYPE_STRING;
        p.buffer = const_cast<char*>(text->data());
        p.buffer_length = textLength;
        p.length = &textLength;
    }
    long long value = -1;
    MYSQL_BIND result[1] = {};
    result[0].buffer_type = MYSQL_TYPE_LONGLONG;
    result[0].buffer = &value;
    bool ok = stmt != nullptr && mysql_stmt_prepare(stmt, sql, static_cast<unsigned long>(std::strlen(sql))) == 0
              && (params.empty() || mysql_stmt_bind_param(stmt, params.data()) == 0) && mysql_stmt_execute(stmt) == 0
              && mysql_stmt_bind_result(stmt, result) == 0 && mysql_stmt_fetch(stmt) == 0;
    if (!ok)
    {
        std::printf("  query failed (%s): %s\n", sql, stmt != nullptr ? mysql_stmt_error(stmt) : "mysql_stmt_init");
        value = -1;
    }
    if (stmt != nullptr)
        mysql_stmt_close(stmt);
    return value;
}

// The page rules (A78) on one ResRanking: score desc; a tie copies the rank above; a new
// score is at its own position (offset + i + 1); the first rank is 1 + accounts with a
// higher score (read from fps_test). Prints the first broken rule.
static bool PageRulesHold(const ResRanking& res)
{
    for (int i = 0; i < res.entries_size(); ++i)
    {
        const RankingEntry& entry = res.entries(i);
        std::uint32_t expected = 0;
        if (i == 0)
            expected = static_cast<std::uint32_t>(
                1 + DbNumber("SELECT COUNT(*) FROM rankings WHERE score > ?", { entry.score() }));
        else if (entry.score() > res.entries(i - 1).score())
        {
            std::printf("  page: entry %d score %d above %d\n", i, entry.score(), res.entries(i - 1).score());
            return false;
        }
        else if (entry.score() == res.entries(i - 1).score())
            expected = res.entries(i - 1).rank();
        else
            expected = res.offset() + static_cast<std::uint32_t>(i) + 1;
        if (entry.rank() != expected)
        {
            std::printf("  page: entry %d (score %d) rank %u, expected %u\n", i, entry.score(), entry.rank(), expected);
            return false;
        }
    }
    return true;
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

static void RunMatchSuite(const std::string& cfgArg, const std::string& gameCfgArg)
{
    const std::wstring cfgPath(cfgArg.begin(), cfgArg.end()); // ASCII paths only (test tool).
    const std::wstring gameCfgPath(gameCfgArg.begin(), gameCfgArg.end());
    ServerConfig cfg;
    std::vector<std::string> warnings;
    std::printf("[S6/S7] match loop and gameplay (config %s, game config %s)\n", cfgArg.c_str(), gameCfgArg.c_str());
    CHECK(LoadConfigFile(cfgPath, cfgArg, ConfigFile::Server, &cfg, &warnings) && warnings.empty());
    CHECK(LoadConfigFile(gameCfgPath, gameCfgArg, ConfigFile::Game, &cfg, &warnings) && warnings.empty());
    const MatchConfig& mc = cfg.match;
    const GameplayConfig& gc = cfg.game;
    MapData map;
    std::vector<std::string> errors;
    // game.map_file is relative to game.cfg (A74).
    const std::wstring mapPath = FolderOf(gameCfgPath) + std::wstring(gc.mapFile.begin(), gc.mapFile.end());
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
    // Log in before the room exists: STARTING (4 s) is for the lobby steps below.
    if (!LogInAll({ { &a, "alice" }, { &b, "bob" }, { &c, "carol" }, { &d, "dave" }, { &o, "olive" }, { &e, "erin" } }))
        return;

    // --- STARTING ---
    r = a.Request(Create("Match", 3));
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
    r = b.Request(Join(roomId));
    const std::uint32_t bobId = r.res_join_room().your_player_id();
    CHECK(r.res_join_room().result() == ROOM_OK && r.res_join_room().match().phase() == PHASE_STARTING
          && r.res_join_room().game().characters_size() == 3);
    CHECK(StampOk(r.res_join_room().match()));
    r = c.Request(Join(roomId));
    const std::uint32_t carolId = r.res_join_room().your_player_id();
    CHECK(StampOk(r.res_join_room().match()));
    r = d.Request(Join(roomId));
    const std::uint32_t daveId = r.res_join_room().your_player_id();
    CHECK(StampOk(r.res_join_room().match()));
    r = o.Request(Join(roomId));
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

    // --- S17 (A76): a bullet scores for its shooter's account even after the shooter left ---
    // Dave and Bob move apart (both last moved long enough ago for the jump), Dave hits Bob
    // (Cone, 75 hp) once, fires again and leaves the room at once; the second bullet kills Bob.
    // The kill push names Dave's player id; S18 checks the points in MySQL.
    {
        Sleep(1100); // Dave spawned just now: allows 5 * 1.5 * 1.1 + 0.5 = 8.75 m.
        const Float3 pd = { -5.0f, 0.0f, 0.0f };   // <= 7.1 m from either spawn.
        const Float3 pbFar = { -5.0f, 0.0f, 9.0f }; // 9 m north of Dave, 5 m west of the spawns.
        SendInput(d, Move(pd, 0.0f, 1));
        SendInput(b, Move(pbFar, 180.0f, 1));
        const bool placed = SnapshotOf(o, daveId, &st) && Near(st.position().x(), pd.x) && Near(st.position().z(), pd.z)
                            && SnapshotOf(o, bobId, &st) && Near(st.position().x(), pbFar.x) && Near(st.position().z(), pbFar.z)
                            && st.alive() && st.hp() == gc.characters[2].maxHp;
        CHECK(placed);
        const Float3 eyeD = pd + Float3(0, kEyeHeight, 0);
        const Float3 atBobFar = pbFar + Float3(0, 1.0f, 0) - eyeD;
        if (placed)
        {
            d.SendRaw(Fire(eyeD, atBobFar, 1).SerializeAsString());
            const auto daveShotAt = std::chrono::steady_clock::now();
            CHECK(Expect(o, Envelope::kResHitPush, 2000, push, [&](const Envelope& x) { return x.res_hit_push().victim_id() == bobId; })
                  && push.res_hit_push().hp_after() == gc.characters[2].maxHp - damage1);
            while (MsSince(daveShotAt) < fireWaitMs)
                Sleep(10);
            d.SendRaw(Fire(eyeD, atBobFar, 2).SerializeAsString());
            const auto secondShotAt = std::chrono::steady_clock::now();
            CHECK(d.Request(Leave()).res_leave_room().result() == ROOM_OK);
            const long long leftAfterMs = MsSince(secondShotAt);
            // Dave's leave push comes first, then the hit and the death credited to him.
            CHECK(Expect(o, Envelope::kResLeaveRoomPush, 1000, push, [&](const Envelope& x) { return x.res_leave_room_push().player_id() == daveId; }));
            CHECK(Expect(o, Envelope::kResDeathPush, 2000, push) && push.res_death_push().victim_id() == bobId
                  && push.res_death_push().killer_id() == daveId);
            std::printf("  shooter left %lld ms after firing; the kill came %lld ms after the shot\n", leftAfterMs, MsSince(secondShotAt));
            CHECK(leftAfterMs < 250); // The bullet needs ~360 ms for 9 m at 25 m/s.
        }
    }

    // A late joiner sees the running match.
    r = e.Request(Join(roomId));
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
    // alice 1 kill 1 death; bob 0/2 (his second death was Dave's kill after Dave left, so no
    // kill is listed for it). Not carol or dave (left), olive or erin (never spawned).
    // MatchResultEntry.score stays 0 in this milestone (no proto change; the ranking is in MySQL).
    CHECK(finished.results_size() == 2);
    if (finished.results_size() == 2)
    {
        const MatchResultEntry& r0 = finished.results(0);
        const MatchResultEntry& r1 = finished.results(1);
        CHECK(r0.player_id() == aliceId && r0.display_name() == a.nick && r0.kills() == 1 && r0.deaths() == 1
              && r0.character_id() == 1 && r0.score() == 0 && r0.rank() == 0);
        CHECK(r1.player_id() == bobId && r1.kills() == 0 && r1.deaths() == 2 && r1.character_id() == 3 && r1.score() == 0);
    }
    CHECK(Expect(o, Envelope::kResLobbyStatePush, 1000, push, [&](const Envelope& x) { return x.res_lobby_state_push().player().player_id() == aliceId; })
          && push.res_lobby_state_push().player().role() == ROLE_SPECTATOR && !push.res_lobby_state_push().player().has_pending_change());
    g_seen.clear();
    b.SendRaw(Fire({ 0, 1.6f, 0 }, { 0, 0, 1 }, 2).SerializeAsString());
    b.SendRaw(Respawn().SerializeAsString());
    CHECK(NoneOf(o, Envelope::kResSnapshotPush, 600));
    CHECK(g_seen[Envelope::kResBulletPush] == 0 && g_seen[Envelope::kResSpawnPush] == 0);
    r = e.Request(Join(roomId));
    CHECK(r.res_join_room().match().phase() == PHASE_FINISHED && r.res_join_room().match().results_size() == 2);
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

    // --- S18: lifetime scores in the rankings table of fps_test (A76, A77) ---
    // With match_game.cfg's points (kill +kp, death -dp): alice 1 kill and 1 fall; bob 2 deaths,
    // so below zero; carol 1 fall; dave the kill that landed after he left; olive and erin
    // never died or killed, so they have no row.
    std::printf("[S18] rankings rows in fps_test (kill +%d, death -%d)\n", gc.killPoints, gc.deathPoints);
    CHECK(gc.killPoints == 7 && gc.deathPoints == 3); // Not the defaults: the server must use game.cfg.
    const bool dbOpen = OpenTestDb();
    CHECK(dbOpen);
    if (!dbOpen)
        return;
    const long long kp = gc.killPoints, dp = gc.deathPoints;
    CHECK(RankingIs("alice", true, kp - dp, 1, 1));
    CHECK(RankingIs("bob", true, -2 * dp, 0, 2));
    CHECK(RankingIs("carol", true, -dp, 0, 1));
    CHECK(RankingIs("dave", true, kp, 1, 0));
    CHECK(RankingIs("olive", false, 0, 0, 0, 0));
    CHECK(RankingIs("erin", false, 0, 0, 0, 0));

    // --- S8: the ranking page, served from the same rows (A78, A88, A89) ---
    // fps_test keeps every earlier run's rows, so the expected ranks come from the table itself.
    std::printf("[S8] ranking page from fps_test\n");
    const long long total = DbNumber("SELECT COUNT(*) FROM rankings", {});
    const std::string aliceLogin = TestId("alice");
    const long long aliceAccount = DbNumber("SELECT account_id FROM accounts WHERE login_id = ?", {}, &aliceLogin);
    const long long aliceScore = kp - dp;
    const long long aliceRank = 1 + DbNumber("SELECT COUNT(*) FROM rankings WHERE score > ?", { aliceScore });
    // Alice's place in the whole order (score desc, account id asc), 0-based.
    const long long alicePos = DbNumber("SELECT COUNT(*) FROM rankings WHERE score > ? OR (score = ? AND account_id < ?)",
                                        { aliceScore, aliceScore, aliceAccount });
    CHECK(total >= 4 && aliceAccount > 0 && aliceRank > 0 && alicePos >= 0);
    const auto selfIs = [](const ResRanking& res, const std::string& nick, long long score, long long kills,
                           long long deaths) {
        const long long rank = 1 + DbNumber("SELECT COUNT(*) FROM rankings WHERE score > ?", { score });
        const bool ok = res.has_self() && res.self().nickname() == nick && res.self().score() == score
                        && res.self().kills() == kills && res.self().deaths() == deaths && res.self().rank() == rank;
        if (!ok)
            std::printf("  self: %s %s %d/%u/%u rank %u; expected %s %lld/%lld/%lld rank %lld\n",
                        res.has_self() ? "row" : "no row", res.self().nickname().c_str(), res.self().score(),
                        res.self().kills(), res.self().deaths(), res.self().rank(), nick.c_str(), score, kills,
                        deaths, rank);
        return ok;
    };

    // Top page with the default limit (0 = 50).
    r = a.Request(RankingReq(0, 0));
    const ResRanking top = r.res_ranking();
    CHECK(r.error() == ERROR_NONE && r.has_res_ranking() && top.result() == RANKING_OK && top.offset() == 0
          && top.total_players() == total && top.entries_size() == std::min<long long>(50, total));
    CHECK(top.entries_size() > 0 && top.entries(0).rank() == 1 && PageRulesHold(top));
    CHECK(selfIs(top, a.nick, aliceScore, 1, 1));

    // Alice's own part of the list: she is entry alicePos, shown with her shared rank.
    const std::uint32_t around = static_cast<std::uint32_t>(alicePos >= 2 ? alicePos - 2 : 0);
    r = a.Request(RankingReq(around, 5));
    const ResRanking nearby = r.res_ranking();
    const int at = static_cast<int>(alicePos - around);
    CHECK(nearby.result() == RANKING_OK && nearby.offset() == around && nearby.total_players() == total
          && nearby.entries_size() == std::min<long long>(5, total - around) && PageRulesHold(nearby));
    CHECK(at < nearby.entries_size() && nearby.entries(at).nickname() == a.nick && nearby.entries(at).score() == aliceScore
          && nearby.entries(at).kills() == 1 && nearby.entries(at).deaths() == 1
          && static_cast<long long>(nearby.entries(at).rank()) == aliceRank);

    // Limits (A88): 3 gives 3; above 50 gives 50 at most; an offset past the end gives no
    // entries, but the total and the caller's own row.
    r = a.Request(RankingReq(0, 3));
    CHECK(r.res_ranking().result() == RANKING_OK && r.res_ranking().entries_size() == 3);
    r = a.Request(RankingReq(0, 1000));
    CHECK(r.res_ranking().result() == RANKING_OK && r.res_ranking().entries_size() == std::min<long long>(50, total));
    r = a.Request(RankingReq(static_cast<std::uint32_t>(total), 10));
    CHECK(r.res_ranking().result() == RANKING_OK && r.res_ranking().entries_size() == 0
          && r.res_ranking().total_players() == total && r.res_ranking().offset() == total
          && selfIs(r.res_ranking(), a.nick, aliceScore, 1, 1));

    // Bob is below zero; Dave scored only the kill that landed after he left.
    r = b.Request(RankingReq(0, 1));
    CHECK(r.res_ranking().result() == RANKING_OK && selfIs(r.res_ranking(), b.nick, -2 * dp, 0, 2));
    r = d.Request(RankingReq(0, 1));
    CHECK(r.res_ranking().result() == RANKING_OK && selfIs(r.res_ranking(), d.nick, kp, 1, 0));
    // Olive never scored: the page is served, without a row of her own.
    r = o.Request(RankingReq(0, 5));
    CHECK(r.res_ranking().result() == RANKING_OK && !r.res_ranking().has_self()
          && r.res_ranking().total_players() == total && r.res_ranking().entries_size() == std::min<long long>(5, total));

    // One read per connection (A89): of a burst of 4, the first is answered RANKING_OK and
    // the ones that arrive while it is with the worker get RANKING_BUSY at once.
    {
        const std::uint32_t firstId = g_nextReq;
        for (int i = 0; i < 4; ++i)
        {
            Envelope req = RankingReq(0, 50);
            req.set_request_id(g_nextReq++);
            o.SendRaw(req.SerializeAsString());
        }
        int ok = 0, busy = 0, other = 0;
        bool firstOk = false;
        for (int i = 0; i < 4; ++i)
        {
            const Envelope reply = o.Recv();
            const bool ranking = reply.error() == ERROR_NONE && reply.has_res_ranking();
            if (ranking && reply.res_ranking().result() == RANKING_OK)
            {
                ++ok;
                firstOk = firstOk || reply.request_id() == firstId;
            }
            else if (ranking && reply.res_ranking().result() == RANKING_BUSY && reply.res_ranking().entries_size() == 0
                     && !reply.res_ranking().has_self())
                ++busy;
            else
                ++other;
        }
        CHECK(firstOk && busy >= 1 && ok + busy == 4 && other == 0);
        if (busy == 0)
            std::printf("  (no RANKING_BUSY: every read finished before the next request arrived)\n");
        CHECK(o.Request(RankingReq(0, 1)).res_ranking().result() == RANKING_OK); // Free again.
    }
}


// --- S12: run against a server started with a custom config ---

static void RunLimitsSuite(std::uint32_t count, std::int64_t windowMs, std::uint32_t history)
{
    std::printf("[S12] custom limits: count %u, window %lld ms, history %u\n", count, static_cast<long long>(windowMs), history);
    Client a;
    Sleep(200);
    if (!LogInAll({ { &a, "alice" } }))
        return;
    Envelope r = a.Request(Create("Limits", 0));
    CHECK(r.res_create_room().result() == ROOM_OK);
    const std::uint32_t roomId = r.res_create_room().room().room_id();
    // S16 (A74): limits.cfg sets game.bullet_speed = 1, which belongs in game.cfg, so the
    // server ignores it and uses game.cfg next to limits.cfg (the sample: 25 m/s).
    CHECK(r.res_create_room().game().bullet_speed() == 25.0f);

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
        CHECK(extra.LogIn("extra" + std::to_string(extras.size())));
        CHECK(extra.Request(Join(roomId)).res_join_room().result() == ROOM_OK);
        for (std::uint32_t i = 0; i < count && sent < history + 2; ++i)
            allOk = extra.Request(Chat("msg " + std::to_string(++sent))).res_chat().result() == CHAT_OK && allOk;
    }
    CHECK(allOk);
    Client joiner;
    CHECK(joiner.LogIn("joiner"));
    r = joiner.Request(Join(roomId));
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
                "  test_client <pub port> <router port> --match <cfg> <game cfg>\n"
                "                                             match loop and gameplay of a server started with\n"
                "                                             --config <cfg> --game-config <game cfg>\n"
                "  test_client --parser                       config, map, collision and bullet checks only (no server)\n");
    return 2;
}

int main(int argc, char** argv)
{
    RunParserChecks();
    RunGameConfigChecks();
    RunMapChecks();
    RunCollisionChecks();
    RunAuthRuleChecks();
    RunScoringChecks();
    RunFlushChecks();
    RunRankChecks();
    if (argc == 2 && std::string(argv[1]) == "--parser")
    {
        std::printf("passed %d, failed %d\n", g_pass, g_fail);
        return g_fail == 0 ? 0 : 1;
    }
    const bool limits = argc == 7 && std::string(argv[3]) == "--limits";
    const bool match = argc == 6 && std::string(argv[3]) == "--match";
    if (argc != 3 && !limits && !match)
        return Usage();
    {
        std::random_device random;
        char tag[8];
        std::snprintf(tag, sizeof tag, "%06x", random() & 0xFFFFFFu);
        g_run = tag;
        std::printf("test accounts: t%s_<name> (server must use --db-name fps_test)\n", tag);
    }
    g_pub = std::string("tcp://127.0.0.1:") + argv[1];
    g_router = std::string("tcp://127.0.0.1:") + argv[2];

    if (match)
        RunMatchSuite(argv[4], argv[5]);
    else if (limits)
        RunLimitsSuite(static_cast<std::uint32_t>(std::stoul(argv[4])), std::stoll(argv[5]),
                       static_cast<std::uint32_t>(std::stoul(argv[6])));
    else
        RunDefaultSuite();

    if (g_db != nullptr)
        mysql_close(g_db);
    std::printf("passed %d, failed %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

