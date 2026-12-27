/*
 * RemoteStreamTesterLoader -- two ETCS runtimes, one stream edge between them.
 *
 * Built to collapse the StrategySocket path: a stream pair with one half in
 * ANOTHER runtime (Entity::callRemote / serveRemoteStream, MirrorBuffer's
 * remote half). Two processes, because EventNode is one per process: the
 * loader forks before either side wires its context, and each side then runs
 * its own runtime with
 *
 *   - a LocalDatabase it SERVES (its own sqlite file), and
 *   - a LocalDatabase PROXY standing for the other side's, whose remote wire
 *     is a broker that dials the other side on 127.0.0.1.
 *
 * The broker is this loader, not core: it plays the "name server equivalent"
 * the readme puts in front of every remote connection. It implements
 * IWireRemote::RemoteStream (connect, hand the fd back) on the asking side,
 * and accept -> Entity::serveRemoteStream on the serving side.
 *
 * Side A (the parent) drives and checks; side B (the child) serves, and
 * answers queries about its own database over a control pipe.
 *
 * Cases:
 *   1. far producer:  B.QueryProduce -> A.RowConsume   (A's table fills)
 *   2. far consumer:  A.QueryProduce -> B.RowConsume   (B's table fills)
 *   3. offers refused: wrong tag hash, unknown tag -- nothing streams, both
 *      sides say why, and B still serves afterwards
 *   4. asking producer drops mid-stream: B's consumer ends, keeps what came
 *   5. asking consumer drops mid-stream: B's producer ends, B's serve returns
 *
 * Built into bin/ (modules load from beside the loader):  bin/Run_RemoteStreamTesterLoader
 */
#include "../ETCS.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

namespace
{
int g_pass = 0, g_fail = 0;
void check(bool ok, const std::string& what)
{
    std::printf("%s  %s\n", ok ? "[PASS]" : "[FAIL]", what.c_str());
    std::fflush(stdout);
    (ok ? g_pass : g_fail)++;
}

int listenLocal(int& port)
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(fd, 16) != 0)
    { ::close(fd); return -1; }
    socklen_t len = sizeof(a);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    port = ntohs(a.sin_port);
    return fd;
}

int dialLocal(int port)
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<uint16_t>(port));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { ::close(fd); return -1; }
    return fd;
}

// The broker's asking half: the proxy's wire. Every stream on it is a fresh
// connection to the other runtime's listener.
struct LocalhostBroker : ETCS::IWireRemote
{
    int far_port = 0;
    bool RemoteWork(const ETCS::Buffer&, ETCS::Buffer&, const ETCS::SignalContext&) override { return false; }
    int  RemoteStream(const ETCS::Buffer&, const ETCS::Buffer&, bool, const ETCS::SignalContext&) override
    { return dialLocal(far_port); }
};

// The broker's serving half: accept, hand the fd to the served entity on a
// thread of its own, count what came back.
struct Listener
{
    int fd = -1;
    ETCS::Entity* served = nullptr;
    ETCS::SignalContext* ctx = nullptr;
    std::atomic<int> accepted{0}, ran{0}, refused{0};
    std::thread th;
    void start()
    {
        th = std::thread([this]
        {
            while (true)
            {
                int c = ::accept(fd, nullptr, nullptr);
                if (c < 0) return;   // listener shut down
                ++accepted;
                std::thread([this, c]
                {
                    if (served->serveRemoteStream(c, *ctx)) ++ran; else ++refused;
                }).detach();
            }
        });
    }
    void stop() { ::shutdown(fd, SHUT_RDWR); ::close(fd); if (th.joinable()) th.join(); }
};

