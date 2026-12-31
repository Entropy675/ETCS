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
//      its Facets stream as TakeFacets reads it: its top is the ground, to the
//      plane -- a pyramid turned and moved is the cone it says it is, a
//      heap's sides stand at its angle of repose, Sierpinski's valleys run
//      down to the floor and its summit is its height -- turned exactly as
//      the node that draws it is (the OrderVector's own turn), and the
//      faults a shape can have are told: across a pit's edge, on other
//      ground, past the walls, and scenery inside them.
//   5c. WHAT FILLS A SHELL. The balls on its Spheres stream reach as far as
//      what is drawn, and a kart driven at it from all round is never in it.
//   6. UNDER A TWISTING RAMP. A kart, a moto and a truck driven at the thinnest
//      places under the maps' twisting ramps, from all round: none is ever
//      caught there, and most slide off with the pedal still down.
//   7. THE EYE. Driven along walls, into corners, beside a ramp and a kerb,
//      through a pit, and under decks and those same twisting ramps: in every
//      frame shown the eye and the corners of its near edge are outside all of
//      it, and the kart is in its sight.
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
#include "../modules/KartProvider/KartProvider/KartFire.h"
#include "../modules/KartProvider/KartProvider/KartWorld.h"
#include "../modules/RenderProvider/RenderProvider/Mesh.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

static constexpr double kPi = 3.14159265358979323846;   // M_PI is no part of C++17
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

