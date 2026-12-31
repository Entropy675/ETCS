// LinkTesterLoader.cc
//
// Two ETCS runtimes on one machine, linked: this process is the guest and the
// tester, and it starts the host as a fresh process of the same binary, told
// what to do over a pipe. Every case is a claim the link layer makes about
// itself (modules/NetworkProvider/NetworkProvider/Edge.h, Room.h, Peer.h,
// Remote.h, LinkHub.h, Lobby.h, Session.h).
//
// Needs NetworkProvider.so and DatabaseProvider.so beside the binary, and
// `openssl` on the path for the TLS cases, which are skipped without it.

#include "../ETCS.h"
#include "../core/CommandExecutor.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{
int g_pass = 0, g_fail = 0;
void check(bool ok, const std::string& what)
{
    std::printf("[%s]  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    ++(ok ? g_pass : g_fail);
}

// The same, saying what came instead.
void same(const std::string& got, const std::string& want, const std::string& what)
{ check(got == want, what + (got == want ? "" : " -- got '" + got + "'")); }

int freePort()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
    socklen_t len = sizeof a;
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    ::close(fd);
    return ntohs(a.sin_port);
}

// Nobody on this machine answers there.
bool portFree(int port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<uint16_t>(port));
    const bool taken = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    ::close(fd);
    return !taken;
}

bool writeLine(int fd, const std::string& s) { const std::string l = s + "\n"; return ::write(fd, l.data(), l.size()) == (ssize_t)l.size(); }
bool readLine(int fd, std::string& out)
{
    out.clear();
    for (char c; ::read(fd, &c, 1) == 1; out += c) if (c == '\n') return true;
    return false;
}

// One runtime's entities, by the calls a script would make.
struct Runtime
{
    ETCS::ExecutionContext& env;
    ETCS::ExecSource&       src;
    ETCS::SignalContext&    ctx;

    // An environment is one script's, so its spawns are one at a time.
    std::mutex              making{};

    ETCS::Entity* spawn(const char* module, const char* type)
    { std::lock_guard<std::mutex> l(making); return ETCS::spawn_entity(module, type, env, src); }
    ETCS::Entity* child(ETCS::Entity* parent, const char* type)
    { std::lock_guard<std::mutex> l(making); return ETCS::make_typed_child("NetworkProvider", type, parent, src); }

    std::string call(ETCS::Entity* e, const std::string& verb, const std::string& arg, const ETCS::SignalContext& c)
    {
        ETCS::Buffer b;
        b.writeString(arg.c_str());
        e->call(ETCS::Buffer((e->getSourceTag().toString() + "." + verb).c_str()), b, c);
        std::string s = b.toString();
        while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
        // Words come back quoted, as a Buffer holds them.
        s.erase(std::remove(s.begin(), s.end(), '"'), s.end());
        return s;
    }
    std::string call(ETCS::Entity* e, const std::string& verb, const std::string& arg = "") { return call(e, verb, arg, ctx); }
    bool yes(ETCS::Entity* e, const std::string& verb, const std::string& arg = "")
    { const std::string s = call(e, verb, arg); return s == "1" || s == "true"; }

    // A Buffer holds 256 bytes, so a statement to a call.
    ETCS::Entity* database(const std::string& path, const std::vector<std::string>& sql)
    {
        std::remove(path.c_str());
        ETCS::Entity* db = spawn("DatabaseProvider", "LocalDatabase");
        if (!db) return nullptr;
        call(db, "Connect", path);
        for (const std::string& one : sql) call(db, "ExecuteRaw", one);
        return db;
    }
    size_t children(ETCS::Entity* e, const char* type)
    {
        std::vector<std::pair<ETCS::Buffer, ETCS::RID>> all;
        e->getTypedChildren(all);
        size_t n = 0;
        for (auto& [t, r] : all) n += t == ETCS::Buffer(type);
        return n;
    }
};
std::string at(ETCS::Entity* e) { return std::to_string(e->getRID()); }

