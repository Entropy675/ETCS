// PaintPageTesterLoader.cc -- Paint's page as its own boot script lays it out,
// pressed where a hand would press it.
//
//   ./Run_PaintPageTesterLoader [picture.ppm [carrying.ppm]]
//
// The script that runs is www/boot_paint_panels.etcs itself, less what needs a
// window, a graphics card, a link or a store: a compositor stands in for the
// window. So a control that the script draws and never binds, binds to a verb
// that is not there, or puts under another one, fails here. Every press goes in
// at the router, at the middle of the node that is drawn.
//
// With a path, the page as it ends up is written there, and with a second one the
// page while a layer is being carried.

#include "../ETCS.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const std::string& what)
{
    ok ? ++g_pass : ++g_fail;
    std::cout << (ok ? "  ok    " : "  FAIL  ") << what << "\n";
}

static std::string rid(ETCS::Entity* e) { return std::to_string(e->getRID()); }

struct Box { int x = 0, y = 0, w = 0, h = 0; };

// Where a node is, on the page.
static Box box_of(ETCS::Entity* e)
{
    Box b;
    for (ETCS::Entity* at = e; at; at = at->getParent())
    {
        void* v = at->getInterfacePointer(ETCS::Buffer("View"));
        if (!v) break;
        const View_* view = static_cast<View_*>(v);
        b.x += static_cast<int>(view->Pose().x.ToInt());
        b.y += static_cast<int>(view->Pose().y.ToInt());
        if (at == e) { b.w = static_cast<int>(view->Lens().width); b.h = static_cast<int>(view->Lens().height); }
    }
    return b;
}
static bool hidden(ETCS::Entity* e)
{
    for (ETCS::Entity* at = e; at; at = at->getParent())
    {
        void* d = at->getInterfacePointer(ETCS::Buffer("Drawable"));
        if (d && static_cast<Drawable_*>(d)->Hidden()) return true;
    }
    return false;
}

// A document's layers as its Record has them, bottom first.
struct LayerSaid { std::string name; int order = 0; bool active = false; };
static std::vector<LayerSaid> layers_of(ETCS::Entity* doc)
{
    ETCS::EnvironmentState st;
    if (Record_* r = etcs_record_of(doc)) r->Snapshot(st);
    std::map<ETCS::RID, LayerSaid> all;
    ETCS::RID active = 0;
    for (const ETCS::EnvironmentValue& v : st.values)
    {
        const std::string type = v.type.c_str(), name = v.name.c_str(), said(v.value.begin(), v.value.end());
        if (type == "PaintProvider:PaintDocument" && name == "active" && said.size() == sizeof active) std::memcpy(&active, said.data(), sizeof active);
        if (type != "PaintProvider:PaintLayer") continue;
        if (name == "name") all[v.rid].name = said;
        if (name == "order" && said.size() == sizeof(int)) std::memcpy(&all[v.rid].order, said.data(), sizeof(int));
    }
    std::vector<LayerSaid> out;
    for (auto& [rid, one] : all) { one.active = rid == active; out.push_back(one); }
    std::sort(out.begin(), out.end(), [](const LayerSaid& a, const LayerSaid& b) { return a.order < b.order; });
    return out;
}

