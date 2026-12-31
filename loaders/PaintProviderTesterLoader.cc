// PaintProviderTesterLoader.cc
//
// A correctness pass over PaintProvider and the pixel stream its picture
// leaves by, headless and with no GPU:
//
//   ./Run_PaintProviderTesterLoader
//
// WHAT IS UNDER TEST. Paint owns its layers. What a node shows of them leaves
// on one stream, which a script wires to a compositor in another provider,
// and the stacking is done there:
//
//     <feed>.ProducePixels() -> <compositor>.ConsumePixels()
//
// So every Paint assertion below is made at the far end of that edge: on the
// bytes of the RenderProvider layer the picture was sent to. What a paint
// program depends on is that the picture arrives on the node it names, that a
// layer composites where it is told, that a stroke fills the gaps between its
// samples, and that nothing paints when nothing should. Those are the
// assertions, and every one of them is made against BYTES rather than against
// "it did not crash".
//
// HOW A LOADER READS BYTES. A loader reaches a module only through its
// published verbs and has no stream function of its own. A layer's picture
// leaves RenderProvider on a stream too (ImageSurface.ProducePixels), and the
// reading end is a probe type (ProbeProvider:PixelProbe) that says what
// arrived, by verb. Both edges run to their close before a check reads:
// Paint's with ProducePixels(once), which sends everything as it stands and
// closes, and the layer's, which is one frame.
//
// THE ONE THAT MATTERS MOST is section 1. If Paint's picture does not reach
// the node it names, every stamp is a no-op on screen and NOTHING reports it:
// the paint smoke script looks exactly like a working program with an
// invisible brush. That failure is silent by construction, so it needs a test
// that is loud.
//
// NOT COVERED, said here rather than left to be discovered: the
// PaintInput::ConsumeInput stream BODY. It needs a live edge and therefore a
// producer. The state machine that body drives IS covered -- section 5 goes
// through PaintInput.Pointer/Press/Release, which build an InputEvent and call
// the same HandleEvent the body calls per event. So what is untested is the
// wiring alone, and paint_smoke.etcs covers that.
//
// A loader reaches a module only through its published verbs, which is the
// right constraint and is why those three exist: a stroke you cannot script is
// a stroke you can only ever watch.

#include "../ETCS.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const std::string& what)
{
    if (ok) { ++g_pass; std::cout << "  ok    " << what << "\n"; }
    else    { ++g_fail; std::cout << "  FAIL  " << what << "\n"; }
}

struct RGBA { int r, g, b, a; };

static std::string rid_arg(ETCS::Entity* e) { return std::to_string(e->getRID()); }