// Something another thread or runtime is about to make true. A tester's wait:
// it gives up, and the case fails, where the runtime itself would not.
bool comes(const std::function<bool()>& is, int seconds = 10)
{
    for (int i = 0; i < seconds * 200; ++i)
    {
        if (is()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return is();
}

struct Places
{
    std::string dir;
    int         port, tls_port;
    std::string hub() const  { return "ws://127.0.0.1:" + std::to_string(port) + "/link"; }
    std::string tls() const  { return "wss://127.0.0.1:" + std::to_string(tls_port) + "/link"; }
    std::string file() const { return dir + "/room.sock"; }
    std::string cert() const { return dir + "/cert.pem"; }
    std::string key() const  { return dir + "/key.pem"; }
    bool        has_tls() const { return ::access(cert().c_str(), R_OK) == 0; }
};

// ── The host ────────────────────────────────────────────────────────────────
int host(const Places& p, int in, int out)
{
    WIRE_CONTEXT();
    Runtime rt{ env, loader, ctx };
    ETCS::Entity* web = rt.spawn("NetworkProvider", "HttpServer");
    ETCS::Entity* book = rt.database(p.dir + "/book.db",
        { "CREATE TABLE t(id INTEGER PRIMARY KEY, val TEXT);",
          "INSERT INTO t(val) VALUES ('b1'),('b2'),('b3');",
          "CREATE TABLE big(id INTEGER PRIMARY KEY, val TEXT);",
          "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<20000) "
          "INSERT INTO big(val) SELECT 'row-' || i || '-' || hex(randomblob(60)) FROM n;" });
    ETCS::Entity* notes = rt.database(p.dir + "/notes.db", { "CREATE TABLE s(val TEXT);", "INSERT INTO s VALUES ('sealed');" });
    ETCS::Entity* mine  = rt.database(p.dir + "/mine.db", { "CREATE TABLE k(val TEXT);", "INSERT INTO k VALUES ('kernel');" });
    if (!web || !book || !notes || !mine) return 2;
    rt.call(web, "SetPort", std::to_string(p.port));
    ETCS::Entity* hub = rt.child(web, "LinkHub");
    rt.call(web, "Start");
    rt.call(rt.child(notes, "Seal"), "Open", "s3cret");
    ETCS::Entity* witness = rt.child(mine, "KernelWitness");
    rt.call(witness, "Open", std::to_string(::getuid()));

    ETCS::Entity* lobby = rt.spawn("NetworkProvider", "Lobby");
    ETCS::Entity* room  = rt.spawn("NetworkProvider", "Room");
    rt.call(room, "SetName", "studio");
    rt.call(room, "Publish", "book " + at(book) + " Query QueryProduce RowConsume");
    rt.call(room, "Publish", "minutes " + at(book) + " Query");
    rt.call(room, "Publish", "notes " + at(notes) + " Query QueryProduce");
    rt.call(room, "Publish", "mine " + at(mine) + " Query");
    rt.call(room, "Publish", "shut " + at(book));
    rt.call(room, "Publish", "room " + at(room) + " Propose Standing Accept Reject Script");
    ETCS::Entity* shell = rt.spawn("ShellProvider", "Shell");
    if (!shell) return 2;
    rt.call(shell, "Bind", "book " + at(book));
    rt.call(shell, "Bind", "room " + at(room));
    bool ok = rt.yes(room, "Host", at(hub) + " studio") && rt.yes(room, "ListenLocal", p.file());

    ETCS::Entity* hall = rt.spawn("NetworkProvider", "Room");
    rt.call(hall, "SetName", "hall");
    rt.call(hall, "Publish", "hall " + at(lobby) + " Advertise Withdraw Seats Resolve Find");
    ok = ok && rt.yes(hall, "Host", at(hub) + " hall");
    ETCS::Entity* kit = rt.spawn("DatabaseProvider", "LocalDatabase");
    rt.call(shell, "Bind", "kit " + at(kit));

    ETCS::Entity* web2 = nullptr;
    if (p.has_tls())
    {
        web2 = rt.spawn("NetworkProvider", "HttpServer");
        rt.call(web2, "SetPort", std::to_string(p.tls_port));
        rt.call(web2, "EnableTLS", p.cert() + " " + p.key());
        ETCS::Entity* hub2 = rt.child(web2, "LinkHub");
        rt.call(web2, "Start");
        ok = ok && rt.yes(room, "Host", at(hub2) + " studio");
    }
    writeLine(out, ok ? "ready" : "not hosted");

    std::thread running;
    for (std::string req; readLine(in, req) && req != "quit"; )
    {
        const std::string arg = req.size() > 2 ? req.substr(2) : "";
        std::string say = "?";
        switch (req[0])
        {
            case 'Q': say = rt.call(book, "Query", arg); break;
            case 'D': say = rt.yes(room, "Drop", arg) ? "dropped" : "no such guest"; break;
            case 'L': say = std::to_string(rt.children(room, "Link")); break;
            case 'N': say = std::to_string(rt.children(lobby, "Name")); break;
            case 'R': say = std::to_string(rt.children(hub, "Route")); break;
            case 'S': say = std::to_string(rt.children(hub, "Splice")); break;
            case 'A': say = rt.yes(lobby, "Advertise", arg) ? "listed" : "refused"; break;
            case 'W': say = rt.yes(witness, "Open", arg) ? "ok" : "refused"; break;
            case 'B':   // what the guest named in `arg` publishes as `diary`
            {
                ETCS::Entity* s = rt.spawn("DatabaseProvider", "LocalDatabase");
                ETCS::Entity* r = rt.child(s, "Remote");
                say = rt.yes(r, "Bind", "diary " + at(room) + " " + arg)
                    ? rt.call(s, "Query", "SELECT val FROM d") : "not bound";
                rt.call(r, "Unbind");
                rt.call(s, "Delete");
                break;
            }
            case 'F':   // what the guest named in `arg` publishes as `passed`: a verb, and a stream each way
            {
                ETCS::Entity* s    = rt.spawn("DatabaseProvider", "LocalDatabase");
                ETCS::Entity* r    = rt.child(s, "Remote");
                ETCS::Entity* into = rt.database(p.dir + "/into_f.db", {});
                say = "not bound";
                if (rt.yes(r, "Bind", "passed " + at(room) + " " + arg))
                {
                    say = rt.call(s, "Query", "SELECT count(*) FROM t");
                    into->call(s, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume", "SELECT * FROM t", ctx);
                    say += " " + rt.call(into, "Query", "SELECT count(*) FROM sqlite_master WHERE name = 't'");
                    s->call(mine, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume", "SELECT * FROM k", ctx);
                }
                rt.call(r, "Unbind");
                for (ETCS::Entity* e : { s, into }) rt.call(e, "Delete");
                break;
            }
            case 'P': say = std::to_string(rt.children(room, "Proposal")); break;
            case 'E': say = std::to_string(rt.children(kit, "Seal")); break;
            case 'Y': say = rt.yes(room, "Accept", arg) ? "accepted" : "no such proposal"; break;
            case 'Z': say = rt.yes(room, "Reject", arg) ? "rejected" : "no such proposal"; break;
            case 'G':   // the host runs what stands as `arg` in its Room
                shell->call(room, "Room.Script", "Shell.RunLines", arg.c_str(), ctx);
                say = "asked";
                break;
            case 'O':   // the host's own, proposed and run with nobody's word
            {
                ETCS::Entity* own = rt.spawn("NetworkProvider", "Proposal");
                rt.call(own, "Add", "requires book");
                rt.call(own, "Add", "book.ExecuteRaw(INSERT INTO kart VALUES ('host');)");
                room->call(own, "Proposal.Script", "Room.Propose", "own", ctx);
                shell->call(room, "Room.Script", "Shell.RunLines", "own", ctx);
                rt.call(own, "Delete");
                say = "ran";
                break;
            }
            case 'X': rt.call(room, "Delete"); say = "gone"; break;
            case 'T':   // the host's own, whose stream has no end but a signal
            {
                ETCS::Entity* own = rt.spawn("NetworkProvider", "Proposal");
                for (const std::string& l : std::vector<std::string>{
                         "spawn DatabaseProvider::LocalDatabase from", "from.Connect(" + p.dir + "/from.db)",
                         "from.ExecuteRaw(CREATE VIEW tick AS WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n) SELECT i FROM n;)",
                         "spawn DatabaseProvider::LocalDatabase into", "into.Connect(" + p.dir + "/into.db)",
                         "from.QueryProduce(SELECT * FROM tick) -> into.RowConsume()" }) rt.call(own, "Add", l);
                rt.call(own, "Open");
                running = std::thread([&, own] { shell->call(own, "Proposal.Script", "Shell.RunLines", "", ctx); });
                say = "running";
                break;
            }
        }
        writeLine(out, say);
    }
    if (running.joinable()) running.join();
    if (web2) rt.call(web2, "Delete");
    rt.call(web, "Delete");
    return 0;
}

// ── The guest, and the cases ────────────────────────────────────────────────
struct Host
{
    int   to, from;
    pid_t pid;
    std::string operator()(const std::string& req)
    { std::string a; writeLine(to, req); readLine(from, a); return a; }
};

int guest(const Places& p, Host ask)
{
    WIRE_CONTEXT();
    Runtime rt{ env, loader, ctx };
    std::string ready;
    readLine(ask.from, ready);
    check(ready == "ready", "the host is up: a room by a hub, by TLS and by a socket file");
    if (ready != "ready") return 1;

    ETCS::Entity* here = rt.database(p.dir + "/here.db",
        { "CREATE TABLE u(id INTEGER PRIMARY KEY, val TEXT);", "INSERT INTO u(val) VALUES ('a1'),('a2');",
          "CREATE TABLE d(val TEXT);", "INSERT INTO d VALUES ('dear diary');" });
    const auto surface = [&](const std::string& bind, const char* wrap = nullptr, const std::string& key = "")
    {
        ETCS::Entity* s = rt.spawn("DatabaseProvider", "LocalDatabase");
        if (wrap) rt.call(rt.child(s, wrap), "Open", key);
        ETCS::Entity* r = rt.child(s, "Remote");
        return std::make_pair(s, rt.yes(r, "Bind", bind));
    };
    const auto query = [&](ETCS::Entity* e, const std::string& sql) { return rt.call(e, "Query", sql); };
    const auto pull  = [&](ETCS::Entity* from, const char* table)
    {
        rt.call(here, "ExecuteRaw", std::string("DROP TABLE IF EXISTS ") + table + ";");
        here->call(from, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume",
                   (std::string("SELECT * FROM ") + table).c_str(), ctx);
        return query(here, std::string("SELECT count(*) FROM ") + table);
    };

    // The same into a table of its own, for askers side by side.
    std::mutex asking;
    std::vector<ETCS::Entity*> stores;
    for (int g = 0; g < 6; ++g) stores.push_back(rt.database(p.dir + "/g" + std::to_string(g) + ".db", {}));
    const auto pull2 = [&](ETCS::Entity* from, int g)
    {
        rt.call(stores[g], "ExecuteRaw", "DROP TABLE IF EXISTS t;");
        stores[g]->call(from, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume", "SELECT * FROM t", ctx);
        return query(stores[g], "SELECT count(*) FROM t");
    };

    // 1. A link, a surface, a verb.
    ETCS::Entity* peer = rt.spawn("NetworkProvider", "Peer");
    rt.call(peer, "SetName", "alice");
    rt.call(peer, "Publish", "diary " + at(here) + " Query");
    check(!rt.yes(peer, "Open", p.hub() + "/nowhere"), "a room nobody hosts is not linked to");
    check(rt.yes(peer, "Open", p.hub() + "/studio"), "linked through the hub");
    check(comes([&] { return ask("L") == "1"; }), "the host has one Link, as a child of its Room");
    auto [book, bound] = surface("book " + at(peer));
    check(bound, "a surface bound to the far book");
    same(query(book, "SELECT group_concat(val) FROM t"), "b1,b2,b3", "a verb on the surface ran there");
    same(query(here, "SELECT count(*) FROM u"), "2", "and one on an entity here ran here");

    // 2. A stream each way.
    same(pull(book, "t"), "3", "far producer, near consumer: three rows came");
    book->call(here, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume", "SELECT * FROM u", ctx);
    same(ask("Q SELECT group_concat(val) FROM u"), "a1,a2", "near producer, far consumer: two rows went");

    // 3. What is not published is not reached.
    check(!surface("nothing " + at(peer)).second, "a name nobody published does not bind");
    {
        ETCS::Entity* wrong = rt.spawn("NetworkProvider", "Lobby");
        check(!rt.yes(rt.child(wrong, "Remote"), "Bind", "book " + at(peer)), "a surface of another type does not bind");
        auto [minutes, ok] = surface("minutes " + at(peer));
        check(ok && query(minutes, "SELECT count(*) FROM t") == "3", "what is published to be read is read");
        rt.call(minutes, "ExecuteRaw", "DELETE FROM t;");
        same(ask("Q SELECT count(*) FROM t"), "3", "an action it was not published with does not run");
        check(pull(minutes, "t") != "3", "nor does a stream it was not published with");
        rt.call(book, "Delete");
        same(query(book, "SELECT count(*) FROM t"), "3", "nor Delete, asked of a surface");
    }

    // 3b. Published with no action: every verb and stream of the type, tried.
    {
        const auto kept = [&] { return ask("Q SELECT group_concat(val) FROM t"); };
        const std::string before = kept();
        auto [shut, ok] = surface("shut " + at(peer));
        check(ok, "a name published with no action binds");
        std::vector<ETCS::Buffer> actions;
        shut->getAllActions(actions);
        int verbs = 0, streams = 0;
        std::string answered;
        for (const ETCS::Buffer& a : actions)
        {
            const std::string key = a.toString(), verb = key.substr(key.find('.') + 1);
            if (key.compare(0, 14, "LocalDatabase.") != 0) continue;
            if (verb == "QueryProduce" || verb == "RowProduce" || verb == "RowConsume") { ++streams; continue; }
            ++verbs;
            if (!rt.call(shut, verb, verb == "Query" ? "SELECT 1" : "DELETE FROM t;").empty()) answered += " " + verb;
        }
        check(verbs > 5 && answered.empty(), "none of its " + std::to_string(verbs) + " verbs answers" + answered);
        rt.call(here, "ExecuteRaw", "DROP TABLE IF EXISTS t;");
        here->call(shut, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume", "SELECT * FROM t", ctx);
        ETCS::Entity* rows = rt.spawn("DatabaseProvider", "BlobRecord");
        rows->call(shut, "LocalDatabase.RowProduce", "BlobRecord.Fill", "SELECT * FROM t", ctx);
        shut->call(here, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume", "SELECT * FROM d", ctx);
        same(query(here, "SELECT count(*) FROM sqlite_master WHERE name = 't'"), "0", "nothing streams from it");
        same(ask("Q SELECT count(*) FROM sqlite_master WHERE name = 'd'"), "0", "nor into it");
        check(streams == 3 && kept() == before && before == "b1,b2,b3", "and the entity there is as it was, not deleted");
    }

    // 3c. A surface, published again: a verb goes on to the real one, and a
    // stream is refused rather than run on what stands here for it.
    {
        const std::string file = p.dir + "/stands_in.db";
        ETCS::Entity* passed = rt.database(file, { "CREATE TABLE t(val TEXT);", "INSERT INTO t VALUES ('not this');" });
        ETCS::Entity* wire   = rt.child(passed, "Remote");
        check(rt.yes(wire, "Bind", "book " + at(peer)), "a surface that has rows of its own");
        rt.call(peer, "Publish", "passed " + at(passed) + " Query QueryProduce RowConsume");
        same(ask("F alice"), "3 0", "published again, a verb is passed on, and no stream runs on what stands here");
        ETCS::Entity* its = rt.spawn("DatabaseProvider", "LocalDatabase");
        rt.call(its, "Connect", file);
        same(query(its, "SELECT count(*) FROM sqlite_master WHERE name = 'k'"), "0", "nor into it");
        rt.call(peer, "Unpublish", "passed");
        rt.call(wire, "Unbind");
        for (ETCS::Entity* e : { its, passed }) rt.call(e, "Delete");
    }

    // 4. A wrapper guards both ends.
    check(!surface("notes " + at(peer)).second, "a sealed entity does not bind to a surface with no Seal");
    {
        auto [wrong, ok] = surface("notes " + at(peer), "Seal", "guess");
        check(ok && query(wrong, "SELECT val FROM s") != "sealed", "with another key nothing passes a Seal: a verb");
        check(pull(wrong, "s") != "1", "with another key nothing passes a Seal: a stream");
        auto [notes, ok2] = surface("notes " + at(peer), "Seal", "s3cret");
        check(ok2 && query(notes, "SELECT val FROM s") == "sealed", "with the same key a verb passes");
        same(pull(notes, "s"), "1", "with the same key a stream passes");
    }

    // 5. Many things at once on one link.
    {
        std::string rows;
        std::thread stream([&, b = book] { rows = pull(b, "big"); });
        int answered = 0;
        for (int i = 0; i < 200; ++i) answered += query(book, "SELECT count(*) FROM t") == "3";
        check(answered == 200, "200 verbs answered while a stream runs: " + std::to_string(answered));
        stream.join();
        check(rows == "20000", "and the stream brought all 20000 rows: " + rows);
        std::atomic<int> right{ 0 };
        std::vector<std::thread> askers;
        for (int t = 0; t < 8; ++t)
            askers.emplace_back([&, b = book, t]
            {
                for (int i = 0; i < 50; ++i)
                {
                    const std::string n = std::to_string(t * 1000 + i);
                    right += query(b, "SELECT " + n) == n;
                }
            });
        for (auto& a : askers) a.join();
        check(right == 400, "eight askers each get their own answers: " + std::to_string(right.load()));
    }

    // 5b. One stream after another: the end of one touches nothing of the next.
    {
        int whole = 0;
        for (int i = 0; i < 100; ++i) whole += pull(book, "t") == "3";
        check(whole == 100, "100 streams one after another each came whole: " + std::to_string(whole));
    }

    // 6. An asker that is interrupted stops waiting.
    {
        ETCS::SignalFlag flag{ 0 };
        ETCS::SignalContext mine;
        mine.setParent(&ctx);
        mine.interrupt = &flag;
        std::atomic<bool> back{ false };
        const std::string slow = "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<30000000) SELECT max(i) FROM n";
        std::thread asker([&, b = book] { rt.call(b, "Query", slow, mine); back = true; });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const bool waited = !back;
        flag.store(1);
        check(comes([&] { return back.load(); }, 1) && waited, "an interrupted asker stops waiting for a far answer");
        asker.join();
    }

    // 7. The other way about, and one guest to a name.
    same(ask("B alice"), "dear diary", "the host binds what the guest published");
    {
        ETCS::Entity* twin = rt.spawn("NetworkProvider", "Peer");
        rt.call(twin, "SetName", "alice");
        check(!rt.yes(twin, "Open", p.hub() + "/studio"), "a second guest of one name is refused");
        rt.call(twin, "SetName", "bob");
        check(rt.yes(twin, "Open", p.hub() + "/studio"), "and linked under another");
        check(rt.yes(twin, "Close") && comes([&] { return ask("L") == "1"; }), "its Link goes from the Room when it closes");
    }

    // 8. The link is dropped: what ran on it ends, and it heals.
    {
        std::atomic<bool> ended{ false };
        std::string rows;
        std::thread stream([&, b = book] { rows = pull(b, "big"); ended = true; });
        comes([&] { return query(here, "SELECT count(*) FROM big").size() > 1; });
        same(ask("D alice"), "dropped", "the host drops the guest");
        check(comes([&] { return ended.load(); }), "a stream on the lost link ends (after " + rows + " rows)");
        stream.join();
        check(comes([&] { return rt.yes(peer, "IsOpen"); }), "the peer links again by itself");
        same(query(book, "SELECT count(*) FROM t"), "3", "and the surface answers again, bound on the new link");
        same(pull(book, "t"), "3", "and streams again");
    }

    // 8b. Links come and go together, each answering while it is there.
    {
        std::atomic<int> answered{ 0 };
        std::vector<std::thread> guests;
        for (int g = 0; g < 6; ++g)
            guests.emplace_back([&, g]
            {
                for (int i = 0; i < 15; ++i)
                {
                    ETCS::Entity* one = rt.spawn("NetworkProvider", "Peer");
                    rt.call(one, "SetName", "guest" + std::to_string(g));
                    ETCS::Entity* s = rt.spawn("DatabaseProvider", "LocalDatabase");
                    ETCS::Entity* r = rt.child(s, "Remote");
                    // The name is free again once the Link before it has gone.
                    answered += comes([&] { return rt.yes(one, "Open", p.hub() + "/studio"); })
                             && rt.yes(r, "Bind", "book " + at(one))
                             && query(s, "SELECT count(*) FROM t") == "3" && pull2(s, g) == "3";
                    if (i % 3 == 0) { std::lock_guard<std::mutex> l(asking); ask("D guest" + std::to_string(g)); }
                    rt.call(one, "Delete");
                    rt.call(r, "Unbind");
                    rt.call(s, "Delete");
                }
            });
        for (auto& g : guests) g.join();
        check(answered == 90, "90 links, six at a time, each carried a verb and a stream: " + std::to_string(answered.load()));
        check(comes([&] { return ask("L") == "1"; }), "and none is left behind");
        same(pull(book, "t"), "3", "and the one that stayed still streams");
    }

    // 9. Names in a far Lobby last as long as their link.
    {
        ETCS::Entity* hp = rt.spawn("NetworkProvider", "Peer");
        rt.call(hp, "SetName", "alice");
        check(rt.yes(hp, "Open", p.hub() + "/hall"), "linked to the hall");
        ETCS::Entity* hall = rt.spawn("NetworkProvider", "Lobby");
        check(rt.yes(rt.child(hall, "Remote"), "Bind", "hall " + at(hp)), "a surface bound to the far Lobby");
        same(ask("A home ws://here/home quiet"), "listed", "the host lists a name of its own");
        check(rt.yes(hall, "Advertise", "den " + p.hub() + "/den chess casual") && ask("N") == "2", "a name put there is a child of the Lobby there");
        rt.call(hall, "Seats", "den 1 4");
        same(rt.call(hall, "Resolve", "den"), p.hub() + "/den", "it resolves to its address");
        same(rt.call(hall, "Find", "casual"), "1 den " + p.hub() + "/den 1 4", "it is found by a tag, with its seats");
        same(rt.call(hall, "Find", ""), "2 den " + p.hub() + "/den 1 4 home ws://here/home 0 0", "no tag finds every name");
        check(!rt.yes(hall, "Advertise", "home ws://elsewhere/x"), "a name that is taken is not replaced");
        check(!rt.yes(hall, "Withdraw", "home"), "nor withdrawn by another");
        rt.call(hp, "Close");
        check(comes([&] { return ask("N") == "1"; }), "the name leaves the Lobby when its link closes");
        rt.call(hall, "Delete");
    }

    // 10. A room hosted in this runtime, through the other one's hub.
    {
        ETCS::Entity* den = rt.spawn("NetworkProvider", "Room");
        rt.call(den, "SetName", "den");
        rt.call(den, "Publish", "here " + at(here) + " Query QueryProduce");
        rt.call(den, "HostVia", p.hub() + "/den");
        check(comes([&] { return ask("R") == "3"; }), "the hub has a Route to a room hosted elsewhere");
        ETCS::Entity* bob = rt.spawn("NetworkProvider", "Peer");
        rt.call(bob, "SetName", "bob");
        check(rt.yes(bob, "Open", p.hub() + "/den"), "a guest reaches that host through the hub");
        same(ask("S"), "1", "by a Splice there");
        auto [far, ok] = surface("here " + at(bob));
        check(ok && query(far, "SELECT count(*) FROM u") == "2", "and a verb crosses it");
        rt.call(den, "Delete");
        check(comes([&] { return ask("S") == "0" && ask("R") == "2"; }), "the Splice and the Route go with the host");
        rt.call(bob, "Close");
    }

    // 11. A socket file, and the kernel's word on who is there.
    {
        ETCS::Entity* near = rt.spawn("NetworkProvider", "Peer");
        rt.call(near, "SetName", "carol");
        check(rt.yes(near, "Open", "unix:" + p.file()), "linked by a socket file");
        const std::string me = std::to_string(::getuid());
        auto [mine, ok] = surface("mine " + at(near), "KernelWitness", me);
        check(ok && query(mine, "SELECT val FROM k") == "kernel", "what a KernelWitness guards is reached by the user it names");
        check(!surface("mine " + at(peer), "KernelWitness", me).second, "and by nobody over a network link");
        ask("W 4242424");
        check(query(mine, "SELECT val FROM k") != "kernel", "and by no other user, a surface already bound included");
        rt.call(near, "Close");
    }

    // 12. TLS under it.
    if (p.has_tls())
    {
        ETCS::Entity* safe = rt.spawn("NetworkProvider", "Peer");
        rt.call(safe, "SetName", "dave");
        check(!rt.yes(safe, "Open", p.tls() + "/studio"), "a certificate nobody vouches for is refused");
        check(rt.yes(safe, "Open", p.tls() + "/studio insecure"), "and taken when told to");
        auto [b, ok] = surface("book " + at(safe));
        check(ok && pull(b, "big") == "20000", "20000 rows over TLS");
        rt.call(safe, "Close");
    }
    else std::printf("[SKIP]  TLS: no certificate could be made (openssl)\n");

    // 13. A Session finds the hall, is found in it, and joins from it.
    {
        ETCS::Entity *a = rt.spawn("NetworkProvider", "Session"),   *b = rt.spawn("NetworkProvider", "Session");
        ETCS::Entity *pa = rt.spawn("NetworkProvider", "Peer"),     *pb = rt.spawn("NetworkProvider", "Peer");
        ETCS::Entity *la = rt.spawn("NetworkProvider", "Lobby"),    *lb = rt.spawn("NetworkProvider", "Lobby");
        ETCS::Entity *game = rt.spawn("NetworkProvider", "Room"),   *join = rt.spawn("NetworkProvider", "Peer");
        rt.call(a, "SetName", "ann");
        same(rt.call(a, "Hall", at(pa) + " " + at(la)), p.hub(), "a Session finds the hall on the first site that answers");
        check(!rt.call(b, "Hall", at(pb) + " " + at(lb)).empty() && !rt.call(b, "Name").empty(), "another, with a name made up for it");
        rt.call(game, "Publish", "game " + at(here) + " Query");
        check(!rt.yes(a, "Listed", "1"), "a Session that hosts nothing is on no list");
        const std::string where = rt.call(a, "Host", at(game) + " " + at(la) + " chess");
        check(where.compare(0, p.hub().size() + 1, p.hub() + "/") == 0, "it hosts a room and lists it");
        same(rt.call(lb, "Find", "chess"), "1 ann " + where + " 0 0", "the other finds it there");
        // Whether anyone may find it (`open`).
        same(rt.call(lb, "Find", "chess open"), "0", "it is not among the open until its host says so");
        check(rt.yes(a, "Listed", "1"), "a host says it is public");
        same(rt.call(lb, "Find", "chess open"), "1 ann " + where + " 0 0", "it is found among the open");
        check(rt.yes(a, "Listed", "0"), "then that it is not");
        same(rt.call(lb, "Find", "chess open"), "0", "it is off that list");
        same(rt.call(lb, "Find", "chess"), "1 ann " + where + " 0 0", "and still listed by its game");
        check(comes([&] { return rt.yes(b, "Join", "ann " + at(lb) + " " + at(join)); }), "and joins it by name");
        auto [g, ok] = surface("game " + at(join));
        check(ok && query(g, "SELECT count(*) FROM u") == "2", "and reaches what it publishes");
        for (ETCS::Entity* e : { join, pb, pa }) rt.call(e, "Delete");
        rt.call(game, "Delete");
        for (ETCS::Entity* e : { a, b }) rt.call(e, "Delete");
        check(comes([&] { return ask("N") == "1"; }), "and is gone from the hall with its link");
    }

    // 13a. Where it looks for a hall, and in which order: a server on this
    // machine first, then what the environment names. The host's one server
    // under four addresses, so whichever is tried first answers.
    if (portFree(8080) && portFree(8443))
    {
        std::vector<std::string> hubs;
        for (const char* host : { "127.0.0.1", "127.0.0.2", "127.0.0.3", "127.0.0.4" })
            hubs.push_back("ws://" + std::string(host) + ":" + std::to_string(p.port) + "/link");
        const std::string shut = "ws://127.0.0.1:" + std::to_string(freePort()) + "/link";
        const auto found = [&](const std::vector<std::string>& named, const std::vector<std::string>& added)
        {
            std::string env;
            for (const std::string& h : named) env += (env.empty() ? "" : ", ") + h;
            ::setenv("ETCS_HUBS", env.c_str(), 1);
            ETCS::Entity *s = rt.spawn("NetworkProvider", "Session"), *with = rt.spawn("NetworkProvider", "Peer"),
                         *l = rt.spawn("NetworkProvider", "Lobby");
            for (const std::string& h : added) rt.call(s, "AddSite", h);
            const std::string hub = rt.call(s, "Hall", at(with) + " " + at(l));
            for (ETCS::Entity* e : { with, l, s }) rt.call(e, "Delete");
            return hub;
        };
        bool first = true;
        for (size_t i = 0; i < hubs.size(); ++i)
        {
            first = first && found(hubs, {}) == hubs[0];
            std::rotate(hubs.begin(), hubs.begin() + 1, hubs.end());
        }
        check(first, "a Session tries the sites the environment names in their order");
        same(found({ shut, hubs[2], hubs[0], hubs[1] }, {}), hubs[2], "and goes on to the next when one does not answer");
        same(found({ shut }, { hubs[3], hubs[1], hubs[2] }), hubs[3], "then those it was given, in theirs");

        ETCS::Entity *web = rt.spawn("NetworkProvider", "HttpServer"), *hall = rt.spawn("NetworkProvider", "Room"),
                     *lobby = rt.spawn("NetworkProvider", "Lobby");
        rt.call(web, "SetPort", "8080");
        ETCS::Entity* hub = rt.child(web, "LinkHub");
        rt.call(web, "Start");
        rt.call(hall, "SetName", "hall");
        rt.call(hall, "Publish", "hall " + at(lobby) + " Advertise Withdraw Seats Resolve Find");
        rt.call(hall, "Host", at(hub) + " hall");
        bool here_first = true;
        for (size_t i = 0; i < hubs.size(); ++i)
        {
            here_first = here_first && found(hubs, {}) == "ws://127.0.0.1:8080/link";
            std::rotate(hubs.begin(), hubs.begin() + 1, hubs.end());
        }
        check(here_first, "but a server on this machine comes before them all");
        for (ETCS::Entity* e : { hall, web, lobby }) rt.call(e, "Delete");
        ::setenv("ETCS_HUBS", p.hub().c_str(), 1);
    }
    else std::printf("[SKIP]  the order of a Session's sites: something here has port 8080 or 8443\n");

    // 13b. Lines handed to a Shell end where its signal finds them. Those of a
    // script that is reached by `detach` or `run` do not: they are its teardown.
    {
        ETCS::SignalFlag    raised{ 0 };
        ETCS::SignalContext sig;
        sig.interrupt = &raised;
        sig.setParent(&ETCS::RootSignalContext());
        const auto lines_run = [&](bool ends_on_signal)
        {
            rt.call(here, "ExecuteRaw", "DROP TABLE IF EXISTS lines;");
            rt.call(here, "ExecuteRaw", "CREATE TABLE lines(val TEXT);");
            ETCS::ExecutionContext lines(&root, &sig);
            lines.is_root        = false;
            lines.ends_on_signal = ends_on_signal;
            lines.names["here"]  = ETCS::NameBinding{ here->getRID(), "DatabaseProvider", "LocalDatabase" };
            std::istringstream in("here.ExecuteRaw(INSERT INTO lines VALUES ('one');)\nhere.ExecuteRaw(INSERT INTO lines VALUES ('two');)\n");
            ETCS::run_script(in, "lines", lines);
            return query(here, "SELECT group_concat(val) FROM lines");
        };
        same(lines_run(true), "one,two", "lines run to their end with no signal");
        raised.store(1, std::memory_order_release);
        same(lines_run(true), "one", "and stop at the next one with it");
        same(lines_run(false), "one,two", "where a script under another's root runs its teardown");
    }

    // 13c. A stream line with an end that its type does not publish: the script
    // does not start, and the line says which one.
    {
        ETCS::SignalFlag    raised{ 0 };
        ETCS::SignalContext sig;
        sig.interrupt = &raised;
        sig.setParent(&ETCS::RootSignalContext());
        rt.call(here, "ExecuteRaw", "DROP TABLE IF EXISTS lines;");
        rt.call(here, "ExecuteRaw", "CREATE TABLE lines(val TEXT);");
        for (const char* pair : { "here.Rows() -> here.RowConsume()", "here.QueryProduce(SELECT * FROM u) -> here.Rows()" })
        {
            ETCS::ExecutionContext lines(&root, &sig);
            lines.is_root       = false;
            lines.names["here"] = ETCS::NameBinding{ here->getRID(), "DatabaseProvider", "LocalDatabase" };
            std::istringstream  in(std::string("here.ExecuteRaw(INSERT INTO lines VALUES ('ran');)\n") + pair + "\n");
            ETCS::ExecuteStatus how{};
            ETCS::run_script(in, "pair", lines, &how);
            check(how == ETCS::ExecuteStatus::Unmet && query(here, "SELECT count(*) FROM lines") == "0",
                  std::string("nothing runs of a script with '") + pair + "'");
        }
        std::string why;
        try { here->call(here, "LocalDatabase.Rows", "LocalDatabase.RowConsume", "", ctx); }
        catch (const std::exception& x) { why = x.what(); }
        same(why, "LocalDatabase publishes no Rows", "and a call from a loader is refused the same way");
    }

    // 14. A guest proposes a script, and the host decides.
    {
        ETCS::Entity* there = rt.spawn("NetworkProvider", "Room");
        check(rt.yes(rt.child(there, "Remote"), "Bind", "room " + at(peer)), "a surface bound to the far Room");
        const auto script = [&](const std::vector<std::string>& lines)
        {
            ETCS::Entity* s = rt.spawn("NetworkProvider", "Proposal");
            for (const std::string& l : lines) rt.call(s, "Add", l);
            return s;
        };
        const auto propose = [&](ETCS::Entity* s, const char* name)
        { there->call(s, "Proposal.Script", "Room.Propose", name, ctx); };
        const auto standing = [&](const std::string& name) { return rt.call(there, "Standing", name); };
        ask("Q CREATE TABLE kart(val TEXT)");
        const auto karts = [&] { return ask("Q SELECT group_concat(val) FROM kart"); };

        ETCS::Entity* red = script({ "# a red one", "requires book", "book.ExecuteRaw(INSERT INTO kart VALUES ('red');)",
                                    "spawn DatabaseProvider::LocalDatabase own", "own.Connect(" + p.dir + "/red.db)",
                                    "own.ExecuteRaw(CREATE TABLE made(val TEXT);)" });
        std::atomic<bool> back{ false };
        std::thread asker([&] { propose(red, "red"); back = true; });
        check(comes([&] { return standing("red") == "waiting"; }) && ask("P") == "1", "it waits as a child of the Room");
        ask("G alice red");
        check(karts().empty(), "the host's shell gets nothing of it before it is accepted");
        check(!rt.yes(there, "Accept", "alice red") && standing("red") == "waiting", "a guest cannot accept its own");
        check(!rt.yes(there, "Reject", "alice red") && ask("P") == "1", "nor delete it");
        ETCS::Entity* blue = script({ "requires book", "book.ExecuteRaw(INSERT INTO kart VALUES ('blue');)" });
        propose(blue, "red");
        check(!back, "nor send another under the same name, and it still waits");
        same(ask("Y alice red"), "accepted", "the host accepts it");
        check(comes([&] { return back.load(); }), "and the guest's line goes on");
        asker.join();
        check(standing("red") == "accepted" && karts().empty(), "accepted, and nothing has run by itself");
        ask("G alice red");
        same(karts(), "red", "the host's shell runs it on the host's entity");
        check(::access((p.dir + "/red.db").c_str(), R_OK) == 0, "and on one that it spawns there");

        // One that puts a part of another module's under an entity of the host's.
        ETCS::Entity* kit = script({ "requires kit", "requires book", "kit.spawn(NetworkProvider::Seal lock)", "lock.Open(s3cret)",
                                    "book.ExecuteRaw(INSERT INTO kart VALUES ('kit');)" });
        std::thread made([&] { propose(kit, "kit"); });
        comes([&] { return standing("kit") == "waiting"; });
        ask("Y alice kit");
        made.join();
        same(ask("E"), "0", "the host has an entity with no Seal");
        ask("G alice kit");
        same(ask("E"), "1", "an accepted script puts one under it, from another module");
        same(karts(), "red,kit", "and goes on after it");
        ask("Z alice kit");
        rt.call(kit, "Delete");
        ask("Q DELETE FROM kart WHERE val = 'kit'");

        back = false;
        std::thread again([&] { propose(blue, "blue"); back = true; });
        comes([&] { return standing("blue") == "waiting"; });
        same(ask("Z alice blue"), "rejected", "the host rejects one");
        check(comes([&] { return back.load(); }), "and that guest's line goes on too");
        again.join();
        check(standing("blue") == "none" && ask("P") == "1", "nothing of it is left");
        ask("G alice blue");
        same(karts(), "red", "and nothing of it runs");

        // One that streams: between two entities of the host's, and between one
        // and a surface of what this runtime publishes.
        rt.call(peer, "Publish", "here " + at(here) + " Query QueryProduce RowConsume");
        ETCS::Entity* flow = script({ "requires book", "requires room",
                                     "spawn DatabaseProvider::LocalDatabase parts", "parts.Connect(" + p.dir + "/parts.db)",
                                     "book.QueryProduce(SELECT * FROM t) -> parts.RowConsume()",
                                     "spawn DatabaseProvider::LocalDatabase far", "far.ensure(NetworkProvider::Remote link)",
                                     "link.Bind(here @room alice)",
                                     "far.QueryProduce(SELECT * FROM d) -> parts.RowConsume()",
                                     "parts.ExecuteRaw(CREATE TABLE sums AS SELECT count(*) AS n, (SELECT val FROM d) AS val FROM t;)",
                                     "parts.QueryProduce(SELECT * FROM sums) -> far.RowConsume()",
                                     "book.ExecuteRaw(INSERT INTO kart VALUES ('flowed');)" });
        std::thread sent([&] { propose(flow, "flow"); });
        comes([&] { return standing("flow") == "waiting"; });
        ask("Y alice flow");
        sent.join();
        rt.call(here, "ExecuteRaw", "DROP TABLE IF EXISTS sums;");
        ask("G alice flow");
        same(query(here, "SELECT n || ' ' || val FROM sums"), "3 dear diary",
             "an accepted script streams between two entities, and to and from one that is here");
        same(karts(), "red,flowed", "and goes on after it");
        ask("Z alice flow");
        rt.call(flow, "Delete");
        ask("Q DELETE FROM kart WHERE val = 'flowed'");

        ETCS::Entity* bad = rt.spawn("NetworkProvider", "Proposal");
        check(!rt.yes(bad, "Add", "run other.etcs") && !rt.yes(bad, "Add", "detach other.etcs")
              && !rt.yes(bad, "Add", "not a line"), "a line that names another script, or is none, is refused");
        check(!rt.yes(bad, "Add", "# a comment\nbook.ExecuteRaw(DROP TABLE kart;)")
              && !rt.yes(bad, "Add", "# \x1b[2K"), "and one that hides another, or itself, from who reads it");
        same(ask("O"), "ran", "the host proposes one of its own");
        same(karts(), "red,host", "and needs nobody's word to run it");

        // As many as a guest may have standing, and then the link goes.
        std::vector<std::thread> many;
        std::atomic<int> returned{ 0 };
        for (int i = 0; i < 10; ++i)
            many.emplace_back([&, i] { propose(blue, ("b" + std::to_string(i)).c_str()); ++returned; });
        check(comes([&] { return returned == 3; }) && ask("P") == "9", "a guest has eight standing at most, the accepted one included");
        ask("D alice");
        for (auto& m : many) m.join();
        check(comes([&] { return ask("P") == "1"; }), "and they go with its link, all but the host's own");
        same(ask("E"), "1", "what one of hers made is the host's, and stays");
        for (ETCS::Entity* e : { red, blue, bad }) rt.call(e, "Delete");
        check(comes([&] { return rt.yes(peer, "IsOpen"); }), "the peer links again");
    }

    // 15. The room goes, with a guest linked.
    same(ask("X"), "gone", "a Room is deleted with a guest linked");
    check(comes([&] { return !rt.yes(peer, "IsOpen"); }), "the guest sees its link go");
    check(query(book, "SELECT count(*) FROM t") != "3", "and its surface answers for nothing");
    rt.call(peer, "Delete");

    // 16. The host is interrupted with a script streaming. It ends by itself
    // only if the signal reaches both halves of the pair (main waits for it).
    same(ask("T"), "running", "the host runs a script whose stream has no end");
    check(comes([&] { return ::access((p.dir + "/into.db-journal").c_str(), F_OK) == 0; }), "and it has begun");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ::kill(ask.pid, SIGINT);
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 7 && std::string(argv[1]) == "host")
        return host(Places{ argv[2], std::atoi(argv[3]), std::atoi(argv[4]) }, std::atoi(argv[5]), std::atoi(argv[6]));

    char dir[] = "/tmp/etcs_link_XXXXXX";
    if (!::mkdtemp(dir)) return 1;
    Places p{ dir, freePort(), freePort() };
    ::setenv("ETCS_HUBS", (p.hub()).c_str(), 1);
    const std::string make = "openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=localhost -keyout " + p.key()
                           + " -out " + p.cert() + " >/dev/null 2>&1";
    if (std::system(make.c_str()) != 0) std::remove(p.cert().c_str());

    int to[2], from[2];
    if (::pipe(to) || ::pipe(from)) return 1;
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        ::close(to[1]); ::close(from[0]);
        std::string a = std::to_string(p.port), b = std::to_string(p.tls_port), c = std::to_string(to[0]), d = std::to_string(from[1]);
        char* args[] = { argv[0], const_cast<char*>("host"), dir, a.data(), b.data(), c.data(), d.data(), nullptr };
        ::execv("/proc/self/exe", args);
        ::_exit(127);
    }
    ::close(to[0]); ::close(from[1]);
    guest(p, Host{ to[1], from[0], pid });
    ::close(to[1]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the host exited cleanly");
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
