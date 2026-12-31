// PaintShareTesterLoader.cc
//
// ONE PAGE, FOUR RUNTIMES' WORTH OF IT, IN ONE PROCESS. Each person has a page,
// a brush, a canvas input, a strip of pages and a share of their own; the host's
// is the witness, the others are copies of what is done on it (PaintShare.h).
// What a link carries between runtimes is carried by the page's own stream
// scripts: directly at first, and over a room with links in section 9.
//
// "The same page" is PaintShare.Stands: how many acts there were, and all that
// is on the page and in everybody's hands as one number.
//
//   ./Run_PaintShareTesterLoader
//
// No display, no GPU, no network.

#include "../ETCS.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

static int g_fail = 0;
static void check(bool ok, const std::string& what)
{
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}

static std::string verb(ETCS::Entity* e, const std::string& action, const std::string& args = "")
{
    ETCS::Buffer a(action.c_str()), d(args.c_str());
    e->call(a, d);
    return d.toString();
}
// Of this run alone: a RID is the same one in every run.
static const std::string TMP = "/tmp/etcs_paint_share_" + std::to_string(::getpid()) + "_";
static std::string rid(ETCS::Entity* e) { return std::to_string(e->getRID()); }

using Pixel = std::array<int, 4>;
struct Picture
{
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px;
    Pixel at(uint32_t x, uint32_t y) const
    {
        if (x >= w || y >= h) return { -1, -1, -1, -1 };
        const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
        return { p[0], p[1], p[2], p[3] };
    }
};
static constexpr Pixel WHITE{ 255, 255, 255, 255 }, RED{ 255, 0, 0, 255 }, GREEN{ 0, 255, 0, 255 }, BLUE{ 0, 0, 255, 255 };

struct Person
{
    std::string   name;
    ETCS::Entity *doc = nullptr, *tool = nullptr, *view = nullptr, *screen = nullptr, *input = nullptr, *pages = nullptr, *share = nullptr;

    std::string snapshot() const { return verb(share, "PaintShare.Stands"); }
    uint64_t    acts()     const { return std::strtoull(snapshot().c_str(), nullptr, 10); }
    std::string here()     const { return verb(share, "PaintShare.Here"); }
    void brush(const std::string& colour, float size, const std::string& kind = "brush") const
    {
        verb(tool, "PaintTool.SetKind", kind);
        verb(tool, "PaintTool.SetColor", colour);
        verb(tool, "PaintTool.SetRadius", std::to_string(size));
    }
    void to(int x, int y) const { verb(input, "PaintInput.Pointer", std::to_string(x) + ", " + std::to_string(y)); }
    void down() const { verb(input, "PaintInput.Press"); }
    void up()   const { verb(input, "PaintInput.Release"); }
    void drag(int x0, int y0, int x1, int y1, int steps = 8) const
    {
        to(x0, y0); down();
        for (int i = 1; i <= steps; ++i) to(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps);
        up();
    }
    Picture picture() const
    {
        const std::string path = TMP + rid(doc) + ".pam";
        verb(doc, "PaintDocument.ExportImage", path);
        std::ifstream in(path, std::ios::binary);
        Picture out;
        std::string line;
        while (std::getline(in, line) && line != "ENDHDR")
        {
            if (line.compare(0, 6, "WIDTH ") == 0)  out.w = static_cast<uint32_t>(std::stoul(line.substr(6)));
            if (line.compare(0, 7, "HEIGHT ") == 0) out.h = static_cast<uint32_t>(std::stoul(line.substr(7)));
        }
        out.px.resize(static_cast<size_t>(out.w) * out.h * 4);
        in.read(reinterpret_cast<char*>(out.px.data()), static_cast<std::streamsize>(out.px.size()));
        std::remove(path.c_str());
        return out;
    }
};

