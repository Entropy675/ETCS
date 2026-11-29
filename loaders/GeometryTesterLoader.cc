// GeometryTesterLoader.cc
//
// GEOMETRYPROVIDER'S SHAPES, held to what they say they are
// (modules/GeometryProvider/GeometryProvider/Facets.h). Each is read the way
// another module reads it -- the facets off the tag surface ("surface"),
// its numbers off the values a verb set -- and drawn the way a scene draws
// it, through a RenderProvider::Mesh it baked, on the host raster.
//
//   1. ON THE SURFACE. What a verb sets is a value (Fixed words); the facets
//      are bound beside it, derived, never kept twice.
//   2. A SOLID. Every shape's facets close up (each edge met once each way)
//      and face out (their signed volume is positive), and hold the volume
//      the shape says: a pyramid's third of base times height, Sierpinski's
//      (5/8)^depth of it, a heap the grains' volume at random close packing
//      (and every face of it at the angle of repose), a coil its tube times
//      its length (Pappus).
//   3. THE SAME AGAIN. The same lines make the same facets, to the bit, and
//      the same state hash; another line, another.
//   4. REFUSED, NOT GUESSED. A size of zero, a word where a number goes, a
//      tube through its axis, a fractal past its cap: each refused, with why,
//      and nothing changed.
//   5. ANSWERS FIT. Every answer is one Buffer.
//   6. A GRAIN BY RID is copied as its line meant it: changing the grain after
//      changes no heap.
//   7. DRAWN. A pyramid baked into a Mesh, on a node, is in the picture; the
//      bake answers its facet count.
//
//   ./Run_GeometryTesterLoader
//
// No display, no GPU.

#include "../ETCS.h"
#include "../modules/GeometryProvider/GeometryProvider/Facets.h"

#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <tuple>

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
static GeometryFacets::List facets(ETCS::Entity* e)
{
    std::string v;
    GeometryFacets::List fs;
    if (!e->valueOf(ETCS::Buffer("surface"), v) || !GeometryFacets::Unpack(v, fs)) fs.clear();
    return fs;
}
static std::string surfaceBytes(ETCS::Entity* e)
{
    std::string v;
    e->valueOf(ETCS::Buffer("surface"), v);
    return v;
}
// Signed volume (the divergence theorem, a tetrahedron a facet), in doubles.
static double volume(const GeometryFacets::List& fs)
{
    double v = 0.0;
    for (const auto& f : fs)
    {
        const double ax = f.a.x.ToDouble(), ay = f.a.y.ToDouble(), az = f.a.z.ToDouble();
        const double bx = f.b.x.ToDouble(), by = f.b.y.ToDouble(), bz = f.b.z.ToDouble();
        const double cx = f.c.x.ToDouble(), cy = f.c.y.ToDouble(), cz = f.c.z.ToDouble();
        v += ax * (by * cz - bz * cy) - ay * (bx * cz - bz * cx) + az * (bx * cy - by * cx);
    }
    return v / 6.0;
}
// Closed: every directed edge a->b met by exactly as many b->a, on the exact
// integers (so shared corners must be the same corner, to the bit).
static bool closed(const GeometryFacets::List& fs)
{
    using Key = std::tuple<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>;
    std::map<Key, int> edges;
    auto add = [&](const GeometryFacets::P& p, const GeometryFacets::P& q) {
        edges[Key{ p.x.raw, p.y.raw, p.z.raw, q.x.raw, q.y.raw, q.z.raw }] += 1;
        edges[Key{ q.x.raw, q.y.raw, q.z.raw, p.x.raw, p.y.raw, p.z.raw }] -= 1;
    };
    for (const auto& f : fs) { add(f.a, f.b); add(f.b, f.c); add(f.c, f.a); }
    for (const auto& [k, n] : edges) if (n != 0) return false;
    return !fs.empty();
}
static bool lowest_on_zero(const GeometryFacets::List& fs)
{
    int64_t lo = INT64_MAX;
    for (const auto& f : fs) for (const auto* p : { &f.a, &f.b, &f.c }) lo = std::min(lo, p->y.raw);
    return lo == 0;
}
static bool near(double a, double b, double rel) { return std::fabs(a - b) <= rel * std::fabs(b); }

