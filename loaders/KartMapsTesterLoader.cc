// KartMapsTesterLoader.cc
//
// THE KART'S MAP GENERATOR, OVER MANY SEEDS. A map from a seed is one nobody
// looked at before it is played on, so what a hand-made map's author checks
// by eye the generator has to get right for every seed. This makes the map of
// each of many seeds -- KartArena::Generate itself, compiled in from the
// module's header, no battle and no runtime -- and holds every one to account:
//
//   1. SOUND. None has a fault (KartArena::Faults): every pad and spring on
//      level ground it can be reached on, room under every deck, every pit
//      clear at its edges with a way out.
//   2. FURNISHED. Every one has its eight spawns, a deck, two springs or
//      more, a pad, a second box, and three or more of blocks, ramps and
//      hills; about one in two has a pit.
//   3. BIG LEVELS. The storey is over a tenth of the arena or more; the low
//      ground, where there is any, is a third of it or more, with two ramps
//      out or more.
//   4. THE SAME AGAIN. A seed makes the same map twice.
//   5. A SHAPE'S GROUND. Another module's shape (GeometryProvider), read off
//      its tag surface as AddShape reads it: its top is the ground, to the
//      plane -- a pyramid turned and moved is the cone it says it is, a
//      heap's sides stand at its angle of repose, Sierpinski's valleys run
//      down to the floor and its summit is its height -- turned exactly as
//      the node that draws it is (the OrderVector's own matrix), and the
//      faults a shape can have are told: across a pit's edge, on other
//      ground, past the walls, and scenery inside them.
//
// It also prints how much of each thing a map has on average and at most: the
// numbers to look at after a change to the generator. A few layouts seen in
// KartTester say nothing about the one seed in six that goes wrong.
//
//   ./Run_KartMapsTesterLoader [<seeds>]      (20000)
//
// The header is KartProvider's own, not its tag surface: the loader's
// manifest (ACE-Build-Tools manifests/loaders/KartMapsTesterLoader.loader.json)
// inherits the module.

#include "../ETCS.h"
#include "../modules/KartProvider/KartProvider/KartArena.h"
#include "../ontology/Epoch.h"
#include "../ontology/Noise.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>

static int g_fail = 0;
static void check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_fail;
}

// Every number on a map, in order: two maps are the same when these are.
static std::string numbers(const KartArena::Map& m)
{
    std::string st;
    auto put = [&st](const Fixed& f) { st += std::to_string(f.raw) + " "; };
    for (const auto& b : m.blocks)  { put(b.x); put(b.z); put(b.w); put(b.d); put(b.h); st += std::to_string(b.yaw) + "|"; }
    for (const auto& r : m.ramps)   { put(r.x); put(r.z); put(r.width); put(r.up); put(r.flat); put(r.down); put(r.height); st += std::to_string(r.yaw) + "|"; }
    for (const auto& k : m.hills)   { put(k.x); put(k.z); put(k.radius); put(k.height); st += "|"; }
    for (const auto& p : m.pads)    { put(p.x); put(p.z); st += std::to_string(p.yaw) + "|"; }
    for (const auto& p : m.springs) { put(p.x); put(p.z); st += "|"; }
    for (const auto& d : m.decks)   { put(d.x); put(d.z); put(d.w); put(d.d); put(d.h); st += "|"; }
    for (const auto& p : m.pits)    { put(p.x); put(p.z); put(p.w); put(p.d); put(p.depth); st += "|"; }
    for (const auto& p : m.spawns)  { put(p.x); put(p.z); }
    for (const auto& p : m.pickups) { put(p.x); put(p.z); if (p.up) st += "u"; }
    return st;
}