// What a shape says on a stream, its facets or its balls: this end is the
// consumer a script's `shape.Facets() -> ...` would name.
template <typename Slot>
static std::vector<Slot> slotsOf(ETCS::Entity* e, const char* what)
{
    std::vector<Slot> out;
    if (!e) return out;
    auto&      registry = ETCS::EventNode::getInstance().stream.module_registry;
    const auto module   = registry.find("GeometryProvider");
    if (module == registry.end() || !module->second) return out;
    ETCS::ModuleBundle& bundle = module->second->catalog()[e->getSourceTag().toString()];
    ETCS::SignalContext sig;
    ETCS::SharedPage*   page = ETCS::SharedPage::allocate(e->getArena(), e->getRID());
    ETCS::MirrorBuffer  from(ETCS::Buffer(""), sig), to(ETCS::Buffer(""), sig);
    {
        ETCS::CoreOwned mine;
        ETCS::MirrorBuffer::makePair<ETCS::StrategyPipe, ETCS::SharedPage>(from, to, page, e->getRID(), e->getRID(), e);
    }
    ETCS::MBuffer transport;
    from.packProducer(transport);
    bundle(e->getRID(), e->myConjugateKey(), ETCS::Buffer(what), transport, sig);
    ETCS::Buffer slot;
    while (to.readRaw(slot))
        if (slot.written == sizeof(Slot)) { Slot f; std::memcpy(&f, slot.buf, sizeof f); out.push_back(f); }
    to.closeRead();
    from.awaitProducers();
    ETCS::MirrorBuffer::teardownPair<ETCS::StrategyPipe, ETCS::SharedPage>(from, to, page);
    return out;
}
static std::vector<ShapeFacet> facetsOf(ETCS::Entity* e) { return slotsOf<ShapeFacet>(e, "Facets"); }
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

    // The fire's warp is Perlin's noise in the battle's integers, redrawn by the
    // renderer in floats: the two must be one field, and smooth -- near points
    // near in value -- and not flat. And the Warp that carries it, with Perlin
    // in its slot, must push alike in both.
    {
        float worst = 0.0f, jump = 0.0f, lo = 1.0f, hi = -1.0f, apart = 0.0f;
        const KartFire::Warp wf{ 0xC0FFEEu, KartArena::F(3, 2), KartArena::F(45, 100) };
        const MeshNoise wg{ 0xC0FFEEu, 1.5f, 0.45f }, field{ 0xC0FFEEu, 1.0f, 1.0f };
        // The field itself, at a point: what is pushed there, over how far out it is.
        auto at = [&field](float x, float y, float z) {
            float px = 0.0f, py = 0.0f, pz = 0.0f;
            field.Push(x, y, z, px, py, pz);
            return px / std::sqrt(x * x + y * y + z * z); };
        for (int i = 0; i < 4000; ++i)
        {
            const float x = -3.0f + 0.0037f * i, y = 1.3f - 0.0011f * i, z = 0.7f + 0.0023f * (i % 1700);
            const float f = KartFire::Perlin(Fixed::From(x), Fixed::From(y), Fixed::From(z), 0xC0FFEEu).ToFloat();
            const float g = at(x, y, z), h = at(x + 0.001f, y, z);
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
        // A shape on a map, as KartBattle::AddShape puts it there.
        auto shape = [&](ETCS::Entity* e, float x, float z, int yaw, bool scenery = false) {
            KartArena::Shape s;
            const bool read = KartArena::ReadFacets(facetsOf(e), s.local);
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
                const double c = std::cos(30.0 * kPi / 180.0), sn = std::sin(30.0 * kPi / 180.0);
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
        // yaw/2, 0) (KartBattle::poseNode) and the device turns its
        // corners by it; every corner of the pyramid lands where its ground is.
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
            const KartArena::Shape& sh = mm.shapes[0];
            for (size_t i = 0; i < sh.local.size(); ++i)
            {
                const KartArena::Tri& t = sh.local[i];
                const KartArena::Tri& w = sh.world[i];
                Fixed vx = t.ax, vy = t.ay, vz = t.az;
                o.RotateVector(vx, vy, vz);
                const float dx = vx.ToFloat() + 3.0f, dz = vz.ToFloat() + 4.0f;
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
            heap = std::max(heap, std::fabs(std::sqrt(f.gx.ToDouble() * f.gx.ToDouble() + f.gz.ToDouble() * f.gz.ToDouble()) - std::tan(32.0 * kPi / 180.0)));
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
        KartArena::Map high;
        high.shapes.push_back(shape(pyr, 0.0f, 0.0f, 0));
        high.shapes[0].drop = KartArena::F(-1);
        const std::string lifted = faults(high);
        KartArena::Map past;
        past.shapes.push_back(shape(pyr, 90.0f, 0.0f, 0));
        const std::string pastwalls = faults(past);
        verb(shell, "Seashell.Create", "6, 2.5, 2.5");
        KartArena::Map in, out;
        in.shapes.push_back(shape(shell, 0.0f, 50.0f, 0, true));
        out.shapes.push_back(shape(shell, 0.0f, 128.0f, 0, true));
        const std::string inside = faults(in), outside = faults(out);
        check(across.find("a shape across its edge") != std::string::npos, "a shape across a pit's edge is told so");
        check(onramp.find("not held") == std::string::npos, "...one sunk into a ramp is held");
        check(lifted.find("shape 0 0: not held: a gap under it") != std::string::npos, "...one a unit off the floor is not: a gap under it");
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

        // ── 5c. what fills a shell: the reef's wreck, and the bowl's mound ──
        std::printf("\n-- 5c. the balls in a shell --\n");
        ETCS::Entity* wreck = ETCS::spawn_entity("GeometryProvider", "Seashell", env, loader);
        ETCS::Entity* mound = ETCS::spawn_entity("GeometryProvider", "Seashell", env, loader);
        verb(wreck, "Seashell.Create", "18, 5, 1.5"); verb(wreck, "Seashell.SetForm", "0.5, 3, 0.55");
        verb(mound, "Seashell.Create", "16, 5, 4");   verb(mound, "Seashell.SetForm", "-1.6, 2, 0.2");
        auto filled = [&](ETCS::Entity* e, float x, float z, float drop) {
            KartArena::Shape sh = shape(e, x, z, 0);
            sh.drop = Fixed::From(drop);
            if (!KartArena::ReadBalls(slotsOf<ShapeBall>(e, "Spheres"), sh.balls)) sh.balls.clear();
            return sh;
        };
        // How far a point is from what they fill: under zero, in it.
        auto from = [](const std::vector<KartArena::Ball>& balls, double x, double y, double z) {
            double least = 1e9;
            for (size_t i = 0; i < balls.size(); ++i)
            {
                const KartArena::Ball& a = balls[i];
                const KartArena::Ball& b = a.on ? balls[i + 1] : a;
                const double ax = a.x.ToDouble(), ay = a.y.ToDouble(), az = a.z.ToDouble(), ar = a.r.ToDouble();
                const double dx = b.x.ToDouble() - ax, dy = b.y.ToDouble() - ay, dz = b.z.ToDouble() - az, l = dx * dx + dy * dy + dz * dz;
                const double t = l > 0.0 ? std::max(0.0, std::min(1.0, ((x - ax) * dx + (y - ay) * dy + (z - az) * dz) / l)) : 0.0;
                least = std::min(least, std::sqrt(std::pow(x - ax - dx * t, 2) + std::pow(y - ay - dy * t, 2) + std::pow(z - az - dz * t, 2)) - ar - (b.r.ToDouble() - ar) * t);
            }
            return least;
        };
        auto short_of = [&](const KartArena::Shape& sh, double& mean) {
            double most = 0.0, sum = 0.0;
            size_t n = 0;
            for (const KartArena::Tri& t : sh.local)
                for (int i = 0; i <= 4; ++i)
                    for (int k = 0; i + k <= 4; ++k, ++n)
                    {
                        const double u = i / 4.0, v = k / 4.0, w = 1.0 - u - v;
                        const double d = from(sh.balls, t.ax.ToDouble() * w + t.bx.ToDouble() * u + t.cx.ToDouble() * v,
                                              t.ay.ToDouble() * w + t.by.ToDouble() * u + t.cy.ToDouble() * v, t.az.ToDouble() * w + t.bz.ToDouble() * u + t.cz.ToDouble() * v);
                        most = std::max(most, d); sum += std::fabs(d);
                    }
            mean = n ? sum / static_cast<double>(n) : 0.0;
            return most;
        };
        const KartArena::Shape ws = filled(wreck, 0.0f, 0.0f, 1.78f), ms = filled(mound, 0.0f, 0.0f, 2.0f);
        double wm = 0.0, mm = 0.0;
        const double wo = short_of(ws, wm), mo = short_of(ms, mm);
        std::printf("        (the wreck %zu balls, at most %.2f short of what is drawn, %.3f on the whole; the mound %zu, %.2f and %.3f)\n",
                    ws.balls.size(), wo, wm, ms.balls.size(), mo, mm);
        check(ws.balls.size() > 300 && ms.balls.size() > 800, "a shell says the balls that fill it, on a stream");
        check(wo < 0.5 && mo < 0.5 && wm < 0.1 && mm < 0.1, "...as far out as what is drawn, to a tenth of the tube");

        // A kart, straight at the wreck from a hundred ways round and off its
        // middle: pushed on at 10 a second, as its pedal does.
        KartArena::Map field;
        field.shapes.push_back(ws);
        KartArena::Prepare(field);
        KartWalls walls;
        walls.Of(field);
        const Fixed tick = KartArena::F(1, 50), zero = Fixed::Zero();
        // A kart: its body, and a wheel at each corner of it.
        KartHull hull;
        hull.Add(KartHull::Box(zero, zero, KartArena::F(77, 100), KartArena::F(14, 10), KartArena::F(3, 100), KartArena::F(3, 10), KartArena::F(1, 4)));
        for (int t = 0; t < 4; ++t)
        {
            KartHull::Part w = KartHull::Box(KartArena::F(t % 2 ? -49 : 49, 100), KartArena::F(t < 2 ? 45 : -45, 100), KartArena::F(17, 100), KartArena::F(32, 100), zero, KartArena::F(32, 100), Fixed::One());
            w.wheel = true;
            hull.Add(w);
        }
        hull.Close();
        int met = 0, kept = 0, in_it = 0;
        for (int way = 0; way < 20; ++way)
            for (int off = -2; off <= 2; ++off)
            {
                KartWorld world;
                KartBody& k = *world.Of(1);
                world.Kart(k, KartArena::F(35, 100));
                k.held = false; k.mass = Fixed::One(); k.energy = KartArena::F(100000);
                k.hull = hull;
                (Fixed::TwoPi() * KartArena::F(way, 20)).SinCos(k.sh, k.ch);
                const Fixed a = KartArena::F(off * 6);
                k.PlaceAt(k.ch * a - k.sh * KartArena::F(45), zero, -k.sh * a - k.ch * KartArena::F(45));
                k.SetVelocity(k.sh * KartArena::F(18), zero, k.ch * KartArena::F(18));
                bool hit = false, inside = false;
                double went = 0.0;
                Fixed feet = zero, gx = zero, gz = zero;
                for (int i = 0; i < 300; ++i)
                {
                    Fixed vx, vy, vz;
                    k.Velocity(vx, vy, vz);
                    k.SetVelocity(vx + k.sh * tick * KartArena::F(10), zero, vz + k.ch * tick * KartArena::F(10));
                    k.stance = KartStance{ feet, gx, gz, KartArena::F(5), k.x, k.z };
                    const Fixed x = k.x, z = k.z;
                    world.Step(tick, walls, KartArena::F(4, 10));
                    hit |= k.met;
                    if (hit) went += Fixed::Length(k.x - x, zero, k.z - z).ToDouble();
                    // On the ground there, and its middle at its own height never in it.
                    feet = KartArena::Height(field, k.x, k.z, feet, climb, &gx, &gz);
                    inside |= from(field.shapes[0].stood, k.x.ToDouble(), feet.ToDouble() + 0.3, k.z.ToDouble()) < 0.0;
                }
                met += hit; kept += hit && went > 5.0; in_it += inside;
            }
        std::printf("        (100 ways at it: met it %d times, went on along it %d, was in it %d)\n", met, kept, in_it);
        check(met > 50 && in_it == 0, "a kart driven at it from all round is never in it");
        check(kept * 10 >= met * 9, "...and slides on along it nine times of ten or more");

        // Between two of its wheels there is nothing: a shot goes through there,
        // and meets a wheel ahead of it, or the body beside it.
        auto hits = [&](double x, double z) {
            const Fixed at[3] = { Fixed::From(static_cast<float>(x)), zero, Fixed::From(static_cast<float>(z)) };
            Fixed when;
            return hull.Meets(at, at, zero, when);
        };
        check(!hits(0.45, 0.0) && hits(0.45, 0.49) && hits(0.45, -0.49) && hits(0.35, 0.0) && !hits(0.55, 0.75), "between two wheels of a kart there is nothing to hit; the wheels and the body are there");

        // A wall's corner put into that room, and at its nose and its wheels: the
        // kart, its pedal down, comes off round it every way but dead on.
        int clips = 0, round = 0;
        double slowest = 0.0;
        for (int off = 6; off <= 56; off += 2, ++clips)
        {
            KartArena::Map one;
            KartArena::Block b;
            b.w = b.d = KartArena::F(6); b.h = KartArena::F(3);
            b.x = KartArena::F(300 + off, 100); b.z = KartArena::F(3);
            one.blocks.push_back(b);
            KartArena::Prepare(one);
            KartWalls block;
            block.Of(one);
            KartWorld world;
            KartBody& k = *world.Of(1);
            world.Kart(k, KartArena::F(35, 100));
            k.held = false; k.mass = Fixed::One(); k.energy = KartArena::F(100000); k.hull = hull;
            k.sh = zero; k.ch = Fixed::One();
            k.PlaceAt(zero, zero, -KartArena::F(5));
            k.SetVelocity(zero, zero, KartArena::F(12));
            int t = 0;
            for (; t < 300 && k.z < KartArena::F(2); ++t)
            {
                Fixed vx, vy, vz;
                k.Velocity(vx, vy, vz);
                k.SetVelocity(vx, zero, vz + tick * KartArena::F(10));
                k.stance = KartStance{ zero, zero, zero, KartArena::F(5), k.x, k.z };
                world.Step(tick, block, KartArena::F(4, 10));
            }
            round += t < 300; slowest = std::max(slowest, t * tick.ToDouble());
        }
        std::printf("        (a wall's corner in its way, %d ways: past it %d times, the slowest in %.1f s)\n", clips, round, slowest);
        check(round == clips, "a kart comes off round a wall's corner, with its nose, a wheel or the room between two");

        // Under the arch of a coil: room for a kart on the floor, a roof to one that rises.
        ETCS::Entity* arch = ETCS::spawn_entity("GeometryProvider", "Seashell", env, loader);
        verb(arch, "Seashell.Create", "12, 2, 1"); verb(arch, "Seashell.SetForm", "3, 1, 0.5");
        KartArena::Map over;
        over.shapes.push_back(filled(arch, 0.0f, 0.0f, 0.0f));
        KartArena::Prepare(over);
        KartWalls roofs;
        roofs.Of(over);
        std::istringstream p(verb(arch, "Seashell.Point", "0.75"));
        float px = 0, py = 0, pz = 0;
        p >> px >> py >> pz;
        const KartRect under_it{ Fixed::From(px), Fixed::From(pz), zero, Fixed::One(), KartArena::F(325, 1000), KartArena::F(45, 100) };
        const KartStance rising{ zero, zero, zero, KartArena::F(50), under_it.x, under_it.z };
        const KartPiece piece{ under_it, KartArena::F(1, 4), zero, KartArena::F(3, 10), under_it.x, under_it.z, zero, zero };
        std::vector<const KartWall*> beside;
        roofs.Near(under_it.x, under_it.z, Fixed::One(), rising, piece.hi, beside);
        const double feet = roofs.Roof(piece, rising, KartArena::F(99)).ToDouble();
        std::printf("        (the tube's middle %.2f up, its underside %.2f: a kart's feet no higher than %.2f)\n", py, py - 1.0, feet);
        check(beside.empty(), "a coil high enough over the floor is nothing to a kart under it");
        check(feet < py - 1.0 - 0.25 && feet > py - 1.0 - 0.6, "...and one that comes up under it stops with its top against it");
    }

    // ── 6. under a twisting ramp ─────────────────────────────────────────────
    // Each is a shell of the maps', put so that the place where its underside
    // is so high over the floor is right ahead, eight ways round. The pedal is
    // held; one that is held in place then backs off, or turns off.
    std::printf("\n-- 6. under a twisting ramp --\n");
    {
        WIRE_CONTEXT();
        ETCS::Entity* world = ETCS::spawn_entity("RenderProvider", "Scene3D", env, loader);
        ETCS::Entity* solo = ETCS::spawn_entity("KartProvider", "KartBattle", env, loader);
        verb(world, "Scene3D.Create", "1, 1, 1");
        verb(world, "Scene3D.SetVisible", "0");
        verb(solo, "KartBattle.Create");
        {
            ETCS::ExecutionContext arena(&root, &ctx);
            arena.names["anchor"] = ETCS::NameBinding{ world->getRID(), "RenderProvider", "Scene3D" };
            arena.names["battle"] = ETCS::NameBinding{ solo->getRID(), "KartProvider", "KartBattle" };
            std::istringstream in("run KartProvider/scripts/kart_arena.etcs anchor=anchor battle=battle\n");
            check(ETCS::run_script(in, ETCS::get_ace_root() + "/modules/kart_world.etcs", arena), "an arena of its own");
        }
        struct Twist { const char* name; double a, b, turns, pitch, growth, flat, drop; };
        const Twist twists[] = { { "ramp", 7, 2.5, 1.25, 2.4, 1.5, 0.45, 0.3 }, { "funnel", 35, 10, 2.5, 2, 4.5, 0.35, 9 }, { "corkscrew", 30, 7.9, 3, 3.2, 1.2, 0.42, 5.5 },
                                 { "wreck", 18, 5, 1.5, 0.5, 3, 0.55, 1.78 }, { "arch", 12, 2, 1.25, 3, 1, 0.5, 1.95 }, { "spire", 8, 2.6, 1.5, 1.2, 1.3, 0.45, 1.75 } };
        std::vector<std::string> maps;
        bool laid = true;
        for (const Twist& w : twists)
        {
            ETCS::Entity* shell = ETCS::spawn_entity("GeometryProvider", "Seashell", env, loader);
            char line[160];
            std::snprintf(line, sizeof line, "%f, %f, %f", w.a, w.b, w.turns);
            laid = laid && shell && verb(shell, "Seashell.Create", line) == "ok";
            std::snprintf(line, sizeof line, "%f, %f, %f", w.pitch, w.growth, w.flat);
            laid = laid && verb(shell, "Seashell.SetForm", line) == "ok";
            for (double high : { 0.3, 0.6, 1.0 })
            {
                // The first place along it whose underside is that high.
                double x = 0, z = 0;
                bool found = false;
                for (int i = 0; i <= 1000 && !found; ++i)
                {
                    double y = 0;
                    std::istringstream at(verb(shell, "Seashell.Point", std::to_string(i / 1000.0)));
                    at >> x >> y >> z;
                    found = y - w.b * w.flat * (1 / w.growth + (1 - 1 / w.growth) * i / 1000.0) - w.drop > high;
                }
                for (int n = 0; found && n < 8; ++n)
                {
                    const int yaw = 45 * n + 10;
                    const double c = std::cos(yaw * kPi / 180), sn = std::sin(yaw * kPi / 180);
                    const std::string map = std::string(w.name) + std::to_string(static_cast<int>(high * 10)) + "_" + std::to_string(n);
                    verb(solo, "KartBattle.AddMap", map);
                    verb(solo, "KartBattle.AddSpawn", "0, -75");
                    std::snprintf(line, sizeof line, "%.3f %.3f %d %.2f", -(x * c + z * sn), -(z * c - x * sn), yaw, w.drop);
                    verb(solo, "KartBattle.AddShape", line);
                    ETCS::ExecutionContext wire(&root, &ctx);
                    wire.names["battle"] = ETCS::NameBinding{ solo->getRID(), "KartProvider", "KartBattle" };
                    wire.names["shell"] = ETCS::NameBinding{ shell->getRID(), "GeometryProvider", "Seashell" };
                    std::istringstream lines("shell.Facets() -> battle.TakeFacets()\nshell.Spheres() -> battle.TakeSpheres()\n");
                    laid = laid && ETCS::run_script(lines, ETCS::get_ace_root() + "/modules/kart_shell.etcs", wire);
                    maps.push_back(map);
                }
            }
        }
        check(laid && maps.size() > 100, "six twisting ramps of the maps, where they are 30, 60 and 100 cm over the floor, eight ways round");
        verb(solo, "KartBattle.Practice", "host");
        auto go = [&](int ticks) { verb(solo, "KartBattle.Run", std::to_string(ticks)); };
        auto hold = [&](int k, bool down) { verb(solo, "KartBattle.Key", std::to_string(k) + (down ? " 1" : " 0")); };
        struct Stood { float x = 0, z = 0, speed = 0; };
        auto stood = [&]() {   // KartBattle.Kart: "<slot> <x> <z> <hx> <hz> <speed> ..."
            Stood k;
            float f;
            int n;
            std::istringstream in(verb(solo, "KartBattle.Kart", "host"));
            in >> n >> k.x >> k.z >> f >> f >> k.speed;
            return k;
        };
        go(2);
        for (const char* ride : { "kart", "moto", "truck" })
        {
            int held = 0, caught = 0;
            std::string where_caught;
            for (const std::string& map : maps)
            {
                verb(solo, "KartBattle.Abandon");
                go(1);
                verb(solo, "KartBattle.Configure", map + " 600");
                verb(solo, "KartBattle.Ride", ride);
                go(1);
                verb(solo, "KartBattle.LockIn", "1");
                verb(solo, "KartBattle.StartRound");
                go(1);
                hold('W', true);
                go(200);
                int still = 0;
                for (int i = 0; i < 60 && still < 15; ++i)
                {
                    go(5);
                    const Stood k = stood();
                    still = k.speed < 1.0f && std::fabs(k.x) < 90.0f && std::fabs(k.z) < 90.0f ? still + 1 : 0;
                }
                hold('W', false);
                if (still < 15) continue;
                ++held;
                const Stood was = stood();
                bool off = false;
                for (const char* way : { "S", "WA", "WD" })
                {
                    if (off) break;
                    for (const char* k = way; *k; ++k) hold(*k, true);
                    go(75);
                    for (const char* k = way; *k; ++k) hold(*k, false);
                    const Stood k = stood();
                    off = std::hypot(k.x - was.x, k.z - was.z) > 1.5f;
                }
                if (!off) { ++caught; where_caught += " " + map; }
            }
            std::printf("        (the %s: held in place %d times of %zu with the pedal down, and could not get off %d%s)\n", ride, held, maps.size(), caught, where_caught.c_str());
            check(caught == 0, (std::string("the ") + ride + " is never caught under one: it can always back or turn off").c_str());
            check(held * 8 < static_cast<int>(maps.size()), "...and slides off by itself seven times of eight or more");
        }

        // ── 7. the eye ───────────────────────────────────────────────────────
        // Each place is said twice: to the battle, and here as what a point is in.
        std::printf("\n-- 7. the eye --\n");
        struct Side { double x, z, w, d, lo, hi, up, down; };   // a block, a deck, a ramp by its slopes' lengths, a pit's hole as its floor
        struct Place { const char* name; std::string map, keys; int frames; std::vector<Side> sides; Side pit; std::vector<KartArena::Ball> balls; };
        std::vector<Place> places;
        auto line = [](const char* form, auto... v) { char s[200]; std::snprintf(s, sizeof s, form, v...); return std::string(s); };
        auto place = [&](const char* name, double x, double z, const char* keys, int frames) -> Place& {
            places.push_back(Place{ name, "eye" + std::to_string(places.size()), keys, frames, {}, {}, {} });
            verb(solo, "KartBattle.AddMap", places.back().map);
            verb(solo, "KartBattle.AddSpawn", line("%f, %f", x, z));
            return places.back();
        };
        auto block = [&](Place& p, double x, double z, double w, double d, double h) { verb(solo, "KartBattle.AddBlock", line("%f, %f, %f, %f, %f, 0", x, z, w, d, h)); p.sides.push_back({ x, z, w, d, 0, h, 0, 0 }); };
        auto deck = [&](Place& p, double x, double z, double w, double d, double h) { verb(solo, "KartBattle.AddDeck", line("%f, %f, %f, %f, %f", x, z, w, d, h)); p.sides.push_back({ x, z, w, d, h - KartArena::ThickOf(KartArena::Deck{}).ToDouble(), h, 0, 0 }); };
        // Keys: a letter held from the frame it is said at, let go at its small one; E and Q turn the look.
        block(place("along a wall", 2.5, -30, "W0 A40 a120 D120", 260), -2, 0, 6, 60, 3);
        block(place("along a wall", 2.9, -30, "W0 A40 a55 D90 d105 A130 a150", 260), -2, 0, 6, 60, 3);
        for (const char* keys : { "S0 A5", "S0 D10 d60 A90" }) { Place& p = place("into a corner", 0, 0, keys, 240); block(p, 0, -6, 20, 4, 3); block(p, 6, 0, 4, 20, 3); }
        block(place("the look turned beside a wall", 0, 0, "E0", 260), 3.4, 0, 4, 40, 3);
        block(place("a kerb beside it", 0, 0, "W0 D0", 200), 1.9, 0, 2, 30, 0.6);
        for (const char* keys : { "W0 A60 a110 D110", "W0 E20" })
        {
            Place& p = place("beside a ramp", 5.6, -20, keys, 260);
            verb(solo, "KartBattle.AddRamp", "0, 0, 0, 8, 12, 14, 12, 4");
            p.sides.push_back({ 0, 0, 8, 38, 0, 4, 12, 12 });
        }
        { Place& p = place("in a pit", 3, 0, "W0 D30 d120 A120 S200 w200", 320); verb(solo, "KartBattle.AddPit", "0, 0, 16, 24, 2.5"); p.pit = { 0, 0, 16, 24, -2.5, 0, 0, 0 }; }
        deck(place("under a deck", 0, -25, "W0 D90 E150", 280), 0, 0, 12, 14, 2.2);
        deck(place("under a deck", 2, -25, "W0 D90 E150", 280), 0, 0, 12, 14, 2.7);
        for (const Twist& w : twists)
            for (int yaw : { 0, 60, 180, 300 })
            {
                const double a = yaw * kPi / 180, x = w.a * 0.55 * std::cos(a), z = w.a * 0.55 * std::sin(a) - 20;
                Place& p = place("under a twisting ramp", 0, -75, "W0 A230 a260", 420);
                ETCS::Entity* shell = ETCS::spawn_entity("GeometryProvider", "Seashell", env, loader);
                verb(shell, "Seashell.Create", line("%f, %f, %f", w.a, w.b, w.turns));
                verb(shell, "Seashell.SetForm", line("%f, %f, %f", w.pitch, w.growth, w.flat));
                verb(solo, "KartBattle.AddShape", line("%f, %f, %d, %.2f", x, z, yaw, w.drop));
                ETCS::ExecutionContext wire(&root, &ctx);
                wire.names["battle"] = ETCS::NameBinding{ solo->getRID(), "KartProvider", "KartBattle" };
                wire.names["shell"] = ETCS::NameBinding{ shell->getRID(), "GeometryProvider", "Seashell" };
                std::istringstream lines("shell.Facets() -> battle.TakeFacets()\nshell.Spheres() -> battle.TakeSpheres()\n");
                ETCS::run_script(lines, ETCS::get_ace_root() + "/modules/kart_shell.etcs", wire);
                KartArena::Map m;
                KartArena::Shape sh;
                sh.x = Fixed::From(static_cast<float>(x)); sh.z = Fixed::From(static_cast<float>(z)); sh.yaw = yaw; sh.drop = Fixed::From(static_cast<float>(w.drop));
                KartArena::ReadFacets(slotsOf<ShapeFacet>(shell, "Facets"), sh.local);
                KartArena::ReadBalls(slotsOf<ShapeBall>(shell, "Spheres"), sh.balls);
                m.shapes.push_back(sh);
                KartArena::Prepare(m);
                p.balls = m.shapes[0].stood;
            }
        auto inside = [&](const Place& p, const double q[3]) {
            const bool hole = std::fabs(q[0] - p.pit.x) < p.pit.w / 2 && std::fabs(q[2] - p.pit.z) < p.pit.d / 2;
            if (q[1] < (hole ? p.pit.lo : 0.0)) return true;
            if (std::max(std::fabs(q[0]), std::fabs(q[2])) > KartArena::Half().ToDouble() && q[1] < KartArena::WallTop().ToDouble()) return true;
            for (const Side& s : p.sides)
            {
                const double t = q[2] - s.z + s.d / 2;
                if (std::fabs(q[0] - s.x) > s.w / 2 || t < 0 || t > s.d) continue;
                const double top = t < s.up ? s.hi * t / s.up : s.d - t < s.down ? s.hi * (s.d - t) / s.down : s.hi;
                if (q[1] > s.lo && q[1] < top) return true;
            }
            for (size_t i = 0; i < p.balls.size(); ++i)
            {
                const KartArena::Ball& a = p.balls[i];
                const KartArena::Ball& b = a.on ? p.balls[i + 1] : a;
                const double x = q[0] - a.x.ToDouble(), y = q[1] - a.y.ToDouble(), z = q[2] - a.z.ToDouble();
                const double dx = (b.x - a.x).ToDouble(), dy = (b.y - a.y).ToDouble(), dz = (b.z - a.z).ToDouble(), l = dx * dx + dy * dy + dz * dz;
                const double u = l > 0.0 ? std::max(0.0, std::min(1.0, (x * dx + y * dy + z * dz) / l)) : 0.0;
                if (std::hypot(std::hypot(x - dx * u, y - dy * u), z - dz * u) < a.r.ToDouble() + (b.r - a.r).ToDouble() * u) return true;
            }
            return false;
        };
        ETCS::Entity* eye = ETCS::spawn_entity("RenderProvider", "Camera3D", env, loader);
        verb(eye, "Camera3D.Create", "64 64");
        verb(solo, "KartBattle.BindCamera", std::to_string(eye->getRID()));
        int frames = 0, in_it = 0, edge = 0, hidden = 0;
        double jolt = 0.0;
        std::string worst;
        for (const char* ride : { "kart", "moto" })
            for (const Place& p : places)
            {
                verb(solo, "KartBattle.Abandon");
                go(1);
                verb(solo, "KartBattle.Configure", p.map + " 600");
                verb(solo, "KartBattle.Ride", ride);
                go(1);
                verb(solo, "KartBattle.LockIn", "1");
                verb(solo, "KartBattle.StartRound");
                go(1);
                double was[3] = { 0, 0, 0 };
                std::string held;
                int bad = 0;
                for (int f = 0; f < p.frames; ++f)
                {
                    std::istringstream keys(p.keys);
                    for (std::string k; keys >> k;)
                    {
                        if (std::atoi(k.c_str() + 1) != f) continue;
                        hold(std::toupper(k[0]), std::isupper(k[0]));
                        held += static_cast<char>(std::toupper(k[0]));
                    }
                    verb(solo, "KartBattle.Frame", "16.667");
                    double e[14] = {}, k[3] = { 0, 0, 0 };   // Eye: the shown eye and what it looks at are its last six
                    std::istringstream said(verb(solo, "KartBattle.Eye")), at(verb(solo, "KartBattle.Drawn", "host"));
                    for (double& d : e) said >> d;
                    for (double& d : k) at >> d;
                    if (f < 5) continue;   // put there: the eye is on its way from the last place
                    ++frames;
                    const double* q = e + 8;
                    double fw[3] = { e[11] - q[0], e[12] - q[1], e[13] - q[2] };
                    const double far = std::hypot(std::hypot(fw[0], fw[1]), fw[2]);
                    for (double& d : fw) d /= far;
                    const double across = std::hypot(fw[0], fw[2]), rt[3] = { fw[2] / across, 0, -fw[0] / across };
                    const double up[3] = { fw[1] * rt[2] - fw[2] * rt[1], fw[2] * rt[0] - fw[0] * rt[2], fw[0] * rt[1] - fw[1] * rt[0] };
                    const bool in = inside(p, q);
                    bool cut = false;
                    for (int c = 0; c < 4; ++c)   // kart_play.etcs's lens: 60 degrees, near 0.05, 16:9
                    {
                        const double h = 0.05 * std::tan(kPi / 6) * (c & 1 ? 1 : -1), w = 0.05 * std::tan(kPi / 6) * 16 / 9 * (c & 2 ? 1 : -1);
                        double n[3];
                        for (int a = 0; a < 3; ++a) n[a] = q[a] + fw[a] * 0.05 + rt[a] * w + up[a] * h;
                        cut |= inside(p, n);
                    }
                    bool hid = false;   // the kart's top, from there
                    for (int n = 1; n < 60 && !hid; ++n)
                    {
                        const double t = n / 60.0, l[3] = { q[0] + (k[0] - q[0]) * t, q[1] + (k[1] + 0.3 - q[1]) * t, q[2] + (k[2] - q[2]) * t };
                        hid = inside(p, l);
                    }
                    in_it += in; edge += cut && !in; hidden += hid; bad += in || cut;
                    double moved = 0.0;
                    for (int n = 0; n < 3; ++n) { const double r = q[n] - k[n]; moved += (r - was[n]) * (r - was[n]); was[n] = r; }
                    if (f > 40 && std::string(p.name) == "a kerb beside it") jolt = std::max(jolt, std::sqrt(moved));
                }
                for (char k : held) hold(k, false);
                if (bad && worst.size() < 300) worst += std::string(" ") + p.name + " " + p.map + " (" + ride + ": " + std::to_string(bad) + ")";
            }
        std::printf("        (%d frames: the eye in something %d, a corner of its near edge %d, the kart out of sight %d; beside a kerb it moved %.2f at most in a frame)%s\n", frames, in_it, edge, hidden, jolt, worst.c_str());
        check(frames > 10000 && in_it == 0, "the eye is never in a wall, a block, a ramp, a deck, a pit's side, a twisting ramp or the ground");
        check(edge == 0, "...and nor is a corner of its near edge");
        check(hidden * 100 < frames, "the kart is in its sight in ninety-nine frames of a hundred or more");
        check(jolt > 0.0 && jolt < 0.6, "a kerb beside the kart is no jolt to it");
        verb(solo, "KartBattle.Delete");
    }

    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