// The layers a page has, bottom first.
static std::vector<ETCS::RID> layers_of(const Person& p)
{
    std::vector<std::pair<int32_t, ETCS::RID>> found;
    std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
    p.doc->getTypedChildren(kids);
    for (const auto& [tag, id] : kids)
        if (tag == ETCS::Buffer("PaintLayer"))
            if (void* o = p.doc->getTypedChild(tag, id)->getInterfacePointer(ETCS::Buffer("Orderable")))
                found.emplace_back(static_cast<Orderable_*>(o)->Order(), id);
    std::sort(found.begin(), found.end());
    std::vector<ETCS::RID> out;
    for (const auto& one : found) out.push_back(one.second);
    return out;
}

static bool within(const std::function<bool()>& done, int ms = 5000)
{
    for (int i = 0; i < ms / 2; ++i) { if (done()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    return done();
}
// Everybody's page is the host's, and no more acts are on their way.
static bool same(const std::vector<Person*>& all)
{
    std::string was;
    return within([&]
    {
        const std::string now = all[0]->snapshot();
        const bool still = now == was;
        was = now;
        if (!still) { std::this_thread::sleep_for(std::chrono::milliseconds(30)); return false; }
        for (Person* p : all) if (p->snapshot() != now) return false;
        return true;
    });
}
static size_t lines(const std::string& s) { return static_cast<size_t>(std::count(s.begin(), s.end(), '\n')); }

int main(int, char**)
{
    WIRE_CONTEXT();
    std::cout << "=== One page, four runtimes' worth ===\n";
    constexpr int W = 320, H = 240;
    const std::string SIZE = std::to_string(W) + ", " + std::to_string(H);

    Person people[4] = { { "ann" }, { "bob" }, { "cat" }, { "dan" } };
    for (Person& p : people)
    {
        p.doc   = ETCS::spawn_entity("PaintProvider", "PaintDocument", env, loader);
        p.tool  = ETCS::spawn_entity("PaintProvider", "PaintTool",     env, loader);
        p.view  = ETCS::spawn_entity("PaintProvider", "PaintSurface",  env, loader);
        p.input = ETCS::spawn_entity("PaintProvider", "PaintInput",    env, loader);
        p.pages = ETCS::spawn_entity("PaintProvider", "PaintPages",    env, loader);
        p.screen = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
        if (!p.doc || !p.tool || !p.screen || !p.view || !p.input || !p.pages) { std::printf("FAILED (could not spawn)\n"); return 1; }
        p.share = ETCS::make_typed_child("PaintProvider", "PaintShare", p.input, loader);
        verb(p.doc, "PaintDocument.Create", SIZE + ", " + p.name + "s");
        for (const char* name : { "paper", "ink" })
        {
            ETCS::Entity* layer = ETCS::make_typed_child("PaintProvider", "PaintLayer", p.doc, loader);
            verb(layer, "PaintLayer.Create", SIZE);
            verb(layer, "PaintLayer.SetName", name);
            verb(layer, "PaintLayer.SetOrder", *name == 'p' ? "0" : "1");
            verb(layer, "PaintLayer.Clear", *name == 'p' ? "1, 1, 1, 1" : "0, 0, 0, 0");
            verb(p.doc, "PaintDocument.SetActiveLayer", rid(layer));
        }
        verb(p.screen, "ImageSurface.Create", SIZE);
        verb(p.view, "PaintSurface.Create", rid(p.screen));
        verb(p.view, "PaintSurface.AttachDocument", rid(p.doc));
        verb(p.view, "PaintSurface.ShowEdgeRuler", "0");
        verb(p.input, "PaintInput.Create", rid(p.doc) + ", " + rid(p.tool) + ", " + rid(p.view));
        verb(p.pages, "PaintPages.Create", rid(p.doc));
        verb(p.input, "PaintInput.BindPages", rid(p.pages));
        verb(p.share, "PaintShare.Create", rid(p.input));
    }
    Person &ann = people[0], &bob = people[1], &cat = people[2], &dan = people[3];
    const std::vector<Person*> three{ &ann, &bob, &cat }, four{ &ann, &bob, &cat, &dan };

    // What their views state, on its way to their screens for as long as this runs.
    ETCS::Entity* feed  = ETCS::spawn_entity("PaintProvider", "PaintFeed", env, loader);
    ETCS::Entity* glass = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
    ETCS::Entity* probe = ETCS::spawn_entity("ProbeProvider", "PixelProbe", env, loader);
    if (!feed || !glass || !probe) { std::printf("FAILED (could not spawn)\n"); return 1; }
    std::thread shows([&] { glass->call(feed, ETCS::Buffer("PaintFeed.ProducePixels"), ETCS::Buffer("CompositeDrawable2D.ConsumePixels"), ETCS::Buffer(""), ctx); });
    // Everybody's screen has their page on it.
    auto on_screen = [&](const std::vector<Person*>& all)
    {
        for (Person* p : all)
        {
            const Picture page = p->picture();
            size_t apart = 0;
            if (!within([&]
            {
                probe->call(p->screen, ETCS::Buffer("ImageSurface.ProducePixels"), ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
                apart = 0;
                for (uint32_t y = 0; y < page.h; y += 2) for (uint32_t x = 0; x < page.w; x += 2)
                {
                    std::istringstream in(verb(probe, "PixelProbe.At", rid(p->screen) + " " + std::to_string(x) + " " + std::to_string(y)));
                    Pixel got{ -1, -1, -1, -1 };
                    in >> got[0] >> got[1] >> got[2] >> got[3];
                    if (got != page.at(x, y)) ++apart;
                }
                return apart == 0;
            }, 40)) { std::printf("        %zu points of %s's screen are not their page\n", apart, p->name.c_str()); return false; }
        }
        return true;
    };

    auto& detached = ETCS::DetachedRegistry::getInstance();
    auto wired = [&](const std::string& text)
    {
        ETCS::ExecutionContext wire(&root, &ctx);
        for (Person& p : people) wire.names[p.name] = ETCS::NameBinding{ p.share->getRID(), "PaintProvider", "PaintShare" };
        std::istringstream in(text);
        const bool ok = ETCS::run_script(in, ETCS::get_ace_root() + "/modules/paint_wiring.etcs", wire);
        return ok ? wire.names : decltype(wire.names)();
    };
    // The ids of the two streams a guest has, so one's can be ended without the others'.
    auto join = [&](Person& p, const std::string& host)
    {
        std::vector<ETCS::RID> before, mine;
        for (auto& [id, script] : detached.list()) before.push_back(id);
        verb(p.share, "PaintShare.Join", p.name + " " + host);
        verb(p.share, "PaintShare.Begin");
        wired("detach PaintProvider/scripts/paint_follow.etcs far=" + host + " share=" + p.name + "\n"
              "detach PaintProvider/scripts/paint_emit.etcs share=" + p.name + " far=" + host + "\n");
        for (auto& [id, script] : detached.list())
            if (std::find(before.begin(), before.end(), id) == before.end()) mine.push_back(id);
        return mine;
    };

    std::cout << "\n-- 1. a page is shared --\n";
    bob.brush("0, 0, 1, 1", 6);
    bob.drag(10, 200, 100, 200);
    check(bob.picture().at(50, 200) == BLUE, "bob draws on a page of their own first");
    ann.brush("1, 0, 0, 1", 6);
    ann.drag(10, 20, 100, 20);
    check(verb(ann.share, "PaintShare.Host", "ann") == "ok" && verb(ann.share, "PaintShare.Begin") == "ok" && ann.here() == "ann\n", "ann shares a page with a stroke on it");
    join(bob, "ann");
    join(cat, "ann");
    check(within([&] { return lines(ann.here()) == 3 && lines(bob.here()) == 3 && lines(cat.here()) == 3; }), "bob and cat come to it, and everybody sees three at the page");
    check(same(three), "...and it is the same page on all three");
    check(bob.picture().at(50, 20) == RED && bob.picture().at(50, 200) == WHITE, "...with ann's stroke on it, and not the one bob had made");

    std::cout << "\n-- 2. three draw at the same time --\n";
    bob.brush("0, 1, 0, 1", 5);
    cat.brush("0, 0, 1, 1", 7);
    {
        std::vector<std::thread> hands;
        for (int who = 0; who < 3; ++who)
            hands.emplace_back([&, who] { for (int i = 0; i < 12; ++i) three[who]->drag(20 + who * 100, 30 + i * 16, 90 + who * 100, 40 + i * 16, 10); });
        for (auto& t : hands) t.join();
    }
    check(same(three), "thirty-six strokes, each with their own brush, and the page is the same on all three, to the bit");
    {
        const Picture p = cat.picture();
        check(p.at(55, 35) == RED && p.at(155, 35) == GREEN && p.at(255, 35) == BLUE, "...everybody's strokes on it, in their own colours");
    }
    // Over each other, in one place.
    {
        std::vector<std::thread> hands;
        for (int who = 0; who < 3; ++who)
            hands.emplace_back([&, who] { for (int i = 0; i < 10; ++i) three[who]->drag(100 + who, 60 + i * 3, 200 - who * 5, 120 - i * 2, 6); });
        for (auto& t : hands) t.join();
    }
    check(same(three), "...and across each other in one place: whoever was later is on top, everywhere alike");

    check(on_screen(three), "...and everybody sees it");

    std::cout << "\n-- 3. taking back --\n";
    ann.brush("1, 0, 0, 1", 8);
    bob.brush("0, 1, 0, 1", 8);
    bob.drag(20, 226, 120, 226);
    check(same(three), "bob draws a line");
    ann.drag(60, 215, 60, 236);
    check(same(three) && ann.picture().at(60, 226) == RED, "ann draws across it");
    verb(bob.doc, "PaintDocument.Undo");
    check(same(three), "bob takes theirs back");
    {
        const Picture p = cat.picture();
        check(p.at(30, 226) == WHITE && p.at(110, 226) == WHITE, "...it is gone from every page");
        check(p.at(60, 226) == RED && p.at(60, 218) == RED, "...and what ann drew over it is still there");
    }
    verb(bob.doc, "PaintDocument.Redo");
    check(same(three) && cat.picture().at(30, 226) == GREEN && cat.picture().at(60, 226) == RED, "...and drawn again, it goes round ann's");
    verb(ann.doc, "PaintDocument.Undo");
    check(same(three) && cat.picture().at(60, 218) == WHITE, "ann's own step takes back ann's line and nobody else's");

    std::cout << "\n-- 4. what else changes a page --\n";
    bob.brush("0, 1, 0, 1", 8);
    bob.drag(130, 226, 190, 226);
    same(three);                             // there to be rubbed out
    verb(cat.tool, "PaintTool.SetTip", "erase");
    cat.drag(160, 215, 160, 236);
    verb(cat.tool, "PaintTool.SetTip", "stylus");
    cat.brush("0, 0, 1, 1", 20);
    cat.drag(210, 215, 230, 235);
    {
        const bool alike = same(three);
        const Picture p = ann.picture();
        check(alike && p.at(160, 226) == WHITE && p.at(135, 226) == GREEN, "cat rubs out a piece of bob's line, on every page");
        check(alike && p.at(220, 225) == BLUE && p.at(214, 231) == BLUE, "...and a stylus is as wide on every page");
    }
    verb(cat.doc, "PaintDocument.Undo"); verb(cat.doc, "PaintDocument.Undo"); verb(bob.doc, "PaintDocument.Undo");
    verb(cat.tool, "PaintTool.SetTip", "round");
    same(three);
    cat.brush("0, 0, 1, 1", 4, "rect");
    cat.drag(130, 150, 180, 190);
    check(same(three) && ann.picture().at(130, 170) == BLUE, "a rectangle lands where the button came up");
    bob.brush("0, 1, 0, 1", 4, "fill");
    bob.drag(150, 170, 150, 170, 1);
    check(same(three) && ann.picture().at(155, 170) == GREEN, "a fill inside it");
    cat.brush("0, 0, 1, 1", 4, "select");
    cat.drag(125, 145, 185, 195);
    same(three);                             // there to be picked up
    cat.brush("0, 0, 1, 1", 4, "move");
    cat.drag(150, 170, 180, 200, 5);
    check(same(three) && ann.picture().at(185, 200) == GREEN && ann.picture().at(135, 160) == WHITE, "a selection, picked up and put down somewhere else");
    verb(bob.doc, "PaintDocument.NewLayer");
    check(same(three), "bob adds a layer");
    bob.brush("0, 1, 0, 1", 12);
    bob.drag(240, 200, 300, 200);
    ann.brush("1, 0, 0, 1", 12);
    ann.drag(270, 180, 270, 220);
    check(same(three) && cat.picture().at(270, 200) == GREEN, "...and draws on it, over what ann then draws on the one below");
    bob.brush("0, 1, 0, 1", 3, "glyph");
    bob.drag(200, 10, 300, 40);
    check(same(three), "a text box");
    {
        // How its words look is said of the box that he has open, and so is where its corner goes.
        verb(bob.doc, "PaintDocument.SetTextBoxText", "1 one three");
        bool each = same(three);
        std::string was = ann.snapshot();
        const auto changed = [&] { const bool all = same(three); const std::string now = ann.snapshot(); return all && now != std::exchange(was, now); };
        verb(bob.doc, "PaintDocument.SetTextBoxColor", "0 1.0 0.0 0.0");
        each = each && changed();
        verb(bob.doc, "PaintDocument.StepTextBoxSize", "0 1");
        each = each && changed();
        check(each, "its colour and its size, on every page");
        bob.drag(296, 36, 296, 86);
        check(changed(), "and its corner dragged down");
        verb(bob.doc, "PaintDocument.RemoveTextBox", "0");
        check(changed(), "and it is gone from all of them");
        bob.drag(200, 10, 300, 40);
        check(same(three), "another one in its place");
    }
    {
        // What the keys and the view of one of them make of a gesture is the same for all.
        ETCS::Entity* keys = ETCS::spawn_entity("PaintProvider", "PaintRouter", env, loader);
        verb(keys, "PaintRouter.Create", "1");
        const auto held = [&](const char* key, int x0, int y0, int x1, int y1)
        { verb(keys, "PaintRouter.Key", key); cat.drag(x0, y0, x1, y1); verb(keys, "PaintRouter.ReleaseKey", key); };
        const char* CTRL = "341"; const char* ALT = "342";
        cat.brush("0, 0, 1, 1", 4, "rect");
        cat.drag(20, 150, 100, 190);
        cat.brush("0, 0, 1, 1", 4, "fill");
        cat.drag(60, 170, 60, 170, 1);
        cat.brush("0, 0, 1, 1", 4, "select");
        cat.drag(25, 155, 45, 185);
        held(CTRL, 75, 155, 95, 185);
        held(ALT, 80, 165, 90, 175);
        check(same(three), "cat selects a part, another with control, and takes a hole out with alt");
        verb(cat.doc, "PaintDocument.DeleteSelection");
        const Picture p = (same(three), ann.picture());
        check(p.at(35, 170) == WHITE && p.at(78, 170) == WHITE && p.at(85, 170) == BLUE && p.at(60, 170) == BLUE, "...and what is cut away is both, less the hole");
        verb(cat.doc, "PaintDocument.Undo");
        check(same(three) && ann.picture().at(35, 170) == BLUE, "...and comes back");
        cat.drag(60, 170, 60, 170, 1);

        // Two pixels at eight times the size are a drag, at one a slip.
        verb(cat.view, "PaintSurface.SetZoom", "8");
        cat.drag(480, 1360, 504, 1384, 4);
        verb(cat.doc, "PaintDocument.DeleteSelection");
        check(same(three) && ann.picture().at(61, 171) == WHITE && ann.picture().at(66, 176) == BLUE, "a small selection made close up is one everywhere");
        verb(cat.view, "PaintSurface.SetZoom", "1");
        cat.drag(60, 180, 62, 181, 2);
        verb(cat.doc, "PaintDocument.DeleteSelection");
        check(same(three) && ann.picture().at(61, 180) != WHITE, "...and a click that slipped is none anywhere");

        cat.brush("0, 0, 1, 1", 4, "select");
        cat.drag(25, 155, 45, 185);
        same(three);
        cat.brush("0, 0, 1, 1", 4, "move");
        cat.to(150, 100); same(three);
        const uint64_t before = cat.acts();
        cat.drag(150, 100, 160, 110);
        check(same(three) && cat.acts() - before <= 1, "the move tool beside it moves cat's view and nothing on the page");
        verb(cat.view, "PaintSurface.SetPan", "0, 0");
        verb(cat.doc, "PaintDocument.ClearSelection");
        verb(keys, "PaintRouter.Delete");
    }
    verb(ann.tool, "PaintTool.SetKind", "ruler");
    {
        const uint64_t before = (same(three), ann.acts());
        ann.drag(10, 10, 200, 200);
        verb(ann.view, "PaintSurface.PanBy", "40, 10");
        verb(ann.view, "PaintSurface.PanBy", "-40, -10");
        same(three);
        check(ann.acts() - before <= 1, "the ruler and a look elsewhere are nobody else's: no more than the change of tool crossed");
    }

    {
        // bob draws on a layer of their own, over what is there.
        verb(bob.doc, "PaintDocument.NewLayer");
        bob.brush("0, 1, 0, 1", 12);
        bob.drag(240, 200, 300, 200);
        same(three);
        const Pixel seen = cat.picture().at(270, 200), below = cat.picture().at(270, 185);
        const size_t had = layers_of(ann).size();
        verb(ann.doc, "PaintDocument.MergeLayer", std::to_string(layers_of(ann).back()) + ", 0");
        const bool alike = same(three);
        const Picture p = bob.picture();
        check(alike && p.at(270, 200) == seen && p.at(270, 185) == below && layers_of(ann).size() == had - 1, "ann makes bob's layer one with theirs: it looks the same, on every page");
        check(layers_of(bob).size() == had - 1 && layers_of(cat).size() == had - 1, "...and it is one layer now");
        bob.brush("0, 1, 0, 1", 6);
        bob.drag(240, 170, 300, 170);
        check(same(three) && ann.picture().at(250, 170) == GREEN, "...on which bob draws on");
        verb(bob.doc, "PaintDocument.Undo");
        check(same(three) && ann.picture().at(250, 170) != GREEN && ann.picture().at(270, 200) == seen, "...and takes back only that");
    }

    std::cout << "\n-- 5. somebody comes later --\n";
    ann.brush("1, 0, 0, 1", 6);
    ann.to(20, 60); ann.down(); ann.to(40, 80);
    const uint64_t acts = ann.acts();
    join(dan, "ann");
    check(within([&] { return lines(dan.here()) == 4; }) && acts > 100, "dan comes after " + std::to_string(acts) + " acts, in the middle of a stroke of ann's");
    ann.to(60, 60); ann.up();
    check(same(four), "...the stroke ends, and all four have the same page");
    dan.brush("0, 0, 1, 1", 9);
    dan.drag(20, 100, 60, 130);
    check(same(four) && ann.picture().at(40, 115) == BLUE, "...and dan draws on it like the others");
    verb(bob.doc, "PaintDocument.Undo");
    check(same(four), "...bob's step back, made before dan came, is the same for dan");

    std::cout << "\n-- 6. somebody goes in the middle of a stroke --\n";
    cat.brush("0, 0, 1, 1", 6);
    cat.to(220, 60); cat.down(); cat.to(240, 90);
    check(same(four), "cat is drawing");
    verb(cat.share, "PaintShare.Leave");
    const std::vector<Person*> rest{ &ann, &bob, &dan };
    check(within([&] { return lines(ann.here()) == 3; }), "cat leaves without letting go");
    ann.drag(200, 100, 240, 100);
    dan.drag(210, 110, 250, 110);
    check(same(rest), "the others draw on, and have the same page");
    check(ann.picture().at(230, 75) == BLUE && cat.picture().at(230, 75) == BLUE, "...with what cat had drawn, on theirs and on cat's own copy");
    {
        const uint64_t before = ann.acts();
        cat.to(10, 10); cat.up();
        cat.drag(110, 6, 190, 6);
        check(cat.picture().at(150, 6) == BLUE && ann.acts() == before && ann.picture().at(150, 6) == WHITE, "cat draws on alone, on a page that is cat's now");
    }

    std::cout << "\n-- 7. a copy that is another one --\n";
    {
        // Behind the share's back: a raster made again, on bob's copy alone.
        std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
        bob.doc->getTypedChildren(kids);
        for (const auto& [tag, at] : kids)
            if (tag == ETCS::Buffer("PaintLayer")) verb(bob.doc->getTypedChild(tag, at), "PaintLayer.Create", "8, 8");
        ann.drag(20, 180, 60, 180);
        check(same(rest), "bob's copy is broken on purpose, finds out at the next stroke, and has the page again");
        dan.drag(20, 170, 60, 170);
        check(same(rest) && bob.picture().at(40, 170) == BLUE, "...and goes on from there");
    }

    std::cout << "\n-- 8. another page, and a picture --\n";
    verb(dan.pages, "PaintPages.NewAt", "200, 100");
    verb(dan.pages, "PaintPages.New");
    check(same(rest) && ann.picture().at(40, 170) == WHITE, "dan turns to a new page, and it is everybody's");
    dan.brush("0, 0, 1, 1", 9);
    dan.drag(20, 50, 60, 50);
    check(same(rest) && ann.picture().at(40, 50) == BLUE, "...to draw on");
    dan.brush("0, 0, 1, 1", 3, "select");
    dan.drag(10, 40, 70, 60);
    same(rest);
    dan.brush("0, 0, 1, 1", 3, "move");
    dan.to(40, 50); dan.down(); dan.to(40, 70);
    check(same(rest), "...and dan picks some of it up, and doesn't put it down");
    verb(ann.pages, "PaintPages.Prev");
    check(same(rest) && bob.picture().at(40, 170) == BLUE, "ann turns back: the page before was kept, and is everybody's again");
    dan.up();
    verb(ann.pages, "PaintPages.Next");
    check(same(rest) && bob.picture().at(40, 70) == BLUE, "...and the one ann left has what dan was carrying");
    verb(ann.pages, "PaintPages.Prev");
    dan.brush("0, 0, 1, 1", 9);
    {
        const std::string path = TMP + "picture.ppm";
        std::ofstream out(path, std::ios::binary);
        out << "P6\n40 30\n255\n";
        for (int i = 0; i < 40 * 30; ++i) { const char px[3] = { static_cast<char>(i * 7), static_cast<char>(i * 13), static_cast<char>(i / 5) }; out.write(px, 3); }
        out.close();
        verb(bob.doc, "PaintDocument.ImportImage", path);
        std::remove(path.c_str());
        check(same(rest), "a picture bob brings in is on every page");
        const Pixel p = dan.picture().at(5, 5);
        check(p == Pixel{ (205 * 7) & 255, (205 * 13) & 255, 41, 255 }, "...to the pixel, from bob's bytes alone");
    }
    check(same(rest), "...nobody's tool is left holding anything");
    verb(ann.doc, "PaintDocument.Resize", "400, 260, 0");
    check(same(rest) && dan.picture().w == 400, "ann makes the page bigger");

    std::cout << "\n-- 9. over links --\n";
    verb(ann.share, "PaintShare.Leave");
    check(within([&] { return bob.here().empty() && dan.here().empty(); }), "ann stops sharing: everybody has a page of their own, as it was");
    {
        const std::string was = dan.snapshot().substr(2);
        bob.brush("0, 1, 0, 1", 6);
        bob.drag(300, 200, 380, 200);
        check(dan.snapshot().substr(2) == was && bob.picture().at(340, 200) == GREEN, "...that nobody else draws on");
    }
    for (int i = 0; i < 2500 && !detached.all_finished(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    check(detached.all_finished(), "...and the streams have ended");
    detached.join_all();

    verb(ann.share, "PaintShare.Host", "ann");
    verb(bob.share, "PaintShare.Join", "bob ann");
    verb(cat.share, "PaintShare.Join", "bob ann");   // two of one name
    for (Person* p : three) verb(p->share, "PaintShare.Begin");
    const std::string door = TMP + rid(ann.share) + ".sock";
    std::string text = "spawn NetworkProvider::Room room\nroom.Publish(game @ann Inputs Take)\nroom.ListenLocal(" + door + ")\n";
    for (const std::string g : { "bob", "cat" })
        text += "spawn NetworkProvider::Peer peer_" + g + "\npeer_" + g + ".SetName(" + g + ")\npeer_" + g + ".Open(unix:" + door + ")\n"
                "spawn PaintProvider::PaintShare far_" + g + "\nfar_" + g + ".spawn(NetworkProvider::Remote r" + g + ")\nr" + g + ".Bind(game @peer_" + g + ")\n"
                "detach PaintProvider/scripts/paint_follow.etcs far=far_" + g + " share=" + g + "\n"
                "detach PaintProvider/scripts/paint_emit.etcs share=" + g + " far=far_" + g + "\n";
    auto names = wired(text);
    check(!names.empty(), "a room, two links into it, and ann's page at the far end of each");
    check(within([&] { return lines(ann.here()) == 3 && lines(bob.here()) == 3 && lines(cat.here()) == 3; }) && ann.here().find("bob.2") != std::string::npos,
          "both come over their links; the second of one name is told apart");
    {
        std::vector<std::thread> hands;
        for (int who = 0; who < 3; ++who)
            hands.emplace_back([&, who] { three[who]->brush(who == 0 ? "1, 0, 0, 1" : who == 1 ? "0, 1, 0, 1" : "0, 0, 1, 1", 5);
                                          for (int i = 0; i < 10; ++i) three[who]->drag(20 + who * 60, 40 + i * 9, 240 - who * 30, 150 - i * 7, 8); });
        for (auto& t : hands) t.join();
    }
    check(same(three), "all three draw at the same time over their links, and have the same page");
    cat.to(300, 30); cat.down(); cat.to(340, 60);
    same(three);
    if (ETCS::Entity* peer = ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), names["peer_cat"].rid)) verb(peer, "Peer.Close");
    check(within([&] { return lines(ann.here()) == 2 && cat.here().empty(); }), "a link lost in the middle of a stroke: cat is gone from the page, and has it alone");
    ann.drag(300, 100, 380, 100);
    check(same({ &ann, &bob }), "...the others go on");
    verb(ann.share, "PaintShare.Leave");
    check(within([&] { return bob.here().empty(); }), "the host stops, and bob has it alone as well");
    for (int i = 0; i < 2500 && !detached.all_finished(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    check(detached.all_finished(), "...and every stream has ended");
    for (auto& [id, script] : detached.list()) detached.interrupt(id);
    detached.join_all();
    if (ETCS::Entity* room = ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), names["room"].rid)) verb(room, "Room.Delete");

    for (Person& p : people) verb(p.share, "PaintShare.Delete");
    verb(feed, "PaintFeed.Delete");
    shows.join();
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
