/*
 * LayoutTesterLoader -- where a Layout puts the nodes of a picture. Headless: a
 * node's place and size are read off its own View (ontology/View.h), as anything
 * outside its provider reads them.
 *
 * What it checks, in order:
 *
 *   1. A box that is `fit` with nothing in it takes the size its node states: a
 *      label's text and padding.
 *   2. An anchored box is on its parent's point by its own, out of the flow, and
 *      stays on that point when the parent's size changes.
 *   3. A menu is placed the same way.
 *   4. A hidden node's box takes no room, and what is in it isn't placed. Shown
 *      again, it has its room back.
 */
#include "../ETCS.h"

#include <cstdio>
#include <string>

static int g_fail = 0;
static void check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_fail;
}

struct Seen { int x = -1, y = -1; int w = -1, h = -1; };
static Seen seen(ETCS::Entity* e)
{
    void* p = e->getInterfacePointer(ETCS::Buffer("View"));
    if (!p) return {};
    View_* v = static_cast<View_*>(p);
    return { static_cast<int>(v->Pose().x.ToInt()), static_cast<int>(v->Pose().y.ToInt()),
             static_cast<int>(v->Lens().width), static_cast<int>(v->Lens().height) };
}
static bool at(ETCS::Entity* e, int x, int y)
{
    const Seen s = seen(e);
    std::printf("        (at %d, %d, %d x %d)\n", s.x, s.y, s.w, s.h);
    return s.x == x && s.y == y;
}

int main(int, char**)
{
    WIRE_CONTEXT();
    const auto call = [&](ETCS::Entity* e, const std::string& verb, const std::string& args = "")
    { ETCS::Buffer a((e->getSourceTag().toString() + "." + verb).c_str()), d(args.c_str()); e->call(a, d, ctx); };
    const auto spawn = [&](const char* module, const char* tag)
    {
        ETCS::Entity* e = ETCS::spawn_entity(module, tag, env, loader);
        if (!e) { std::printf("FAILED (could not spawn %s)\n", tag); std::exit(1); }
        return e;
    };
    const auto rid = [](ETCS::Entity* e) { return std::to_string(e->getRID()); };
    const auto label = [&](const char* text)
    {
        ETCS::Entity* e = spawn("RenderProvider", "TextLabel");
        call(e, "Create", "16"); call(e, "SetText", text); call(e, "SetPadding", "4");
        return e;
    };

    ETCS::Entity* layout = spawn("LayoutProvider", "Layout");
    ETCS::Entity* stage  = spawn("RenderProvider", "CompositeDrawable2D");
    call(stage, "Create", "400, 300");
    call(layout, "Create", "400, 300");
    call(layout, "AddBox", rid(stage) + ", 0, 1, 0, 1, 0");

    // Four letters of 5 columns and a gap each but the last, twice as large, and 4 round it.
    std::printf("-- 1. a node's own size --\n");
    ETCS::Entity* one = label("four");
    ETCS::Entity* two = label("four");
    for (ETCS::Entity* e : { one, two }) call(layout, "AddBox", rid(e) + ", " + rid(stage) + ", 0, 0, 0, 0");
    call(layout, "Solve");
    check(seen(one).w == 54 && seen(one).h == 24 && at(one, 0, 0) && at(two, 0, 24), "TextLabel: two in a column, each as tall as its text and padding");

    std::printf("-- 2. on a corner --\n");
    ETCS::Entity* help = label("four");
    call(layout, "AddBox", rid(help) + ", " + rid(stage) + ", 0, 0, 0, 0");
    call(layout, "Anchor", rid(help) + ", 2, 2, 16, -8");
    ETCS::Entity* corner = label("four");
    call(layout, "AddBox", rid(corner) + ", " + rid(stage) + ", 0, 0, 0, 0");
    call(layout, "Anchor", rid(corner) + ", 8, 8, -16, -8");
    ETCS::Entity* three = label("four");
    call(layout, "AddBox", rid(three) + ", " + rid(stage) + ", 0, 0, 0, 0");
    call(layout, "Solve");
    check(at(help, 16, 300 - 8 - 24), "TextLabel: its left bottom on the parent's, moved by what was asked");
    check(at(corner, 400 - 16 - 54, 300 - 8 - 24), "TextLabel: the same at the right bottom");
    check(at(three, 0, 48), "...and the column goes on as if neither were in it");
    ETCS::Entity* wide = spawn("LayoutProvider", "Layout");   // the same picture, solved at another size
    call(wide, "Create", "640, 480");
    call(wide, "AddBox", rid(stage) + ", 0, 1, 0, 1, 0");
    call(wide, "AddBox", rid(help) + ", " + rid(stage) + ", 0, 0, 0, 0");
    call(wide, "Anchor", rid(help) + ", 2, 2, 16, -8");
    call(wide, "Solve");
    check(at(help, 16, 480 - 8 - 24), "TextLabel: a taller parent, and it is still on the corner");

    std::printf("-- 3. a menu --\n");
    ETCS::Entity* menu = spawn("RenderProvider", "Menu");
    call(menu, "Create", "200, 100");
    call(layout, "AddBox", rid(menu) + ", " + rid(stage) + ", 0, 0, 0, 0");
    call(layout, "Anchor", rid(menu) + ", 4, 4, 0, 0");
    call(layout, "Solve");
    check(at(menu, 100, 100), "Menu: its middle on the parent's middle");

    std::printf("-- 4. hidden --\n");
    call(one, "SetHidden", "1");
    call(layout, "Solve");
    check(at(two, 0, 0) && at(three, 0, 24), "TextLabel: with the first hidden, the others move up into its room");
    call(one, "SetHidden", "0");
    call(layout, "Solve");
    check(at(one, 0, 0) && at(two, 0, 24) && at(three, 0, 48), "...and shown again, it has its room back");
    ETCS::Entity* box = spawn("RenderProvider", "CompositeDrawable2D");
    call(box, "Create", "100, 40");
    ETCS::Entity* in = label("four");
    call(layout, "AddBox", rid(box) + ", " + rid(stage) + ", 2, 100, 2, 40");
    call(layout, "AddBox", rid(in) + ", " + rid(box) + ", 0, 0, 0, 0");
    call(layout, "Solve");
    call(in, "MoveTo", "77, 66");
    call(box, "SetHidden", "1");
    call(layout, "Solve");
    check(at(in, 77, 66), "TextLabel: in a hidden box it is left where it is");

    for (ETCS::Entity* e : { wide, layout }) call(e, "Delete");
    for (ETCS::Entity* e : { one, two, three, help, corner, in, menu, box, stage }) call(e, "Delete");
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