static std::string read_file(const std::string& path)
{
    std::ifstream in(path);
    std::ostringstream all;
    all << in.rdbuf();
    return all.str();
}
static bool letter(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// `text` with every word `from` as `to`.
static std::string renamed(const std::string& text, const std::string& from, const std::string& to)
{
    std::string out;
    for (size_t at = 0; at < text.size(); )
    {
        size_t end = at;
        while (end < text.size() && letter(text[end])) ++end;
        if (end == at) { out += text[at++]; continue; }
        const std::string word = text.substr(at, end - at);
        const bool given = end < text.size() && text[end] == '=';     // a run line's name for it, in the other script
        out += word == from && !given ? to : word;
        at = end;
    }
    return out;
}

// The boot script, without what a loader has no window, card, link or store for,
// and with the scripts it runs written out in their place, so that this holds a
// name for each of their nodes too. A script's own names are its own: one that
// the page uses and only a script it runs has made goes into `strangers`.
static std::string page_script(const std::string& path, std::string& strangers)
{
    std::istringstream in(read_file(path));
    std::ostringstream out;
    std::set<std::string> names{ "main" };   // what the page itself has made
    for (std::string line; std::getline(in, line); )
    {
        if (line.empty() || line[0] == '#') continue;
        bool out_of_reach = false;
        for (const char* what : { "spawn RenderProvider::Instance", "gpu.", "main.Create(", "main.ProduceEvents", "main.spawn(RenderProvider::Surface",
                                  "view.", "sheet_root.spawn(RenderProvider::Device", "sheet_dev.", "spawn NetworkProvider::", "spawn ShellProvider::",
                                  "spawn DatabaseProvider::", "sh.", "db.", "detach " })
            if (line.compare(0, std::string(what).size(), what) == 0) out_of_reach = true;
        if (line.find("WindowProvider::Window main") != std::string::npos)
        { out << "spawn RenderProvider::CompositeDrawable2D main\nmain.Create(1024, 768)\n"; continue; }
        if (out_of_reach) continue;

        for (size_t at = line.find('@'); at != std::string::npos; at = line.find('@', at + 1))
        {
            size_t end = at + 1;
            while (end < line.size() && letter(line[end])) ++end;
            const std::string name = line.substr(at + 1, end - at - 1);
            if (!names.count(name)) strangers += name + " ";
        }
        const size_t spawned = line.find("spawn");
        if (spawned != std::string::npos)
        {
            size_t end = line.find_last_not_of(" )"), at = end;
            while (at > 0 && letter(line[at])) --at;
            names.insert(line.substr(at + 1, end - at));
        }
        if (line.compare(0, 4, "run ") != 0) { out << line << "\n"; continue; }

        std::istringstream words(line.substr(4));
        std::string script, given;
        words >> script;
        std::string text = read_file(ETCS::get_ace_root() + "/modules/" + script);
        for (; words >> given; )
        {
            const size_t is = given.find('=');
            text = renamed(text, given.substr(0, is), given.substr(is + 1));
        }
        std::istringstream lines(text);
        for (std::string one; std::getline(lines, one); )
        {
            if (one.empty() || one[0] == '#' || one.compare(0, 9, "requires ") == 0) continue;
            // A script beside this one is named from its folder.
            if (one.compare(0, 4, "run ") == 0 && one.find('/') == std::string::npos)
                one = "run " + script.substr(0, script.rfind('/') + 1) + one.substr(4);
            out << one << "\n";
        }
    }
    return out.str();
}

int main(int argc, char** argv)
{
    WIRE_CONTEXT();
    std::cout << "=== Paint's page, pressed ===\n";

    ETCS::ExecutionContext page(&root, &ctx);
    {
        std::string strangers;
        std::istringstream in(page_script(ETCS::get_ace_root() + "/modules/PaintProvider/scripts/www/boot_paint_panels.etcs", strangers));
        check(strangers.empty(), "every name the boot script uses is one it has" + (strangers.empty() ? "" : ", but for " + strangers));
        check(ETCS::run_script(in, ETCS::get_ace_root() + "/modules/paint_page.etcs", page), "the boot script runs to its end");
    }
    auto node = [&](const std::string& name) -> ETCS::Entity*
    {
        const auto it = page.names.find(name);
        ETCS::Entity* e = it == page.names.end() ? nullptr : ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), it->second.rid);
        if (!e) { std::cout << "        (no " << name << " on the page)\n"; ++g_fail; }
        return e;
    };
    auto verb = [&](const std::string& name, const std::string& action, const std::string& args = "")
    {
        ETCS::Buffer io(args.c_str());
        if (ETCS::Entity* e = node(name)) e->call((e->getSourceTag().toString() + "." + action).c_str(), io, ctx);
        return io.toString();
    };
    ETCS::Entity* screen = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
    ETCS::Entity* probe  = ETCS::spawn_entity("ProbeProvider", "PixelProbe", env, loader);
    ETCS::Entity* feed   = ETCS::spawn_entity("PaintProvider", "PaintFeed", env, loader);
    ETCS::Entity* sheet  = node("sheet_root");
    if (!screen || !probe || !feed || !sheet) { std::cout << "FAILED (the page did not come up)\n"; return 1; }
    screen->call("ImageSurface.Create", "1024 768", ctx);

    auto to    = [&](int x, int y) { verb("router", "Pointer", std::to_string(x) + " " + std::to_string(y)); };
    auto over  = [&](const std::string& name) { if (ETCS::Entity* e = node(name)) { const Box b = box_of(e); to(b.x + b.w / 2, b.y + b.h / 2); } };
    auto press = [&](const std::string& name) { over(name); verb("router", "Press"); verb("router", "Release"); };
    auto drag  = [&](std::vector<std::pair<int, int>> path)
    {
        to(path.front().first, path.front().second);
        verb("router", "Press");
        for (const auto& at : path) to(at.first, at.second);
        verb("router", "Release");
    };
    // The page as it is now, to the probe.
    auto look = [&]
    {
        sheet->call(feed, ETCS::Buffer("PaintFeed.ProducePixels"), ETCS::Buffer("CompositeDrawable2D.ConsumePixels"), ETCS::Buffer("once"), ctx);
        screen->call("ImageSurface.Clear", "0.13 0.13 0.15 1.0", ctx);
        sheet->call("CompositeDrawable2D.Draw", rid(screen).c_str(), ctx);
        probe->call(screen, ETCS::Buffer("ImageSurface.ProducePixels"), ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
    };
    auto pixel = [&](int x, int y) -> std::string
    {
        ETCS::Buffer io((rid(screen) + " " + std::to_string(x) + " " + std::to_string(y)).c_str());
        probe->call("PixelProbe.At", io, ctx);
        return io.toString();
    };

    // How many pixels of a box have the colour.
    auto count = [&](int x0, int y0, int x1, int y1, const std::string& rgba)
    {
        int n = 0;
        for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) n += pixel(x, y) == rgba;
        return n;
    };

    auto picture = [&](const char* path)
    {
        std::ofstream out(path, std::ios::binary);
        out << "P6\n1024 768\n255\n";
        for (int y = 0; y < 768; ++y) for (int x = 0; x < 1024; ++x)
        {
            int c[3] = { 0, 0, 0 };
            std::istringstream in(pixel(x, y));
            in >> c[0] >> c[1] >> c[2];
            for (int one : c) out.put(static_cast<char>(one));
        }
    };
    const std::string PAPER = "255 255 255 255", RED = "217 46 56 255";

    // ── a picture brought in ─────────────────────────────────────────────────
    std::cout << "\n-- a picture brought in --\n";
    {
        const std::string file = "/tmp/harbour_at_noon_" + std::to_string(getpid()) + ".pam";
        std::ofstream(file, std::ios::binary) << "P7\nWIDTH 2\nHEIGHT 2\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n"
                                              << "\x01\x02\x03\xff\x01\x02\x03\xff\x01\x02\x03\xff\x01\x02\x03\xff";
        check(hidden(node("import_pane")), "the prompt is away until a file comes");
        verb("menu", "OfferImport", file);
        std::remove(file.c_str());
        const int letters = static_cast<int>(file.size()) - 5 - 4;      // no /tmp/, no .pam
        check(!hidden(node("import_pane")), "then it is there");
        check(box_of(node("import_name")).w == letters * 6 - 1, "with the file's name on it (" + std::to_string(box_of(node("import_name")).w) + " wide)");
        press("import_layer");
        check(hidden(node("import_pane")), "and gone once it is answered");
    }

    // ── the bar ──────────────────────────────────────────────────────────────
    std::cout << "\n-- the bar --\n";
    {
        press("tool_brush"); press("size_16"); press("swatch_red");
        drag({ { 200, 200 }, { 300, 200 } });
        look();
        check(count(250, 180, 250, 220, RED) == 16, "a 16 pixel brush, from its own button, is 16 wide (" + std::to_string(count(250, 180, 250, 220, RED)) + ")");
        press("size_1");
        drag({ { 200, 240 }, { 300, 240 } });
        look();
        check(count(250, 230, 250, 250, RED) == 1, "and a 1 pixel one is 1 wide");
        press("undo_btn"); press("undo_word");
        look();
        check(count(250, 180, 250, 250, RED) == 0, "two presses of undo take both back");
        press("redo_btn");
        look();
        check(count(250, 180, 250, 250, RED) == 16, "and one of redo puts the first there again");

        // The tip, by the arrow on the brush's slice.
        press("size_16"); press("mode_arrow_brush");               // stylus
        drag({ { 200, 300 }, { 300, 400 } });                      // across its slant
        drag({ { 400, 400 }, { 500, 300 } });                      // along it
        look();
        const int across = count(230, 350, 270, 350, RED), along = count(430, 350, 470, 350, RED);
        check(across >= 18 && along <= 8 && along >= 3, "a stylus draws thick across its slant and thin along it ("
              + std::to_string(across) + ", " + std::to_string(along) + " in a row)");
        int gaps = 0;
        for (int i = 0; i < 80; ++i) gaps += pixel(210 + i, 310 + i) != RED || pixel(211 + i, 310 + i) != RED;
        check(gaps == 0, "with no gap in it");
        press("mode_arrow_brush");                                 // erase
        drag({ { 250, 190 }, { 250, 215 } });
        look();
        check(pixel(250, 200) == PAPER && pixel(230, 200) == RED, "an eraser takes the ink away and not the paper");
        press("undo_btn");
        look();
        check(pixel(250, 200) == RED, "and undo brings it back");
        press("mode_arrow_brush");                                 // round again
        drag({ { 600, 200 }, { 650, 200 } });
        look();
        check(pixel(625, 200) == RED, "the third press is the round one");
    }

    // ── hints ────────────────────────────────────────────────────────────────
    std::cout << "\n-- hints --\n";
    {
        ETCS::Entity* hint = node("hint");
        to(400, 300);
        check(hint && hidden(hint), "none over the picture");
        for (const char* name : { "tool_brush", "mode_arrow_brush", "tool_glyph", "alpha_plus", "undo_word", "size_64_word", "gear", "swatch_ink", "layers_fold_mark" })
        {
            over(name);
            ETCS::Entity* e = node(name);
            if (!hint || !e) continue;
            const Box h = box_of(hint), c = box_of(e);
            check(!hidden(hint) && h.w > 40 && h.x >= 0 && h.y >= 0 && h.x + h.w <= 1024 && h.y + h.h <= 768
                  && (h.y + h.h <= c.y || h.y >= c.y + c.h), std::string("one beside ") + name + ", inside the page");
        }
        to(400, 300);
        check(hint && hidden(hint), "and none again");
        // A control looks as it did once the pointer is off it.
        std::string before, after;
        for (const char* name : { "mode_arrow_brush", "zoom_in", "undo_btn" }) for (std::string* to_look : { &before, &after })
        {
            const Box b = box_of(node(name));
            if (to_look == &after) { over(name); to(400, 300); }
            look();
            *to_look += pixel(b.x + b.w / 2, b.y + b.h - 2) + " ";
        }
        check(before == after, "a control the pointer has been on looks as it did (" + before + (before == after ? "" : "| " + after) + ")");
    }

    // ── the layer window ─────────────────────────────────────────────────────
    std::cout << "\n-- the layer window --\n";
    {
        // The stack as the document says it, top first, with the active one marked.
        auto stack = [&]() -> std::string
        {
            std::vector<LayerSaid> all = layers_of(node("doc"));
            std::string out;
            for (size_t i = all.size(); i-- > 0; ) out += all[i].name + (i ? " " : "");
            return out;
        };
        ETCS::Entity* window = node("layers_pane");
        auto row   = [&](int i, int x) { const Box w = box_of(window); return std::pair<int, int>{ w.x + 4 + x, w.y + 26 + 28 * i + 13 }; };
        auto down  = [&](std::pair<int, int> at) { to(at.first, at.second); verb("router", "Press"); };
        auto click = [&](std::pair<int, int> at) { down(at); verb("router", "Release"); };
        auto type  = [&](const std::string& text) { for (char c : text) verb("router", "Key", c == '\b' ? "259" : std::to_string(std::toupper(c))); };
        constexpr int EYE = 11, NAME = 60, BODY = 150, MERGE = 200, GONE = 220;

        click(row(0, GONE));                                       // the picture brought in above
        check(stack() == "Ink Paper", "the picture's layer goes by its cross: " + stack());
        press("layers_add"); press("layers_add_word");
        click(row(0, NAME)); type("\b\b\b\b\b\b\b\btop"); to(500, 500); verb("router", "Press"); verb("router", "Release");
        check(stack().compare(0, 4, "top ") == 0, "a name typed stands after a press somewhere else: " + stack());
        verb("router", "Key", std::to_string('Q'));
        check(stack().compare(0, 4, "top ") == 0 && stack().find('q') == std::string::npos, "and a key after that is not the name's");
        click(row(1, NAME)); type("\b\b\b\b\b\b\b\bmid"); verb("router", "Key", "257");
        check(stack() == "top mid Ink Paper", "Enter keeps one too: " + stack());

        // Carried.
        ETCS::Entity* ghost = node("layers_ghost"); ETCS::Entity* line = node("drop_line");
        check(ghost && line && hidden(ghost) && hidden(line), "nothing is carried yet");
        down(row(0, BODY));
        to(row(0, BODY).first + 2, row(0, BODY).second + 1);
        check(ghost && hidden(ghost), "a slip of two pixels carries nothing");
        to(row(1, BODY).first, row(1, BODY).second); to(row(2, BODY).first, row(2, BODY).second + 3);
        look();
        if (argc > 2) picture(argv[2]);
        const Box g = ghost ? box_of(ghost) : Box(), l = line ? box_of(line) : Box();
        check(ghost && !hidden(ghost) && std::abs(g.y + g.h / 2 - row(2, BODY).second) <= 3, "the row is under the pointer as it is carried");
        check(line && !hidden(line) && l.y == row(2, 0).second + 13, "and a line is under the row it would take the place of");
        verb("router", "Release");
        check(stack() == "mid Ink top Paper", "let go, it is there: " + stack());
        check(ghost && line && hidden(ghost) && hidden(line), "and the ghost and the line are away");
        down(row(2, NAME)); to(row(1, BODY).first, row(1, BODY).second); to(row(0, BODY).first, row(0, BODY).second); verb("router", "Release");
        check(stack() == "top mid Ink Paper", "back up again, by its name: " + stack());
        down(row(0, BODY)); to(row(1, BODY).first, row(1, BODY).second); to(400, 600); verb("router", "Release");
        check(stack() == "top mid Ink Paper", "let go outside the window it stays: " + stack());

        // Merged. The page looks as it did.
        click(row(1, BODY));
        press("tool_brush"); press("size_32"); press("swatch_blue");
        drag({ { 500, 450 }, { 600, 450 } });
        click(row(0, BODY));
        press("swatch_red"); press("size_8");
        drag({ { 500, 450 }, { 600, 450 } });
        look();
        const std::string mid = pixel(550, 450), edge = pixel(550, 438), old = pixel(250, 200);
        check(mid == RED && edge != RED && edge != PAPER, "a red line over a blue one, on two layers");
        to(row(0, MERGE).first, row(0, MERGE).second + 6); verb("router", "Press"); verb("router", "Release");
        look();
        check(pixel(550, 450) == mid && pixel(550, 438) == edge && pixel(250, 200) == old, "nothing to see of a merge");
        check(stack() == "mid Ink Paper", "top went into mid: " + stack());
        to(row(1, MERGE).first, row(1, MERGE).second - 6); verb("router", "Press"); verb("router", "Release");
        look();
        check(stack() == "mid Paper" && pixel(550, 450) == mid && pixel(250, 200) == old, "and Ink into mid, by the arrow up: " + stack());
        click(row(0, EYE));
        to(row(0, MERGE).first, row(0, MERGE).second + 6); verb("router", "Press"); verb("router", "Release");
        check(stack() == "mid Paper", "one that is hidden stays as it is: " + stack());
        click(row(0, EYE));

        // Folded.
        press("layers_fold"); look();
        check(box_of(window).h == 22, "folded, the window is its title bar (" + std::to_string(box_of(window).h) + ")");
        check(pixel(row(0, BODY).first, row(0, BODY).second) == PAPER, "and the picture shows where the rows were");
        press("layers_fold_mark"); look();
        check(box_of(window).h == 224, "and open again");

        // The window's title has the pointer until the button is up.
        const Box was = box_of(window);
        down({ was.x + 60, was.y + 10 });
        to(500, 200); to(300, -40); to(1200, 300); to(360, 210);
        verb("router", "Release");
        const Box now = box_of(window);
        check(now.x == 300 && now.y == 200, "dragged off the page and back, the window is where the hand is (" + std::to_string(now.x) + ", " + std::to_string(now.y) + ")");
        to(700, 500);
        check(box_of(window).x == 300, "and stays there once it is let go");
        down({ 360, 210 }); to(was.x + 60, was.y + 10); verb("router", "Release");
        // So has a stroke.
        press("tool_brush"); press("size_8");
        drag({ { 700, 400 }, { 760, 400 }, { 1100, 400 } });
        to(700, 550); to(760, 550);
        look();
        check(pixel(730, 400) == RED && pixel(730, 550) == PAPER && pixel(730, 475) == PAPER, "a stroke let go off the page is over");

        // More layers than rows.
        for (int i = 0; i < 8; ++i) press("layers_add");
        check(layers_of(node("doc")).size() == 10, "ten layers in a window of seven rows");
        to(row(3, BODY).first, row(3, BODY).second);
        verb("layers", "Scroll", "3");
        to(row(6, NAME).first, row(6, NAME).second);
        check(!hidden(node("hint")), "a row's name has a hint");
        click(row(6, BODY));
        check(layers_of(node("doc")).front().active, "scrolled to the end, the last row is the page's ground");
        verb("layers", "Scroll", "-9");
    }

    // ── words ────────────────────────────────────────────────────────────────
    std::cout << "\n-- words --\n";
    {
        const std::string INK = "26 26 31 255", BLUE = "51 107 204 255";
        const auto key  = [&](int code) { verb("router", "Key", std::to_string(code)); };
        const auto type = [&](const std::string& s) { for (char c : s) key(std::toupper(static_cast<unsigned char>(c))); };
        // The rows and columns of a box that have the colour: where the words are.
        const auto inked = [&](int x0, int y0, int x1, int y1, const std::string& rgba)
        {
            int l = 9999, t = 9999, r = -1, b = -1;
            for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) if (pixel(x, y) == rgba) { l = std::min(l, x); r = std::max(r, x); t = std::min(t, y); b = std::max(b, y); }
            return std::array<int, 4>{ l, t, r, b };
        };
        const auto said = [](const std::array<int, 4>& a) { return std::to_string(a[0]) + " " + std::to_string(a[1]) + " " + std::to_string(a[2]) + " " + std::to_string(a[3]); };
        press("swatch_ink"); press("tool_glyph");
        check(hidden(node("text_pane")), "no text bar without a box");
        // 100 wide: 92 for the words, eight letters of 12.
        drag({ { 200, 100 }, { 300, 180 } });
        type("one three");
        look();
        const Box bar = box_of(node("text_pane"));
        check(!hidden(node("text_pane")) && bar.x == 200 && bar.y + bar.h <= 100 && bar.y + bar.h >= 90, "a box that is open has its bar over it");
        auto at = inked(202, 102, 288, 168, INK);
        check(at[0] >= 204 && at[0] <= 206 && at[1] >= 104 && at[1] <= 108 && at[3] >= 130 && at[3] <= 140, "nine letters are two lines, from the top left (" + said(at) + ")");
        key(257); type("a");
        look();
        at = inked(202, 145, 288, 168, INK);
        check(at[3] > 0, "Enter begins another (" + said(at) + ")");

        // By its corner, to one line and room under it.
        drag({ { 296, 176 }, { 396, 146 } });
        look();
        at = inked(202, 102, 396, 122, INK);
        check(at[2] >= 304, "a corner dragged out has the words on one line (" + said(at) + ")");
        press("text_larger"); press("text_blue"); key(259);
        look();
        at = inked(202, 102, 396, 128, BLUE);
        check(at[3] - at[1] >= 20 && inked(202, 102, 390, 140, INK)[2] < 0, "larger letters, and blue ones (" + said(at) + ")");
        if (argc > 3) picture(argv[3]);
        press("text_smaller_sign");
        look();
        const auto plain = inked(202, 102, 396, 128, BLUE);

        // Half as large, the same words on the same line.
        verb("canvas", "SetZoom", "0.5");
        look();
        const auto half = inked(36, 36, 400, 90, BLUE);
        check(half[2] - half[0] <= (plain[2] - plain[0]) / 2 + 2 && half[2] - half[0] >= (plain[2] - plain[0]) / 2 - 2, "at half the zoom the words are half as wide (" + said(plain) + ", " + said(half) + ")");
        verb("canvas", "SetZoom", "1.0");

        // Carried by its middle; the bar goes along.
        drag({ { 300, 130 }, { 300, 330 } });
        check(box_of(node("text_pane")).y == bar.y + 200, "carried, its bar goes along");
        press("text_done");
        check(hidden(node("text_pane")), "done, and the bar is away");
        look();
        check(inked(202, 302, 396, 328, BLUE)[2] > 0, "the words stay");
        press("tool_glyph");
        to(300, 330); verb("router", "Press"); verb("router", "Release");
        check(!hidden(node("text_pane")), "a press on them opens the box again");
        press("text_away");
        look();
        check(hidden(node("text_pane")) && inked(202, 302, 396, 328, BLUE)[2] < 0, "and x takes it away");
        press("tool_brush");
    }

    // ── the pages ────────────────────────────────────────────────────────────
    std::cout << "\n-- the pages --\n";
    {
        enum Part { PICTURE = 18, WORDS = 60, CROSS = 172 };
        const auto place = [&](int row, int part) { const Box b = box_of(node("menu_page_" + std::to_string(row))); return std::pair<int, int>{ b.x + part, b.y + 13 }; };
        const auto click = [&](std::pair<int, int> at) { to(at.first, at.second); verb("router", "Press"); verb("router", "Release"); };
        const auto key   = [&](int code) { verb("router", "Key", std::to_string(code)); };
        // How many pixels of a row's part are not what the row is made of.
        const auto marks = [&](int row, int from, int wide)
        {
            const Box b = box_of(node("menu_page_" + std::to_string(row)));
            const std::string ground = pixel(b.x + 160, b.y + 2);
            int n = 0;
            for (int y = b.y + 2; y < b.y + 24; ++y) for (int x = b.x + from; x < b.x + from + wide; ++x) n += pixel(x, y) != ground;
            return n;
        };
        // What the picture in a row has that is neither paper nor the checker under it.
        const auto coloured = [&](int row)
        {
            const Box b = box_of(node("menu_page_" + std::to_string(row)));
            int n = 0;
            for (int y = b.y + 1; y < b.y + 25; ++y) for (int x = b.x + 2; x < b.x + 34; ++x)
            { int c[3] = { 0, 0, 0 }; std::istringstream in(pixel(x, y)); in >> c[0] >> c[1] >> c[2]; n += std::abs(c[0] - c[2]) > 8; }
            return n;
        };
        const auto away = [&] { to(900, 600); look(); };       // no hint over the rows
        away();
        const std::string old = pixel(550, 450);
        press("gear"); away();
        check(marks(0, 40, 118) == 0 && marks(0, 164, 16) == 0, "no page is put away yet, and the rows are empty");
        press("menu_new"); away();
        check(pixel(550, 450) == PAPER && marks(0, 40, 118) > 0 && marks(1, 40, 118) > 0 && marks(2, 40, 118) == 0, "a new page, and two rows");
        check(coloured(0) == 0 && coloured(1) > 3, "the older one's picture has its colours, the new one's none (" + std::to_string(coloured(1)) + ")");
        click(place(1, PICTURE)); away();
        check(pixel(550, 450) == old, "a press on the picture goes back to it");

        // Its name.
        const int before = marks(1, 40, 118);
        click(place(1, WORDS)); away();
        const int open = marks(1, 40, 118);
        if (argc > 4) picture(argv[4]);
        for (int i = 0; i < 12; ++i) key(259);
        for (char c : std::string("SEA")) key(c);
        away();
        check(open != before && marks(1, 40, 118) != open, "its name opens, and takes the keys (" + std::to_string(before) + ", " + std::to_string(open) + ", " + std::to_string(marks(1, 40, 118)) + ")");
        key(257); away();
        const int sea = marks(1, 40, 118);
        click(place(0, WORDS)); click(place(1, WORDS)); away();
        check(marks(1, 40, 118) == sea && pixel(550, 450) == old, "another page and back: the name stays");
        click(place(1, WORDS)); key('S'); press("gear");
        key('Z'); press("gear"); away();
        const int seas = marks(1, 40, 118);
        click(place(1, WORDS)); key(259); key(257); away();
        check(seas != sea && marks(1, 40, 118) == sea, "a list that is put away keeps what was typed, and takes no more");

        // More of them than rows.
        for (int i = 0; i < 5; ++i) press("menu_new");
        away();
        check(coloured(4) == 0, "seven pages, and the first is under the last row");
        to(place(2, WORDS).first, place(2, WORDS).second);
        verb("page_list", "Scroll", "9"); away();
        check(coloured(4) > 3, "scrolled to the end it is the last one");
        click(place(4, WORDS)); away();
        check(pixel(550, 450) == old, "and a press goes there");
        for (int i = 0; i < 6; ++i) { verb("page_list", "Scroll", "-9"); click(place(0, CROSS)); }
        away();
        check(coloured(0) > 3 && marks(1, 40, 118) == 0 && pixel(550, 450) == old, "six taken out, and the one on screen is left");
        click(place(0, CROSS)); away();
        check(marks(0, 40, 118) == 0 && pixel(550, 450) == old, "taken out too, it stays on screen");
        press("gear");
    }

    // ── another size of window ───────────────────────────────────────────────
    std::cout << "\n-- another size of window --\n";
    {
        auto at = [&](const std::string& name) { const Box b = box_of(node(name)); return std::to_string(b.x) + " " + std::to_string(b.y) + " " + std::to_string(b.w) + " " + std::to_string(b.h); };
        auto sized = [&](int w, int h)
        {
            const std::string size = std::to_string(w) + " " + std::to_string(h);
            verb("main", "ResizeTo", size);
            screen->call("ImageSurface.Create", size.c_str(), ctx);
            verb("router", "PollResize");
        };
        // Paint's stream as the page has it, one edge that stands: a pane is sized
        // by whoever composes it, after what it shows has come. The flag's picture
        // is stated last, so once it shows everything before it is there.
        ETCS::Entity* standing = ETCS::spawn_entity("PaintProvider", "PaintFeed", env, loader);
        ETCS::Entity* reader   = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader);
        ETCS::Entity* flag     = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
        ETCS::Entity* flag_doc = ETCS::spawn_entity("PaintProvider", "PaintDocument", env, loader);
        ETCS::Entity* flag_at  = ETCS::spawn_entity("PaintProvider", "PaintSurface", env, loader);
        flag->call("ImageSurface.Create", "2 2", ctx);
        flag_doc->call("PaintDocument.Create", "2 2 flag", ctx);
        flag_at->call("PaintSurface.Create", rid(flag).c_str(), ctx);
        flag_at->call("PaintSurface.AttachDocument", rid(flag_doc).c_str(), ctx);
        flag_at->call("PaintSurface.ShowEdgeRuler", "0", ctx);
        std::thread edge([&] { reader->call(standing, ETCS::Buffer("PaintFeed.ProducePixels"), ETCS::Buffer("CompositeDrawable2D.ConsumePixels"), ETCS::Buffer(""), ctx); });
        int steps_seen = 0;
        auto look = [&]
        {
            const std::string c = (++steps_seen % 2) ? "255 255 255 255" : "0 0 0 255";
            flag_at->call("PaintSurface.SetBackground", steps_seen % 2 ? "1.0 1.0 1.0 1.0" : "0.0 0.0 0.0 1.0", ctx);
            flag_at->call("PaintSurface.Render", "", ctx);
            while (true)
            {
                const uint32_t seen = ETCS::Crossings().load(std::memory_order_acquire);
                probe->call(flag, ETCS::Buffer("ImageSurface.ProducePixels"), ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
                ETCS::Buffer io((rid(flag) + " 0 0").c_str());
                probe->call("PixelProbe.At", io, ctx);
                if (io.toString() == c) break;
                ETCS::WaitCrossing(seen);
            }
            screen->call("ImageSurface.Clear", "0.13 0.13 0.15 1.0", ctx);
            sheet->call("CompositeDrawable2D.Draw", rid(screen).c_str(), ctx);
            probe->call(screen, ETCS::Buffer("ImageSurface.ProducePixels"), ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
        };
        const std::string paper = at("paper_pane"), steps = at("steps"), bar = at("bar");
        check(paper == "36 36 952 604" && steps == "0 676 1024 28" && bar == "0 704 1024 64", "laid out for 1024x768 as the script made it");
        const Box layers = box_of(node("layers_pane"));
        const std::string ground = pixel(1000, 740);       // the bar's own, beside its last control

        sized(1400, 900);
        check(at("paper_pane") == "36 36 1328 736" && at("steps") == "0 808 1400 28" && at("bar") == "0 836 1400 64",
              "the paper has what the window gained, and the bar is at its foot (" + at("paper_pane") + ")");
        const Box moved = box_of(node("layers_pane"));
        check(1400 - moved.x == 1024 - layers.x && moved.y == layers.y, "the layer window is as far from the right side as it was");
        press("tool_brush"); press("swatch_red"); press("size_8");     // where they are now, before any frame
        drag({ { 1100, 700 }, { 1300, 700 } });
        look();
        check(pixel(1050, 700) == PAPER && pixel(1055, 760) == PAPER, "the page shows where there was no pane");
        check(pixel(1200, 760) != PAPER && pixel(1200, 760) != pixel(20, 820), "and what is past the page is the pane's ground");
        check(pixel(1390, 860) == ground, "the bar goes to the edge");
        check(pixel(1000, 740) == PAPER, "and is not where it was");

        sized(700, 500);
        press("gear");
        look();
        const Box small = box_of(node("layers_pane")), menu = box_of(node("menu_pane"));
        check(at("paper_pane") == "36 36 628 336", "in a small one the paper gives way (" + at("paper_pane") + ")");
        check(small.x >= 0 && small.x + small.w <= 700, "the layer window is still inside it");
        check(!hidden(node("menu_pane")) && menu.x >= 0 && menu.y >= 0 && menu.y + menu.h <= 500, "so is what the gear opens");
        press("gear");

        sized(1024, 768);
        look();
        check(at("paper_pane") == paper && at("steps") == steps && at("bar") == bar, "and back again");
        check(pixel(1000, 740) == ground && pixel(950, 639) == PAPER, "with everything where it was");

        // The router keeps each size among its inputs, so a run put back is laid out
        // as it was at each press, whatever the window is by then.
        std::vector<ETCS::Buffer> sizes;
        for (const ETCS::EnteredInput& in : etcs_entered_in_tree(node("router"))) if (in.input.written == 8) sizes.push_back(in.input);
        check(sizes.size() == 4, "the four sizes are inputs (" + std::to_string(sizes.size()) + ")");
        if (sizes.size() == 4)
        {
            etcs_environmental_of(node("router"))->Enter(sizes[1]);
            const std::string again = at("paper_pane");
            verb("router", "PollResize");
            check(again == "36 36 1328 736" && at("paper_pane") == paper, "one put back lays the page out again, and the window's own comes after it");
        }
        standing->call("PaintFeed.Delete", "", ctx);
        edge.join();
    }

    over("tool_select");
    look();
    if (argc > 1) picture(argv[1]);
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::cout << "\n=== Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
    return g_fail ? 1 : 0;
}
