// ===========================================================================
// WindowRunTesterLoader.cc
//
// A window that a script makes, run by the script it detaches first
// (WindowProvider/scripts/window_run.etcs), as every script with a window does:
// it answers whoever asks from outside, it takes a size asked for on another
// thread, what is pressed reaches the key edge, and its cross ends the script
// that runs it.
// ===========================================================================
#include "../ETCS.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const std::string& what)
{
    (ok ? g_pass : g_fail)++;
    std::cout << (ok ? "  ok    " : "  FAIL  ") << what << std::endl;
}

static const char* const TITLE = "ETCS window run";

template <typename Asked>
static bool within_seconds(Asked&& asked)
{
    for (int i = 0; i < 300; ++i)
    {
        if (asked()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

#ifdef _WIN32
static HWND on_the_desktop() { return FindWindowA(nullptr, TITLE); }

// The way the desktop asks before it calls a window hung.
static bool answers()
{
    DWORD_PTR said = 0;
    return on_the_desktop() && SendMessageTimeoutA(on_the_desktop(), WM_NULL, 0, 0, SMTO_NORMAL, 3000, &said) != 0;
}
#endif

int main()
{
    WIRE_CONTEXT();

    // The closure the window's cross ends: this script's, not the process.
    ETCS::SignalFlag    interrupt{0}, terminate{0}, user1{0};
    ETCS::SignalContext sig;
    sig.tag          = ETCS::Buffer("window_run");
    sig.interrupt    = &interrupt;
    sig.terminate    = &terminate;
    sig.user1        = &user1;
    sig.closure_root = true;
    sig.setParent(&ETCS::RootSignalContext());
    ETCS::ExecutionContext script(&root, &sig);
#ifndef _WIN32
    // What a script detached in it calls with, as Run does when the desktop closes the window.
    ETCS::SignalFlag    own{0};
    ETCS::SignalContext member;
    member.interrupt = &own;
    member.setParent(&sig);
#endif

    std::istringstream lines(std::string("#!/usr/bin/env etcs\n"
        "spawn WindowProvider::Window main\n"
        "main.Create(640, 480, '") + TITLE + "')\n"
        "detach WindowProvider/scripts/window_run.etcs window=main\n");

    const auto first = std::this_thread::get_id();
    ETCS::DetachedRegistry& jobs = ETCS::DetachedRegistry::getInstance();
    ETCS::carry(ETCS::main_script(lines, ETCS::get_ace_root() + "/modules/window_run.etcs", script, [&](ETCS::ExecuteStatus how)
    {
        check(how == ETCS::ExecuteStatus::Ok && std::this_thread::get_id() != first,
              "[Window] the script that made it goes on beside it, on another thread");
        ETCS::Entity* window = ETCS::resolve_entity_anywhere(script.resolve_name("main"));
        View_* view = window ? static_cast<View_*>(window->getInterfacePointer(ETCS::Buffer("View"))) : nullptr;
        if (!view) { check(false, "[Window] it is there"); interrupt.tell(); return; }

        const auto takes = [&](uint32_t w, uint32_t h)
        {
            window->call("Window.ResizeTo", (std::to_string(w) + " " + std::to_string(h)).c_str(), ctx);
            return within_seconds([&] { const ViewLens at = view->Lens(); return at.width == w && at.height == h; });
        };
#ifdef _WIN32
        check(answers(), "[Window] it answers");
#endif
        check(takes(700, 500), "[Window] a size asked for on another thread arrives");
        check(takes(640, 480), "[Window] and the next one");

        const bool still = !jobs.main_members_finished();
#ifdef _WIN32
        PostMessageA(on_the_desktop(), WM_CLOSE, 0, 0);
#else
        window->call("Window.Close", "", member);
#endif
        check(still && within_seconds([&] { return jobs.main_members_finished(); }),
              "[Window] its cross ends the script that runs it");
        check(interrupt.load() != 0, "[Window] ...and the closure that opened it hears of it");
#ifdef _WIN32
        check(!on_the_desktop(), "[Window] ...and the window is gone");
#endif
        window->call("Window.Delete", "", ctx);
    }));
    jobs.join_main();

#ifndef _WIN32
    // The same from the prompt, twice: a script that is over when its window closes.
    // On Windows a window belongs to the thread that made it, here the prompt's.
    const std::string path = "wr_prompt.etcs";
    std::ofstream(path) << "#!/usr/bin/env etcs\n#IMPORT ACE_ROOT/modules\n"
        "spawn WindowProvider::Window wr_window\n"
        "wr_window.Create(640, 480, '" << TITLE << "')\n"
        "detach WindowProvider/scripts/window_run.etcs window=wr_window\n";
    int asked = 0;
    ReplLineSource prompt = [&](const std::string&, std::string& out) -> bool
    {
        if (asked++ == 0) { out = path; return true; }
        const auto    name   = ETCS::live_global("wr_window");
        ETCS::Entity* window = name ? ETCS::resolve_bound_entity(*name) : nullptr;
        ETCS::Entity* shell  = window ? window->getParent() : nullptr;
        check(shell != nullptr, asked == 2 ? "[Window] a script at the prompt made it, in the script's Shell"
                                           : "[Window] ...and the same script goes again");
        if (!shell) { out = "exit"; return true; }
        const ETCS::RID made = name->rid, in = shell->getRID();
        ETCS::SignalContext member;
        ETCS::SignalFlag    own{0};
        member.interrupt = &own;
        {
            std::lock_guard<std::mutex> lock(jobs.mutex_);
            for (const auto& e : jobs.executors_)
                if (e->creator && !e->finished.load()) member.setParent(&e->local_sig);
        }
        window->call("Window.Close", "", member);
        check(within_seconds([&] { return !ETCS::resolve_entity_anywhere(made) && !ETCS::resolve_entity_anywhere(in); }),
              "[Window] ...its cross takes down the Shell and what is in it, with the script long over");
        out = asked == 2 ? path : std::string("exit");
        return true;
    };
    check(repl_shell_loop_with(ctx, prompt) && !ctx.isInterrupted(), "[Window] ...and the prompt stays");
    std::remove(path.c_str());
#endif
    ETCS::shutdown_detached_executors();
    ETCS::PendingUnloadRegistry::getInstance().join_all();

    std::cout << g_pass << " passed, " << g_fail << " failed" << std::endl;
    return g_fail ? 1 : 0;
}
