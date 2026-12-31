// FamilyMirrorTesterLoader.cc
//
// ONE FAMILY, TWO PROVIDERS -- the case the loader's RIDList mirror exists for,
// and the one nothing exercised until it broke.
//
// Lifecycle is claimed by every provider in the tree; Gate and Observable by
// several. So the loader's view of a family is a SET of lists, one per image
// that published the name, and the only interesting question about it is whether
// a second publisher can make the first one disappear.
//
// IT COULD. While the mirror was a single handle per bare name, absorbing a
// module was `ridMap[name] = handle` -- an overwrite -- so the last module to
// load owned the row and every earlier provider's entities stopped resolving by
// family. Nothing caught it because every existing test loads one provider at a
// time, and a module resolving its OWN entity answers out of its own map without
// ever consulting the loader. It takes two providers AND a loader-side resolve,
// which is exactly what this file is.
//
// The teardown half is the same bug with the sign flipped: rows were dropped by
// NAME, so unloading one module erased whichever provider happened to hold the
// shared row. Checked here too, since a mirror that leaks a stale handle into
// unmapped memory fails later and somewhere else.
//
//   ./Run_FamilyMirrorTesterLoader
//
// No display, no GPU, no network: ImageSurface and Layout are both pure CPU.

#include "../ETCS.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

static int g_fail = 0;

// A child that does something as it is destroyed.
class LastChild : public LifecycleBase<LastChild>
{
public:
    WIRE_TYPE_IDENTITY(LastChild)
    bool operator<(const LastChild& o) const { return this->getRID() < o.getRID(); }
    std::function<void()> as_it_goes;
    ~LastChild() override { if (as_it_goes) as_it_goes(); }
};

static void check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_fail;
}

