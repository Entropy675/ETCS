// ===========================================================================
// ShellTesterLoader.cc
//
// Replaces REPLTesterLoader, and the replacement is the point rather than a
// rename.
//
// The old tester was a black-box PROCESS test: it forked the compiled `etcs`
// binary, drove its terminal over pipes, and watched for prompts. That made
// sense while the shell was ShellREPL.h -- a terminal wedged beside core behind
// an ETCS_LOADER guard, reachable no other way. Two things were wrong with it
// as a suite member:
//
//   - it tested a BINARY, not a type, so it could only ever assert on
//     observable process behaviour and never on the causal structure
//     underneath;
//   - `ace make loaders` builds without -DETCS_REPL_SHELL, so the `etcs` it
//     forked had no shell compiled in and the test failed by construction in
//     exactly the mode CI would use. A test that cannot pass in the standard
//     build is not reporting anything.
//
// Now that a shell is an ordinary provider type (ShellProvider), the thing
// worth testing is the type, and the line between it and core: a Shell is a
// skin that closes one way and the anchor a script is run on, while the
// control thread itself -- its signals, the jobs it detaches, their joining --
// is the executor's (core/CommandExecutor.h), whatever the script is rooted on.
//
// The second of those complaints is now structurally impossible rather than
// merely avoided: ShellREPL.h is gone, -DETCS_REPL_SHELL no longer selects any
// code, and the terminal is a .so this loader could dlopen like any other. What
// still needs a process test is the terminal ITSELF under a real TTY -- raw
// mode, prompts, line editing -- and that belongs beside the OS backend
// (modules/ShellProvider/Linux/LinuxTerminal.h). This file deliberately does
// not pretend to cover it.
// ===========================================================================

#include "../ETCS.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const std::string& what)
{
    if (ok) { ++g_pass; std::cout << "  ok    " << what << "\n"; }
    else    { ++g_fail; std::cout << "  FAIL  " << what << "\n"; }
}

static bool has_iface(ETCS::Entity* e, const char* family)
{
    return e && e->getInterfacePointer(ETCS::Buffer(family)) != nullptr;
}

// The shell's skin, reached by family name with no knowledge of the type.
static Gate_* gate_of(ETCS::Entity* e)
{
    void* p = e ? e->getInterfacePointer(ETCS::Buffer("Gate")) : nullptr;
    return static_cast<Gate_*>(p);
}

static std::vector<std::pair<ETCS::Buffer, ETCS::RID>> children_of(ETCS::Entity* e)
{
    std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
    if (e) e->getTypedChildren(kids);
    return kids;
}

/*
 * A CLOSURE'S OUTER EDGE, held the way anything that runs a script and means
 * to outlive it holds one: three flags and the context that names them, marked
 * closure_root, parented to the process root.
 *
 * NEVER FREED, and that is the rule under test as much as a convenience. A job
 * a script detaches parents its chain to this context's ADDRESS
 * (DetachedRegistry::create) and can run on after the script has returned, so
 * the context and its flags have to outlive every member
 * (SignalContext::closure_root). A tester that kept one on a block's stack
 * would be the bug it is here to rule out.
 */
struct Closure
{
    ETCS::SignalFlag    interrupt{0};
    ETCS::SignalFlag    terminate{0};
    ETCS::SignalFlag    user1{0};
    ETCS::SignalContext sig;

    explicit Closure(const char* tag)
    {
        sig.tag          = ETCS::Buffer(tag);
        sig.interrupt    = &interrupt;
        sig.terminate    = &terminate;
        sig.user1        = &user1;
        sig.closure_root = true;
        sig.setParent(&ETCS::RootSignalContext());
    }
    Closure(const Closure&)            = delete;
    Closure& operator=(const Closure&) = delete;
};
static Closure& closure(const char* tag) { return *new Closure(tag); }

// A script the shell can actually run to completion, written beside the binary
// so the shell resolves it the way a session would.
static bool write_script(const std::string& path, const std::string& body)
{
    std::ofstream out(path);
    if (!out.is_open()) return false;
    out << body;
    return true;
}