int main(int argc, char** argv)
{
    const int seeds = argc > 1 ? std::atoi(argv[1]) : 20000;
    if (seeds <= 0) { std::printf("FAILED (seeds: %s)\n", argv[1]); return 1; }
    std::printf("-- the kart's map generator, %d seeds --\n", seeds);

    // What a map has, by kind: how many maps have none, the sum, the most.
    static const char* const kinds[] = { "blocks", "ramps", "hills", "pads", "springs", "decks", "pits", "boxes" };
    enum { Kinds = sizeof kinds / sizeof kinds[0] };
    long none[Kinds] = {}, sum[Kinds] = {}, most[Kinds] = {};
    int faulty = 0, bare = 0, differs = 0, small = 0;
    long climbs = 0, stairless = 0, exits = 0;
    uint64_t dice = 0x9e3779b97f4a7c15ull;
    for (int i = 0; i < seeds; ++i)
    {
        const uint64_t seed = KartArms::Next(dice);
        KartArena::Map m;
        KartArena::Generate(seed, m);
        const size_t has[Kinds] = { m.blocks.size(), m.ramps.size(), m.hills.size(), m.pads.size(),
                                    m.springs.size(), m.decks.size(), m.pits.size(), m.pickups.size() };
        for (int k = 0; k < Kinds; ++k)
        {
            none[k] += has[k] == 0;
            sum[k] += static_cast<long>(has[k]);
            if (static_cast<long>(has[k]) > most[k]) most[k] = static_cast<long>(has[k]);
        }
        // The levels: how much of the arena each takes, the ramps up to the
        // storey and the ramps out of the low ground.
        const double side = static_cast<double>(KartArena::Half().ToFloat()) * 2.0, arena = side * side;
        double storey = 0.0, low = 0.0;
        for (const auto& d : m.decks) storey += static_cast<double>((d.w * d.d).ToFloat()) / arena;
        for (const auto& p : m.pits)  low += static_cast<double>((p.w * p.d).ToFloat()) / arena;
        long up = 0, out = 0;
        for (const auto& a : m.ramps)
        {
            up += a.height == KartArena::StoreyHeight();
            out += !m.pits.empty() && a.base.raw < 0 && a.height == KartArena::LowDepth();
        }
        climbs += up; stairless += up == 0; exits += out;
        const bool big = storey >= 0.09 && (m.pits.empty() || (low >= 0.3 && out >= 2));
        if (!big && small++ < 5)
            std::printf("        seed %llu: a storey over %.0f%%, low ground %.0f%% with %ld ramps out\n",
                        static_cast<unsigned long long>(seed), storey * 100.0, low * 100.0, out);
        const std::string faults = KartArena::Faults(m);
        if (!faults.empty() && faulty++ < 5) std::printf("        seed %llu:\n%s\n", static_cast<unsigned long long>(seed), faults.c_str());
        const bool furnished = m.spawns.size() == 8 && !m.decks.empty() && m.springs.size() >= 2 && !m.pads.empty()
                            && m.pickups.size() >= 2 && m.blocks.size() + m.ramps.size() + m.hills.size() >= 3;
        if (!furnished && bare++ < 5)
            std::printf("        seed %llu: %zu spawns, %zu decks, %zu springs, %zu pads, %zu boxes, %zu blocks, %zu ramps, %zu hills\n",
                        static_cast<unsigned long long>(seed), m.spawns.size(), m.decks.size(), m.springs.size(), m.pads.size(),
                        m.pickups.size(), m.blocks.size(), m.ramps.size(), m.hills.size());
        if (i % 100 == 0)   // the same again, one seed in a hundred
        {
            KartArena::Map again;
            KartArena::Generate(seed, again);
            differs += numbers(again) != numbers(m);
        }
    }
    for (int k = 0; k < Kinds; ++k)
        std::printf("        %-8s %5.2f a map, at most %ld, none on %ld (%.1f%%)\n", kinds[k],
                    static_cast<double>(sum[k]) / seeds, most[k], none[k], 100.0 * static_cast<double>(none[k]) / seeds);
    std::printf("        ramps up to the storey %.2f a map, none on %ld (%.1f%%); ramps out of the low ground %.2f where there is any\n",
                static_cast<double>(climbs) / seeds, stairless, 100.0 * static_cast<double>(stairless) / seeds,
                seeds > none[6] ? static_cast<double>(exits) / static_cast<double>(seeds - none[6]) : 0.0);
    std::printf("        (%d with a fault, %d short of something, %d with a level too small)\n", faulty, bare, small);
    check(faulty == 0, "every map is sound: nothing on it where it cannot be reached or used");
    check(bare == 0, "every map has eight spawns, a deck, two springs, a pad, a second box and three things to drive round");
    check(small == 0, "every storey is over a tenth of the arena or more; low ground is a third or more, with two ramps out or more");
    const double pits = static_cast<double>(seeds - none[6]) / seeds;
    check(seeds < 1000 || (pits > 0.4 && pits < 0.6), "about one in two has a pit");
    check(differs == 0, "a seed makes the same map twice");

    // A bank by hand, up to the north wall: its lip half a unit short of the
    // karts' bound leaves a trench under it, which is a fault; right on the
    // bound is one too (a hairline of floor there, which a slim bike found
    // in the bowl and the skatepark); run on into the wall, there is none.
    auto bank = [](float middle, int up, float height) {
        KartArena::Map m;
        KartArena::Ramp r;
        r.x = Fixed::Zero(); r.z = Fixed::From(middle); r.yaw = 0;
        r.width = Fixed::FromInt(194); r.up = Fixed::FromInt(up); r.flat = r.down = Fixed::Zero(); r.height = Fixed::From(height);
        m.ramps.push_back(r);
        KartArena::Prepare(m);
        return KartArena::Faults(m);
    };
    const std::string shy = bank(84.0f, 21, 3.0f), flush = bank(84.5f, 21, 3.0f), into = bank(85.5f, 23, 3.2857f);
    std::printf("        (a bank to 94.5: %s; to 95: %s; into the wall: %s)\n", shy.empty() ? "sound" : shy.c_str(),
                flush.empty() ? "sound" : flush.c_str(), into.empty() ? "sound" : into.c_str());
    check(shy.find("a trench between its lip and the wall") != std::string::npos, "a bank whose lip is short of the karts' bound is a fault: a trench to hide in");
    check(flush.find("a trench between its lip and the wall") != std::string::npos, "...and so is one with its lip right on the bound: a hairline of trench");
    check(into.find("trench") == std::string::npos, "...and run on into the wall there is none (this map of one bank is bare, and is told that instead)");

    // The fire's warp is Perlin's noise in the rows' integers, redrawn by the
    // renderer in floats: the two must be one field, and smooth -- near points
    // near in value -- and not flat. And the Warp that carries it, with Perlin
    // in its slot, must push alike in both.
    {
        using ETCS::Noise::Perlin;
        float worst = 0.0f, jump = 0.0f, lo = 1.0f, hi = -1.0f, apart = 0.0f;
        const ETCS::Noise::Warp<Perlin, Fixed> wf{ 0xC0FFEEu, KartArena::F(3, 2), KartArena::F(45, 100) };
        const ETCS::Noise::Warp<Perlin, float> wg{ 0xC0FFEEu, 1.5f, 0.45f };
        for (int i = 0; i < 4000; ++i)
        {
            const float x = -3.0f + 0.0037f * i, y = 1.3f - 0.0011f * i, z = 0.7f + 0.0023f * (i % 1700);
            const float f = Perlin::At(Fixed::From(x), Fixed::From(y), Fixed::From(z), 0xC0FFEEu).ToFloat();
            const float g = Perlin::At(x, y, z, 0xC0FFEEu);
            const float h = Perlin::At(x + 0.001f, y, z, 0xC0FFEEu);
            worst = std::max(worst, std::fabs(f - g)); jump = std::max(jump, std::fabs(h - g));
            lo = std::min(lo, g); hi = std::max(hi, g);
            Fixed px = Fixed::Zero(), py = Fixed::Zero(), pz = Fixed::Zero();
            float qx = 0.0f, qy = 0.0f, qz = 0.0f;
            wf.Push(Fixed::From(x), Fixed::From(y), Fixed::From(z), px, py, pz);
            wg.Push(x, y, z, qx, qy, qz);
            apart = std::max({ apart, std::fabs(px.ToFloat() - qx), std::fabs(py.ToFloat() - qy), std::fabs(pz.ToFloat() - qz) });
        }
        std::printf("        (the warp's noise: integers against floats at most %.6f apart; a step of 0.001 moves it at most %.5f; it ranges %.2f..%.2f;"
                    " the warp's pushes at most %.6f apart)\n", worst, jump, lo, hi, apart);
        check(worst < 1e-4f, "the fire's warp is one field in integers and in floats: what is drawn is what was decided");
        check(jump < 0.01f && hi - lo > 0.8f, "...smooth, and not flat");
        check(apart < 1e-3f, "...and the Warp with Perlin in its slot pushes alike in both");
    }

    // ── 5. a shape's ground ─────────────────────────────────────────────
    {
        std::printf("\n-- 5. a shape's ground --\n");
        WIRE_CONTEXT();
        auto verb = [](ETCS::Entity* e, const std::string& a, const std::string& d = "") {
            ETCS::Buffer x(a.c_str()), y(d.c_str()); e->call(x, y); return y.toString(); };
        // A shape on a map, as KartBattle::AddShape puts it there.
        auto shape = [&](ETCS::Entity* e, float x, float z, int yaw, bool scenery = false) {
            KartArena::Shape s;
            std::string v;
            const bool read = e->valueOf(ETCS::Buffer("surface"), v) && KartArena::ReadFacets(v, s.local);
            s.x = Fixed::From(x); s.z = Fixed::From(z); s.yaw = yaw; s.scenery = scenery;
            if (!read) s.local.clear();
            return s;
        };
        ETCS::Entity* pyr = ETCS::spawn_entity("GeometryProvider", "Pyramid", env, loader);
        ETCS::Entity* pile = ETCS::spawn_entity("GeometryProvider", "GrainSet", env, loader);
        ETCS::Entity* great = ETCS::spawn_entity("GeometryProvider", "Pyramid", env, loader);
        ETCS::Entity* shell = ETCS::spawn_entity("GeometryProvider", "Seashell", env, loader);
        if (!pyr || !pile || !great || !shell) { std::printf("FAILED (no GeometryProvider)\n"); return 1; }
        verb(pyr, "Pyramid.Create", "20, 4, 4");

        // A square pyramid with its corners on its axes is a cone of the L1
        // norm: h = H (1 - (|lx| + |lz|) / R). Turned 30 and moved off the middle.
        KartArena::Map m;
        m.shapes.push_back(shape(pyr, 10.0f, -5.0f, 30));
        KartArena::Prepare(m);
        const KartArena::Shape& s = m.shapes[0];
        check(!s.local.empty() && !s.top.empty(), "AddShape's read: the pyramid's facets, four of them facing up");
        double worst = 0.0, slope = 0.0;
        int on = 0, off = 0;
        for (int i = -15; i <= 15; ++i)
            for (int k = -15; k <= 15; ++k)
            {
                const double wx = 10.0 + i * 0.83, wz = -5.0 + k * 0.83;
                const double c = std::cos(30.0 * M_PI / 180.0), sn = std::sin(30.0 * M_PI / 180.0);
                const double lx = (wx - 10.0) * c - (wz + 5.0) * sn, lz = (wx - 10.0) * sn + (wz + 5.0) * c;
                const double l1 = std::fabs(lx) + std::fabs(lz);
                Fixed gx, gz;
                const double h = KartArena::Solid(m, Fixed::From(wx), Fixed::From(wz), &gx, &gz).ToDouble();
                const double want = l1 < 10.0 ? 4.0 * (1.0 - l1 / 10.0) : 0.0;
                worst = std::max(worst, std::fabs(h - want));
                if (l1 < 9.5 && std::fabs(lx) > 0.2 && std::fabs(lz) > 0.2)
                {
                    slope = std::max(slope, std::fabs(std::sqrt(gx.ToDouble() * gx.ToDouble() + gz.ToDouble() * gz.ToDouble()) - 0.4 * std::sqrt(2.0)));
                    ++on;
                }
                else if (l1 > 10.0) ++off;
            }
        std::printf("        (%d points on it, %d off: the ground off the cone by at most %.2e, its slope by %.2e)\n", on, off, worst, slope);
        check(on > 100 && off > 100 && worst < 1e-4, "a pyramid turned 30 and moved: its ground is the cone it says it is, and the floor off it");
        check(slope < 1e-4, "...its slope on a face is the face's (height over apothem)");

        // Drawn as the ground is: the node's facing is (cos yaw/2, 0, sin
        // yaw/2, 0) (KartBattle::poseNode) and the device draws with its
        // matrix; every corner of the pyramid lands where its ground is.
        double apart = 0.0;
        for (int yaw : { 0, 30, 45, 90, 135, 210, 300 })
        {
            KartArena::Map mm;
            mm.shapes.push_back(shape(pyr, 3.0f, 4.0f, yaw));
            KartArena::Prepare(mm);
            OrderVector o;
            Fixed ys, yc;
            (Fixed::TwoPi() * KartArena::F(yaw, 720)).SinCos(ys, yc);
            o.qw = yc; o.qx = Fixed::Zero(); o.qy = ys; o.qz = Fixed::Zero();
            const Matrix4 r = o.ToMatrix4();
            const KartArena::Shape& sh = mm.shapes[0];
            for (size_t i = 0; i < sh.local.size(); ++i)
            {
                const KartArena::Tri& t = sh.local[i];
                const KartArena::Tri& w = sh.world[i];
                const float lx = t.ax.ToFloat(), ly = t.ay.ToFloat(), lz = t.az.ToFloat();
                const float dx = r.at(0, 0) * lx + r.at(0, 1) * ly + r.at(0, 2) * lz + 3.0f;
                const float dz = r.at(2, 0) * lx + r.at(2, 1) * ly + r.at(2, 2) * lz + 4.0f;
                apart = std::max({ apart, std::fabs(static_cast<double>(dx - w.ax.ToFloat())), std::fabs(static_cast<double>(dz - w.az.ToFloat())) });
            }
        }
        std::printf("        (drawn and driven on at most %.2e apart, over seven turns)\n", apart);
        check(apart < 1e-3, "a shape is turned for its ground as its node is turned for the picture");

        // A heap's sides at its repose.
        verb(pile, "GrainSet.Create");
        verb(pile, "GrainSet.SetRepose", "32");
        for (int i = 0; i < 8; ++i) verb(pile, "GrainSet.SpawnGrain", std::to_string(i % 3) + ", 1, " + std::to_string(i / 3) + ", 1.75");
        KartArena::Map hm;
        hm.shapes.push_back(shape(pile, -40.0f, 20.0f, 0));
        KartArena::Prepare(hm);
        const KartArena::Shape& hs = hm.shapes[0];
        double heap = 0.0;
        for (const KartArena::Face& f : hs.top)
            heap = std::max(heap, std::fabs(std::sqrt(f.gx.ToDouble() * f.gx.ToDouble() + f.gz.ToDouble() * f.gz.ToDouble()) - std::tan(32.0 * M_PI / 180.0)));
        std::printf("        (a heap's %zu faces off tan 32 by at most %.2e)\n", hs.top.size(), heap);
        check(hs.top.size() == 24 && heap < 1e-5, "a heap's ground is its sides, every one at the angle of repose");

        // Sierpinski's, as the desert has it.
        verb(great, "Pyramid.Create", "64, 10, 4");
        verb(great, "Pyramid.SetFractal", "1, 0.5");
        KartArena::Map gm;
        gm.shapes.push_back(shape(great, 0.0f, 0.0f, 45));
        KartArena::Prepare(gm);
        const double summit = KartArena::Solid(gm, Fixed::Zero(), Fixed::Zero()).ToDouble();
        const double valley = KartArena::Solid(gm, KartArena::F(18), Fixed::Zero()).ToDouble();
        const double foot = KartArena::Solid(gm, KartArena::F(10), Fixed::Zero()).ToDouble();
        std::printf("        (Sierpinski's: the summit %.4f, a valley %.4f, the top one's foot %.4f)\n", summit, valley, foot);
        check(std::fabs(summit - 10.0) < 1e-4 && std::fabs(valley) < 1e-4 && foot >= 5.0,
              "Sierpinski's: its summit its height, its valleys down to the floor, the top one standing on the four");

        // The faults a shape can have.
        auto faults = [&](KartArena::Map& f) { KartArena::Prepare(f); return KartArena::Faults(f); };
        KartArena::Map pit;
        pit.pits.push_back({ KartArena::F(30), Fixed::Zero(), KartArena::F(20), KartArena::F(20), KartArena::F(2) });
        pit.ramps.push_back([] { KartArena::Ramp r; r.x = KartArena::F(30); r.z = Fixed::Zero(); r.yaw = 0; r.width = KartArena::F(4);
                                 r.up = KartArena::F(6); r.flat = r.down = Fixed::Zero(); r.height = KartArena::F(2); return r; }());
        pit.shapes.push_back(shape(pyr, 22.0f, 0.0f, 0));
        const std::string across = faults(pit);
        KartArena::Map ramp;
        ramp.ramps.push_back([] { KartArena::Ramp r; r.x = Fixed::Zero(); r.z = Fixed::Zero(); r.yaw = 0; r.width = KartArena::F(30);
                                  r.up = KartArena::F(30); r.flat = r.down = Fixed::Zero(); r.height = KartArena::F(3); return r; }());
        ramp.shapes.push_back(shape(pyr, 0.0f, 0.0f, 0));
        const std::string onramp = faults(ramp);
        KartArena::Map past;
        past.shapes.push_back(shape(pyr, 90.0f, 0.0f, 0));
        const std::string pastwalls = faults(past);
        verb(shell, "Seashell.Create", "6, 2.5, 2.5");
        KartArena::Map in, out;
        in.shapes.push_back(shape(shell, 0.0f, 50.0f, 0, true));
        out.shapes.push_back(shape(shell, 0.0f, 128.0f, 0, true));
        const std::string inside = faults(in), outside = faults(out);
        check(across.find("a shape across its edge") != std::string::npos, "a shape across a pit's edge is told so");
        check(onramp.find("shape 0 0: not on level ground") != std::string::npos, "...one on a ramp is not on level ground");
        check(pastwalls.find("shape 90 0: past the walls") != std::string::npos, "...one past the walls is told so");
        check(inside.find("scenery 0 50: inside the walls") != std::string::npos && outside.find("scenery") == std::string::npos,
              "...scenery inside the walls is, and scenery past the rim is not");
        check(KartArena::Solid(out, Fixed::Zero(), KartArena::F(128)).IsZero(), "scenery is not ground");

        // ── 5b. room under it: a hole to drive through, shells to drive up ──
        std::printf("\n-- 5b. room under a shape --\n");
        const Fixed climb = KartArena::F(35, 100), nose = KartArena::F(7, 10);
        // A kart's way over the ground, as KartBattle::groundLocked takes it: a
        // step a twentieth of a unit (3 u/s at 50 Hz is far slower than a kart
        // drives; slower is stricter), its feet on what Height says is under
        // them, stopped where the ground rises more than climb() in a step or
        // noseRise() 0.9 ahead. How far it gets, and the highest it stood.
        auto drive = [&](const KartArena::Map& dm, double x0, double z0, double dx, double dz, double far, double& top) {
            Fixed feet = KartArena::Height(dm, Fixed::From(x0), Fixed::From(z0), Fixed::Zero(), climb);
            top = feet.ToDouble();
            double went = 0.0;
            for (; went < far; went += 0.05)
            {
                const double x = x0 + dx * (went + 0.05), z = z0 + dz * (went + 0.05);
                const Fixed g = KartArena::Height(dm, Fixed::From(x), Fixed::From(z), feet, climb);
                const Fixed n = KartArena::Height(dm, Fixed::From(x + dx * 0.9), Fixed::From(z + dz * 0.9), feet, climb);
                if (g - feet > climb || n - feet > nose) break;
                feet = g;
                top = std::max(top, feet.ToDouble());
            }
            return went;
        };
        // The desert's: its corner pyramids 0.4 its size, apart; its top on their apexes.
        verb(great, "Pyramid.SetFractal", "1, 0.4");
        KartArena::Map hm2;
        hm2.shapes.push_back(shape(great, 0.0f, 0.0f, 45));
        KartArena::Prepare(hm2);
        const Fixed f0 = Fixed::Zero();
        const double top0 = KartArena::Top(hm2, f0, f0).ToDouble();
        const double under = KartArena::Height(hm2, f0, f0, f0, climb).ToDouble();
        const double shot = KartArena::Height(hm2, f0, f0, KartArena::F(2), Fixed::Zero()).ToDouble();
        const double roof = KartArena::Height(hm2, f0, f0, KartArena::F(5), Fixed::Zero()).ToDouble();
        std::printf("        (its top over the middle %.4f; the ground there for a kart on the floor %.4f, a shot 2 up %.4f, one in its top %.4f)\n",
                    top0, under, shot, roof);
        check(std::fabs(top0 - 10.0) < 1e-4 && std::fabs(under) < 1e-6 && std::fabs(shot) < 1e-6 && roof > 9.0,
              "the hole is a hole: over the middle its top is 10 up, and under it the floor -- for a kart, and a shot -- but in it, its top");
        double hi = 0.0;
        const double ns = drive(hm2, 0.0, -40.0, 0.0, 1.0, 80.0, hi);
        double hi2 = 0.0;
        const double ew = drive(hm2, -40.0, 0.0, 1.0, 0.0, 80.0, hi2);
        std::printf("        (driven north through it %.1f of 80, at most %.3f up; east %.1f, at most %.3f up)\n", ns, hi, ew, hi2);
        check(ns >= 80.0 - 1e-6 && ew >= 80.0 - 1e-6 && hi < 1e-6 && hi2 < 1e-6,
              "...a kart drives straight through it, north to south and east to west, on the floor all the way");
        double side = 0.0;
        // Nine east of the way, over a corner one's shoulder under the top
        // there is room (2 over it); twelve east, there is not.
        const double wide = drive(hm2, 9.0, -40.0, 0.0, 1.0, 80.0, side);
        double side12 = 0.0;
        const double wall = drive(hm2, 12.0, -40.0, 0.0, 1.0, 80.0, side12);
        std::printf("        (9 east of the way: through, %.1f of 80, %.2f up at most; 12 east: stopped after %.1f, %.2f up)\n", wide, side, wall, side12);
        check(wide >= 80.0 - 1e-6 && side > 1.5 && wall < 40.0,
              "...over a corner one's shoulder with room under the top, and not where there is too little: the corner ones are solid");
        // A corner one's slope under the top: a kart climbing it meets the
        // top's foot with less than Headroom() over it, and that is a wall.
        const double into = drive(hm2, 8.0, 8.0, 0.7071, 0.7071, 20.0, side);
        check(into < 12.0 && side < 4.0 - 1.4, "...up a corner one's slope toward the top, it is stopped before its head meets it");

        // A shell's coil, a road: the desert's funnel and corkscrew. Its top
        // climbed from the floor at its tip, along the tube (Seashell.Point,
        // its middle), at most climb() a step and never through the coil
        // over it.
        auto road = [&](ETCS::Entity* sh, float drop, int samples, double& rose, double& worst, double& lowest) {
            KartArena::Map rm;
            KartArena::Shape s = shape(sh, 0.0f, 0.0f, 0);
            s.drop = Fixed::From(drop);
            rm.shapes.push_back(s);
            KartArena::Prepare(rm);
            Fixed feet = Fixed::Zero();
            rose = 0.0; worst = 0.0; lowest = 1e9;
            int ok = 0;
            for (int i = 1; i <= samples; ++i)
            {
                std::istringstream p(verb(sh, "Seashell.Point", std::to_string(0.98 * (i - 1) / samples)));
                float px = 0, py = 0, pz = 0;
                p >> px >> py >> pz;
                const Fixed g = KartArena::Height(rm, Fixed::From(px), Fixed::From(pz), feet, climb);
                const double step = (g - feet).ToDouble();
                worst = std::max(worst, step);
                if (!(g - feet > climb)) ++ok;
                // How far the road is over the tube's middle: the tube's
                // top, not the floor and not the coil above.
                lowest = std::min(lowest, g.ToDouble() - (py - drop));
                feet = g;
                rose = std::max(rose, g.ToDouble());
            }
            return ok == samples;
        };
        ETCS::Entity* funnel = ETCS::spawn_entity("GeometryProvider", "Seashell", env, loader);
        ETCS::Entity* cork = ETCS::spawn_entity("GeometryProvider", "Seashell", env, loader);
        verb(funnel, "Seashell.Create", "9, 3.4, 2.5");
        const std::string fform = verb(funnel, "Seashell.SetForm", "2, 4, 0.45");
        verb(cork, "Seashell.Create", "5, 1.6, 3");
        const std::string cform = verb(cork, "Seashell.SetForm", "4.5, 1, 0.5");
        double fr = 0, fw = 0, fl = 0, cr = 0, cw = 0, cl = 0;
        const bool fok = road(funnel, 0.6f, 900, fr, fw, fl), cok = road(cork, 1.4f, 900, cr, cw, cl);
        std::printf("        (the funnel's road: up to %.2f, its worst step %.3f, over the tube's middle by %.3f at least)\n", fr, fw, fl);
        std::printf("        (the corkscrew's: up to %.2f, its worst step %.3f, over the middle by %.3f at least)\n", cr, cw, cl);
        check(fform == "ok" && cform == "ok", "a shell's form: a funnel and a corkscrew");
        check(fok && cok && fr > 10.0 && cr > 18.0, "...each coil a road from the floor at its tip to its mouth high up, no step on it a wall");
        check(fl > 0.0 && cl > 0.0, "...the road its tube's top all the way, not the floor under it nor the coil over it");
    }

    // A seed every runtime that can interact picks alike: the loader's epoch,
    // found the way a module finds it -- exported, not compiled in.
    {
        const uint64_t own = XXH3_64bits(ETCS::trust::loader_epoch().data(), 32);
        std::printf("        (the epoch's seed: %016llx)\n", static_cast<unsigned long long>(ETCS::EpochSeed()));
        check(ETCS::EpochSeed() == own && own != 0, "the epoch's seed is the loader's own epoch, found through its export");
    }

    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