int main(int, char**)
{
    WIRE_CONTEXT();

    // -- 1. one provider, one entity, resolvable by family --------------------
    ETCS::Entity* a = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
    check(a != nullptr, "RenderProvider:ImageSurface spawns");
    if (!a) return 1;
    a->call("ImageSurface.Create", "32 32", ctx);

    check(ETCS::resolve_in_family<Lifecycle_>("Lifecycle", a->getRID()) != nullptr,
          "it resolves as a Lifecycle with one provider loaded");

    // -- 2. a SECOND provider claiming the same family ------------------------
    //
    // The whole test. Nothing about A changed; if A stops resolving here, the
    // mirror merged two providers into one row.
    ETCS::Entity* b = ETCS::spawn_entity("LayoutProvider", "Layout", env, loader);
    check(b != nullptr, "LayoutProvider:Layout spawns");
    if (!b) return 1;
    b->call("Layout.Create", "32 32", ctx);

    check(ETCS::resolve_in_family<Lifecycle_>("Lifecycle", a->getRID()) != nullptr,
          "A still resolves as a Lifecycle after a second provider loaded");
    check(ETCS::resolve_in_family<Lifecycle_>("Lifecycle", b->getRID()) != nullptr,
          "B resolves as a Lifecycle too");

    // Both, from one bare-family ask. collect_in_family is the honest shape --
    // resolve_in_family can only answer with one -- and it is also where a
    // single-address-space build used to double-count, reading the same list
    // once directly and once through the mirror.
    {
        std::vector<Lifecycle_*> found;
        ETCS::collect_in_family<Lifecycle_>("Lifecycle", a->getRID(), found);
        check(found.size() == 1, "collect_in_family returns A exactly once, not twice");
    }

    // -- 3. the mirror holds one row PER PROVIDER -----------------------------
    ETCS::EventNode* ldr = ETCS::etcs_loader_event_node();
    check(ldr != nullptr, "the loader EventNode is reachable");
    if (ldr)
    {
        auto it = ldr->ridMirror.find(ETCS::Buffer("Lifecycle"));
        const size_t rows = (it == ldr->ridMirror.end()) ? 0 : it->second.size();
        check(rows >= 2, "the Lifecycle mirror bucket has a row for each provider");
        std::printf("        (Lifecycle rows: %zu)\n", rows);
    }

    // -- 4. naming the provider narrows it ------------------------------------
    //
    // A qualified ask is a caller SAYING which provider it meant, which is the
    // disambiguation resolve_in_family's ambiguity report asks for. It must
    // answer for that provider and refuse for the other.
    check(ETCS::resolve_in_family<Lifecycle_>("RenderProvider:Lifecycle", a->getRID()) != nullptr,
          "RenderProvider:Lifecycle resolves A");
    check(ETCS::resolve_in_family<Lifecycle_>("LayoutProvider:Lifecycle", a->getRID()) == nullptr,
          "LayoutProvider:Lifecycle does NOT resolve A");

    // -- 5. per-type rows, by bare name and by qualified name -----------------
    check(ETCS::etcs_ridmap_named(ldr, ETCS::Buffer("RenderProvider:ImageSurface")) != nullptr,
          "a per-type list is reachable by qualified name");
    check(ETCS::etcs_ridmap_named(ldr, ETCS::Buffer("ImageSurface")) != nullptr,
          "...and by bare name, since one provider publishes it");
    check(ETCS::etcs_resolve_by_key(ETCS::Buffer("RenderProvider:ImageSurface"), a->getRID()) != nullptr,
          "etcs_resolve_by_key finds A by its conjugate key");
    check(ETCS::etcs_resolve_by_key(ETCS::Buffer("LayoutProvider:Layout"), b->getRID()) != nullptr,
          "...and B by its own");

    // -- 5b. A BARE RID, NO TYPE, NO FAMILY -----------------------------------
    //
    // The walk four modules hand-wrote over getLoader().ridMap, and the one that
    // broke silently when the absorbed lists moved into the mirror: a registered
    // subscriber stopped resolving at dispatch, self-healed out of its own list,
    // and the server dropped every connection it accepted. Checked for BOTH
    // providers, because a single-provider check passes against a map that only
    // ever holds one.
    check(ETCS::etcs_resolve_rid_anywhere(ldr, a->getRID()) == a,
          "etcs_resolve_rid_anywhere finds A from a bare RID");
    check(ETCS::etcs_resolve_rid_anywhere(ldr, b->getRID()) == b,
          "...and B, in a different module's image");
    check(ETCS::etcs_resolve_rid_anywhere(ldr, 0) == nullptr,
          "...and answers null for RID 0 rather than the first row");

    // -- 5c. A QUALIFIED ASK WHEN NOTHING MIRRORED THE NAME -------------------
    //
    // THE COLLAPSED BUILD, which is what emscripten (and the kernel path later)
    // actually is: one address space, the module's EventNode IS the loader's, so
    // registerLoader skips the absorb and every module's list sits in ridMap with
    // ridMirror empty. A qualified lookup that insists on a mirror row then
    // refuses with the list in the very map it declined to read -- and that broke
    // EVERY qualified lookup in the browser: the shell re-resolving the entity it
    // was standing on, a global name's liveness check, a bound entity by
    // conjugate key.
    //
    // Cannot be reproduced natively by loading modules -- the mirror is never
    // empty here -- so the RULE is tested directly: a name this image publishes
    // and nothing mirrors must answer a qualified ask naming any module, because
    // with one image this image IS that module.
    if (ldr)
    {
        const ETCS::Buffer probe_name("ZZCollapsedProbe");
        ETCS::RIDList<ETCS::Entity*> probe_list;
        ldr->ridMap[probe_name] = probe_list.handle("ZZCollapsedProbe");

        check(ETCS::etcs_ridmap_named(ldr, probe_name) != nullptr,
              "an unmirrored name answers a bare ask");
        check(ETCS::etcs_ridmap_named(ldr, ETCS::Buffer("AnyProvider:ZZCollapsedProbe")) != nullptr,
              "...and answers a QUALIFIED ask naming a foreign module (collapsed build)");

        // And the opposite must still hold: a name that IS mirrored refuses a
        // module that did not publish it, rather than falling through.
        check(ETCS::etcs_ridmap_named(ldr, ETCS::Buffer("NoSuchProvider:Lifecycle")) == nullptr,
              "a mirrored name still refuses a module that never published it");

        ldr->ridMap.erase(probe_name);
    }

    // -- 5d. A LOOKUP AND AN UNLOAD TAKE TURNS --------------------------------
    //
    // Three threads look names up while this one publishes and drops a
    // module's rows, as a load and an unload do. After a drop nobody is in its
    // list or can get to it, which is what lets the unload unmap it.
    if (ldr)
    {
        static std::atomic<bool> mapped{false};
        static std::atomic<int>  inside{0}, answered{0}, late{0};
        ETCS::RIDListHandle row;
        row.count = [](void*) -> size_t
        {
            ++inside;
            for (int i = 0; i < 50; ++i) if (!mapped.load()) { ++late; break; }
            --inside;
            ++answered;
            return 0;
        };
        std::atomic<bool> stop{false};
        std::vector<std::thread> lookers;
        for (int t = 0; t < 3; ++t) lookers.emplace_back([&]
        {
            while (!stop.load())
            {
                if (const auto l = ETCS::etcs_ridmap_named(ldr, ETCS::Buffer("ZZModule:ZZRow")))
                    l->invoke_count();
                (void)ETCS::etcs_type_published(ETCS::Buffer("ImageSurface"));
            }
        });
        int still = 0;
        for (int i = 0; i < 300 || !answered.load(); ++i)
        {
            mapped.store(true);
            ldr->RegisterMirror(ETCS::Buffer("ZZRow"), ETCS::Buffer("ZZModule"), row);
            // More names, so the table is rebuilt under the lookups too.
            for (int n = 0; n < 8; ++n)
                ldr->RegisterMirror(ETCS::Buffer(("ZZRow" + std::to_string(i % 40) + "_" + std::to_string(n)).c_str()),
                                    ETCS::Buffer("ZZModule"), row);
            std::this_thread::yield();
            ldr->DropMirror(ETCS::Buffer("ZZModule"));
            still += inside.load();
            mapped.store(false);
        }
        stop.store(true);
        for (auto& t : lookers) t.join();
        check(answered.load() > 0, "lookups are answered while a module's rows come and go");
        check(still == 0 && late.load() == 0, "...and none is in a list once its module's rows are dropped");
        check(ETCS::etcs_resolve_rid_anywhere(ldr, a->getRID()) == a, "...and the other modules' rows are as they were");
    }

    // -- 6. a bare FAMILY name with no RID has no single answer ---------------
    //
    // Refused rather than guessed: several providers publish Lifecycle, so
    // "the Lifecycle list" is not a thing. The same refusal resolve_in_family
    // makes on a genuine ambiguity, for the same reason -- a wrong answer here
    // is indistinguishable from a right one.
    check(ETCS::etcs_ridmap_named(ldr, ETCS::Buffer("Lifecycle")) == nullptr,
          "a multi-provider family refuses a no-RID lookup");

    // -- 7. fan-in removes it from the family list ----------------------------
    const ETCS::RID a_rid = a->getRID();
    a->call("ImageSurface.Delete", "", ctx);
    ETCS::PendingUnloadRegistry::getInstance().settle();
    check(ETCS::resolve_in_family<Lifecycle_>("Lifecycle", a_rid) == nullptr,
          "a deleted entity leaves the family list");
    check(ETCS::resolve_in_family<Lifecycle_>("Lifecycle", b->getRID()) != nullptr,
          "...and B, in another provider's list, is untouched by it");

    // -- 8. WHAT DECIDES WHEN A MODULE GOES -----------------------------------
    //
    // Its last entity gone and its last call out, in the order they came to the
    // loader. How long anything took is not asked.
    {
        auto& unloads  = ETCS::PendingUnloadRegistry::getInstance();
        auto  instance = [&]() -> ETCS::Module*   // the loaded one, after what was asked for is done
        {
            unloads.settle();
            auto& mods = ldr->stream.module_registry;
            auto  it   = mods.find("LayoutProvider");
            return it == mods.end() ? nullptr : it->second;
        };
        // The Root that a spawn resolved the module on keeps it too: let go of both.
        auto fill  = [&] { return ETCS::spawn_entity("LayoutProvider", "Layout", env, loader); };
        auto empty = [&](ETCS::Entity* e) { root.changeModule(""); e->call("Layout.Delete", "", ctx); };

        empty(b);
        check(instance() == nullptr, "a module goes with its last entity");

        // Loaded again it is a new image: statics built anew, lists published anew.
        // A library that dlclose left mapped gives neither.
        ETCS::Entity* again = fill();
        check(again && ETCS::etcs_resolve_by_key("LayoutProvider:Layout", again->getRID()) != nullptr,
              "...and loaded again, it finds its own entities");
        empty(again);

        auto kept_over = [&](int ms)
        {
            ETCS::Entity* first = fill();
            ETCS::Module* was   = instance();
            empty(first);
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            ETCS::Entity* second = fill();
            const bool    kept   = instance() == was;
            empty(second);
            return kept;
        };
        check(kept_over(0) == kept_over(300), "a script that waits before its next spawn finds what one that does not finds");

        ETCS::Entity* c  = fill();
        ETCS::Module* at = instance();
        auto call = std::make_unique<ETCS::ModuleCall>(at);
        empty(c);
        check(instance() == at && at->hasLibrary(), "a call still in its code keeps it mapped, with no entity left");
        call.reset();
        check(instance() == nullptr && !at->hasLibrary(), "...and it goes once that call is out");

        c  = fill();
        at = instance();
        call = std::make_unique<ETCS::ModuleCall>(at);
        empty(c);
        unloads.settle();
        c = fill();
        call.reset();
        check(instance() == at && at->hasLibrary(), "claimed again before that call is out, it stays");
        empty(c);

        // Deleted straight from its arena, on this thread: from the election on nobody
        // owns the module, and its children are still to go.
        c  = fill();
        at = instance();
        bool still = false;
        if (LastChild* child = c->addTag<LastChild>()) child->as_it_goes = [&] { unloads.settle(); still = at->hasLibrary(); };
        root.changeModule("");
        c->getOwningArena().deleteEntity(c, true);
        check(still, "a delete on another thread than the loader's keeps the module until its children are gone");
        check(instance() == nullptr && !at->hasLibrary(), "...and it goes once that delete is through");

        // Emptied from inside itself (a.Delete() is the module's own code) while
        // another thread fills it: a call that comes back into an unmapped library
        // ends the run here.
        std::atomic<int> made{0};
        auto churn = [&]
        {
            ETCS::Root             mine(ctx);
            ETCS::ExecutionContext here(&mine, &ctx);
            for (int i = 0; i < 100; ++i)
                if (ETCS::Entity* e = ETCS::spawn_entity("LayoutProvider", "Layout", here, loader))
                {
                    mine.changeModule("");
                    e->call("Layout.Delete", "", ctx);
                    ++made;
                }
        };
        std::thread one(churn), two(churn);
        one.join();
        two.join();
        check(made == 200, "two threads fill and empty it 200 times");
        check(instance() == nullptr, "...and it is gone after the last");

#if defined(__linux__)
        // The sealed copy each load is mapped from (core/Trust.h), by the name the
        // linker has for it.
        auto copies = []
        {
            ::std::vector<::std::string> out;
            ::std::error_code            ec;
            for (auto& fd : ::std::filesystem::directory_iterator("/proc/self/fd", ec))
                if (::std::filesystem::read_symlink(fd.path(), ec).string().rfind("/memfd:etcs:LayoutProvider", 0) == 0)
                    out.push_back(fd.path().string());
            return out;
        };
        check(copies().empty(), "...with no copy kept of any of the times it was loaded");

        c = fill();
        const auto one_copy = copies();
        check(one_copy.size() == 1, "loaded, it has the one copy it is mapped from");
        void* held = one_copy.empty() ? nullptr : dlopen(one_copy[0].c_str(), RTLD_LAZY | RTLD_NOLOAD);
        empty(c);
        check(held && instance() == nullptr && copies() == one_copy,
              "unloaded while something else holds the library, the copy stays, and its number is not reused");
        c = fill();
        check(c && ETCS::etcs_resolve_by_key("LayoutProvider:Layout", c->getRID()) != nullptr && copies().size() == 2,
              "...and loaded again beside it, it is a new image and finds its own entities");
        empty(c);
        check(instance() == nullptr && copies() == one_copy, "...which leaves nothing behind when it goes");
        if (held) dlclose(held);
#endif
    }
    ETCS::PendingUnloadRegistry::getInstance().join_all();

    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED",
                g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