int main()
{
    WIRE_CONTEXT();

    std::cout << "=== Shell ===\n";

    ETCS::Entity* sh = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
    if (!sh) { std::cerr << "cannot spawn ShellProvider:Shell\n"; return 1; }
    sh->call("Shell.Create", "", ctx);

    // -- 1. What a shell says of itself through the families ----------------
    //
    // A skin and a lifecycle, and nothing about threads: a control thread is a
    // script's execution, which is core's, so no family stands for it and the
    // shell claims none.
    check(has_iface(sh, "Gate"),      "Shell registers Gate");
    check(has_iface(sh, "Lifecycle"), "Shell registers Lifecycle");
    check(!has_iface(sh, "Thread"),   "and no Thread: there is no such family to claim");

    Gate_* skin = gate_of(sh);
    check(skin != nullptr, "the skin is reachable without naming the type");
    check(skin && skin->IsOpen(), "and it is open from the start");

    // -- 2. Shell.Detach makes CHILD shells, and starts nothing --------------
    {
        sh->call("Shell.Detach", "a.etcs", ctx);
        sh->call("Shell.Detach", "b.etcs", ctx);

        const auto kids = children_of(sh);
        check(kids.size() == 2 && kids[0].second != kids[1].second,
              "two Detach verbs yield two distinct children");

        ETCS::Entity* child = kids.empty() ? nullptr
                            : sh->getTypedChild(kids[0].first, kids[0].second);
        check(child && child->getSourceTag().toString() == "Shell",
              "and a child is a Shell too");
        check(ETCS::DetachedRegistry::getInstance().list().empty(),
              "the verb started no control thread: the executor's registry is empty");
    }

    // -- 3. Bindings travel to children, by value ----------------------------
    {
        const char* q = "SELECT 1";
        sh->call("Shell.Bind", (std::string("query ") + q).c_str(), ctx);
        sh->call("Shell.Detach", "uses_query.etcs", ctx);
        check(children_of(sh).size() == 3, "a shell with bindings still makes a child");
    }

    // -- 4. Running a script anchors it on the SHELL ------------------------
    //
    // The reason the type exists. ExecutionContext::root_entity is this entity
    // rather than a bare Root, so everything the script spawns is owned by the
    // shell that ran it -- which is what makes a session's history a subtree.
    {
        const std::string path = "shelltest_ok.etcs";
        check(write_script(path, "#!/usr/bin/env etcs\n\nexit\n"),
              "a script can be written for the shell to run");

        sh->call("Shell.Run", path.c_str(), ctx);
        check(true, "Shell.Run returns rather than hanging on a script that exits");
        std::remove(path.c_str());
    }

    // -- 4b. A `detach` in a script is the EXECUTOR'S, whatever it is rooted on
    //
    // One path. A script rooted on a shell detaches exactly as one rooted on a
    // bare Root does: the job is a row of the registry with its own signals
    // and its own Root, and nothing is asked of the entity the launching
    // script stands on. Observably: the registry lists the job, and the shell
    // gained no child for it.
    //
    // DRIVEN FROM HERE RATHER THAN THROUGH Shell.Run: this tester is a loader,
    // so run_root_script here exercises the loader's own arms.
    {
        ETCS::Entity* runner = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        check(runner != nullptr, "a shell to run the script under");
        if (runner)
        {
            runner->call("Shell.Create", "", ctx);
            const size_t before = children_of(runner).size();

            check(write_script("shelltest_child.etcs", "#!/usr/bin/env etcs\n\nexit\n"),
                  "a script for the detached job exists");
            check(write_script("shelltest_parent.etcs",
                               "#!/usr/bin/env etcs\n\ndetach shelltest_child.etcs\nexit\n"),
                  "and a parent script that detaches it");

            Closure& c = closure("st_4b");
            ETCS::ExecutionContext rctx(runner, &c.sig);
            rctx.is_root = true;
            ETCS::run_root_script("shelltest_parent.etcs", rctx);

            ETCS::DetachedRegistry& reg = ETCS::DetachedRegistry::getInstance();
            // Woken by the member's own end; no deadline and no poll.
            reg.await_main_members();

            bool listed = false;
            for (const auto& row : reg.list())
                if (row.second == "shelltest_child.etcs") listed = true;
            check(listed, "the detached job is a row of the executor's registry");
            check(children_of(runner).size() == before,
                  "and the shell it was launched under gained no child for it");
            reg.join_main_members();
            check(reg.list().empty(), "a joined member leaves the registry");

            std::remove("shelltest_parent.etcs");
            std::remove("shelltest_child.etcs");
            runner->call("Shell.Delete", "", ctx);
        }
    }

    // -- 4c. Signal chains GROUP BY CLOSURE ----------------------------------
    //
    // A member's chain passes through the closure it was detached inside, so a
    // closure that ends takes its members with it and nobody else's. The edge
    // is `up`, set once at create to the nearest closure root on the detach
    // site's chain (DetachedRegistry::create) -- never to the detach site's
    // own context, which may be a frame that has returned.
    //
    // Each member still holds its OWN local flags, so a targeted stop lands on
    // one job without touching the rest.
    {
        ETCS::DetachedRegistry& reg = ETCS::DetachedRegistry::getInstance();
        Closure& a = closure("st_4c_a");
        Closure& b = closure("st_4c_b");

        ETCS::DetachedExecutor* ja = reg.create("grouped.etcs", &a.sig);
        ETCS::DetachedExecutor* jb = reg.create("other.etcs",   &b.sig);

        check(!ja->local_sig.isTerminated() && !jb->local_sig.isTerminated(),
              "nothing is terminated to begin with");

        a.terminate = 1;
        check(ja->local_sig.isTerminated(),
              "a closure's own stop reaches its member -- the chain passes THROUGH it");
        check(!jb->local_sig.isTerminated(),
              "...and stops there: another closure's member is untouched");
        a.terminate.store(0);

        ja->local_terminate = 1;
        check(!a.sig.isTerminated(),
              "a member's targeted stop does NOT climb back into its closure");
        ja->local_terminate.store(0);

        // A detach issued from inside a `run`: the run ends with its script,
        // so the member parents past it, to the closure. From a run inside a
        // run as well, which has a copy of the outer one above it.
        {
            ETCS::RunSignalScope run_scope("st_4c_run.etcs", &a.sig);
            ETCS::RunSignalScope inner("st_4c_inner.etcs", &run_scope.local_sig);
            ETCS::DetachedExecutor* jn = reg.create("nested.etcs", &run_scope.local_sig);
            ETCS::DetachedExecutor* ji = reg.create("nested.etcs", &inner.local_sig);
            check(jn->local_sig.up == &a.sig && ji->local_sig.up == &a.sig,
                  "a member detached inside a run parents to the closure, not to the run's frame");
            reg.finish(jn);
            reg.finish(ji);
        }

        // What a script started reads the run's flags after the run is over,
        // through its own copy of the context: a server, whose accept goes on.
        {
            ETCS::SignalContext server;
            ETCS::SignalFlag*   inner_flag = nullptr;
            {
                ETCS::RunSignalScope run_scope("st_4c_run.etcs", &a.sig);
                ETCS::RunSignalScope inner("st_4c_inner.etcs", &run_scope.local_sig);
                server     = inner.local_sig;
                inner_flag = inner.local_sig.interrupt;
            }
            check(server.interrupt == inner_flag && server.scope->holds.load() == 1,
                  "a run that is over leaves its flags to the one context that still points at them");
            check(!server.isInterrupted() && !server.isTerminated(),
                  "...which hears nothing while nobody asks it to stop");
            a.terminate = 1;
            check(server.isTerminated(), "...and hears its closure, through both runs");
            a.terminate.store(0);
        }

        /*
         * A MEMBER IS TOLD BY ITS OWN FLAG, AND NOTHING CAN REFUSE.
         *
         * interrupt_members is what a closure winding up calls on the members
         * that descend from it. `creator` is that edge, taken from the
         * detaching thread at create, so this stands where a detached thread
         * stands for the length of one create.
         */
        {
            ETCS::tl_detached_self = ja;
            ETCS::DetachedExecutor* kid = reg.create("member.etcs", &ja->local_sig);
            ETCS::tl_detached_self = nullptr;

            check(kid->creator == ja, "a job records the thread that detached it");
            check(reg.interrupt_members(ja) == 1,
                  "winding up a closure tells exactly the members that descend from it");
            check(kid->local_sig.isInterrupted(),
                  "the member reads the raise on its own flag");
            check(!ja->local_sig.isInterrupted() && !jb->local_sig.isInterrupted(),
                  "its creator and an unrelated job do not");

            reg.finish(kid);
            reg.join_members(ja);
        }

        reg.finish(ja);
        reg.finish(jb);
        reg.join_main_members();
        check(reg.list().empty(), "and every row made here is gone again");
    }

    /*
     * -- 4d. ENDING a closure, which is the half that did not exist ----------
     *
     * A context marked closure_root is a closure boundary, so a raise from
     * inside a script run under one stops there rather than reaching
     * g_sig_int. That settles who HEARS it. What ending a
     * closure actually DOES had no implementation at all: a signalled script
     * had its detached members wound up and its entities left standing, which
     * is why closing the window on scene3d.etcs left the whole scene graph
     * resident with nothing left naming it.
     *
     * ExecutionContext::owned_ was always the record of what a script brought
     * into being. It had simply never been read as a teardown -- its own
     * comment called itself "provenance, not a sweep", which was right while
     * nothing could end a closure. dissolve_closure is that read.
     */
    {
        ETCS::Entity* host      = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        ETCS::Entity* member    = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        ETCS::Entity* bystander = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        check(host && member && bystander,
              "an execution anchor, a closure member, and an unrelated shell");

        if (host && member && bystander)
        {
            host->call("Shell.Create", "", ctx);
            member->call("Shell.Create", "", ctx);
            bystander->call("Shell.Create", "", ctx);

            // A child of the member, so the sweep has something to reach that
            // the owned set never names.
            member->call("Shell.Detach", "st_swept.etcs", ctx);
            const auto mkids = children_of(member);
            const ETCS::RID kid = mkids.empty() ? 0 : mkids[0].second;
            check(kid != 0 && ETCS::resolve_entity_anywhere(kid) != nullptr,
                  "the member has a child of its own");

            const ETCS::RID host_rid = host->getRID();
            const ETCS::RID mem_rid  = member->getRID();
            const ETCS::RID by_rid   = bystander->getRID();

            Closure& hc = closure("st_4d");
            ETCS::ExecutionContext hctx(host, &hc.sig);
            hctx.is_root = true;
            hctx.own(host_rid);   // exactly as a `root` binding would put it there
            hctx.own(mem_rid);

            const ETCS::ExecSource src{"st_sweep", 0};
            const size_t gone = ETCS::dissolve_closure(hctx, src);

            check(gone == 1,
                  "the sweep deletes the closure's members and reports how many");
            check(ETCS::resolve_entity_anywhere(mem_rid) == nullptr,
                  "an owned entity is gone");
            check(ETCS::resolve_entity_anywhere(kid) == nullptr,
                  "...and so is its child, which the set never named -- the sweep "
                  "cascades, because nothing owns a subtree once its root is gone");
            check(ETCS::resolve_entity_anywhere(host_rid) != nullptr,
                  "the ANCHOR survives its own sweep: root_entity is what GRANTED "
                  "the closure, not a member of it");
            check(ETCS::resolve_entity_anywhere(by_rid) != nullptr,
                  "and an unrelated shell is untouched -- a closure, not a purge");

            check(ETCS::dissolve_closure(hctx, src) == 0,
                  "a second sweep is a no-op, not a second pass over dead RIDs");

            host->call("Shell.Delete", "", ctx);
            bystander->call("Shell.Delete", "", ctx);
        }
    }

    /*
     * -- 4d2. A signalled script STOPS, and the shell it ran under does not --
     *
     * The same thing from the script side, and the pair is the point: a raise
     * addressed to the closure has to end the SCRIPT and spare the SHELL, or
     * the boundary is decorative. Two runs of one file, differing only in
     * whether the shell's own interrupt was raised first.
     *
     * DRIVEN THROUGH run_root_script HERE rather than through Shell.Run, for
     * the reason 4b already gives: execute_command's spawn arm is inside
     * #ifdef ETCS_LOADER, so a script run inside ShellProvider.so spawns
     * nothing and there would be no closure to end. The shell-side half of
     * this -- clearing the flags so the next Run starts clean -- is
     * Shell::RunScript, and is exercised by running a real session.
     */
    {
        const char* body = "#!/usr/bin/env etcs\n\n"
                           "spawn ShellProvider::Shell sweep_a\n"
                           "spawn ShellProvider::Shell sweep_b\n";
        check(write_script("st_sweep.etcs", body),
              "a script that spawns two entities and nothing else");

        // Control: nothing raised. A script that finishes normally leaves what
        // it made STANDING -- `etcs script.etcs` plus a drain is exactly that,
        // so a sweep on completion would be the wrong behaviour, not a missing
        // one.
        {
            ETCS::Entity* quiet = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
            check(quiet != nullptr, "a shell for the unsignalled run");
            if (quiet)
            {
                quiet->call("Shell.Create", "", ctx);
                ETCS::GlobalNames::getInstance().clear();

                Closure& qc = closure("st_4d2_quiet");
                ETCS::ExecutionContext qctx(quiet, &qc.sig);
                qctx.is_root = true;

                ETCS::ExecuteStatus st = ETCS::ExecuteStatus::Ok;
                const bool ok = ETCS::run_root_script("st_sweep.etcs", qctx, &st);
                check(ok, "it runs to the end when nothing is raised");

                auto a = ETCS::GlobalNames::getInstance().find("sweep_a");
                auto b = ETCS::GlobalNames::getInstance().find("sweep_b");
                check(a && b, "both lines ran");
                check(a && b
                   && ETCS::resolve_entity_anywhere(a->rid)
                   && ETCS::resolve_entity_anywhere(b->rid),
                      "and what it spawned is still standing afterwards");

                if (a) if (ETCS::Entity* e = ETCS::resolve_entity_anywhere(a->rid))
                    e->getOwningArena().deleteEntity(e, true);
                if (b) if (ETCS::Entity* e = ETCS::resolve_entity_anywhere(b->rid))
                    e->getOwningArena().deleteEntity(e, true);
                quiet->call("Shell.Delete", "", ctx);
            }
        }

        // Signalled: the closure's OWN interrupt, which is what a window
        // closing inside it raises.
        {
            ETCS::Entity* runner = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
            check(runner != nullptr, "a shell for the signalled run");
            if (runner)
            {
                runner->call("Shell.Create", "", ctx);
                ETCS::GlobalNames::getInstance().clear();

                Closure& rc = closure("st_4d2_signalled");
                ETCS::SignalContext& rsig = rc.sig;
                {
                    check(!ETCS::SignalContext::raised(&g_sig_int),
                          "the process interrupt is clear before the run");

                    rsig.interrupt->store(1, std::memory_order_release);

                    ETCS::ExecutionContext rctx(runner, &rsig);
                    rctx.is_root = true;

                    ETCS::ExecuteStatus st = ETCS::ExecuteStatus::Ok;
                    const bool ok = ETCS::run_root_script("st_sweep.etcs", rctx, &st);

                    check(!ok && st == ETCS::ExecuteStatus::Vanished,
                          "a signalled closure stops the script -- Vanished, not a "
                          "quiet run to the end");

                    auto a = ETCS::GlobalNames::getInstance().find("sweep_a");
                    auto b = ETCS::GlobalNames::getInstance().find("sweep_b");
                    check(a && !b,
                          "it stopped AT the raise: line one ran, line two never did");
                    check(a && ETCS::resolve_entity_anywhere(a->rid) == nullptr,
                          "and what line one made was swept -- the closure ended, so "
                          "its members did");
                    check(rctx.owned_.empty(),
                          "the record is spent, so a later sweep cannot re-walk it");

                    check(ETCS::resolve_entity_anywhere(runner->getRID()) != nullptr,
                          "THE SHELL IS STILL UP: the raise ended the script's closure, "
                          "not the thing that ran it");
                    Gate_* rg = gate_of(runner);
                    check(rg && rg->IsOpen(),
                          "...and its skin still open, so it can be handed the next script");
                    check(!ETCS::SignalContext::raised(&g_sig_int),
                          "and the process interrupt was never touched -- the boundary "
                          "held for the whole round trip");

                    rsig.interrupt->store(0, std::memory_order_release);
                }
                runner->call("Shell.Delete", "", ctx);
            }
        }

        /*
         * -- AND THE SHELL CAN RUN IT AGAIN, which is the point of the whole
         * boundary. -------------------------------------------------------
         *
         * Ending a closure that leaves the shell unable to re-enter it is not
         * a boundary, it is a slower exit. So the test is the round trip: run,
         * signal, sweep, run the SAME FILE again and have it work -- with
         * fresh entities, because the old ones are gone.
         *
         * THE NAMES ARE WHAT MAKE THIS NON-OBVIOUS. A root script publishes
         * what it introduces into GlobalNames, and `spawn` refuses a name that
         * is already in scope -- so a swept closure whose names were still
         * standing would refuse its own second run, on the grounds that it
         * clashes with entities it deleted. lookup_live retracts a global the
         * moment it stops resolving, which is what makes the second run see
         * the names as free; this asserts that the two halves actually meet.
         */
        {
            ETCS::Entity* again = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
            check(again != nullptr, "a shell to run one script twice");
            if (again)
            {
                again->call("Shell.Create", "", ctx);
                ETCS::GlobalNames::getInstance().clear();

                Closure& ac = closure("st_4d2_again");
                ETCS::SignalContext& asig = ac.sig;
                {
                    /*
                     * 1. THE RUN THAT IS SIGNALLED, and it has to be this way
                     *    round. Running it cleanly first and signalling the
                     *    SECOND run tests nothing: `spawn` refuses a name
                     *    already in scope, so the second run would fail on its
                     *    first line with a clash and never reach the raise --
                     *    and the sweep would then have to be made by hand,
                     *    which is not what is under test.
                     *
                     *    So the raise stands before the first line runs. Line
                     *    one spawns, the end-of-line check sees the closure
                     *    signalled, and the sweep is made BY the run.
                     */
                    asig.interrupt->store(1, std::memory_order_release);
                    ETCS::ExecutionContext c1(again, &asig);
                    c1.is_root = true;
                    ETCS::ExecuteStatus st1 = ETCS::ExecuteStatus::Ok;
                    const bool ok1 = ETCS::run_root_script("st_sweep.etcs", c1, &st1);
                    check(!ok1 && st1 == ETCS::ExecuteStatus::Vanished,
                          "the signalled run stops where the raise was seen");

                    auto first = ETCS::GlobalNames::getInstance().find("sweep_a");
                    const ETCS::RID first_rid = first ? first->rid : 0;
                    check(first_rid != 0,
                          "line one had already run, so the closure really had a member");
                    check(!ETCS::resolve_entity_anywhere(first_rid),
                          "and the run swept it on the way out -- unwound by the "
                          "closure ending, not by anything here");

                    // 2. The flag is cleared, which is the whole of what
                    //    Shell::RunScript does for itself.
                    asig.interrupt->store(0, std::memory_order_release);

                    /*
                     * 3. THE RE-RUN, with nothing else reset by hand.
                     *
                     * The names are what make this non-obvious: `sweep_a` is
                     * still a global row pointing at the entity just swept, and
                     * `spawn` refuses a name already in scope. lookup_live
                     * retracting a global the moment it stops resolving is what
                     * frees it -- this is where that meets the sweep.
                     */
                    ETCS::ExecutionContext c3(again, &asig);
                    c3.is_root = true;
                    ETCS::ExecuteStatus st3 = ETCS::ExecuteStatus::Ok;
                    const bool re_ok = ETCS::run_root_script("st_sweep.etcs", c3, &st3);

                    check(re_ok,
                          "THE SAME SCRIPT RUNS AGAIN -- a swept closure leaves the "
                          "shell able to re-enter it, which is the whole difference "
                          "between a boundary and an exit");

                    auto second = ETCS::GlobalNames::getInstance().find("sweep_a");
                    check(second && ETCS::resolve_entity_anywhere(second->rid),
                          "...and its names bind to entities that are actually there");
                    check(second && second->rid != first_rid,
                          "to NEW ones: the names were reused, the entities were not");
                    auto second_b = ETCS::GlobalNames::getInstance().find("sweep_b");
                    check(second_b && ETCS::resolve_entity_anywhere(second_b->rid),
                          "and the line the signalled run never reached ran this time");

                    Gate_* ag = gate_of(again);
                    check(ag && ag->IsOpen(),
                          "and the shell went through all of it with its skin open");
                }
                again->call("Shell.Delete", "", ctx);
            }
        }

        std::remove("st_sweep.etcs");
        ETCS::GlobalNames::getInstance().clear();
    }

    // -- 4e. The detach topology of a script IS the registry's creator tree --
    //
    // The structural claim, tested as structure rather than as a count. A
    // script that detaches two jobs, one of which detaches a third, leaves
    // exactly that shape in the registry: each job records the thread that
    // detached it (DetachedExecutor::creator), and a job detached by the main
    // script has none. The shell the script ran on is not part of the record.
    {
        ETCS::Entity* top = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        check(top != nullptr, "a shell to run a nested topology");
        if (top)
        {
            top->call("Shell.Create", "", ctx);

            check(write_script("st_leaf.etcs",   "#!/usr/bin/env etcs\n\nexit\n")
               && write_script("st_mid.etcs",    "#!/usr/bin/env etcs\n\ndetach st_leaf.etcs\nexit\n")
               && write_script("st_top.etcs",    "#!/usr/bin/env etcs\n\n"
                                                 "detach st_mid.etcs\ndetach st_leaf.etcs\nexit\n"),
                  "a three-level detach topology on disk");

            Closure& tc = closure("st_4e");
            ETCS::ExecutionContext tctx(top, &tc.sig);
            tctx.is_root = true;
            ETCS::run_root_script("st_top.etcs", tctx);

            /*
             * Wait on the members' own ends, not on a clock and not by
             * draining. shutdown_detached_executors() sets g_sig_term globally
             * -- correct at exit, poisonous in the middle of a run. A job that
             * detaches does so before it finishes, so by the time every main
             * member has finished the whole tree has been created.
             */
            ETCS::DetachedRegistry& reg = ETCS::DetachedRegistry::getInstance();
            reg.await_main_members();

            int mids = 0, leaves_of_main = 0, leaves_of_mid = 0, others = 0;
            {
                std::lock_guard<std::mutex> lock(reg.mutex_);
                const ETCS::DetachedExecutor* mid = nullptr;
                for (const auto& e : reg.executors_)
                    if (e->script == "st_mid.etcs" && !e->creator) { mid = e.get(); ++mids; }
                for (const auto& e : reg.executors_)
                {
                    if (e->script == "st_mid.etcs") continue;
                    if (e->script != "st_leaf.etcs") { ++others; continue; }
                    if (!e->creator)            ++leaves_of_main;
                    else if (e->creator == mid) ++leaves_of_mid;
                    else                        ++others;
                }
            }
            check(mids == 1 && leaves_of_main == 1,
                  "the top script's two detaches are two rows with no creator");
            check(leaves_of_mid == 1 && others == 0,
                  "and the one that detached again is the creator of exactly one row");
            check(children_of(top).empty(),
                  "none of it is a child of the shell the script ran on");
            reg.join_main_members();

            std::remove("st_top.etcs");
            std::remove("st_mid.etcs");
            std::remove("st_leaf.etcs");
            top->call("Shell.Delete", "", ctx);
        }
    }

    // -- 4f. A module can ask the loader for ANOTHER module's type -----------
    //
    // The gap, stated plainly: a module could always create its OWN types
    // (addTag<T> has the type compiled in) and the loader could create any
    // module's, but no module could ask for another module's. Nothing
    // structural was stopping it -- LoadEvent is present in module builds and
    // the loader's ordering thread is what acts on it -- there was simply no
    // caller, because the only thing that ever spawned cross-module lived on
    // the loader side.
    //
    // Creation stays the loader's alone. What crosses from module scope is the
    // REQUEST, exactly as addTag<T> crosses it with AddTagEvent.
    {
        ETCS::Entity* sp = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        check(sp != nullptr, "a shell to spawn through");
        if (sp)
        {
            sp->call("Shell.Create", "", ctx);

            // Load RenderProvider loader-side first, so a failure here means
            // "a module cannot reach an already-loaded module" rather than
            // "a module cannot trigger an on-demand load".
            ETCS::Entity* warm = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
            check(warm != nullptr, "RenderProvider is loaded and reachable loader-side");

            sp->call("Shell.Spawn", "RenderProvider::ImageSurface", ctx);

            // NOT checked as a child: evt.root sets the LIFETIME OWNER, not
            // parentage, and a script's own `spawn` makes a top-level entity
            // too. Ownership and containment are different edges; conflating
            // them is what made the first version of this test wrong.
            check(sp->hasTag(ETCS::Buffer("spawned")),
                  "a module asked the loader for another module's type, by origin-affixed "
                  "name, and got one");

            sp->call("Shell.Delete", "", ctx);
        }
    }

    // -- 4g. Shell.Run spawns from a COLD module -----------------------------
    //
    // The bug this closes, and it long predates the Shell: the execution root
    // doubled as the module BOOTSTRAP HOST, and attachModule allows one module
    // per entity for life. A bare Root has a vacant slot so it always worked;
    // an entity root already has its own module, so every first-request of a
    // foreign module from one was dropped before it started. Unreachable until
    // something other than a Root ran a script.
    //
    // Cold on purpose -- no loader-side warm-up first, so this exercises the
    // first-request load, which is the lifetime machinery doing its job.
    {
        ETCS::Entity* cold = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        check(cold != nullptr, "a shell for the cold-module case");
        if (cold)
        {
            cold->call("Shell.Create", "", ctx);
            check(write_script("st_cold.etcs",
                               "#!/usr/bin/env etcs\n\n"
                               "spawn ChessProvider::ChessGame g\n"
                               "spawn LayoutProvider::Layout lay\n"
                               "exit\n"),
                  "a script naming two modules nothing has loaded yet");

            cold->call("Shell.Run", "st_cold.etcs", ctx);

            /*
 * ASKED THROUGH etcs_ridmap_named, NOT BY POKING ridMap WITH A COMPOSED KEY.
 *
 * This used to do ridMap.find("ChessProvider:ChessGame"), which was reading the
 * loader's map for a row keyed by the origin-affixed name. That key no longer
 * exists -- a module's lists are mirrored under the BARE name with the provider
 * on the row (EventNode::ridMirror) -- so both checks failed for the wrong
 * reason: the modules loaded fine, the test was looking in the old place.
 *
 * The accessor is also the better question regardless of spelling. What this
 * step means to assert is "that provider's list for that type is reachable from
 * here", and a raw find() on a hand-built key asserts the storage layout
 * instead, which is why it broke the moment the layout changed.
 */
            ETCS::Held<ETCS::Entity> probe;
            ETCS::EventNode* ldr = &ETCS::EventNode::getInstance();
            const bool loaded  = ETCS::etcs_ridmap_named(
                                     ldr, ETCS::Buffer("ChessProvider:ChessGame")) != nullptr;
            const bool loaded2 = ETCS::etcs_ridmap_named(
                                     ldr, ETCS::Buffer("LayoutProvider:Layout")) != nullptr;
            check(loaded,
                  "a module-hosted Shell.Run triggered a first-request module load");
            // The migration, not just the first bind: one Root moved between two
            // modules in a single execution, which is what Root::changeModule is
            // for and what a fresh-Root-per-spawn would never exercise.
            check(loaded2,
                  "...and a SECOND cold module in the same script, by migrating the same host");

            std::remove("st_cold.etcs");
            cold->call("Shell.Delete", "", ctx);
        }
    }

    // -- 5. A halted shell stops accepting work -----------------------------
    //
    // The skin closes one way. Halt is the Gate's Close, the latch is the
    // whole request, and what matters here is that the shell honours it: one
    // in teardown makes no child into an arena that is being reclaimed.
    {
        ETCS::Entity* dying = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        check(dying != nullptr, "a second shell spawns independently");
        if (dying)
        {
            dying->call("Shell.Create", "", ctx);
            Gate_* dg = gate_of(dying);

            dying->call("Shell.Detach", "before.etcs", ctx);
            check(children_of(dying).size() == 1, "it makes a child while open");

            dying->call("Shell.Halt", "", ctx);
            check(dg && !dg->IsOpen(), "Halt closes the skin");
            check(dying->hasTag(ETCS::Buffer("halted")),
                  "and the request is a flag on the state surface");
            check(dg && !dg->Open(ETCS::Buffer("")),
                  "a halted skin does not open again");

            dying->call("Shell.Detach", "after.etcs", ctx);
            check(children_of(dying).size() == 1,
                  "a halted shell refuses to make a child");

            dying->call("Shell.Delete", "", ctx);
        }

        // And from the other side: closing the skin by family IS the halt.
        ETCS::Entity* closed = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        if (closed)
        {
            closed->call("Shell.Create", "", ctx);
            Gate_* cg = gate_of(closed);
            check(cg && cg->Close() && !cg->IsOpen(), "Gate's Close is the same one-way halt");
            closed->call("Shell.Detach", "after_close.etcs", ctx);
            check(children_of(closed).empty(), "and the shell honours it the same way");
            closed->call("Shell.Delete", "", ctx);
        }
    }

    // -- 6. Report is a read, not a mutation --------------------------------
    sh->call("Shell.Report", "", ctx);
    check(has_iface(sh, "Gate"), "the shell is intact after reporting");

    /*
     * -- The console is a process resource, claimed by ONE shell -------------
     *
     * A Shell is an ordinary entity of which there can be many, and there is
     * exactly one stdin. So the console
     * is claimed by RID, and a shell that was never handed it cannot take it
     * by asking. Not a security boundary; the same kind of statement Pixels_
     * makes about owning its buffer.
     *
     * ReadLine is only ever exercised HERE on the refusal path. The owner's
     * ReadLine blocks on stdin by design, so a test that called it would hang
     * rather than fail -- which is why the console is claimed by `first` and
     * every read below is issued by `second`.
     *
     * The reply protocol is the thing under test as much as the guard:
     *   '+' <line>  a line (possibly empty)     '-' finished
     *   <nothing>   never dispatched -- which is what a refusal looks like
     */
    {
        ETCS::Entity* first  = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        ETCS::Entity* second = ETCS::spawn_entity("ShellProvider", "Shell", env, loader);
        check(first && second, "two Shells spawn independently");
        if (first && second)
        {
            first->call("Shell.Create", "", ctx);
            second->call("Shell.Create", "", ctx);

            ETCS::Buffer r;
            first->call(ETCS::Buffer("Shell.OpenConsole"), r, ctx);
            check(r.toString() == "+", "the first Shell to ask is given the console");

            r.clear();
            second->call(ETCS::Buffer("Shell.OpenConsole"), r, ctx);
            check(r.toString().empty(), "a second Shell asking for the console is refused");

            r.clear();
            r.writeString("prompt> ");
            second->call(ETCS::Buffer("Shell.ReadLine"), r, ctx);
            check(r.toString().empty(),
                  "a Shell that does not hold the console reads nothing "
                  "-- and an empty reply is 'finished', not 'you typed nothing'");

            r.clear();
            r.writeString("/tmp/nowhere.sock");
            second->call(ETCS::Buffer("Shell.Attach"), r, ctx);
            check(r.toString().empty(),
                  "attach is refused from a Shell without the console "
                  "-- the relay borrows a line editor it is not holding");

            // Released, so nothing later in this process inherits a claim on
            // stdin that no live shell is actually driving.
            r.clear();
            first->call(ETCS::Buffer("Shell.CloseConsole"), r, ctx);

            r.clear();
            second->call(ETCS::Buffer("Shell.OpenConsole"), r, ctx);
            check(r.toString() == "+",
                  "the console is claimable again once its holder closes it");
            r.clear();
            second->call(ETCS::Buffer("Shell.CloseConsole"), r, ctx);

            first->call("Shell.Delete", "", ctx);
            second->call("Shell.Delete", "", ctx);
        }
    }

    sh->call("Shell.Delete", "", ctx);

    /*
     * Drain before leaving, the way etcs.cc does.
     *
     * A detached job is a real std::thread, and destroying a joinable one
     * terminates the process -- which is exactly what happened the first time
     * this file ran CmdDetach to completion, since nothing else in the suite
     * had ever produced a detached thread to leave behind. Not core's bug: an
     * entry point that launches jobs owns draining them.
     */
    ETCS::shutdown_detached_executors();

    std::cout << "=== Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
    return g_fail == 0 ? 0 : 1;
}
