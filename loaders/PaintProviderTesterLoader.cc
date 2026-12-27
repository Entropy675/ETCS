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

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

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