std::string query(ETCS::Entity* db, const char* sql, ETCS::SignalContext& ctx)
{
    ETCS::Buffer b(sql);
    db->call("LocalDatabase.Query", b, ctx);
    std::string s = b.toString();
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

// Control pipe lines, one per request and one per answer.
bool writeLine(int fd, const std::string& s) { std::string l = s + "\n"; return ::write(fd, l.data(), l.size()) == (ssize_t)l.size(); }
bool readLine(int fd, std::string& out)
{
    out.clear();
    char c;
    while (true)
    {
        ssize_t r = ::read(fd, &c, 1);
        if (r <= 0) return false;
        if (c == '\n') return true;
        out += c;
    }
}

// Waits on B's served count over the control pipe: B blocks the answer until
// its serve count reaches n, which is how A learns a far serve has returned
// without any clock.
std::string askB(int to_b, int from_b, const std::string& req)
{
    std::string ans;
    writeLine(to_b, req);
    readLine(from_b, ans);
    return ans;
}

ETCS::Entity* openDb(const char* path, ETCS::ExecutionContext& env, ETCS::ExecSource& loader,
                     ETCS::SignalContext& ctx)
{
    std::remove(path);
    ETCS::Entity* db = ETCS::spawn_entity("DatabaseProvider", "LocalDatabase", env, loader);
    if (db) db->call("LocalDatabase.Connect", path, ctx);
    return db;
}

int runB(int listen_fd, int a_port, int ctl_in, int ctl_out)
{
    WIRE_CONTEXT();
    ETCS::Entity* db = openDb("/tmp/etcs_remote_b.db", env, loader, ctx);
    if (!db) return 2;
    db->call("LocalDatabase.ExecuteTransaction",
        "CREATE TABLE t(id INTEGER PRIMARY KEY, val TEXT);"
        "INSERT INTO t(val) VALUES ('b1'),('b2'),('b3');"
        "CREATE TABLE big(id INTEGER PRIMARY KEY, val TEXT);", ctx);
    {
        std::string ins = "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<20000) "
                          "INSERT INTO big(val) SELECT 'row-' || i FROM n;";
        db->call("LocalDatabase.ExecuteRaw", ins.c_str(), ctx);
    }
    (void)a_port;
    Listener l;
    l.fd = listen_fd; l.served = db; l.ctx = &ctx;
    l.start();
    writeLine(ctl_out, "ready");
    std::string req;
    while (readLine(ctl_in, req))
    {
        if (req == "quit") break;
        if (req.rfind("Q ", 0) == 0) { writeLine(ctl_out, query(db, req.c_str() + 2, ctx)); continue; }
        if (req.rfind("served ", 0) == 0)
        {
            // Answer once `n` serves have returned. The wait is on the serve
            // threads' own counters, re-read after each serve ends: a
            // condition, not a deadline. Bounded by the cases themselves.
            const int n = std::stoi(req.substr(7));
            while (l.ran.load() + l.refused.load() < n) std::this_thread::yield();
            writeLine(ctl_out, std::to_string(l.ran.load()) + " " + std::to_string(l.refused.load()));
            continue;
        }
        writeLine(ctl_out, "?");
    }
    l.stop();
    db->call("LocalDatabase.Disconnect", "", ctx);
    return 0;
}

int runA(int listen_fd, int b_port, int to_b, int from_b)
{
    WIRE_CONTEXT();
    ETCS::Entity* db = openDb("/tmp/etcs_remote_a.db", env, loader, ctx);
    ETCS::Entity* proxyB = ETCS::spawn_entity("DatabaseProvider", "LocalDatabase", env, loader);
    if (!db || !proxyB) { check(false, "spawn LocalDatabase on side A"); return 1; }
    db->call("LocalDatabase.ExecuteTransaction",
        "CREATE TABLE u(id INTEGER PRIMARY KEY, val TEXT);"
        "INSERT INTO u(val) VALUES ('a1'),('a2');", ctx);
    LocalhostBroker broker;
    broker.far_port = b_port;
    proxyB->setRemoteWire(&broker);
    Listener l;   // A serves too, so the edge exists in both directions
    l.fd = listen_fd; l.served = db; l.ctx = &ctx;
    l.start();

    std::string ready;
    readLine(from_b, ready);
    check(ready == "ready", "side B runtime up");
    int served = 0;

    // 1. Far producer: B's QueryProduce, A's RowConsume inline on this frame.
    db->call(proxyB, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume",
             "SELECT * FROM t", ctx);
    ++served;
    check(query(db, "SELECT count(*) FROM t", ctx) == "3",
          "far producer: B.QueryProduce -> A.RowConsume mirrored 3 rows into A");
    check(query(db, "SELECT group_concat(val) FROM t", ctx) == "b1,b2,b3",
          "far producer: rows arrive whole and in order");
    check(askB(to_b, from_b, "served " + std::to_string(served)) == "1 0",
          "far producer: B's serve returned and ran");

    // 2. Far consumer: A's QueryProduce on the pool, B's RowConsume there.
    //    This frame returns only after B's consumer has.
    proxyB->call(db, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume",
                 "SELECT * FROM u", ctx);
    ++served;
    check(askB(to_b, from_b, "Q SELECT count(*) FROM u") == "2",
          "far consumer: A.QueryProduce -> B.RowConsume mirrored 2 rows into B");
    check(askB(to_b, from_b, "served " + std::to_string(served)) == "2 0",
          "far consumer: B's serve returned and ran");

    const HASH_TYPE h = proxyB->tagHash(ETCS::Buffer("LocalDatabase"));
    check(h != 0, "the proxy holds LocalDatabase's tag hash");

    auto rawHalf = [&](bool produces, int& fd_out, ETCS::SharedPage*& page,
                       ETCS::MirrorBuffer& half)
    {
        fd_out = dialLocal(b_port);
        page = ETCS::SharedPage::allocate(db->getArena(), db->getRID());
        half.bindContext(ctx);
        ETCS::MirrorBuffer::makeRemoteHalf(half, produces, page, fd_out,
                                           produces ? db->getRID() : 0,
                                           produces ? 0 : db->getRID(), nullptr);
    };

    // 3. Refusals.
    {
        int fd; ETCS::SharedPage* page; ETCS::MirrorBuffer half;
        rawHalf(true, fd, page, half);
        std::string why;
        const bool ok = half.offerRemote(ETCS::Buffer("LocalDatabase.RowConsume"), h + 1, why);
        check(!ok && why.find("hashes differently") != std::string::npos,
              "wrong tag hash refused, with the reason: " + why);
        ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
        ++served;
    }
    {
        int fd; ETCS::SharedPage* page; ETCS::MirrorBuffer half;
        rawHalf(true, fd, page, half);
        std::string why;
        const bool ok = half.offerRemote(ETCS::Buffer("NoSuchTag.Thing"), h, why);
        check(!ok && why.find("no tag") != std::string::npos,
              "unknown tag refused, with the reason: " + why);
        ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
        ++served;
    }
    check(askB(to_b, from_b, "served " + std::to_string(served)) == "2 2",
          "refusals: B counted two refused offers and ran nothing for them");

    // 4. Asking producer drops mid-stream: two statements, then the fd goes.
    {
        int fd; ETCS::SharedPage* page; ETCS::MirrorBuffer half;
        rawHalf(true, fd, page, half);
        std::string why;
        const bool ok = half.offerRemote(ETCS::Buffer("LocalDatabase.RowConsume"), h, why);
        check(ok, "producer-drop: offer accepted" + (why.empty() ? std::string() : ": " + why));
        ETCS::Buffer s1("CREATE TABLE IF NOT EXISTS dropped(x INTEGER);");
        ETCS::Buffer s2("INSERT INTO dropped VALUES (1);");
        check(half.writeRaw(s1) && half.writeRaw(s2), "producer-drop: two frames written");
        ETCS::MirrorBuffer::teardownRemoteHalf(half, page);   // no closeWrite: an abrupt drop
        ++served;
    }
    check(askB(to_b, from_b, "served " + std::to_string(served)) == "3 2",
          "producer-drop: B's consumer ended on the drop and its serve returned");
    check(askB(to_b, from_b, "Q SELECT count(*) FROM dropped") == "1",
          "producer-drop: B kept what arrived before the drop");

    // 5. Asking consumer drops mid-stream: read a few frames of 20000 rows,
    //    then the fd goes. B's producer has to end on the failed write.
    {
        int fd = dialLocal(b_port);
        ETCS::SharedPage* page = ETCS::SharedPage::allocate(db->getArena(), db->getRID());
        ETCS::MirrorBuffer half(ETCS::Buffer("SELECT * FROM big"), ctx);
        ETCS::MirrorBuffer::makeRemoteHalf(half, false, page, fd, 0, db->getRID(), nullptr);
        std::string why;
        const bool ok = half.offerRemote(ETCS::Buffer("LocalDatabase.QueryProduce"), h, why);
        check(ok, "consumer-drop: offer accepted" + (why.empty() ? std::string() : ": " + why));
        int got = 0;
        ETCS::Buffer f;
        while (got < 5 && half.readRaw(f)) ++got;
        check(got == 5, "consumer-drop: frames arrived before the drop");
        ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
        ++served;
    }
    check(askB(to_b, from_b, "served " + std::to_string(served)) == "4 2",
          "consumer-drop: B's producer ended on the drop and its serve returned");

    // B still serves after all of it.
    db->call("LocalDatabase.ExecuteRaw", "DROP TABLE t;", ctx);
    db->call(proxyB, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume",
             "SELECT * FROM t", ctx);
    ++served;
    check(query(db, "SELECT count(*) FROM t", ctx) == "3",
          "after drops and refusals: B still serves a whole stream");

    writeLine(to_b, "quit");
    proxyB->setRemoteWire(nullptr);
    l.stop();
    db->call("LocalDatabase.Disconnect", "", ctx);
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    // No SIGPIPE handling here on purpose: a dropped peer has to be EPIPE
    // from MirrorBuffer itself (fdio::write), whatever the host does.

    // Side B: this same binary, re-executed, so it starts as a fresh process
    // with its own EventNode and ordering thread (a bare fork would inherit
    // the parent's loader state without its threads).
    if (argc == 6 && std::string(argv[1]) == "serve")
        return runB(std::atoi(argv[2]), std::atoi(argv[3]), std::atoi(argv[4]), std::atoi(argv[5]));

    int a_port = 0, b_port = 0;
    int la = listenLocal(a_port), lb = listenLocal(b_port);
    int to_b[2], from_b[2];
    if (la < 0 || lb < 0 || ::pipe(to_b) || ::pipe(from_b))
    { std::printf("[FAIL]  could not set up localhost listeners\n"); return 1; }

    pid_t pid = ::fork();
    if (pid == 0)
    {
        ::close(la); ::close(to_b[1]); ::close(from_b[0]);
        std::string s_l = std::to_string(lb), s_p = std::to_string(a_port),
                    s_i = std::to_string(to_b[0]), s_o = std::to_string(from_b[1]);
        char* args[] = { argv[0], const_cast<char*>("serve"), s_l.data(), s_p.data(),
                         s_i.data(), s_o.data(), nullptr };
        ::execv("/proc/self/exe", args);
        ::_exit(127);
    }
    ::close(lb); ::close(to_b[0]); ::close(from_b[1]);
    runA(la, b_port, to_b[1], from_b[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "side B exited cleanly");
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
