// HallTesterLoader.cc
//
// THE HALL: WHERE A BATTLE IS FOUND, AND HOW A RUNTIME WITH NO PAGE GETS
// THERE. NetworkProvider's Lobby searched (HallQuery.h, Lobby.Find), a
// battle's line in it (KartBattle's HallConcrete, SetListing), and the words
// a page fills its session scripts in with kept by the runtime (Session.h):
//
//   1. THE QUERY. Fields, tags, words, negation, alternatives, numbers as
//      numbers, sorts with what lacks a field last either way, the fields
//      shown, a limit; a name is the entry's place in the line whatever its
//      words claim; a query that is not one is refused.
//   2. A PAGE AT A TIME. Lobby.Find answers fit one Buffer and page through
//      every entry exactly once, where List is cut at the Buffer's end.
//   3. A BATTLE'S LINE. Hosting into a hall: its drivers and karts, its map,
//      length and phase, and the host's listing -- a place, tags -- always
//      one Buffer; made private it is withdrawn, public it is back at once.
//   4. A SESSION'S WORDS. A name made up as a page makes one; a hub checked;
//      a battle picked from the hall by a query, not this runtime's own.
//   5. WITH NO PAGE. Over a hub on this machine (as the site's): the hall
//      linked by NetworkProvider/scripts/session_online.etcs, a battle hosted
//      by KartProvider/scripts/kart_online_host.etcs and listed there, and
//      another runtime's battle joining it by kart_online_join.etcs -- the
//      scripts scripts/kart.etcs's prompt runs, as they are.
//
//   ./Run_HallTesterLoader
//
// No display. Plain sockets on 127.0.0.1 (no TLS: the hub's certificate is
// the transport's business, tested elsewhere).

#include "../ETCS.h"
#include "../modules/NetworkProvider/NetworkProvider/HallQuery.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