int main()
{
    WIRE_CONTEXT();
    std::printf("-- GeometryProvider's shapes --\n");
    auto make = [&](const char* tag) { return ETCS::spawn_entity("GeometryProvider", tag, env, loader); };
    ETCS::Entity* pyr = make("Pyramid");
    ETCS::Entity* shell = make("Seashell");
    ETCS::Entity* grain = make("Grain");
    ETCS::Entity* pile = make("GrainSet");
    if (!pyr || !shell || !grain || !pile) { std::printf("FAILED (no GeometryProvider)\n"); return 1; }

    // ── 1. on the surface ────────────────────────────────────────────────
    std::printf("\n-- 1. on the surface --\n");
    std::string v;
    check(!pyr->valueOf(ETCS::Buffer("pyramid"), v) && facets(pyr).empty(), "before Create: no value, no facets");
    check(verb(pyr, "Pyramid.Create", "2, 1.5, 4") == "ok", "Pyramid.Create(2, 1.5, 4) answers ok");
    int64_t w[5] = {};
    check(pyr->valueOf(ETCS::Buffer("pyramid"), v) && GeometryFacets::ReadWords(&v, w, 5)
          && w[0] == Fixed::From(2.0f).raw && w[1] == Fixed::From(1.5f).raw && w[2] == 4 && w[3] == 0,
          "...and its numbers are the value behind \"pyramid\", as Fixed words");
    check(pyr->hasTag(ETCS::Buffer("active")), "...and it is active");
    const auto plain = facets(pyr);
    check(plain.size() == 6, "a four-sided pyramid is six facets: four faces and a base of two");

    // ── 2. a solid ───────────────────────────────────────────────────────
    std::printf("\n-- 2. a solid --\n");
    {
        const double V = volume(plain);
        std::printf("        (pyramid 2 across, 1.5 up: volume %.6f)\n", V);
        check(closed(plain) && lowest_on_zero(plain), "the pyramid closes up, its base on y = 0");
        check(near(V, 1.0, 1e-6), "...faces out, and holds a third of its base (2) times its height");
        for (int d = 1; d <= 3; ++d)
        {
            verb(pyr, "Pyramid.SetFractal", std::to_string(d) + ", 0.5");
            const auto fs = facets(pyr);
            const double want = std::pow(5.0 / 8.0, d);
            std::printf("        (depth %d: %zu facets, volume %.6f, Sierpinski's %.6f)\n", d, fs.size(), volume(fs), want);
            check(fs.size() == 6u * static_cast<size_t>(std::pow(5, d)) && closed(fs) && near(volume(fs), want, 1e-5),
                  d == 1 ? "a fractal of depth 1..3 at 0.5: (4+1)^depth pyramids, closed, (5/8)^depth of the volume" : "...");
        }
        verb(pyr, "Pyramid.SetFractal", "0, 0.5");
        check(facets(pyr).size() == 6 && surfaceBytes(pyr) == [&] { std::string s; GeometryFacets::Pack(plain, s); return s; }(),
              "depth 0 again is the plain pyramid again, to the bit");
        const std::string apex = verb(pyr, "Pyramid.PathOnFace", "1, 1"), foot = verb(pyr, "Pyramid.PathOnFace", "0, 0");
        std::printf("        (face 1 at t 1: %s; face 0 at t 0: %s)\n", apex.c_str(), foot.c_str());
        check(apex == "0.0000 1.5000 0.0000" && foot == "0.5000 0.0000 0.5000",
              "PathOnFace runs from a face's base edge middle (t 0) to the apex (t 1)");

        check(verb(shell, "Seashell.Create", "1, 0.25, 3") == "ok", "Seashell.Create(1, 0.25, 3)");
        const auto fs = facets(shell);
        // Pappus: the tube's cross-section (a 12-gon of radius b) times the length of its middle.
        const double b = 0.25, a = 1.0, p = 0.35 * b, len = 2.0 * M_PI * 3.0 * std::sqrt(a * a + p * p);
        const double section = 0.5 * 12.0 * b * b * std::sin(2.0 * M_PI / 12.0);
        std::printf("        (seashell: %zu facets, volume %.4f, Pappus about %.4f)\n", fs.size(), volume(fs), section * len);
        check(closed(fs) && lowest_on_zero(fs), "the coil closes up, its ends capped, its lowest point on y = 0");
        check(near(volume(fs), section * len, 0.03), "...faces out, and holds its tube times its length");

        verb(pile, "GrainSet.Create");
        for (int i = 0; i < 30; ++i)
            verb(pile, "GrainSet.SpawnGrain", std::to_string(i % 6) + ", 2, " + std::to_string(i / 6) + ", 1");
        const auto hs = facets(pile);
        const double want = 30.0 * 4.0 / 3.0 * M_PI / 0.64;
        std::printf("        (heap of 30: %zu facets, volume %.3f, the grains' at 0.64: %.3f; %s)\n", hs.size(), volume(hs), want,
                    verb(pile, "GrainSet.Observe").c_str());
        check(closed(hs) && lowest_on_zero(hs) && near(volume(hs), want, 1e-4), "the heap closes up and holds the grains' volume at random close packing");
        // Every side face at the angle of repose: its rise over its run, in from its edge.
        double worst = 0.0;
        for (const auto& f : hs)
        {
            const double ux = f.b.x.ToDouble() - f.a.x.ToDouble(), uy = f.b.y.ToDouble() - f.a.y.ToDouble(), uz = f.b.z.ToDouble() - f.a.z.ToDouble();
            const double vx = f.c.x.ToDouble() - f.a.x.ToDouble(), vy = f.c.y.ToDouble() - f.a.y.ToDouble(), vz = f.c.z.ToDouble() - f.a.z.ToDouble();
            const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
            if (ny <= 1e-9) continue;   // the base
            worst = std::max(worst, std::fabs(std::sqrt(nx * nx + nz * nz) / ny - std::tan(30.0 * M_PI / 180.0)));
        }
        std::printf("        (the heap's faces: slope off tan 30 by at most %.2e)\n", worst);
        check(worst < 1e-6, "...and every face of it stands at the angle of repose, 30 degrees");
        const std::string ob = verb(pile, "GrainSet.Observe");
        check(ob.rfind("heap 30 2.5000 2.0000 ", 0) == 0, "Observe answers the heap: thirty grains, about where they were dropped");
    }

    // ── 3. the same again ────────────────────────────────────────────────
    std::printf("\n-- 3. the same again --\n");
    {
        ETCS::Entity* twin = make("Pyramid");
        verb(twin, "Pyramid.Create", "2, 1.5, 4");
        verb(pyr, "Pyramid.SetFractal", "2, 0.5");
        verb(twin, "Pyramid.SetFractal", "2, 0.5");
        const std::string a = surfaceBytes(pyr), b = surfaceBytes(twin);
        std::printf("        (depth 2: %zu bytes of surface, digest %016llx)\n", a.size(),
                    static_cast<unsigned long long>(XXH3_64bits(a.data(), a.size())));
        check(!a.empty() && a == b, "two pyramids made by the same lines have the same facets, to the bit");
        check(pyr->getHash() == twin->getHash(), "...and the same state hash");
        verb(twin, "Pyramid.SetFractal", "2, 0.4");
        check(surfaceBytes(twin) != a && pyr->getHash() != twin->getHash(), "another scale: other facets, another hash");
        verb(pyr, "Pyramid.SetFractal", "0, 0.5");
    }

    // ── 4. refused, not guessed ──────────────────────────────────────────
    std::printf("\n-- 4. refused, not guessed --\n");
    {
        const std::string before = surfaceBytes(pyr);
        const std::string r1 = verb(pyr, "Pyramid.Create", "0, 1.5, 4");
        const std::string r2 = verb(pyr, "Pyramid.Create", "2, 1.5, two");
        const std::string r3 = verb(pyr, "Pyramid.SetFractal", "5, 0.5");
        const std::string r4 = verb(pyr, "Pyramid.SetFractal", "1, 1.5");
        const std::string r5 = verb(pyr, "Pyramid.PathOnFace", "4, 0.5");
        std::printf("        (%s | %s | %s | %s | %s)\n", r1.c_str(), r2.c_str(), r3.c_str(), r4.c_str(), r5.c_str());
        check(r1.rfind("refused: ", 0) == 0 && r2.rfind("refused: ", 0) == 0, "a zero base, or a word for the sides, is refused");
        check(r3.rfind("refused: ", 0) == 0 && r4.rfind("refused: ", 0) == 0, "a fractal past its cap, or a scale not under 1, is refused");
        check(r5.rfind("refused: ", 0) == 0, "a face that is not there is refused");
        check(surfaceBytes(pyr) == before, "...and none of them changed the shape");
        ETCS::Entity* s2 = make("Seashell");
        const std::string r6 = verb(s2, "Seashell.Create", "0.2, 0.25, 3"), r7 = verb(s2, "Seashell.Create", "1, 0.25, 9");
        std::printf("        (%s | %s)\n", r6.c_str(), r7.c_str());
        check(r6.rfind("refused: ", 0) == 0 && r7.rfind("refused: ", 0) == 0 && facets(s2).empty(),
              "a tube through its own axis, or too many turns, is refused, and there is no shape");
        const std::string r8 = verb(grain, "Grain.SetMaterial", "30, 0.5");
        check(r8.rfind("refused: ", 0) == 0, "a grain's material before the grain is made is refused");
    }

    // ── 5. answers fit ───────────────────────────────────────────────────
    std::printf("\n-- 5. answers fit --\n");
    {
        verb(pyr, "Pyramid.SetFractal", "3, 0.5");
        const std::string all[] = { verb(pyr, "Pyramid.Describe"), verb(shell, "Seashell.Describe"), verb(shell, "Seashell.Point", "0.5"),
                                    verb(pile, "GrainSet.Describe"), verb(pile, "GrainSet.Observe"), verb(grain, "Grain.Describe") };
        bool fit = true;
        for (const std::string& s : all) { std::printf("        (%s)\n", s.c_str()); fit = fit && !s.empty() && s.size() < 256; }
        check(fit, "every answer says something, in one Buffer -- even of a shape of 750 facets");
        verb(pyr, "Pyramid.SetFractal", "0, 0.5");
    }

    // ── 6. a grain by RID ────────────────────────────────────────────────
    std::printf("\n-- 6. a grain by RID --\n");
    {
        check(verb(grain, "Grain.Create", "2") == "ok" && verb(grain, "Grain.SetMaterial", "40, 0.6") == "ok", "a grain, 2 across... of radius 2, lying at 40");
        ETCS::Entity* set = make("GrainSet");
        verb(set, "GrainSet.Create");
        const std::string a = verb(set, "GrainSet.AddGrain", std::to_string(grain->getRID()) + ", 0, 0, 0");
        check(a == "grains 1", "AddGrain(@grain) takes it: grains 1");
        const std::string heap = verb(set, "GrainSet.Observe");
        std::printf("        (%s)\n", heap.c_str());
        check(heap.size() > 7 && heap.substr(heap.size() - 7) == "40.0000", "...and the heap lies at the grain's own repose");
        const std::string before = surfaceBytes(set);
        verb(grain, "Grain.SetMaterial", "20, 0.6");
        check(surfaceBytes(set) == before, "the grain changed after: the heap is what the line meant");
        check(verb(set, "GrainSet.AddGrain", std::to_string(pyr->getRID()) + ", 0, 0, 0").rfind("refused: ", 0) == 0,
              "a pyramid is not a grain: refused");
    }

    // ── 7. drawn ─────────────────────────────────────────────────────────
    std::printf("\n-- 7. drawn --\n");
    {
        ETCS::Entity* world = ETCS::spawn_entity("RenderProvider", "Scene3D", env, loader);
        ETCS::Entity* eye = ETCS::spawn_entity("RenderProvider", "Camera3D", env, loader);
        if (!world || !eye) { std::printf("FAILED (no RenderProvider)\n"); return 1; }
        verb(world, "Scene3D.Create", "1, 1, 1");
        verb(world, "Scene3D.SetVisible", "0");
        verb(eye, "Camera3D.Create", "128, 128");
        verb(eye, "Camera3D.SetBackground", "0.0, 0.0, 0.0, 1.0");
        verb(eye, "Camera3D.SetLens", "60, 0.1, 100");
        verb(eye, "Camera3D.LookAt", "0, 1, -6, 0, 1, 0");
        verb(eye, "Camera3D.SetScene", std::to_string(world->getRID()));
        ETCS::Entity* mesh = ETCS::make_typed_child("RenderProvider", "Mesh", world, loader);
        ETCS::Entity* node = ETCS::make_typed_child("RenderProvider", "Scene3D", world, loader);
        verb(mesh, "Mesh.Create");
        verb(pyr, "Pyramid.Create", "4, 3, 4");
        const std::string baked = verb(pyr, "Pyramid.Bake", std::to_string(mesh->getRID()));
        check(baked == "6", "Bake(@mesh) fills the Mesh and answers its facets: 6");
        check(verb(pyr, "Pyramid.Bake", std::to_string(node->getRID())).rfind("refused: ", 0) == 0, "...and refuses a RID that is no Mesh");
        verb(node, "Scene3D.Create", "1, 1, 1");
        verb(node, "Scene3D.SetColor", "0.9, 0.7, 0.2, 1.0");
        verb(node, "Scene3D.SetMesh", std::to_string(mesh->getRID()));
        verb(eye, "Camera3D.Render");
        Pixels_* px = static_cast<Pixels_*>(eye->getInterfacePointer(ETCS::Buffer("Pixels")));
        if (!px || !px->PixelData()) { std::printf("FAILED (the camera has no pixels)\n"); return 1; }
        auto at = [&](int x, int y) { const uint8_t* p = px->PixelData() + static_cast<size_t>(y) * px->PixelStride() + static_cast<size_t>(x) * 4; return std::array<int, 3>{ p[0], p[1], p[2] }; };
        // The eye is 6 back at the pyramid's middle height: its body is at
        // the frame's middle; its apex (3 up) is below the top edge; the
        // corners of the frame are sky.
        const auto body = at(64, 70), corner = at(4, 4), above = at(64, 8);
        std::printf("        (the body %d %d %d; a corner %d %d %d; over the apex %d %d %d)\n",
                    body[0], body[1], body[2], corner[0], corner[1], corner[2], above[0], above[1], above[2]);
        check(body[0] > 60 && body[0] > body[2], "the pyramid is in the picture, in its colour");
        check(corner == std::array<int, 3>{ 0, 0, 0 } && above == std::array<int, 3>{ 0, 0, 0 }, "...and only where it is");
    }

    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
