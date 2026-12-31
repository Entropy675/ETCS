// KartGarageTesterLoader.cc
//
// THE GARAGE IS THIS TAB'S IMAGINATION. A driver drafts a vehicle on the
// lobby's second page -- drafts, kept in the tab and in no input. "Use it"
// sends the draft whole, one `build` line. On a practising battle:
//
//   1. THE PAGE. A draft from the vehicle ridden, nobody's but the tab's; each
//      row a number stepped within its bounds; back to the lobby.
//   2. USED. The draft sent: ridden, and (the host's own) accepted, so it locks
//      in. Kept to the arena's vehicles, it goes, and using it again is refused.
//   3. KEPT. Practising again, the build is gone and the draft is not.
//   4. THE LOBBY'S. A round begun shuts the page.
//
//   ./Run_KartGarageTesterLoader
//
// No display, no GPU, no network.

#include "../ETCS.h"

#include <cstdio>
#include <sstream>
#include <string>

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
// Kart's eighteenth word is the vehicle it rides.
static std::string rideOf(ETCS::Entity* b, const std::string& who)
{
    std::istringstream in(verb(b, "KartBattle.Kart", who));
    std::string w;
    for (int i = 0; i < 18 && (in >> w); ++i) {}
    return w;
}
static std::string field(const std::string& text, int k)
{
    std::istringstream in(text);
    std::string w;
    for (int i = 0; i <= k; ++i) if (!(in >> w)) return std::string();
    return w;
}

int main(int, char**)
{
    WIRE_CONTEXT();
    std::cout << "=== The garage is the lobby's ===\n";
    ETCS::Entity* world = ETCS::spawn_entity("RenderProvider", "Scene3D", env, loader);
    ETCS::Entity* b = ETCS::spawn_entity("KartProvider", "KartBattle", env, loader);
    if (!world || !b) { std::printf("FAILED (could not spawn)\n"); return 1; }
    verb(world, "Scene3D.Create", "1, 1, 1");
    verb(world, "Scene3D.SetVisible", "0");
    verb(b, "KartBattle.Create");
    {
        ETCS::ExecutionContext page(&root, &ctx);
        page.names["anchor"] = ETCS::NameBinding{ world->getRID(), "RenderProvider", "Scene3D" };
        page.names["battle"] = ETCS::NameBinding{ b->getRID(), "KartProvider", "KartBattle" };
        std::istringstream in("run KartProvider/scripts/kart_arena.etcs anchor=anchor battle=battle\n"
                              "run KartProvider/scripts/kart_garage.etcs battle=battle\n");
        if (!ETCS::run_script(in, ETCS::get_ace_root() + "/modules/kart_world.etcs", page)) { std::printf("FAILED (the arena script)\n"); return 1; }
    }
    const std::string arena = verb(b, "KartBattle.Vehicles");

    auto frame = [&](ETCS::Entity* x, int n = 2) { for (int i = 0; i < n; ++i) verb(x, "KartBattle.Frame", "16"); };
    auto press = [&](const std::string& what) { const std::string r = verb(b, "KartBattle.GaragePress", what); frame(b); return r; };
    verb(b, "KartBattle.Practice", "me");
    frame(b, 4);

    // -- 1. the page ---------------------------------------------------------------
    std::cout << "\n-- 1. the page --\n";
    check(press("garage") == "ok" && verb(b, "KartBattle.Garage") == "1 -", "the garage's row opens its page: no draft yet");
    press("g_new");
    const std::string mine = field(verb(b, "KartBattle.Garage"), 1);
    std::printf("        (drafted %s)\n", mine.c_str());
    check(mine == "kart-1" && verb(b, "KartBattle.Vehicles") == arena && rideOf(b, "me") == "kart",
          "a draft from the kart, named for it -- no line: nobody's but this tab's, the kart still ridden");
    press("g_r0 next");
    check(verb(b, "KartBattle.TuneOf", mine + " top") == "23", "the first row steps its top speed: 22 to 23");
    press("g_r0 prev"); press("g_r0 prev");
    check(verb(b, "KartBattle.TuneOf", mine + " top") == "21", "...and back, a step at a time");
    for (int i = 0; i < 40; ++i) verb(b, "KartBattle.GaragePress", "g_r0 next");
    frame(b);
    check(verb(b, "KartBattle.TuneOf", mine + " top") == "40", "...no further than its most (40)");
    for (int i = 0; i < 19; ++i) verb(b, "KartBattle.GaragePress", "g_r0 prev");
    press("g_r7 next");
    check(verb(b, "KartBattle.TuneOf", mine + " tyres") == "4 0.7 0.64", "the tyres row stays at its most, four");
    press("g_r7 prev");
    check(verb(b, "KartBattle.TuneOf", mine + " tyres") == "2 0.7 0.64", "...and steps to two, the rest of the line as it was");
    press("g_back");
    check(verb(b, "KartBattle.Garage") == "0 " + mine, "back to the lobby's page");

    // -- 2. used ----------------------------------------------------------------------
    std::cout << "\n-- 2. used --\n";
    press("garage");
    press("g_use");
    check(rideOf(b, "me") == mine && field(verb(b, "KartBattle.LookOf", mine), 3) == "me", "use it: one `build` line, and the seat rides it");
    check(verb(b, "KartBattle.Standing", "me") == "0 1 0", "...the host's own, so accepted");
    press("g_back");
    press("lockin");
    check(verb(b, "KartBattle.Standing", "me") == "1 1 0", "the lobby's lock-in takes it");
    verb(b, "KartBattle.LockDriver", "me 1");
    frame(b);
    check(rideOf(b, "me") == "kart" && verb(b, "KartBattle.Standing", "me") == "0 0 1", "kept to the arena's vehicles: the build gone, the kart ridden");
    press("garage");
    press("g_use");
    check(rideOf(b, "me") == "kart", "...and using it again is refused");
    verb(b, "KartBattle.LockDriver", "me 0");
    press("g_back");

    // -- 3. kept ----------------------------------------------------------------------
    std::cout << "\n-- 3. kept --\n";
    press("garage"); press("g_use"); press("g_back");
    frame(b, 4);
    verb(b, "KartBattle.Leave");
    verb(b, "KartBattle.Practice", "me");
    frame(b, 4);
    check(rideOf(b, "me") == "kart" && verb(b, "KartBattle.Garage") == "0 " + mine, "practising again, the build is gone and the draft is not");
    check(verb(b, "KartBattle.TuneOf", mine + " top") == "21", "...its numbers as they were left");

    // -- 4. the lobby's ------------------------------------------------------------------
    std::cout << "\n-- 4. the lobby's --\n";
    press("garage");
    verb(b, "KartBattle.LockIn", "1");
    verb(b, "KartBattle.StartRound");
    frame(b);
    check(verb(b, "KartBattle.Garage") == "0 " + mine && verb(b, "KartBattle.MenuUp") == "0", "a round begun shuts the page");
    verb(b, "KartBattle.Abandon");

    verb(b, "KartBattle.Delete");
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
