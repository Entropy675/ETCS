// RowConsumeTesterLoader.cc
//
// What one connection's transaction belongs to while rows are streamed into it.
// The stream that stays open is a view whose third row takes a few seconds to
// compute, so rows one and two have arrived and the stream has not ended.
//
// Needs DatabaseProvider.so beside the binary.

#include "../ETCS.h"

#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

namespace
{
int g_pass = 0, g_fail = 0;
void same(const std::string& got, const std::string& want, const std::string& what)
{
    const bool ok = got == want;
    std::printf("[%s]  %s%s\n", ok ? "PASS" : "FAIL", what.c_str(), ok ? "" : (" -- got '" + got + "', wanted '" + want + "'").c_str());
    std::fflush(stdout);
    ++(ok ? g_pass : g_fail);
}
void pause_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}

int main()
{
    WIRE_CONTEXT();
    for (const char* f : { "/tmp/rc_src.db", "/tmp/rc_to.db", "/tmp/rc_to.db-wal", "/tmp/rc_to.db-shm", "/tmp/rc_src.db-wal", "/tmp/rc_src.db-shm", "/tmp/rc_held.db" })
        std::remove(f);

    auto spawn = [&](const char* file) {
        ETCS::Entity* e = ETCS::spawn_entity("DatabaseProvider", "LocalDatabase", env, loader);
        if (e) e->call("LocalDatabase.Connect", file, ctx);
        return e;
    };
    ETCS::Entity* src = spawn("/tmp/rc_src.db");
    ETCS::Entity* src2 = spawn("/tmp/rc_src.db");
    ETCS::Entity* to  = spawn("/tmp/rc_to.db");
    ETCS::Entity* see = spawn("/tmp/rc_to.db");     // another connection: it sees only what is committed
    if (!src || !src2 || !to || !see) { std::printf("[FAIL]  DatabaseProvider did not load\n"); return 1; }

    auto run = [&](ETCS::Entity* e, const std::string& sql) { e->call("LocalDatabase.ExecuteRaw", sql.c_str(), ctx); };
    auto ask = [&](ETCS::Entity* e, const std::string& sql) {
        ETCS::Buffer b;
        b.writeRaw(sql.data(), sql.size());
        e->call("LocalDatabase.Query", b, ctx);
        std::string s = b.toString();
        while (!s.empty() && s.back() == '\n') s.pop_back();
        return s;
    };
    // rows of `from` in `producer`, into `to`, on this thread until the stream ends
    auto stream = [&](ETCS::Entity* producer, const char* from, ETCS::SignalContext sc) {
        ETCS::Buffer q((std::string("SELECT * FROM ") + from).c_str());
        to->call(producer, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume", q, sc);
    };

    run(to,  "PRAGMA journal_mode=WAL;");
    run(src, "PRAGMA journal_mode=WAL;");
    run(src, "CREATE TABLE quick(v TEXT); INSERT INTO quick VALUES ('q1'), ('q2');");
    run(src, "CREATE VIEW slow AS SELECT 'a' AS v UNION ALL SELECT 'b' UNION ALL SELECT CAST((WITH RECURSIVE c(i) AS"
             " (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i < 40000000) SELECT count(*) FROM c) AS TEXT);");
    run(to,  "CREATE TABLE mine(v TEXT); CREATE TABLE quick(v TEXT); CREATE TABLE slow(v TEXT);");

    // 1. A transaction the script has open is the script's.
    to->call("LocalDatabase.BeginTransaction", "", ctx);
    run(to, "INSERT INTO mine VALUES ('held')");
    stream(src, "quick", ctx);
    same(ask(see, "SELECT count(*) FROM mine"), "0", "a stream does not commit a transaction the script has open");
    to->call("LocalDatabase.Rollback", "", ctx);
    same(ask(to, "SELECT count(*) FROM mine"), "0", "and the script can still roll it back");
    same(ask(to, "SELECT count(*) FROM quick"), "0", "no row of that stream ran inside it");

    // 2. Another stream on the same connection, while one is open.
    {
        const auto t0 = std::chrono::steady_clock::now();
        std::thread slow([&] { stream(src, "slow", ctx); });
        pause_ms(700);
        std::thread second([&] { stream(src2, "quick", ctx); });
        pause_ms(700);
        same(ask(see, "SELECT count(*) FROM slow"), "0", "a second stream does not commit the first one's rows");
        slow.join();
        second.join();
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        same(ask(see, "SELECT count(*) FROM slow"), "3", "the first stream's rows are all there when it ends");
        same(ask(see, "SELECT count(*) FROM quick"), "2", "and so are the second one's");
        std::printf("        (both took %lld ms)\n", static_cast<long long>(took));
    }

    // 3. A blob stored on the same connection, while a stream is open.
    {
        ETCS::Root host(ctx);
        ETCS::Entity* rec = nullptr;
        if (ETCS::ResolveEvent{ "DatabaseProvider", &host }())
        {
            auto& catalog = host.module_.catalog();
            const auto type = catalog.find("BlobRecord");
            if (type != catalog.end() && type->second.makeChildFunc) rec = type->second.makeChildFunc(to);
        }
        if (!rec) { std::printf("[FAIL]  no BlobRecord child could be made\n"); return 1; }
        run(to, "DELETE FROM slow");
        std::thread slow([&] { stream(src, "slow", ctx); });
        pause_ms(700);
        std::thread blob([&] { ETCS::Buffer q("SELECT * FROM quick"); rec->call(src2, "LocalDatabase.RowProduce", "BlobRecord.Fill", q, ctx); });
        pause_ms(700);
        same(ask(see, "SELECT count(*) FROM slow"), "0", "storing a blob does not commit the stream's rows");
        slow.join();
        blob.join();
        same(ask(see, "SELECT count(*) FROM slow"), "3", "which are all there when it ends");
        same(ask(see, "SELECT count(*) FROM blob_records"), "1", "and the blob is stored");
    }

    // 8. ExecuteTransaction on the same connection, while a stream is open.
    {
        run(to, "DELETE FROM slow; DELETE FROM mine");
        std::thread slow([&] { stream(src, "slow", ctx); });
        pause_ms(700);
        std::thread tx([&] { to->call("LocalDatabase.ExecuteTransaction", "INSERT INTO mine VALUES ('tx')", ctx); });
        pause_ms(700);
        same(ask(see, "SELECT count(*) FROM slow"), "0", "ExecuteTransaction does not commit the stream's rows");
        slow.join();
        tx.join();
        same(ask(see, "SELECT count(*) FROM slow"), "3", "which are all there when it ends");
        same(ask(see, "SELECT count(*) FROM mine"), "1", "and its own statement is committed");

        run(to, "DELETE FROM slow; DELETE FROM mine");
        std::thread again([&] { stream(src, "slow", ctx); });
        pause_ms(700);
        std::thread bad([&] { to->call("LocalDatabase.ExecuteTransaction", "INSERT INTO nowhere VALUES (1)", ctx); });
        again.join();
        bad.join();
        same(ask(see, "SELECT count(*) FROM slow"), "3", "one that fails does not roll back the stream's rows");
    }

    // 9. A script's open transaction, and what else makes one on that connection.
    {
        run(to, "DELETE FROM mine");
        to->call("LocalDatabase.BeginTransaction", "", ctx);
        run(to, "INSERT INTO mine VALUES ('held')");
        to->call("LocalDatabase.ExecuteTransaction", "INSERT INTO mine VALUES ('tx')", ctx);
        same(ask(see, "SELECT count(*) FROM mine"), "0", "ExecuteTransaction does not commit it");
        same(ask(to, "SELECT count(*) FROM mine"), "1", "and runs nothing inside it");

        ETCS::Root host(ctx);
        ETCS::Entity* rec = nullptr;
        if (ETCS::ResolveEvent{ "DatabaseProvider", &host }())
        {
            auto& catalog = host.module_.catalog();
            const auto type = catalog.find("BlobRecord");
            if (type != catalog.end() && type->second.makeChildFunc) rec = type->second.makeChildFunc(to);
        }
        if (!rec) { std::printf("[FAIL]  no BlobRecord child could be made\n"); return 1; }
        run(src, "CREATE TABLE other(v TEXT); INSERT INTO other VALUES ('another body');");
        const std::string blobs = ask(see, "SELECT count(*) FROM blob_records");
        ETCS::Buffer q("SELECT * FROM other");
        rec->call(src2, "LocalDatabase.RowProduce", "BlobRecord.Fill", q, ctx);
        same(ask(see, "SELECT count(*) FROM mine"), "0", "a blob store does not commit it");
        same(ask(to, "SELECT count(*) FROM blob_records"), blobs, "and stores nothing inside it");

        to->call("LocalDatabase.DropRecords", "0", ctx);
        same(ask(see, "SELECT count(*) FROM mine"), "0", "DropRecords does not commit it");

        to->call("LocalDatabase.Rollback", "", ctx);
        same(ask(see, "SELECT count(*) FROM mine"), "0", "and the script can still roll it back");
    }

    // 10. A script's Commit and Rollback, while a stream has the transaction.
    for (const char* verb : { "LocalDatabase.Commit", "LocalDatabase.Rollback" })
    {
        const std::string name = std::string(verb).substr(14);
        run(to, "DELETE FROM slow");
        std::thread slow([&] { stream(src, "slow", ctx); });
        pause_ms(700);
        std::thread end([&] { to->call(verb, "", ctx); });
        pause_ms(700);
        same(ask(see, "SELECT count(*) FROM slow"), "0", "a script's " + name + " does not end the stream's transaction");
        slow.join();
        end.join();
        same(ask(see, "SELECT count(*) FROM slow"), "3", "and the stream's rows are all there when it ends");
    }

    // 11. A wait for the connection ends when the one waiting is told to stop.
    {
        struct Waiter { const char* what; std::function<void(ETCS::SignalContext)> call; };
        const Waiter waiters[] = {
            { "ExecuteTransaction", [&](ETCS::SignalContext sc) { to->call("LocalDatabase.ExecuteTransaction", "INSERT INTO mine VALUES ('tx')", sc); } },
            { "Commit",             [&](ETCS::SignalContext sc) { to->call("LocalDatabase.Commit", "", sc); } },
            { "a second stream",    [&](ETCS::SignalContext sc) { stream(src2, "quick", sc); } },
        };
        for (const Waiter& w : waiters)
        {
            run(to, "DELETE FROM slow; DELETE FROM mine; DELETE FROM quick");
            ETCS::SignalFlag    stop{ 0 };
            ETCS::SignalContext sc;
            sc.setParent(&ctx); sc.interrupt = &stop;
            std::thread slow([&] { stream(src, "slow", ctx); });
            pause_ms(700);
            std::thread waiting([&] { w.call(sc); });
            pause_ms(700);
            stop.store(1);
            ETCS::Cross();
            waiting.join();
            same(ask(see, "SELECT count(*) FROM slow"), "0", std::string("a stopped wait returns while the stream goes on: ") + w.what);
            slow.join();
            same(ask(see, "SELECT count(*) FROM mine") + " " + ask(see, "SELECT count(*) FROM quick"), "0 0", std::string("and nothing of it ran: ") + w.what);
        }
    }

    // 4. As before: a statement that fails is skipped, the rest are kept.
    run(to, "DELETE FROM quick; CREATE UNIQUE INDEX quick_v ON quick(v);");
    run(src, "INSERT INTO quick VALUES (NULL);");
    run(to, "CREATE TRIGGER no_q1 BEFORE INSERT ON quick WHEN new.v = 'q1' BEGIN SELECT RAISE(ABORT, 'no'); END;");
    stream(src, "quick", ctx);
    same(ask(see, "SELECT count(*) FROM quick"), "2", "one failed statement, the other rows are kept");

    // 5. As before: an interrupted stream keeps what had arrived.
    {
        run(to, "DELETE FROM slow");
        ETCS::SignalFlag    stop{ 0 };
        ETCS::SignalContext sc;
        sc.setParent(&ctx); sc.interrupt = &stop;
        std::thread t([&] { stream(src, "slow", sc); });
        pause_ms(700);
        stop.store(1);
        ETCS::Cross();
        t.join();
        same(ask(see, "SELECT count(*) FROM slow"), "2", "a stopped stream keeps the rows that had arrived");
    }

    // 6. The connection is free afterwards.
    to->call("LocalDatabase.BeginTransaction", "", ctx);
    run(to, "INSERT INTO mine VALUES ('after')");
    to->call("LocalDatabase.Commit", "", ctx);
    same(ask(see, "SELECT count(*) FROM mine"), "1", "and no transaction is left open");

    // 7. A commit that is refused: a reader holds the file, so it cannot be written.
    {
        std::remove("/tmp/rc_held.db");
        ETCS::Entity* held   = spawn("/tmp/rc_held.db");
        ETCS::Entity* reader = spawn("/tmp/rc_held.db");
        run(held, "CREATE TABLE quick(v TEXT);");
        reader->call("LocalDatabase.BeginTransaction", "", ctx);
        ask(reader, "SELECT count(*) FROM quick");
        ETCS::Buffer q("SELECT * FROM quick");
        held->call(src, "LocalDatabase.QueryProduce", "LocalDatabase.RowConsume", q, ctx);
        reader->call("LocalDatabase.Commit", "", ctx);
        same(ask(reader, "SELECT count(*) FROM quick"), "0", "a refused commit keeps nothing");
        held->call("LocalDatabase.BeginTransaction", "", ctx);
        run(held, "INSERT INTO quick VALUES ('next')");
        held->call("LocalDatabase.Commit", "", ctx);
        same(ask(reader, "SELECT count(*) FROM quick"), "1", "and the connection writes again");
    }

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