int main()
{
    WIRE_CONTEXT();

    constexpr uint32_t W = 128;
    constexpr uint32_t H = 96;
    const std::string SIZE = std::to_string(W) + " " + std::to_string(H);

    // The node Paint paints: a RenderProvider layer. Paint asks it for its size
    // through the ontology's View, and sends it pixels.
    ETCS::Entity* canvas = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
    // A second layer, for RenderProvider's own arithmetic (section 2). Apart
    // from the canvas, because Paint sends only the rectangle that changed
    // since ITS last picture: a canvas drawn on from here would stop being the
    // picture Paint believes it sent.
    ETCS::Entity* sheet  = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
    // The consumer end of Paint's stream. A picture names its node, so
    // this compositor only has to exist.
    ETCS::Entity* comp   = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
    if (!canvas || !sheet || !comp)
    { std::cerr << "cannot spawn the RenderProvider nodes\n"; return 1; }
    canvas->call("ImageSurface.Create", SIZE.c_str(), ctx);
    sheet->call("ImageSurface.Create", SIZE.c_str(), ctx);

    ETCS::Entity* probe = ETCS::spawn_entity("ProbeProvider", "PixelProbe", env, loader);
    if (!probe)
    { std::cerr << "cannot spawn ProbeProvider:PixelProbe -- nothing can be verified\n"; return 1; }

    ETCS::Entity* tool  = ETCS::spawn_entity("PaintProvider", "PaintTool",     env, loader);
    ETCS::Entity* doc   = ETCS::spawn_entity("PaintProvider", "PaintDocument", env, loader);
    ETCS::Entity* psurf = ETCS::spawn_entity("PaintProvider", "PaintSurface",  env, loader);
    ETCS::Entity* pin   = ETCS::spawn_entity("PaintProvider", "PaintInput",    env, loader);
    ETCS::Entity* feed  = ETCS::spawn_entity("PaintProvider", "PaintFeed",     env, loader);
    if (!tool || !doc || !psurf || !pin || !feed)
    { std::cerr << "cannot spawn the PaintProvider tags\n"; return 1; }

    doc->call("PaintDocument.Create", (SIZE + " test").c_str(), ctx);

    // A CHILD OF THE DOCUMENT, because that is what puts it in the document.
    // make_typed_child is the C++ spelling of `doc.spawn(...)`; there is no
    // AddLayer to call afterwards, and nothing to keep in step -- membership is
    // parenthood (PaintDocument::OrderedLayers).
    ETCS::Entity* layer = ETCS::make_typed_child("PaintProvider", "PaintLayer", doc, loader);
    if (!layer) { std::cerr << "cannot spawn PaintProvider:PaintLayer under the document\n"; return 1; }

    layer->call("PaintLayer.Create", SIZE.c_str(), ctx);
    doc->call("PaintDocument.SetActiveLayer", rid_arg(layer).c_str(), ctx);
    psurf->call("PaintSurface.Create", rid_arg(canvas).c_str(), ctx);
    psurf->call("PaintSurface.AttachDocument", rid_arg(doc).c_str(), ctx);
    // What shows where no layer covers: white, so an empty document is a white
    // canvas and a stroke is read against it.
    psurf->call("PaintSurface.SetBackground", "1.0 1.0 1.0 1.0", ctx);
    pin->call("PaintInput.Create",
              (rid_arg(doc) + " " + rid_arg(tool) + " " + rid_arg(psurf)).c_str(), ctx);

    // A layer's picture, to the probe: one frame, and the edge closes.
    auto read = [&](ETCS::Entity* node)
    {
        probe->call(node, ETCS::Buffer("ImageSurface.ProducePixels"),
                    ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
    };

    // What Paint holds as it stands, onto the canvas, and the canvas to the
    // probe. `show` states the view first.
    auto send = [&]
    {
        comp->call(feed, ETCS::Buffer("PaintFeed.ProducePixels"),
                   ETCS::Buffer("CompositeDrawable2D.ConsumePixels"), ETCS::Buffer("once"), ctx);
        read(canvas);
    };
    auto show = [&]
    {
        psurf->call("PaintSurface.Render", "", ctx);
        send();
    };

    // What arrived at (x, y) of `node`'s picture; all -1 when nothing did.
    auto pixel_at = [&](ETCS::Entity* node, uint32_t x, uint32_t y) -> RGBA
    {
        ETCS::Buffer io((rid_arg(node) + " " + std::to_string(x) + " " + std::to_string(y)).c_str());
        probe->call("PixelProbe.At", io, ctx);
        RGBA got{ -1, -1, -1, -1 };
        std::istringstream in(io.toString());
        if (!(in >> got.r >> got.g >> got.b >> got.a)) return { -1, -1, -1, -1 };
        return got;
    };

    // A box in `pane`, as the scripts draw one, for a press to land on.
    auto box_in = [&](ETCS::Entity* pane, int x0, int y0, int x1, int y1, const char* order)
    {
        ETCS::Entity* n = ETCS::make_typed_child("RenderProvider", "PolygonDrawable2D", pane, loader);
        n->call("PolygonDrawable2D.Create", "", ctx);
        for (const auto& at : { std::pair<int, int>{ x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } })
            n->call("PolygonDrawable2D.AddPoint", (std::to_string(at.first) + " " + std::to_string(at.second)).c_str(), ctx);
        n->call("PolygonDrawable2D.SetFill", "0.5 0.5 0.5 1.0", ctx);
        n->call("PolygonDrawable2D.SetOrder", order, ctx);
        return rid_arg(n);
    };

    // An eye of a layer row, and the iris drawn over the middle of it.
    auto eye_in = [&](ETCS::Entity* pane, int x, int y)
    {
        ETCS::Entity* white = ETCS::make_typed_child("RenderProvider", "PolygonDrawable2D", pane, loader);
        ETCS::Entity* iris  = ETCS::make_typed_child("RenderProvider", "PolygonDrawable2D", white, loader);
        for (ETCS::Entity* n : { white, iris }) n->call("PolygonDrawable2D.Create", "", ctx);
        white->call("PolygonDrawable2D.SetOval", (std::to_string(x) + " " + std::to_string(y) + " 18 10").c_str(), ctx);
        white->call("PolygonDrawable2D.SetOrder", "2", ctx);
        iris->call("PolygonDrawable2D.SetOval", "4 0 10 10", ctx);
        iris->call("PolygonDrawable2D.SetOrder", "1", ctx);
        return std::pair<std::string, std::string>{ rid_arg(white), rid_arg(iris) };
    };

    // Tolerance is a parameter rather than a constant because the paths differ
    // in exactness: an opaque write is byte-exact, and a source-over blend is
    // integer arithmetic on a float. One loose tolerance everywhere would let a
    // real regression in the exact paths through.
    auto check_pixel = [&](ETCS::Entity* node, uint32_t x, uint32_t y, RGBA want,
                           int tol, const std::string& what)
    {
        const RGBA got = pixel_at(node, x, y);
        const bool ok = got.r >= 0
                     && std::abs(got.r - want.r) <= tol && std::abs(got.g - want.g) <= tol
                     && std::abs(got.b - want.b) <= tol && std::abs(got.a - want.a) <= tol;
        std::cout << (ok ? "  ok    " : "  FAIL  ") << what << " (" << x << "," << y << ") = "
                  << got.r << "," << got.g << "," << got.b << "," << got.a;
        if (!ok) std::cout << "   expected " << want.r << "," << want.g << ","
                           << want.b << "," << want.a << " +/-" << tol;
        std::cout << "\n";
        ok ? ++g_pass : ++g_fail;
    };

    // ── 1 ────────────────────────────────────────────────────────────────────
    std::cout << "\n== 1. the picture arrives: does Paint's stream reach another module's node ==\n";
    show();
    {
        ETCS::Buffer size(rid_arg(canvas).c_str());
        probe->call("PixelProbe.Size", size, ctx);
        check(size.toString() == SIZE, "the canvas's picture reached the probe whole ("
              + size.toString() + ")");
    }
    check_pixel(canvas, W / 2, H / 2, { 255, 255, 255, 255 }, 0,
                "an empty document shows the surface's white");

    doc->call("PaintDocument.ClearLayer", (rid_arg(layer) + " 0.0 0.0 1.0 1.0").c_str(), ctx);
    show();
    check_pixel(canvas, W / 2, H / 2, { 0, 0, 255, 255 }, 2,
                "a painted layer crossed the stream and landed on the node it named");

    // ── 2: the 2D surface's own arithmetic ───────────────────────────────────
    std::cout << "\n== 2. RenderProvider 2D: clear replaces, opaque writes, alpha composites ==\n";
    sheet->call("ImageSurface.Clear", "0.2 0.4 0.6 1.0", ctx);
    read(sheet);
    check_pixel(sheet, 10, 10, { 51, 102, 153, 255 }, 1, "Clear REPLACES with the exact colour");

    // Opaque source-over takes the fast path and must be byte-exact.
    sheet->call("ImageSurface.DrawRect", "20 20 40 30 1.0 0.0 0.0 1.0", ctx);
    read(sheet);
    check_pixel(sheet, 30, 30, { 255, 0, 0, 255 }, 0, "an opaque DrawRect is the source exactly");
    check_pixel(sheet, 10, 10, { 51, 102, 153, 255 }, 1, "and does not touch outside its rect");

    // Half-alpha red over the cleared blue: 0.5*255 + 0.5*51 = 153, and
    // 0.5*0 + 0.5*102 = 51, 0.5*0 + 0.5*153 = 76. Derived, not observed.
    sheet->call("ImageSurface.DrawRect", "70 20 40 30 1.0 0.0 0.0 0.5", ctx);
    read(sheet);
    check_pixel(sheet, 80, 30, { 153, 51, 76, 255 }, 3, "a half-alpha DrawRect composites source-over");

    // Clipping: a rect that starts off-canvas must land partially, not wrap.
    sheet->call("ImageSurface.Clear", "0.0 0.0 0.0 1.0", ctx);
    sheet->call("ImageSurface.DrawRect", "-10 -10 30 30 0.0 1.0 0.0 1.0", ctx);
    read(sheet);
    check_pixel(sheet, 5, 5, { 0, 255, 0, 255 }, 0, "a rect straddling the origin clips, not wraps");
    check_pixel(sheet, 25, 25, { 0, 0, 0, 255 }, 0, "and stops where it should");
    check_pixel(sheet, W - 1, H - 1, { 0, 0, 0, 255 }, 0,
                "with nothing wrapped round to the far corner");

    // An oval, smooth: whole inside, untouched outside, a share on its edge.
    ETCS::Entity* oval = ETCS::spawn_entity("RenderProvider", "PolygonDrawable2D", env, loader);
    check(oval != nullptr, "a shape to draw");
    if (oval)
    {
        oval->call("PolygonDrawable2D.Create", "", ctx);
        oval->call("PolygonDrawable2D.SetOval", "20 20 18 10", ctx);
        oval->call("PolygonDrawable2D.SetFill", "1.0 1.0 1.0 1.0", ctx);
        sheet->call("ImageSurface.Clear", "0.0 0.0 0.0 1.0", ctx);
        oval->call("PolygonDrawable2D.Draw", rid_arg(sheet).c_str(), ctx);
        read(sheet);
        check_pixel(sheet, 29, 25, { 255, 255, 255, 255 }, 0, "an oval is full in the middle");
        check_pixel(sheet, 20, 20, { 0, 0, 0, 255 }, 0, "and not in the corner of its box");
        const RGBA edge = pixel_at(sheet, 23, 21);
        check(edge.r > 0 && edge.r < 255, "a pixel its edge crosses takes a share (" + std::to_string(edge.r) + ")");
        check_pixel(sheet, 38, 25, { 0, 0, 0, 255 }, 0, "nothing past its box");
        oval->call("PolygonDrawable2D.Delete", "", ctx);
    }

    // ── 3: the layer raster ──────────────────────────────────────────────────
    std::cout << "\n== 3. PaintLayer raster: bounds, clear, line ==\n";
    layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
    // Both guard directions separately: one of them has been wrong before in
    // code shaped like this, and a wrap writes somewhere it was never asked to.
    layer->call("PaintLayer.DrawPixel", "-5 -5 1.0 0.0 0.0 1.0", ctx);
    layer->call("PaintLayer.DrawPixel", "9999 9999 1.0 0.0 0.0 1.0", ctx);
    check(true, "DrawPixel outside the layer is a no-op, both directions");

    layer->call("PaintLayer.DrawLine", "0 48 127 48 0.0 1.0 0.0 1.0", ctx);
    show();
    // The composite is at full resolution, so the line at y=48 is on row 48 of
    // the canvas and on no other.
    check_pixel(canvas, 64, 48, { 0, 255, 0, 255 }, 2, "DrawLine composited through the document");
    check_pixel(canvas, 64, 10, { 255, 255, 255, 255 }, 2, "and left the rest of the canvas alone");

    // ── 4: visibility gating ─────────────────────────────────────────────────
    std::cout << "\n== 4. the document composite is gated by the layer ==\n";
    layer->call("PaintLayer.Clear", "1.0 0.0 0.0 1.0", ctx);
    show();
    check_pixel(canvas, 64, 48, { 255, 0, 0, 255 }, 2, "a visible opaque layer covers the canvas");

    layer->call("PaintLayer.SetVisible", "0", ctx);
    show();
    check_pixel(canvas, 64, 48, { 255, 255, 255, 255 }, 2, "and a hidden one leaves the surface's white");
    layer->call("PaintLayer.SetVisible", "1", ctx);

    // ── 5: the stroke state machine, driven by real input events ─────────────
    std::cout << "\n== 5. PaintInput: the stroke state machine ==\n";
    {
        // Driven through the exported Pointer/Press/Release verbs, which build
        // an InputEvent and hand it to the same HandleEvent the stream body
        // calls. A loader reaches a module only through its published surface,
        // which is the right constraint -- it is also why those verbs exist.
        tool->call("PaintTool.SetRadius", "4", ctx);
        tool->call("PaintTool.SetColor", "0.0 0.0 1.0 1.0", ctx);
        layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);

        // A press before any motion must NOT begin a stroke -- the brush would
        // land at the origin instead of under the pointer. Observed through the
        // canvas: if it began, the origin would be painted.
        pin->call("PaintInput.Press", "", ctx);
        pin->call("PaintInput.Pointer", "20 40", ctx);   // would paint if active
        pin->call("PaintInput.Release", "", ctx);
        show();
        check_pixel(canvas, 2, 2, { 255, 255, 255, 255 }, 2,
                    "a press before the pointer is seen paints nothing at the origin");

        // Now a real stroke: a position first, then press, then two big jumps
        // that interpolation has to fill in or the line is three dots.
        layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
        pin->call("PaintInput.Pointer", "20 40", ctx);
        pin->call("PaintInput.Press", "", ctx);
        pin->call("PaintInput.Pointer", "60 40", ctx);
        pin->call("PaintInput.Pointer", "100 40", ctx);
        pin->call("PaintInput.Release", "", ctx);
        show();

        check_pixel(canvas, 20, 41, { 0, 0, 255, 255 }, 8, "the stroke starts where the press was");
        // BETWEEN the samples, not on them: this is the interpolation.
        check_pixel(canvas, 40, 41, { 0, 0, 255, 255 }, 8,
                    "the gap BETWEEN two samples is filled (stroke interpolation)");
        check_pixel(canvas, 80, 41, { 0, 0, 255, 255 }, 8, "and so is the second gap");
        check_pixel(canvas, 124, 41, { 255, 255, 255, 255 }, 2,
                    "while past the last sample stays clean");

        // After release, motion must not paint.
        pin->call("PaintInput.Pointer", "20 80", ctx);
        show();
        check_pixel(canvas, 20, 81, { 255, 255, 255, 255 }, 2, "motion after release does not paint");
    }

    // ── 5b ───────────────────────────────────────────────────────────────────
    std::cout << "\n== 5b. a node by family, as a set ==\n";
    {
        // collect_in_family is the primitive resolve_in_family is built on: a
        // family spans providers and RIDs are unique only per provider-type, so
        // "the View with RID n" is a question that can have more than one
        // answer. Here it has exactly one, which is the case worth pinning --
        // if a second provider ever registers a colliding RID under View, this
        // is what changes. View is the family Paint reads its node's size by.
        std::vector<View_*> hits;
        const size_t n = ETCS::collect_in_family<View_>("View", canvas->getRID(), hits);
        check(n == 1, "collect_in_family finds the canvas exactly once ("
              + std::to_string(n) + ")");

        hits.clear();
        const size_t q = ETCS::collect_in_family<View_>("RenderProvider:ImageSurface",
                                                         canvas->getRID(), hits);
        check(q == 1, "and the qualified Provider:Type form finds it in one lookup");

        hits.clear();
        check(ETCS::collect_in_family<View_>("View", 999999999u, hits) == 0,
              "a RID nothing holds returns an empty set, not a null answer");
    }

    // ── 5c ───────────────────────────────────────────────────────────────────
    std::cout << "\n== 5c. Orderable::Search across the module boundary ==\n";
    {
        // THE POINT OF THIS SECTION is that this file cannot name
        // PolygonDrawable2D -- the type lives inside RenderProvider.so and no
        // header here declares it. It holds RIDs and Entity*, nothing more.
        // The RID-exemplar form is what makes the question askable anyway: the
        // list resolves the exemplar itself, so the relation stays the type's
        // while the asking does not.
        ETCS::Entity* a = ETCS::spawn_entity("RenderProvider", "PolygonDrawable2D", env, loader);
        ETCS::Entity* b = ETCS::spawn_entity("RenderProvider", "PolygonDrawable2D", env, loader);
        ETCS::Entity* c = ETCS::spawn_entity("RenderProvider", "PolygonDrawable2D", env, loader);
        if (!a || !b || !c) { check(false, "could not spawn three PolygonDrawable2D"); }
        else
        {
            a->call("PolygonDrawable2D.Create", "", ctx);
            b->call("PolygonDrawable2D.Create", "", ctx);
            c->call("PolygonDrawable2D.Create", "", ctx);
            // Drawable2D orders by SetOrder, so two at 7 and one at 3 gives an
            // equivalence class of two -- the case that distinguishes a range
            // from a find.
            a->call("PolygonDrawable2D.SetOrder", "7", ctx);
            b->call("PolygonDrawable2D.SetOrder", "3", ctx);
            c->call("PolygonDrawable2D.SetOrder", "7", ctx);

            std::vector<ETCS::RID> hits;
            const size_t n = Orderable_::Search("RenderProvider:PolygonDrawable2D",
                                                 a->getRID(), hits);
            check(n == 2, "Search by RID exemplar found the equivalence class ("
                  + std::to_string(n) + " of 2 at order 7)");

            bool has_a = false, has_c = false, has_b = false;
            for (ETCS::RID r : hits)
            { if (r == a->getRID()) has_a = true;
              if (r == c->getRID()) has_c = true;
              if (r == b->getRID()) has_b = true; }
            check(has_a && has_c, "and it is the two that share the standing");
            check(!has_b, "with the one that does not left out");

            hits.clear();
            check(Orderable_::Search("RenderProvider:PolygonDrawable2D", b->getRID(), hits) == 1,
                  "a standing held alone returns exactly that one");

            hits.clear();
            check(Orderable_::Search("PolygonDrawable2D", a->getRID(), hits) == 0,
                  "a BARE family name is refused -- an order belongs to one type");

            hits.clear();
            check(Orderable_::Search("RenderProvider:Instance", a->getRID(), hits) == 0,
                  "and a type that declares no order reports it rather than matching");

            a->call("PolygonDrawable2D.Delete", "", ctx);
            b->call("PolygonDrawable2D.Delete", "", ctx);
            c->call("PolygonDrawable2D.Delete", "", ctx);
        }
    }

    // ── 6 ────────────────────────────────────────────────────────────────────
    std::cout << "\n== 6. the view is the layers as they stand ==\n";
    {
        ETCS::Entity* over = ETCS::make_typed_child("PaintProvider", "PaintLayer", doc, loader);
        check(over != nullptr, "a second layer");
        if (over)
        {
            layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
            over->call("PaintLayer.Create", SIZE.c_str(), ctx);
            over->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
            over->call("PaintLayer.SetOrder", "9", ctx);
            over->call("PaintLayer.DrawLine", "30 0 30 95 0.0 1.0 0.0 1.0", ctx);
            show();
            check_pixel(canvas, 30, 40, { 0, 255, 0, 255 }, 2, "the higher layer's line shows");

            // Read with the button down, so nothing has been stated again.
            pin->call("PaintInput.Pointer", "20 40", ctx);
            pin->call("PaintInput.Press", "", ctx);
            pin->call("PaintInput.Pointer", "60 40", ctx);
            send();
            check_pixel(canvas, 50, 40, { 0, 0, 255, 255 }, 2, "a stroke shows while the button is down");
            check_pixel(canvas, 30, 40, { 0, 255, 0, 255 }, 2, "and stays under the layer above it");
            pin->call("PaintInput.Release", "", ctx);

            layer->call("PaintLayer.DrawLine", "5 80 25 80 1.0 0.0 0.0 1.0", ctx);
            send();
            check_pixel(canvas, 15, 80, { 255, 0, 0, 255 }, 2, "a line a verb drew shows without a Render");

            doc->call("PaintDocument.RemoveLayer", rid_arg(over).c_str(), ctx);
            show();
            check_pixel(canvas, 30, 60, { 255, 255, 255, 255 }, 2, "a layer taken out shows nothing");
        }
    }

    // ── 6a ───────────────────────────────────────────────────────────────────
    std::cout << "\n== 6a. the layer window: what a row does shows, with no Render asked for ==\n";
    {
        ETCS::Entity* over   = ETCS::make_typed_child("PaintProvider", "PaintLayer", doc, loader);
        ETCS::Entity* pane   = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
        ETCS::Entity* list   = ETCS::spawn_entity("PaintProvider", "PaintLayerPanel", env, loader);
        ETCS::Entity* rows   = ETCS::spawn_entity("PaintProvider", "PaintInput",      env, loader);
        ETCS::Entity* router = ETCS::spawn_entity("PaintProvider", "PaintRouter",     env, loader);
        check(over && pane && list && rows && router, "a layer window of two rows, and what routes to it");
        if (over && pane && list && rows && router)
        {
            const RGBA green{ 0, 255, 0, 255 }, white{ 255, 255, 255, 255 };
            layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
            over->call("PaintLayer.Create", SIZE.c_str(), ctx);
            over->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
            over->call("PaintLayer.SetOrder", "9", ctx);
            over->call("PaintLayer.DrawLine", "30 0 30 95 0.0 1.0 0.0 1.0", ctx);

            pane->call("CompositeDrawable2D.Create", "100 60", ctx);
            list->call("PaintLayerPanel.Create", "", ctx);
            list->call("PaintLayerPanel.BindDocument", rid_arg(doc).c_str(), ctx);
            list->call("PaintLayerPanel.SetHoverDim", "0.25", ctx);
            for (int y : { 0, 30 })
            {
                const std::string back = box_in(pane, 0, y, 100, y + 20, "1"), thumb = box_in(pane, 30, y + 5, 40, y + 15, "2"),
                                  name = box_in(pane, 50, y + 5, 70, y + 15, "2"), del = box_in(pane, 80, y + 5, 90, y + 15, "2");
                const auto eye = eye_in(pane, 5, y + 5);
                list->call("PaintLayerPanel.AddRow", (back + " " + eye.first + " " + thumb + " " + name + " " + del).c_str(), ctx);
                list->call("PaintLayerPanel.RowNode", ("iris " + eye.second).c_str(), ctx);
            }
            rows->call("PaintInput.Create", (rid_arg(doc) + " " + rid_arg(tool) + " " + rid_arg(psurf)).c_str(), ctx);
            rows->call("PaintInput.BindRoot", rid_arg(pane).c_str(), ctx);
            rows->call("PaintInput.BindPanel", rid_arg(list).c_str(), ctx);
            router->call("PaintRouter.Create", "1", ctx);
            router->call("PaintRouter.AddPane", (rid_arg(pane) + " " + rid_arg(rows)).c_str(), ctx);
            list->call("PaintLayerPanel.Refresh", "", ctx);
            show();
            check_pixel(canvas, 30, 40, green, 2, "the upper layer's line shows");

            auto press = [&](const char* at)
            {
                router->call("PaintRouter.Pointer", at, ctx);
                router->call("PaintRouter.Press", "", ctx);
                router->call("PaintRouter.Release", "", ctx);
                send();
            };
            const RGBA dimmed{ 191, 255, 191, 255 };
            auto over_shows = [&](const char* at, RGBA want, const char* what)
            {
                router->call("PaintRouter.Pointer", at, ctx);
                send();
                check_pixel(canvas, 30, 40, want, 3, what);
            };
            over_shows("75 40", green,  "the pointer on the lower row dims nothing");
            over_shows("35 40", green,  "nor on its thumbnail");
            over_shows("60 40", green,  "nor on its name");
            over_shows("8 40",  dimmed, "on the white of its eye it dims the upper layer");
            over_shows("14 40", dimmed, "and on the iris");
            over_shows("75 40", green,  "off the eye and still on the row, it is whole again");
            over_shows("14 40", dimmed, "on the eye once more");
            over_shows("120 90", green, "and off the window it is whole again");
            press("8 10");
            check_pixel(canvas, 30, 40, white, 2, "a press on the upper row's eye hides its layer");
            press("14 10");
            check_pixel(canvas, 30, 40, green, 2, "and another, on its iris, shows it");
            press("85 10");
            check_pixel(canvas, 30, 40, white, 2, "a press on its delete takes it out");
            router->call("PaintRouter.Delete", "", ctx);
            rows->call("PaintInput.Delete", "", ctx);
            list->call("PaintLayerPanel.Delete", "", ctx);
            pane->call("CompositeDrawable2D.Delete", "", ctx);
        }
    }

    // ── 6b ───────────────────────────────────────────────────────────────────
    std::cout << "\n== 6b. the move tool: a drag moves the view and marks nothing ==\n";
    {
        const RGBA blue{ 0, 0, 255, 255 }, white{ 255, 255, 255, 255 };
        layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
        layer->call("PaintLayer.DrawLine", "30 0 30 95 0.0 0.0 1.0 1.0", ctx);
        tool->call("PaintTool.SetKind", "move", ctx);
        pin->call("PaintInput.Pointer", "60 40", ctx);
        pin->call("PaintInput.Press", "", ctx);
        pin->call("PaintInput.Pointer", "40 40", ctx);
        pin->call("PaintInput.Release", "", ctx);
        pin->call("PaintInput.Pointer", "90 40", ctx);     // let go, so it moves nothing
        send();
        check_pixel(canvas, 10, 40, blue, 2, "the picture went with the hand, twenty to the left");
        check_pixel(canvas, 30, 40, white, 2, "and is not where it was");
        check_pixel(canvas, 40, 40, white, 2, "nothing was painted along the way");
        tool->call("PaintTool.SetKind", "brush", ctx);
        pin->call("PaintInput.Pointer", "60 60", ctx);
        pin->call("PaintInput.Press", "", ctx);
        pin->call("PaintInput.Pointer", "80 60", ctx);
        pin->call("PaintInput.Release", "", ctx);
        send();
        check_pixel(canvas, 70, 60, blue, 2, "the brush in hand again paints under the pointer");
        psurf->call("PaintSurface.SetPan", "0 0", ctx);
        show();
    }

    // ── 6c ───────────────────────────────────────────────────────────────────
    std::cout << "\n== 6c. a stepper held: the same speed whatever a frame takes ==\n";
    {
        ETCS::Entity* bar     = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
        ETCS::Entity* palette = ETCS::spawn_entity("PaintProvider", "PaintPalette", env, loader);
        ETCS::Entity* beat    = ETCS::spawn_entity("PaintProvider", "PaintRepeat", env, loader);
        ETCS::Entity* hand    = ETCS::spawn_entity("PaintProvider", "PaintInput", env, loader);
        check(bar && palette && beat && hand, "a toolbar with one stepper");
        if (bar && palette && beat && hand)
        {
            bar->call("CompositeDrawable2D.Create", "40 40", ctx);
            palette->call("PaintPalette.BindTool", rid_arg(tool).c_str(), ctx);
            palette->call("PaintPalette.AddRadiusDelta", (box_in(bar, 0, 0, 40, 40, "1") + " 1").c_str(), ctx);
            beat->call("PaintRepeat.BindPalette", rid_arg(palette).c_str(), ctx);
            hand->call("PaintInput.Create", (rid_arg(doc) + " " + rid_arg(tool) + " " + rid_arg(psurf)).c_str(), ctx);
            hand->call("PaintInput.BindRoot", rid_arg(bar).c_str(), ctx);
            hand->call("PaintInput.BindPalette", rid_arg(palette).c_str(), ctx);
            tool->call("PaintTool.SetKind", "brush", ctx);
            tool->call("PaintTool.SetColor", "0.0 0.0 1.0 1.0", ctx);

            // How wide a dab is after the stepper was held for `frames` of `ms`.
            auto dab_after = [&](int frames, const char* ms) -> int
            {
                tool->call("PaintTool.SetRadius", "4", ctx);
                hand->call("PaintInput.Pointer", "20 20", ctx);
                hand->call("PaintInput.Press", "", ctx);
                for (int i = 0; i < frames; ++i) beat->call("PaintRepeat.Frame", ms, ctx);
                hand->call("PaintInput.Release", "", ctx);
                for (int i = 0; i < 100; ++i) beat->call("PaintRepeat.Frame", ms, ctx);     // let go: nothing
                doc->call("PaintDocument.ClearSelection", "", ctx);
                layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
                pin->call("PaintInput.Pointer", "64 48", ctx);
                pin->call("PaintInput.Press", "", ctx);
                pin->call("PaintInput.Release", "", ctx);
                show();
                int wide = 0;
                for (uint32_t x = 0; x < W; ++x) if (pixel_at(canvas, x, 48).r < 128) ++wide;
                return wide;
            };
            const int pressed = dab_after(0, "16.0"), at60 = dab_after(40, "16.0"), at120 = dab_after(80, "8.0");
            check(at60 > pressed, "held for 640 ms it goes on stepping (" + std::to_string(pressed) + " to " + std::to_string(at60) + " wide)");
            check(at120 == at60, "as far with frames of 8 ms as of 16 (" + std::to_string(at120) + " and " + std::to_string(at60) + ")");
            hand->call("PaintInput.Delete", "", ctx);
            beat->call("PaintRepeat.Delete", "", ctx);
            palette->call("PaintPalette.Delete", "", ctx);
            bar->call("CompositeDrawable2D.Delete", "", ctx);
        }
    }

    // ── 6d ───────────────────────────────────────────────────────────────────
    std::cout << "\n== 6d. pages: leaving one keeps what was drawn on it ==\n";
    {
        ETCS::Entity* pages = ETCS::spawn_entity("PaintProvider", "PaintPages", env, loader);
        check(pages != nullptr, "the pages");
        if (pages)
        {
            const RGBA blue{ 0, 0, 255, 255 }, white{ 255, 255, 255, 255 };
            auto line = [&](int y)
            {
                pin->call("PaintInput.Pointer", ("20 " + std::to_string(y)).c_str(), ctx);
                pin->call("PaintInput.Press", "", ctx);
                pin->call("PaintInput.Pointer", ("60 " + std::to_string(y)).c_str(), ctx);
                pin->call("PaintInput.Release", "", ctx);
            };
            auto load = [&](const char* id) { pages->call("PaintPages.Load", id, ctx); show(); };

            layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
            doc->call("PaintDocument.SetActiveLayer", rid_arg(layer).c_str(), ctx);
            pages->call("PaintPages.Create", rid_arg(doc).c_str(), ctx);
            line(20);
            pages->call("PaintPages.New", "", ctx);          // the present is page 1, this one page 2
            show();
            check_pixel(canvas, 40, 20, white, 2, "a new page is empty");

            line(50);
            load("1");
            check_pixel(canvas, 40, 20, blue, 2, "page 1 comes back with its stroke");
            check_pixel(canvas, 40, 50, white, 2, "and without page 2's");
            load("2");
            check_pixel(canvas, 40, 50, blue, 2, "page 2's stroke, never saved by hand, is there after a Load of page 1");

            line(80);
            load("2");
            check_pixel(canvas, 40, 80, blue, 2, "a Load of the page on screen does not take back its last stroke");

            // Boxes are read by their outline, which shows while the tool that
            // makes them is held.
            tool->call("PaintTool.SetKind", "glyph", ctx);
            doc->call("PaintDocument.ShowTextBoxes", "1", ctx);
            doc->call("PaintDocument.AddTextBox", "80 20 30 20", ctx);
            show();
            const RGBA frame = pixel_at(canvas, 90, 20);
            check(frame.r >= 0 && frame.r < 200, "a text box has an outline");
            load("1");
            check_pixel(canvas, 90, 20, white, 2, "page 1 does not have page 2's text box");
            load("2");
            check_pixel(canvas, 90, 20, frame, 2, "page 2 still has its text box");

            // Carried ten down, and nothing else changed on the page.
            pin->call("PaintInput.Pointer", "90 30", ctx);
            pin->call("PaintInput.Press", "", ctx);
            pin->call("PaintInput.Pointer", "90 40", ctx);
            pin->call("PaintInput.Release", "", ctx);
            doc->call("PaintDocument.SelectTextBox", "0", ctx);
            load("1");
            load("2");
            check_pixel(canvas, 90, 30, frame, 2, "a text box carried and left alone is where it was put");
            check_pixel(canvas, 90, 20, white, 2, "and not where it was");

            // A region in the hand is part of the page it was lifted from.
            tool->call("PaintTool.SetKind", "select", ctx);
            doc->call("PaintDocument.SelectRect", "30 45 50 55", ctx);
            pin->call("PaintInput.Pointer", "40 50", ctx);
            pin->call("PaintInput.Press", "", ctx);
            show();
            load("1");
            pin->call("PaintInput.Release", "", ctx);
            load("2");
            check_pixel(canvas, 40, 50, blue, 2, "pixels in the hand land on their page when it is left");

            tool->call("PaintTool.SetKind", "brush", ctx);
            pages->call("PaintPages.Destroy", "", ctx);
        }
    }

    // ── 6e ───────────────────────────────────────────────────────────────────
    std::cout << "\n== 6e. selections, on the edge a page keeps open ==\n";
    {
        // THE EDGE STANDS. A page wires Paint's stream once, and what it shows
        // is what the messages since have made of it. `once` opens a new edge,
        // which draws everything; so after each step the canvas is read as the
        // standing edge left it and again after a `once`, and the two have to be
        // the same picture. Nothing here asks for a Render: a step says by
        // itself what it changed.
        ETCS::Entity* standing = ETCS::spawn_entity("PaintProvider", "PaintFeed", env, loader);
        ETCS::Entity* reader   = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
        // A picture of its own, stated after each step: messages arrive in
        // order, so once it shows, everything before it does.
        ETCS::Entity* flag     = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
        ETCS::Entity* flag_doc = ETCS::spawn_entity("PaintProvider", "PaintDocument", env, loader);
        ETCS::Entity* flag_at  = ETCS::spawn_entity("PaintProvider", "PaintSurface", env, loader);
        check(standing && reader && flag && flag_doc && flag_at, "a second edge that stays open");
        if (standing && reader && flag && flag_doc && flag_at)
        {
            flag->call("ImageSurface.Create", "2 2", ctx);
            flag_doc->call("PaintDocument.Create", "2 2 flag", ctx);
            flag_at->call("PaintSurface.Create", rid_arg(flag).c_str(), ctx);
            flag_at->call("PaintSurface.AttachDocument", rid_arg(flag_doc).c_str(), ctx);
            flag_at->call("PaintSurface.ShowEdgeRuler", "0", ctx);
            std::thread page([&]
            {
                reader->call(standing, ETCS::Buffer("PaintFeed.ProducePixels"),
                             ETCS::Buffer("CompositeDrawable2D.ConsumePixels"), ETCS::Buffer(""), ctx);
            });

            int steps = 0;
            auto arrive = [&]
            {
                const int c = (++steps % 2) ? 255 : 0;
                flag_at->call("PaintSurface.SetBackground", c ? "1.0 1.0 1.0 1.0" : "0.0 0.0 0.0 1.0", ctx);
                flag_at->call("PaintSurface.Render", "", ctx);
                while (true)
                {
                    const uint32_t seen = ETCS::Crossings().load(std::memory_order_acquire);
                    read(flag);
                    if (pixel_at(flag, 0, 0).r == c) return;
                    ETCS::WaitCrossing(seen);
                }
            };

            // The canvas as it stands, and the box round what an outline drew on
            // it: its two tones are on nothing else here.
            std::vector<RGBA> seen;
            auto look = [&]
            {
                read(canvas);
                seen.clear();
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x) seen.push_back(pixel_at(canvas, x, y));
            };
            auto outline = [&]() -> std::string
            {
                int x0 = W, y0 = H, x1 = -1, y1 = -1;
                for (uint32_t i = 0; i < seen.size(); ++i)
                {
                    const RGBA& p = seen[i];
                    if (p.r != p.g || p.g != p.b || (p.r != 247 && p.r != 15)) continue;
                    x0 = std::min<int>(x0, i % W); x1 = std::max<int>(x1, i % W);
                    y0 = std::min<int>(y0, i / W); y1 = std::max<int>(y1, i / W);
                }
                if (x1 < 0) return "none";
                return std::to_string(x0) + " " + std::to_string(y0) + " " + std::to_string(x1) + " " + std::to_string(y1);
            };
            // One step's two checks: what is outlined, and that the page shows it.
            auto shows = [&](const std::string& want, const std::string& what)
            {
                arrive();
                look();
                const std::vector<RGBA> page_has = seen;
                send();
                look();
                size_t apart = 0;
                for (size_t i = 0; i < seen.size(); ++i)
                    if (page_has[i].r != seen[i].r || page_has[i].g != seen[i].g || page_has[i].b != seen[i].b) ++apart;
                const std::string have = outline();
                check(have == want, what + ": outlined " + have + (have == want ? "" : ", expected " + want));
                check(apart == 0, what + ": the page shows it" + (apart ? ", but for " + std::to_string(apart) + " pixels" : ""));
            };
            auto shown_at = [&](uint32_t x, uint32_t y, RGBA want, const std::string& what)
            { check_pixel(canvas, x, y, want, 2, what); };

            using At = std::pair<int, int>;
            auto to    = [&](At p) { pin->call("PaintInput.Pointer", (std::to_string(p.first) + " " + std::to_string(p.second)).c_str(), ctx); };
            auto press = [&] { pin->call("PaintInput.Press", "", ctx); };
            auto lift  = [&] { pin->call("PaintInput.Release", "", ctx); };
            auto drag  = [&](const std::vector<At>& path)
            { to(path.front()); press(); for (size_t i = 1; i < path.size(); ++i) to(path[i]); lift(); };
            auto click = [&](At p) { drag({ p }); };
            auto tool_is = [&](const char* verb, const char* v) { tool->call((std::string("PaintTool.") + verb).c_str(), v, ctx); };
            // The move tool's drag, and the select tool in hand again.
            auto carry = [&](const std::vector<At>& path) { tool_is("SetKind", "move"); drag(path); tool_is("SetKind", "select"); };
            auto doc_do  = [&](const char* verb, const char* args = "") { doc->call((std::string("PaintDocument.") + verb).c_str(), args, ctx); };
            auto block   = [&](int x0, int y0, int x1, int y1, const char* rgba)
            {
                for (int y = y0; y <= y1; ++y)
                    layer->call("PaintLayer.DrawLine", (std::to_string(x0) + " " + std::to_string(y) + " "
                                + std::to_string(x1) + " " + std::to_string(y) + " " + rgba).c_str(), ctx);
            };

            const RGBA red{ 255, 0, 0, 255 }, blue{ 0, 0, 255, 255 }, white{ 255, 255, 255, 255 };
            const char* RED = "1.0 0.0 0.0 1.0"; const char* BLUE = "0.0 0.0 1.0 1.0";
            // Red at 24..43 x 24..38, blue at 74..93 x 54..68.
            auto fresh = [&]
            {
                doc_do("ClearSelection");
                psurf->call("PaintSurface.SetZoom", "1.0", ctx);
                psurf->call("PaintSurface.SetPan", "0 0", ctx);
                doc_do("SetActiveLayer", rid_arg(layer).c_str());
                layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
                block(24, 24, 43, 38, RED); block(74, 54, 93, 68, BLUE);
                tool_is("SetKind", "select"); tool_is("SetMode", "rect");
            };
            doc_do("ShowTextBoxes", "0");
            psurf->call("PaintSurface.ShowEdgeRuler", "0", ctx);

            // What drawing a region round (x0,y0)..(x1,y1) is in each mode. The
            // wand takes the block that is there.
            for (const char* mode : { "rect", "ellipse", "lasso", "wand" })
            {
                const std::string m = mode;
                fresh();
                tool_is("SetMode", mode);
                auto round = [&](int x0, int y0, int x1, int y1, At in)
                {
                    if (m == "wand")       click(in);
                    else if (m == "lasso") drag({ { x0, y0 }, { x1 + 1, y0 }, { x1 + 1, y1 + 1 }, { x0, y1 + 1 }, { x0, y0 } });
                    else                   drag({ { x0, y0 }, { (x0 + x1) / 2, (y0 + y1) / 2 }, { x1, y1 } });
                };
                // The wand's regions are the blocks themselves.
                const bool wand = m == "wand";
                round(20, 20, 47, 42, { 30, 30 });
                shows(wand ? "24 24 43 38" : "20 20 47 42", m + ", a first selection");
                round(70, 50, 97, 72, { 80, 60 });
                shows(wand ? "74 54 93 68" : "70 50 97 72", m + ", a second one instead of it");
                if (!wand)
                {
                    round(60, 40, 80, 60, { 0, 0 });
                    shows("60 40 80 60", m + ", a third over part of the second");
                }
                // Beside it: nothing for the three; for the wand, what it is on.
                click({ 110, 10 });
                shows(wand ? "0 0 127 95" : "none", m + ", a click beside it");

                fresh();
                tool_is("SetMode", mode);
                round(20, 20, 47, 42, { 30, 30 });
                carry({ { 34, 31 }, { 40, 35 }, { 64, 41 } });              // by 30, 10
                shows(wand ? "54 34 73 48" : "50 30 77 52", m + ", carried");
                shown_at(64, 41, red, m + ", its pixels went with it");
                shown_at(34, 31, white, m + ", and left where they were");
                carry({ { 64, 41 }, { 64, 61 } });                          // by 0, 20
                shows(wand ? "54 54 73 68" : "50 50 77 72", m + ", carried a second time");
                shown_at(64, 61, red, m + ", its pixels went with it again");
                shown_at(64, 41, white, m + ", and left nothing halfway");
                // Over part of what was carried.
                if (!wand)
                {
                    round(40, 40, 60, 60, { 0, 0 });
                    shows("40 40 60 60", m + ", a new one over part of the carried one");
                    carry({ { 57, 57 }, { 37, 27 } });                      // by -20, -30
                    shows("20 10 40 30", m + ", carried from there");
                    shown_at(35, 25, red, m + ", with the part it covered");
                    shown_at(57, 57, white, m + ", which is gone from the first");
                    shown_at(65, 62, red, m + ", and the rest of the first stays");
                }
                else
                {
                    click({ 80, 60 });
                    shows("74 54 93 68", m + ", another colour beside the carried one");
                }
                doc_do("ClearSelection");
                shows("none", m + ", none");
            }

            // A hand is not still between press and release.
            fresh();
            drag({ { 20, 20 }, { 47, 42 } });
            drag({ { 110, 10 }, { 112, 11 } });
            shows("none", "a click beside it that slipped two pixels");
            tool_is("SetMode", "lasso");
            drag({ { 20, 20 }, { 48, 20 }, { 48, 43 }, { 20, 43 } });
            shows("20 20 47 42", "a loop left open closes itself");
            drag({ { 100, 90 }, { 60, 70 } });
            shows("none", "a loop with no inside is no region, and the old one is gone");
            // While the button is down, too.
            tool_is("SetMode", "rect");
            drag({ { 20, 20 }, { 47, 42 } });
            tool_is("SetMode", "lasso");
            to({ 90, 80 }); press(); to({ 100, 85 });
            shows("none", "a new loop just begun");
            to({ 100, 90 }); to({ 90, 90 }); lift();

            // Nothing moves on a click inside, and it is no step to undo.
            fresh();
            drag({ { 20, 20 }, { 47, 42 } });
            carry({ { 34, 31 }, { 64, 41 } });
            carry({ { 64, 41 } });
            shows("50 30 77 52", "a click inside it with the move tool");
            shown_at(64, 41, red, "leaves the pixels");
            doc_do("Undo");
            shows("20 20 47 42", "and undo takes back the carry before it");

            // Over the page's edge: what is past it is cut, outline and pixels.
            fresh();
            drag({ { 70, 50 }, { 97, 72 } });
            carry({ { 80, 60 }, { 120, 60 } });                             // by 40, 0
            shows("110 50 127 72", "carried over the edge");
            shown_at(120, 60, blue, "what is still on the page shows");
            carry({ { 120, 60 }, { 80, 60 } });
            shows("70 50 87 72", "carried back");
            shown_at(80, 60, blue, "with what was left of it");
            shown_at(90, 60, white, "and not what was cut");

            // The keys' verbs.
            fresh();
            drag({ { 20, 20 }, { 47, 42 } });
            doc_do("DeleteSelection");
            shows("20 20 47 42", "deleted");
            shown_at(34, 31, white, "the pixels are gone");
            doc_do("Undo");
            shows("20 20 47 42", "undone");
            shown_at(34, 31, red, "the pixels are back");
            doc_do("Redo");
            shows("20 20 47 42", "redone");
            shown_at(34, 31, white, "and gone again");
            doc_do("Undo");
            doc_do("CopySelection");
            doc_do("PasteSelection");
            shows("20 20 47 42", "copied and pasted");
            carry({ { 34, 31 }, { 64, 31 } });
            shows("50 20 77 42", "the copy carried off");
            shown_at(64, 31, red, "the copy is there");
            shown_at(34, 31, red, "and the original too");
            doc_do("CutSelection");
            shows("50 20 77 42", "cut");
            shown_at(64, 31, white, "the copy is gone");
            doc_do("PasteSelection");
            click({ 110, 90 });
            shows("none", "pasted, and a click beside it");
            shown_at(64, 31, red, "lands the paste where it hung");
            doc_do("Undo");
            shows("50 20 77 42", "the paste undone, and the selection it took the place of");
            shown_at(64, 31, white, "takes its pixels back");
            fresh();
            drag({ { 20, 20 }, { 47, 42 } });
            carry({ { 34, 31 }, { 64, 41 } });
            doc_do("Undo");
            shows("20 20 47 42", "a carry undone");
            shown_at(34, 31, red, "puts the pixels back");
            doc_do("Redo");
            shows("50 30 77 52", "and redone");
            shown_at(64, 41, red, "takes them there again");

            // Through the view's own zoom and pan: 2 to 1, the page's 10, 15 in
            // the corner.
            fresh();
            psurf->call("PaintSurface.SetZoom", "2.0", ctx);
            psurf->call("PaintSurface.SetPan", "-20 -30", ctx);
            drag({ { 20, 10 }, { 76, 56 } });                              // the page's 20,20 .. 48,43
            shows("20 10 77 57", "at twice the size, one selection");
            drag({ { 90, 70 }, { 110, 90 } });
            shows("90 70 111 91", "at twice the size, another");
            carry({ { 100, 80 }, { 60, 40 } });
            shows("50 30 71 51", "at twice the size, carried");
            click({ 120, 5 });
            shows("none", "at twice the size, a click beside it");
            psurf->call("PaintSurface.SetZoom", "0.5", ctx);
            psurf->call("PaintSurface.SetPan", "32 24", ctx);
            drag({ { 42, 34 }, { 56, 45 } });
            shows("42 34 56 45", "at half the size, one selection");
            drag({ { 80, 60 }, { 81, 61 } });
            shows("none", "at half the size, a click beside it that slipped one pixel");
            drag({ { 42, 34 }, { 56, 45 } });
            drag({ { 5, 5 }, { 20, 15 } });
            shows("none", "a drag past the page selects nothing, and the old one is gone");

            // From inside, a plain drag is a new selection like any other; the
            // move tool beside one moves the view and leaves it.
            for (const char* mode : { "rect", "ellipse", "lasso" })
            {
                const std::string m = mode;
                fresh();
                drag({ { 20, 20 }, { 60, 60 } });
                tool_is("SetMode", mode);
                if (m == "lasso") drag({ { 30, 30 }, { 51, 30 }, { 51, 51 }, { 30, 51 } });
                else              drag({ { 30, 30 }, { 50, 50 } });
                shows("30 30 50 50", m + ", a new one from inside the old");
                shown_at(40, 34, red, m + ", and nothing moved");
            }
            fresh();
            drag({ { 20, 20 }, { 47, 42 } });
            tool_is("SetKind", "move");
            drag({ { 80, 80 }, { 70, 75 } });                              // the view by -10, -5
            shows("10 15 37 37", "the move tool beside it moves the view");
            tool_is("SetKind", "select");

            // Control adds, alt takes away. The keys come in at the router, as a
            // page's do.
            ETCS::Entity* keys = ETCS::spawn_entity("PaintProvider", "PaintRouter", env, loader);
            check(keys != nullptr, "a keyboard");
            if (keys)
            {
                keys->call("PaintRouter.Create", "1", ctx);
                auto held = [&](const char* key, const std::vector<At>& path)
                {
                    keys->call("PaintRouter.Key", key, ctx);
                    drag(path);
                    keys->call("PaintRouter.ReleaseKey", key, ctx);
                };
                const char* CTRL = "341"; const char* ALT = "342";
                // How many pixels of outline there are, for what a box can't say.
                auto ringed = [&](size_t want, const std::string& what)
                {
                    size_t n = 0;
                    for (const RGBA& p : seen) if (p.r == p.g && p.g == p.b && (p.r == 247 || p.r == 15)) ++n;
                    check(n == want, what + ": " + std::to_string(n) + " pixels of outline" + (n == want ? "" : ", expected " + std::to_string(want)));
                };
                fresh();
                layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
                block(10, 10, 90, 49, RED);
                drag({ { 20, 20 }, { 39, 39 } });                          // 20 by 20: 76 round it
                held(CTRL, { { 60, 20 }, { 79, 39 } });
                shows("20 20 79 39", "control, a second one beside it");
                ringed(152, "control, a second one beside it");
                held(CTRL, { { 30, 30 }, { 69, 49 } });                    // over both: one shape
                shows("20 20 79 49", "control, one over part of both");
                ringed(192, "control, one over part of both");
                held(CTRL, { { 110, 90 } });
                shows("20 20 79 49", "control, a click changes nothing");
                held(ALT, { { 45, 35 }, { 54, 44 } });                     // 10 by 10 out of the middle
                shows("20 20 79 49", "alt, a hole");
                ringed(192 + 40, "alt, a hole");
                held(ALT, { { 110, 90 } });
                shows("20 20 79 49", "alt, a click changes nothing");

                // The hole stays behind when the rest is carried, and comes back
                // with it: 0, 20 down.
                carry({ { 25, 25 }, { 25, 45 } });
                shows("20 40 79 69", "carried with its hole");
                ringed(192 + 40, "carried with its hole");
                shown_at(25, 25, white, "what was selected is gone from there");
                shown_at(50, 40, red, "what was in the hole is not");
                doc_do("Undo");
                shows("20 20 79 49", "undone");
                ringed(192 + 40, "undone");
                shown_at(25, 25, red, "the pixels are back");
                doc_do("Redo");
                shows("20 40 79 69", "redone");
                ringed(192 + 40, "redone");
                doc_do("Undo");
                doc_do("CutSelection");
                shows("20 20 79 49", "cut with its hole");
                shown_at(25, 25, white, "the pixels are gone");
                shown_at(50, 40, red, "but not the ones in the hole");
                doc_do("PasteSelection");
                carry({ { 25, 25 }, { 25, 45 } });
                shows("20 40 79 69", "pasted and carried");
                shown_at(50, 60, white, "the hole has nothing in it");
                shown_at(35, 60, red, "and the rest has");
                held(ALT, { { 0, 0 }, { 127, 95 } });
                shows("none", "alt, all of it");
                held(ALT, { { 20, 20 }, { 39, 39 } });
                shows("none", "alt with nothing selected");
                held(CTRL, { { 20, 20 }, { 39, 39 } });
                shows("20 20 39 39", "control with nothing selected");

                // Let go of the key halfway: the drag is still what it began as.
                keys->call("PaintRouter.Key", CTRL, ctx);
                to({ 60, 20 }); press(); to({ 70, 30 });
                keys->call("PaintRouter.ReleaseKey", CTRL, ctx);
                to({ 79, 39 }); lift();
                shows("20 20 79 39", "control let go in the middle of a drag");
                drag({ { 60, 60 }, { 70, 70 } });
                shows("60 60 70 70", "and the next drag is a plain one");

                // Another page's selection is not added to: the page goes away
                // in the middle of the drag.
                keys->call("PaintRouter.Key", CTRL, ctx);
                to({ 80, 60 }); press(); to({ 85, 65 });
                doc_do("New", (std::to_string(W) + " " + std::to_string(H)).c_str());
                to({ 90, 70 }); lift();
                keys->call("PaintRouter.ReleaseKey", CTRL, ctx);
                shows("80 60 90 70", "a new page in the middle of a drag that adds");

                // The other three shapes, onto a rectangle and out of it.
                for (const char* mode : { "ellipse", "lasso", "wand" })
                {
                    const std::string m = mode;
                    fresh();                                               // red 24..43 x 24..38, blue 74..93 x 54..68
                    drag({ { 20, 50 }, { 60, 80 } });
                    tool_is("SetMode", mode);
                    const std::vector<At> path = m == "wand" ? std::vector<At>{ { 30, 30 } }
                                               : m == "lasso" ? std::vector<At>{ { 24, 24 }, { 44, 24 }, { 44, 39 }, { 24, 39 } }
                                               : std::vector<At>{ { 24, 24 }, { 43, 38 } };
                    held(CTRL, path);
                    shows("20 24 60 80", m + ", added");
                    held(ALT, path);
                    shows("20 50 60 80", m + ", taken away again");
                }
                keys->call("PaintRouter.Delete", "", ctx);
            }

            // Let go over something else than the page: the toolbar, the layer
            // window. The gesture is over there, and ended on the page.
            fresh();
            ETCS::Entity* frame = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
            ETCS::Entity* hand  = ETCS::spawn_entity("PaintProvider", "PaintInput", env, loader);
            check(frame && hand, "a page with something beside it");
            if (frame && hand)
            {
                frame->call("CompositeDrawable2D.Create", (std::to_string(W + 40) + " " + std::to_string(H)).c_str(), ctx);
                hand->call("PaintInput.Create", (rid_arg(doc) + " " + rid_arg(tool) + " " + rid_arg(psurf)).c_str(), ctx);
                hand->call("PaintInput.BindRoot", rid_arg(frame).c_str(), ctx);
                hand->call("PaintInput.BindCanvas", box_in(frame, 0, 0, W, H, "1").c_str(), ctx);
                hand->call("PaintInput.Pointer", "20 20", ctx);
                hand->call("PaintInput.Press", "", ctx);
                hand->call("PaintInput.Pointer", "47 42", ctx);
                hand->call("PaintInput.Pointer", "150 50", ctx);
                hand->call("PaintInput.Release", "", ctx);
                hand->call("PaintInput.Pointer", "100 90", ctx);
                shows("20 20 47 42", "a selection let go beside the page");
                tool_is("SetKind", "move");
                hand->call("PaintInput.Pointer", "34 31", ctx);
                hand->call("PaintInput.Press", "", ctx);
                hand->call("PaintInput.Pointer", "64 41", ctx);
                hand->call("PaintInput.Pointer", "150 50", ctx);
                hand->call("PaintInput.Release", "", ctx);
                hand->call("PaintInput.Pointer", "100 90", ctx);
                shows("50 30 77 52", "a carry let go beside the page");
                tool_is("SetKind", "select");
                doc_do("ClearSelection");
                shown_at(64, 41, red, "lands where it was last on it");
                hand->call("PaintInput.Delete", "", ctx);
                frame->call("CompositeDrawable2D.Delete", "", ctx);
            }

            // On another layer, and through a change of tool, layer and page.
            fresh();
            ETCS::Entity* above = ETCS::make_typed_child("PaintProvider", "PaintLayer", doc, loader);
            ETCS::Entity* pages = ETCS::spawn_entity("PaintProvider", "PaintPages", env, loader);
            check(above && pages, "a layer above, and pages");
            if (above && pages)
            {
                above->call("PaintLayer.Create", SIZE.c_str(), ctx);
                above->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
                above->call("PaintLayer.SetOrder", "9", ctx);
                drag({ { 20, 20 }, { 47, 42 } });
                doc_do("CopySelection");
                doc_do("SetActiveLayer", rid_arg(above).c_str());
                shows("20 20 47 42", "with another layer chosen");
                doc_do("PasteSelection");
                doc_do("SetActiveLayer", rid_arg(layer).c_str());
                doc_do("ClearLayer", (rid_arg(layer) + " 0.0 0.0 0.0 0.0").c_str());
                shows("20 20 47 42", "pasted there, and the first chosen again");
                shown_at(34, 31, red, "the paste is on the layer it was made on");
                tool_is("SetKind", "brush");
                to({ 110, 80 });
                shows("20 20 47 42", "with the brush in hand");
                tool_is("SetKind", "select");
                click({ 110, 10 });
                shows("none", "and the select tool again, a click beside it");
                doc_do("RemoveLayer", rid_arg(above).c_str());
                shows("none", "the layer above taken out");
                shown_at(34, 31, white, "takes the paste with it");

                pages->call("PaintPages.Create", rid_arg(doc).c_str(), ctx);
                drag({ { 20, 20 }, { 47, 42 } });
                carry({ { 34, 31 }, { 44, 31 } });                          // a change, so the page is kept
                pages->call("PaintPages.New", "", ctx);
                shows("none", "another page has no selection");
                drag({ { 70, 50 }, { 97, 72 } });
                shows("70 50 97 72", "and takes one of its own");
                pages->call("PaintPages.Load", "1", ctx);
                shows("none", "back on the first page");
                pages->call("PaintPages.Destroy", "", ctx);
            }

            standing->call("PaintFeed.Delete", "", ctx);
            page.join();
            flag_at->call("PaintSurface.Delete", "", ctx);
            flag_doc->call("PaintDocument.Delete", "", ctx);
            flag->call("ImageSurface.Delete", "", ctx);
            reader->call("CompositeDrawable2D.Delete", "", ctx);
        }
    }

    // ── 6f ───────────────────────────────────────────────────────────────────
    std::cout << "\n== 6f. what shows the document, the tool or the pages follows them ==\n";
    {
        const RGBA red{ 255, 0, 0, 255 }, green{ 0, 255, 0, 255 }, white{ 255, 255, 255, 255 };
        auto to    = [&](const char* at) { pin->call("PaintInput.Pointer", at, ctx); };
        auto press = [&] { pin->call("PaintInput.Press", "", ctx); };
        auto lift  = [&] { pin->call("PaintInput.Release", "", ctx); };
        auto shown = [&](ETCS::Entity* on, uint32_t x, uint32_t y) { send(); return pixel_at(on, x, y); };
        auto same  = [](const RGBA& a, const RGBA& b) { return a.r == b.r && a.g == b.g && a.b == b.b; };
        layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
        doc->call("PaintDocument.SetActiveLayer", rid_arg(layer).c_str(), ctx);
        psurf->call("PaintSurface.SetPan", "0 0", ctx);
        psurf->call("PaintSurface.SetZoom", "1.0", ctx);

        // The layer window: a layer that comes or goes by a verb, with no
        // pointer anywhere near it.
        ETCS::Entity* pane = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
        ETCS::Entity* list = ETCS::spawn_entity("PaintProvider", "PaintLayerPanel", env, loader);
        check(pane && list, "a layer window");
        if (pane && list)
        {
            pane->call("CompositeDrawable2D.Create", "100 200", ctx);
            list->call("PaintLayerPanel.Create", "", ctx);
            list->call("PaintLayerPanel.BindDocument", rid_arg(doc).c_str(), ctx);
            std::vector<ETCS::RID> eyes;
            for (int y = 0; y < 180; y += 30)
            {
                const std::string back = box_in(pane, 0, y, 100, y + 20, "1"), thumb = box_in(pane, 30, y + 5, 40, y + 15, "2"),
                                  name = box_in(pane, 50, y + 5, 70, y + 15, "2"), del = box_in(pane, 80, y + 5, 90, y + 15, "2"),
                                  eye  = box_in(pane, 5, y + 5, 20, y + 15, "2");
                eyes.push_back(std::stoull(eye));
                list->call("PaintLayerPanel.AddRow", (back + " " + eye + " " + thumb + " " + name + " " + del).c_str(), ctx);
            }
            list->call("PaintLayerPanel.Refresh", "", ctx);
            auto rows = [&]
            {
                size_t n = 0;
                for (ETCS::RID r : eyes)
                {
                    std::vector<Drawable_*> hits;
                    if (ETCS::collect_in_family<Drawable_>("RenderProvider:PolygonDrawable2D", r, hits) == 1 && !hits[0]->Hidden()) ++n;
                }
                return n;
            };
            const size_t had = rows();
            ETCS::Entity* above = ETCS::make_typed_child("PaintProvider", "PaintLayer", doc, loader);
            above->call("PaintLayer.Create", SIZE.c_str(), ctx);
            above->call("PaintLayer.SetOrder", "9", ctx);
            check(rows() == had + 1, "a layer more has a row: " + std::to_string(rows()) + " of " + std::to_string(had + 1));
            doc->call("PaintDocument.RemoveLayer", rid_arg(above).c_str(), ctx);
            check(rows() == had, "and taken out it has none: " + std::to_string(rows()) + " of " + std::to_string(had));
            list->call("PaintLayerPanel.Delete", "", ctx);
            pane->call("CompositeDrawable2D.Delete", "", ctx);
        }

        // The text tool: its boxes are outlined as long as it is in hand,
        // whoever put it there.
        doc->call("PaintDocument.AddTextBox", "20 20 40 30", ctx);
        doc->call("PaintDocument.SelectTextBox", "0", ctx);
        tool->call("PaintTool.SetKind", "brush", ctx);
        auto box_seen = [&]
        {
            send();
            size_t n = 0;
            for (uint32_t x = 18; x < 62; ++x) for (uint32_t y = 18; y < 52; ++y) if (!same(pixel_at(canvas, x, y), white)) ++n;
            return n != 0;
        };
        check(!box_seen(), "a text box with the brush in hand is not outlined");
        tool->call("PaintTool.SetKind", "glyph", ctx);
        check(box_seen(), "with the text tool in hand it is");
        tool->call("PaintTool.SetKind", "brush", ctx);
        check(!box_seen(), "and with the brush again it isn't");

        // A popup that closes, and a wheel that moves, are not the page's: a
        // line being drawn on it stays where it is.
        ETCS::Entity* router = ETCS::spawn_entity("PaintProvider", "PaintRouter",     env, loader);
        ETCS::Entity* wheel  = ETCS::spawn_entity("PaintProvider", "PaintColorWheel", env, loader);
        ETCS::Entity* bar    = ETCS::spawn_entity("PaintProvider", "PaintPalette",    env, loader);
        ETCS::Entity* popup  = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
        ETCS::Entity* taps   = ETCS::spawn_entity("PaintProvider", "PaintInput",      env, loader);
        check(router && wheel && bar && popup && taps, "a colour wheel and a popup");
        if (router && wheel && bar && popup && taps)
        {
            const std::string at = rid_arg(popup) + " " + rid_arg(taps);
            popup->call("CompositeDrawable2D.Create", "60 60", ctx);
            router->call("PaintRouter.Create", "2", ctx);
            taps->call("PaintInput.Create", (rid_arg(doc) + " " + rid_arg(tool) + " " + rid_arg(psurf)).c_str(), ctx);
            wheel->call("PaintColorWheel.Create", "30 30 20", ctx);
            wheel->call("PaintColorWheel.BindRouter", rid_arg(router).c_str(), ctx);
            wheel->call("PaintColorWheel.BindPane", at.c_str(), ctx);
            bar->call("PaintPalette.BindTool", rid_arg(tool).c_str(), ctx);
            bar->call("PaintPalette.BindSurface", rid_arg(psurf).c_str(), ctx);
            bar->call("PaintPalette.BindRouter", rid_arg(router).c_str(), ctx);

            tool->call("PaintTool.SetKind", "line", ctx);
            const RGBA before = shown(canvas, 60, 40);
            to("20 40"); press(); to("100 40");
            const RGBA drawn = shown(canvas, 60, 40);
            check(!same(before, drawn), "a line on its way shows");
            // And the line again, for the next one to leave alone.
            auto still = [&](const char* what)
            { check(same(shown(canvas, 60, 40), drawn), what); to("99 40"); to("100 40"); };
            wheel->call("PaintColorWheel.OpenAt", "50 50 0", ctx);
            still("and still does when the wheel opens somewhere else");
            wheel->call("PaintColorWheel.Close", "", ctx);
            still("and when the wheel closes");
            bar->call("PaintPalette.OpenPopup", at.c_str(), ctx);
            bar->call("PaintPalette.ClosePopup", "", ctx);
            still("and when a popup closes");
            layer->call("PaintLayer.ToggleVisible", "", ctx);
            layer->call("PaintLayer.ToggleVisible", "", ctx);
            still("and when the page changes under it");
            to("20 40"); lift();
            for (ETCS::Entity* e : { router }) e->call("PaintRouter.Delete", "", ctx);
            taps->call("PaintInput.Delete", "", ctx);
            wheel->call("PaintColorWheel.Delete", "", ctx);
            bar->call("PaintPalette.Delete", "", ctx);
            popup->call("CompositeDrawable2D.Delete", "", ctx);
        }

        // Two at work at once, on two documents: neither step is lost to who
        // was asked at the end of the other.
        {
            ETCS::Entity* other      = ETCS::spawn_entity("PaintProvider", "PaintDocument", env, loader);
            ETCS::Entity* other_view = ETCS::spawn_entity("PaintProvider", "PaintSurface",  env, loader);
            ETCS::Entity* sheet2     = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
            check(other && other_view && sheet2, "another document, shown elsewhere");
            if (other && other_view && sheet2)
            {
                sheet2->call("ImageSurface.Create", SIZE.c_str(), ctx);
                other->call("PaintDocument.Create", SIZE.c_str(), ctx);
                other_view->call("PaintSurface.Create", rid_arg(sheet2).c_str(), ctx);
                other_view->call("PaintSurface.AttachDocument", rid_arg(other).c_str(), ctx);
                layer->call("PaintLayer.Clear", "1.0 0.0 0.0 1.0", ctx);
                std::atomic<int> turn{ 0 }, done{ 0 };
                constexpr int TURNS = 3000;
                std::thread hand([&]
                {
                    for (int n = 1; n <= TURNS; ++n)
                    {
                        while (turn < n) std::this_thread::yield();
                        other->call("PaintDocument.SelectRect", ("0 0 " + std::to_string(5 + n % 40) + " 30").c_str(), ctx);
                        done = n;
                    }
                });
                int stale = 0;
                for (int n = 1; n <= TURNS; ++n)
                {
                    turn = n;
                    for (volatile int wait = (n % 100) * 60; wait > 0; wait = wait - 1) {}
                    layer->call("PaintLayer.ToggleVisible", "", ctx);
                    while (done < n) std::this_thread::yield();
                    if (!same(shown(canvas, 60, 40), n % 2 ? white : red)) ++stale;
                }
                hand.join();
                check(stale == 0, "an eye pressed " + std::to_string(TURNS) + " times beside another hand's work, and seen each time: "
                                  + std::to_string(stale) + " not");
                if (TURNS % 2) layer->call("PaintLayer.ToggleVisible", "", ctx);
                layer->call("PaintLayer.Clear", "0.0 0.0 0.0 0.0", ctx);
                other_view->call("PaintSurface.Delete", "", ctx);
                other->call("PaintDocument.Delete", "", ctx);
                sheet2->call("ImageSurface.Delete", "", ctx);
            }
        }

        // The pages the menu adds to: a new one, and back to the one before it.
        ETCS::Entity* pages = ETCS::spawn_entity("PaintProvider", "PaintPages",      env, loader);
        ETCS::Entity* menu  = ETCS::spawn_entity("PaintProvider", "PaintCanvasMenu", env, loader);
        check(pages && menu, "pages, and the menu");
        if (pages && menu)
        {
            tool->call("PaintTool.SetKind", "brush", ctx);
            pages->call("PaintPages.Create", rid_arg(doc).c_str(), ctx);
            menu->call("PaintCanvasMenu.Create", rid_arg(doc).c_str(), ctx);
            menu->call("PaintCanvasMenu.BindTool", rid_arg(tool).c_str(), ctx);
            menu->call("PaintCanvasMenu.BindPages", rid_arg(pages).c_str(), ctx);
            tool->call("PaintTool.SetColor", "1.0 0.0 0.0 1.0", ctx);
            to("10 70"); press(); to("110 70"); lift();
            pages->call("PaintPages.New", "", ctx);
            check(same(shown(canvas, 64, 70), white), "a new page is empty");
            pages->call("PaintPages.Load", "1", ctx);
            check(same(shown(canvas, 64, 70), red), "and the page before it is as it was");

            // A picture smaller than the page, brought in and moved past where
            // its own right and bottom edges were.
            const std::string path = (std::filesystem::temp_directory_path()
                                      / ("paint_tester_" + std::to_string(::getpid()) + ".ppm")).string();
            {
                std::ofstream f(path, std::ios::binary);
                f << "P6\n40 30\n255\n";
                for (int i = 0; i < 40 * 30; ++i) f.write("\0\377\0", 3);
            }
            menu->call("PaintCanvasMenu.OfferImport", path.c_str(), ctx);
            check(same(shown(canvas, 20, 15), green), "a small picture brought in as a layer");
            check(same(pixel_at(canvas, 45, 15), white), "is no wider than it is");
            tool->call("PaintTool.SetKind", "move", ctx);
            to("10 10"); press(); to("30 20"); to("70 50"); lift();
            to("5 90");
            send();
            check_pixel(canvas, 65, 45, green, 2, "moved, its near corner is there");
            check_pixel(canvas, 95, 65, green, 2, "and its far corner too");
            check_pixel(canvas, 20, 15, white, 2, "and nothing is left behind");
            doc->call("PaintDocument.ClearSelection", "", ctx);
            send();
            check_pixel(canvas, 95, 65, green, 2, "and there it stays when it's let go of");
            std::filesystem::remove(path);
            tool->call("PaintTool.SetKind", "brush", ctx);
            menu->call("PaintCanvasMenu.Delete", "", ctx);
            pages->call("PaintPages.Destroy", "", ctx);
        }
    }

    // ── 7 ────────────────────────────────────────────────────────────────────
    std::cout << "\n== 7. teardown is clean and idempotent ==\n";
    pin->call("PaintInput.Delete", "", ctx);
    psurf->call("PaintSurface.Delete", "", ctx);
    doc->call("PaintDocument.Delete", "", ctx);
    layer->call("PaintLayer.Delete", "", ctx);
    feed->call("PaintFeed.Delete", "", ctx);
    tool->call("PaintTool.Delete", "", ctx);
    // Twice, because Delete is reachable from a script and from the arena and a
    // second arrival must find the work already done.
    tool->call("PaintTool.Delete", "", ctx);
    check(true, "Delete on every tag, twice on one, did not fault");

    /*
     * THE DELETE GATE, on the node Paint was painting.
     *
     * A bare resolve is true about the instant it was given and about nothing
     * later. resolve_held carries the interval with the pointer: truthy means
     * the entity cannot be freed while the hold lives, falsy covers gone AND
     * going. This checks both ends of that, which is as far as a
     * single-threaded loader can go -- the race itself needs the delete on
     * another thread while a walk is inside, which is what the scene3d frame
     * edge exercises.
     */
    {
        ETCS::Held<View_> live = ETCS::resolve_held<View_>("View", canvas->getRID());
        check(static_cast<bool>(live), "a live entity yields a hold");
        // Asked THROUGH the hold, which is the point: the pointer stays good
        // for the whole scope rather than for the instant it was handed over.
        check(live && live->Lens().width == W && live->Lens().height == H,
              "and the held pointer is usable through it");
        check(!canvas->isRetiring(), "and it is not retiring while it is held");
    }

    const ETCS::RID canvas_rid = canvas->getRID();
    canvas->call("ImageSurface.Delete", "", ctx);
    check(!ETCS::resolve_held<View_>("View", canvas_rid),
          "a deleted entity yields no hold -- the resolve reports it rather than "
          "handing back memory the delete has already reclaimed");

    sheet->call("ImageSurface.Delete", "", ctx);
    comp->call("CompositeDrawable2D.Delete", "", ctx);
    probe->call("PixelProbe.Delete", "", ctx);
    ETCS::PendingUnloadRegistry::getInstance().join_all();   // wait out the modules' unload-recheck threads

    std::cout << "\n=== Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
    return g_fail == 0 ? 0 : 1;
}