static int g_fail = 0;
static void check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_fail;
}
static std::string verb(ETCS::Entity* e, const std::string& action, const std::string& args = "")
{
    ETCS::Buffer a(action.c_str()), d(args.c_str());
    e->call(a, d);
    return d.toString();
}
// The names of what a query picks, in its order.
static std::string names(const std::string& listing, const std::string& q)
{
    const hall_query::Result r = hall_query::run(listing, q + " show:name");
    if (!r.bad.empty()) return "refused: " + r.bad;
    std::string out;
    for (const std::string& n : r.rows) out += (out.empty() ? "" : " ") + n;
    return out;
}
static bool waitFor(const std::function<bool()>& f, int ms = 8000)
{
    for (int i = 0; i < ms / 10; ++i) { if (f()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    return f();
}

int main()
{
    // As the runtime does at its start (CommandExecutor.h, shell_startup): a
    // link whose far end went is an error on the write, not the process's end.
    ::signal(SIGPIPE, SIG_IGN);
    WIRE_CONTEXT();
    std::printf("=== The hall ===\n");

    // ── 1. the query ────────────────────────────────────────────────────
    std::printf("\n-- 1. the query --\n");
    const std::string hall =
        "alice kart 0a1b 1 8 map=desert secs=180 phase=lobby loc=Europe/Paris #casual #en\n"
        "bob kart 0b2c 7 8 map=bowl secs=60 phase=playing loc=America/Toronto #pro\n"
        "carol kart 0c3d 3 8 map=desert secs=300 phase=lobby loc=Europe/Berlin\n"
        "dave chess d4 open bob\n"
        "erin kart - 8 8 map=lava secs=120 phase=results #casual\n"
        "frank golf f6 2 4\n"
        "mallory kart m1 1 8 name=alice map=desert\n"
        "ranked1 ranked t1 open open\n";
    check(names(hall, "kind=kart") == "alice bob carol erin mallory", "a kind: every one of it, in the hall's own order (by name)");
    check(names(hall, "kind=kart free>0 sort:players") == "alice mallory carol bob",
          "a place free, the fewest drivers first (free and players from the line's two counts); a tie by name");
    check(names(hall, "kind=kart sort:-players") == "erin bob carol alice mallory", "...the most first");
    check(names(hall, "map=desert|lava") == "alice carol erin mallory", "a field's alternatives");
    check(names(hall, "#casual") == "alice erin" && names(hall, "#CASUAL") == "alice erin" && names(hall, "kind=kart -#casual") == "bob carol mallory",
          "a tag, folded, and not a tag");
    check(names(hall, "loc^europe") == "alice carol" && names(hall, "loc~toronto") == "bob" && names(hall, "toronto") == "bob",
          "starts with, holds, and a word anywhere in the line");
    check(names(hall, "kind=kart -loc^europe") == "bob erin mallory" && names(hall, "map!=desert") == "bob erin",
          "what lacks a field fails its test (and so passes it negated): != is of those that have it");
    check(names(hall, "secs>99") == "alice carol erin" && names(hall, "secs>=180 secs<300") == "alice",
          "numbers compare as numbers (180 > 99, as text it is not), and every term must hold");
    check(names(hall, "name=alice") == "alice" && names(hall, "$3=open") == "dave ranked1",
          "a name is the line's first word, whatever its words claim; $n is the n-th word");
    check(names(hall, "players>0") == "alice bob carol erin frank mallory" && names(hall, "-kind=kart") == "dave frank ranked1",
          "a line without counts has no players (chess's seats are names)");
    {
        const hall_query::Result r = hall_query::run(hall, "kind=kart sort:name show:name,players,places,free,map,tags");
        std::string all;
        for (const std::string& row : r.rows) all += row + "|";
        std::printf("        (%s)\n", all.c_str());
        check(all == "alice 1 8 7 desert casual,en|bob 7 8 1 bowl pro|carol 3 8 5 desert -|erin 8 8 0 lava casual|mallory 1 8 7 desert -|",
              "the fields shown, \"-\" for one an entry lacks");
    }
    check(names(hall, "kind=kart sort:loc") == "bob carol alice erin mallory" && names(hall, "kind=kart sort:-loc") == "alice carol bob erin mallory",
          "what lacks the field sorts last, whichever way");
    check(names(hall, "kind=kart sort:-players limit:2") == "erin bob" && names(hall, "limit:0").empty(), "a limit, after the sort");
    check(names(hall, "sort:-") == "refused: not a field: " && names(hall, "limit:x").compare(0, 8, "refused:") == 0
          && names(hall, "show:a.b").compare(0, 8, "refused:") == 0, "a query that is not one is refused, and says why");
    {
        // A page: as many rows as fit, every row once across the pages.
        std::vector<std::string> rows;
        for (int i = 0; i < 37; ++i) rows.push_back("row" + std::to_string(i) + " " + std::string(static_cast<size_t>(10 + (i * 7) % 40), 'x'));
        rows.push_back(std::string(400, 'y'));
        size_t from = 0, pages = 0, seen = 0, longest = 0;
        bool order = true, cut = false;
        while (from < rows.size() && pages < 100)
        {
            const std::string p = hall_query::page(rows, from, 9, 255);
            longest = std::max(longest, p.size());
            std::istringstream in(p);
            size_t total = 0, next = 0; uint64_t v = 0;
            in >> total >> next >> v;
            std::string line;
            std::getline(in, line);
            while (std::getline(in, line))
            {
                if (line.size() > 3 && line.compare(line.size() - 3, 3, "...") == 0) cut = true;
                else order = order && line == rows[seen];
                ++seen;
            }
            order = order && total == rows.size() && next > from && v == 9;
            from = next; ++pages;
        }
        std::printf("        (%zu rows in %zu pages, the longest answer %zu bytes)\n", seen, pages, longest);
        check(seen == rows.size() && order && longest <= 255 && cut, "a page holds what one answer does; every row once, in order; one too long alone cut, and passed");
    }

    // ── 2. a page at a time ─────────────────────────────────────────────
    std::printf("\n-- 2. a page at a time --\n");
    ETCS::Entity* lobby = ETCS::spawn_entity("NetworkProvider", "Lobby", env, loader);
    if (!lobby) { std::printf("FAILED (no NetworkProvider)\n"); return 1; }
    for (int i = 0; i < 40; ++i)
    {
        char line[128];
        std::snprintf(line, sizeof line, "host%02d kart id%02d %d 8 map=%s secs=180 phase=lobby", i, i, 1 + i % 8, i % 3 ? "bowl" : "desert");
        verb(lobby, "Lobby.Advertise", line);
    }
    verb(lobby, "Lobby.Advertise", "someone chess c1 open open");
    const std::string list = verb(lobby, "Lobby.List", "kart");
    std::printf("        (List: %zu bytes, ends \"%s\")\n", list.size(), list.substr(list.size() - 3).c_str());
    check(list.size() >= 250 && list.compare(list.size() - 3, 3, "...") == 0, "List is cut where an answer ends: some forty battles, a few shown");
    {
        size_t from = 0, got = 0, pages = 0;
        uint64_t version = 0;
        bool fits = true, same = true;
        std::string first;
        while (pages < 50)
        {
            const std::string a = verb(lobby, "Lobby.Find", std::to_string(from) + " kind=kart map=desert|bowl sort:-players show:name,players");
            fits = fits && a.size() <= 255;
            std::istringstream in(a);
            size_t total = 0, next = 0; uint64_t v = 0;
            in >> total >> next >> v;
            if (!pages) version = v;
            same = same && v == version && total == 40;
            std::string line;
            std::getline(in, line);
            while (std::getline(in, line)) { if (first.empty()) first = line; ++got; }
            ++pages;
            if (next >= total) break;
            from = next;
        }
        std::printf("        (Find: %zu rows in %zu pages, the first \"%s\")\n", got, pages, first.c_str());
        check(got == 40 && pages > 1 && fits && same && first == "host07 8", "Find pages through all forty, each answer one Buffer, the most drivers first");
        const std::string before = verb(lobby, "Lobby.Find", "limit:0");
        verb(lobby, "Lobby.Advertise", "late kart l1 1 8");
        const std::string after = verb(lobby, "Lobby.Find", "limit:0");
        std::istringstream b(before), c(after);
        size_t t0, n0, t1, n1; uint64_t v0 = 0, v1 = 0;
        b >> t0 >> n0 >> v0; c >> t1 >> n1 >> v1;
        check(v1 > v0, "...with the listing's version: a page of another listing is told from one of the same");
        check(verb(lobby, "Lobby.Find", "0, kind=chess show:name") == "1 1 " + std::to_string(v1) + "\nsomeone\n"
              && verb(lobby, "Lobby.Find", "kind=chess show:name") == "1 1 " + std::to_string(v1) + "\nsomeone\n",
              "a script's Find(0, ...) and a page's \"0 ...\" alike; no start is the first");
        check(verb(lobby, "Lobby.Find", "0 sort:-").compare(0, 8, "refused:") == 0, "...and a query that is not one, refused");
    }

    // ── 3. a battle's line ──────────────────────────────────────────────
    std::printf("\n-- 3. a battle's line --\n");
    auto arena = [&](const char* tag) -> ETCS::Entity* {
        ETCS::Entity* world = ETCS::spawn_entity("RenderProvider", "Scene3D", env, loader);
        ETCS::Entity* b = ETCS::spawn_entity("KartProvider", "KartBattle", env, loader);
        if (!world || !b) return nullptr;
        verb(world, "Scene3D.Create", "1, 1, 1");
        verb(world, "Scene3D.SetVisible", "0");
        verb(b, "KartBattle.Create");
        verb(b, "KartBattle.BindWorld", std::to_string(world->getRID()));
        ETCS::ExecutionContext a(&root, &ctx);
        a.names["anchor"] = ETCS::NameBinding{ world->getRID(), "RenderProvider", "Scene3D" };
        a.names["battle"] = ETCS::NameBinding{ b->getRID(), "KartProvider", "KartBattle" };
        std::istringstream in("run KartProvider/scripts/kart_arena.etcs anchor=anchor battle=battle\n");
        if (!ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/modules/hall_" + tag + ".etcs", a)) return nullptr;
        return b;
    };
    ETCS::Entity* host = arena("host");
    if (!host) { std::printf("FAILED (the arena)\n"); return 1; }
    ETCS::Entity* local = ETCS::spawn_entity("NetworkProvider", "Lobby", env, loader);
    verb(host, "KartBattle.Host", "hosty " + std::to_string(local->getRID()) + " abcd1234");
    std::string line = verb(local, "Lobby.List", "kart");
    std::printf("        (%s)\n", line.substr(0, line.size() - 1).c_str());
    check(line == "hosty kart abcd1234 1 8 map=bowl secs=180 phase=lobby\n",
          "hosting lists the battle: its id, one driver of eight, its map, a round's length and its phase");
    check(verb(host, "KartBattle.SetListing", "public loc=Europe/Paris #Casual #en #casual") == "ok"
          && verb(host, "KartBattle.Listing") == "public loc=Europe/Paris #casual #en", "the host's listing: a place and tags (folded, once each)");
    line = verb(local, "Lobby.List", "kart");
    check(line == "hosty kart abcd1234 1 8 map=bowl secs=180 phase=lobby loc=Europe/Paris #casual #en\n", "...said in the hall at once");
    check(verb(local, "Lobby.Find", "kind=kart #casual loc^europe show:name") .find("\nhosty\n") != std::string::npos, "...and found by them");
    check(verb(host, "KartBattle.SetListing", "public #no!").compare(0, 8, "refused:") == 0
          && verb(host, "KartBattle.SetListing", "public loc=../etc").compare(0, 8, "refused:") == 0
          && verb(host, "KartBattle.SetListing", "#a #b #c #d #e #f #g").compare(0, 8, "refused:") == 0
          && verb(host, "KartBattle.SetListing", "hello").compare(0, 8, "refused:") == 0
          && verb(host, "KartBattle.Listing") == "public loc=Europe/Paris #casual #en",
          "a tag of anything but a-z 0-9 -, a place that is not a zone, a seventh tag, an unknown word: refused, nothing changed");
    check(verb(host, "KartBattle.SetListing", "private") == "ok" && verb(local, "Lobby.List", "kart").empty(), "private: withdrawn from the hall");
    verb(host, "KartBattle.Tick");
    check(verb(local, "Lobby.List", "kart").empty(), "...and the beat does not put it back");
    check(verb(host, "KartBattle.SetListing", "public loc=Europe/Paris") == "ok"
          && verb(local, "Lobby.List", "kart") == "hosty kart abcd1234 1 8 map=bowl secs=180 phase=lobby loc=Europe/Paris\n",
          "public again: back at once, as it stands");
    check(verb(host, "KartBattle.Configure", "desert 60") == "ok", "the host sets the next round");
    verb(host, "KartBattle.Run", "2");
    verb(host, "KartBattle.Tick");
    check(verb(local, "Lobby.List", "kart") == "hosty kart abcd1234 1 8 map=desert secs=60 phase=lobby loc=Europe/Paris\n",
          "...and the beat says it in the hall");
    {
        // A long name and every word the listing may have: one Buffer still,
        // the host's last words dropped until it is.
        verb(host, "KartBattle.SetListing", "public loc=America/Argentina/Buenos_Aires #aaaaaaaaaaaaaaaa #bbbbbbbbbbbbbbbb #cccccccccccccccc "
                                            "#dddddddddddddddd #eeeeeeeeeeeeeeee #ffffffffffffffff");
        const std::string longName(60, 'n');
        verb(host, "KartBattle.Host", longName + " " + std::to_string(local->getRID()) + " 0123456789abcdef");
        const std::string l = verb(local, "Lobby.List", "kart");
        std::printf("        (%zu bytes: ...%s)\n", l.size(), l.size() > 60 ? l.substr(l.size() - 60, 59).c_str() : l.c_str());
        check(!l.empty() && l.size() <= 256 && l.find("loc=America/Argentina/Buenos_Aires") != std::string::npos
              && l.find("#aaaaaaaaaaaaaaaa") != std::string::npos && l.find("#ffffffffffffffff") == std::string::npos,
              "a line longer than an answer keeps the battle's own words and as many of the host's as fit");
    }
    {
        setenv("TZ", "America/Toronto", 1);
        check(verb(host, "KartBattle.SetListing", "public loc=auto") == "ok" && verb(host, "KartBattle.Listing") == "public loc=America/Toronto",
              "loc=auto: this machine's own zone");
        unsetenv("TZ");
    }
    verb(host, "KartBattle.Leave");
    check(verb(local, "Lobby.List", "kart").empty(), "leaving withdraws it");

    // ── 4. a session's words ────────────────────────────────────────────
    std::printf("\n-- 4. a session's words --\n");
    ETCS::Entity* s = ETCS::spawn_entity("NetworkProvider", "Session", env, loader);
    if (!s) { std::printf("FAILED (no Session)\n"); return 1; }
    {
        const std::string hubs = verb(s, "Session.Hubs");
        std::printf("        (%s)\n", std::regex_replace(hubs, std::regex("\n"), " | ").c_str());
        check(hubs == "* ws://127.0.0.1:8080/link\n- wss://127.0.0.1:8443/link insecure\n- wss://127.0.0.1:8445/link insecure\n"
                      "- wss://anticurrententropy.com/link\n",
              "a session's scopes as made: this machine's sites, nearest first, then the site's");
        check(verb(s, "Session.AddHub", "ws://192.168.1.20:8080/link") == "ok" && verb(s, "Session.AddHub", "http://x") != "ok"
              && verb(s, "Session.Hubs").find("- ws://192.168.1.20:8080/link\n") != std::string::npos,
              "...and one on the local network added, tried last");
    }
    check(verb(s, "Session.SetName", "auto") == "ok" && std::regex_match(verb(s, "Session.Name"), std::regex("[a-z]+-[a-z]+-[0-9]{2}")),
          "a name made up as a page makes one");
    check(verb(s, "Session.SetName", "no!") != "ok" && verb(s, "Session.SetName", std::string(25, 'a')) != "ok"
          && verb(s, "Session.SetHub", "http://x/link") != "ok" && verb(s, "Session.SetHub", "ws://") != "ok",
          "a name of other letters, or longer than 24; a hub not ws[s]://: refused");
    check(verb(s, "Session.Invite", "kart").compare(0, 8, "refused:") == 0, "nothing hosted, nothing to invite to");
    verb(s, "Session.SetName", "host03");
    const std::string pick = verb(s, "Session.Pick", std::to_string(lobby->getRID()) + " kind=kart free>0 sort:players,name");
    std::printf("        (%s)\n", pick.c_str());
    check(pick == "ok host00 id00", "a battle picked from the hall by a query: the fewest drivers with a place (then by name), not this runtime's own");
    verb(s, "Session.SetName", "host00");
    check(verb(s, "Session.Pick", std::to_string(lobby->getRID()) + " kind=kart free>0 sort:players,name") == "ok host08 id08",
          "...and named host00, the next: never its own");
    check(verb(s, "Session.Pick", std::to_string(lobby->getRID()) + " kind=golf").compare(0, 8, "refused:") == 0, "...or none, said so");

    // ── 5. with no page ─────────────────────────────────────────────────
    std::printf("\n-- 5. with no page --\n");
    const std::string port = "18493", hub = "ws://127.0.0.1:" + port + "/link";
    ETCS::ExecutionContext site(&root, &ctx);
    {
        std::istringstream in("spawn NetworkProvider::HttpServer web\nweb.SetPort(" + port + ")\nweb.spawn(NetworkProvider::LinkHub links)\nweb.Start()\n"
                              "run NetworkProvider/scripts/session_hall.etcs links=links\n");
        check(ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/modules/hall_site.etcs", site), "a hub on this machine, and its hall (session_hall.etcs)");
    }
    auto entity = [](ETCS::ExecutionContext& c, const char* n) { return ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), c.names[n].rid); };
    // The host's runtime, as scripts/kart.etcs makes it: the battle, and the hall by session_online.etcs.
    ETCS::ExecutionContext h(&root, &ctx);
    h.names["battle"] = ETCS::NameBinding{ host->getRID(), "KartProvider", "KartBattle" };
    {
        // Its scopes: one where nothing answers, then this machine's hub.
        std::istringstream in("spawn NetworkProvider::Session online\nonline.SetHub(ws://127.0.0.1:1/link)\nonline.AddHub(" + hub + ")\nonline.SetName(hostname)\n"
                              "spawn NetworkProvider::Peer hallpeer\nspawn NetworkProvider::Lobby halllist\nspawn NetworkProvider::Lobby hall0\n"
                              "battle.Practice(driver)\nbattle.SetListing(public loc=Europe/Paris #native)\n"
                              "run NetworkProvider/scripts/session_online.etcs online=online peer=hallpeer far=halllist hall=hall0\n");
        check(ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/modules/hall_kart.etcs", h), "a window's runtime links the hall (session_online.etcs)");
    }
    ETCS::Entity* hall0 = entity(h, "hall0");
    ETCS::Entity* online = entity(h, "online");
    check(verb(online, "Session.Hubs") == "- ws://127.0.0.1:1/link\n* " + hub + "\n",
          "...at the first scope whose hall answers: the dead one passed over, the hub in use marked");
    {
        std::istringstream in("run KartProvider/scripts/kart_online_host.etcs battle=battle online=online halllist=halllist\n");
        check(ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/modules/hall_host.etcs", h), "...and hosts (kart_online_host.etcs)");
    }
    const bool listed = waitFor([&]() { return verb(hall0, "Lobby.List", "kart").find("hostname kart ") == 0; });
    const std::string seen = verb(hall0, "Lobby.List", "kart");
    std::printf("        (the hall's copy: %s)\n", seen.empty() ? "-" : seen.substr(0, seen.size() - 1).c_str());
    check(listed && seen.find(" 1 8 map=bowl secs=180 phase=lobby loc=Europe/Paris #native") != std::string::npos,
          "the battle is in the hall, over the hub, with its listing");
    std::string id;
    { std::istringstream in(seen); std::string n, k; in >> n >> k >> id; }
    check(verb(online, "Session.Invite", "kart") == "http://127.0.0.1:" + port + "/kart/?s=" + id + "&owner=hostname",
          "where a browser joins it: the page's own link, on the hub's site");

    // Another runtime's battle joins it, by the hall (in this one process
    // the hall's link is the host's: one Peer to an address).
    ETCS::Entity* guest = arena("guest");
    if (!guest) { std::printf("FAILED (the guest's arena)\n"); return 1; }
    ETCS::ExecutionContext g(&root, &ctx);
    g.names["battle"] = ETCS::NameBinding{ guest->getRID(), "KartProvider", "KartBattle" };
    g.names["hall0"] = h.names["hall0"];
    {
        // Its own names: in one process, the host's are globals already.
        std::istringstream in("spawn NetworkProvider::Session online2\nonline2.SetHub(" + hub + ")\nonline2.SetName(guestname)\n"
                              "run KartProvider/scripts/kart_online_join.etcs battle=battle online=online2 hall0=hall0\n");
        check(ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/modules/hall_guest.etcs", g), "a second runtime picks it from the hall and joins (kart_online_join.etcs)");
    }
    const bool seated = waitFor([&]() { verb(host, "KartBattle.Run", "2"); return verb(host, "KartBattle.Kart", "guestname") != "-"; }, 15000);
    std::string st = verb(guest, "KartBattle.Status");
    std::printf("        (the guest: %s; the host's battle has it: %s)\n", st.c_str(), seated ? "yes" : "no");
    check(seated && st.find(" guest guestname ") != std::string::npos, "...seated in the host's battle, mirroring it");
    waitFor([&]() { verb(host, "KartBattle.Tick"); return verb(hall0, "Lobby.List", "kart").find(" 2 8 ") != std::string::npos; });
    check(verb(hall0, "Lobby.List", "kart").find("hostname kart " + id + " 2 8 ") == 0, "the hall says two drivers now");
    {
        const std::string found = verb(hall0, "Lobby.Find", "0 kind=kart free>0 #native sort:players show:name,players,places,loc");
        std::printf("        (%s)\n", found.c_str());
        check(found.find("\nhostname 2 8 Europe/Paris\n") != std::string::npos, "...and a search of it finds it as it is");
    }

    auto& detached = ETCS::DetachedRegistry::getInstance();
    for (auto& [jid, script] : detached.list()) detached.interrupt(jid);
    for (int i = 0; i < 2500 && !detached.all_finished(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    detached.join_all();
    verb(host, "KartBattle.Delete");
    verb(guest, "KartBattle.Delete");
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    std::fflush(stdout);
    std::_Exit(g_fail ? 1 : 0);
}
