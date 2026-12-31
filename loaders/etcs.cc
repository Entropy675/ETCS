// ETCS_REPL_SHELL says what this binary should DO, not what compiles into it.
//
// With it: load the Shell provider, take the terminal it exports, and drop the
// operator into the navigator. Without it: run the initial script, then block
// until every `detach`ed job it spawned has finished (wait_for_environment
// _drain, CommandExecutor.h), or accept control sessions on --listen. Both
// binaries compile from this source file and contain the same code -- only the
// top-level loop differs.
//
// It USED to select code, back when the terminal was ShellREPL.h beside core.
// It no longer can: the terminal is ShellProvider.so, an ordinary module the
// loader dlopens, so an interactive runtime needs that file present at RUNTIME
// rather than a flag present at build time. A build carrying the flag with no
// provider to find says so and drains instead of prompting.
//
// BUILD-SIDE, unchanged: whichever Makefile target produces the interactive
// `etcs` must pass -DETCS_REPL_SHELL. A target without it is the
// daemon/environment binary.
#undef ETCS_PRODUCTION_BUILD
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#endif
#include "../ETCS.h"
#include "WebStart.h"
#include <fstream>
#include <iostream>
#include <string>

// COLOR_WARN/COLOR_RESET (and every other COLOR_* macro) come from
// core/CommandExecutor.h, which arrives with ETCS.h in any executor host.
// They are RUNTIME conditionals now rather than build-mode literals: real
// ANSI codes when stdout is a terminal, empty strings when it is a pipe or a
// file, in either binary. No fallback needed here.


#if defined(__EMSCRIPTEN__)
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include <cstring>

/*
 * What a page takes for this file, whatever its script names. `pool` is the
 * workers of the loader's pool; `threads` are its watchdog, the
 * loader's ordering thread, the start script's, the prompt's and the end's.
 * `each` is what a module starts: its ordering thread, and the pool's as well
 * where a module has its own. The build says how large a stack it links (ace,
 * loaders/Makefile). Without that the memory is a fixed one, and nothing is
 * stated.
 */
#if defined(ETCS_WEB_STACK_KB)
#define ETCS_WEB_TEXT_(x) #x
#define ETCS_WEB_TEXT(x)  ETCS_WEB_TEXT_(x)
#if ETCS_SHARED_THREAD_POOL
#define ETCS_WEB_EACH "1"
#else
static_assert(DEFAULT_THREAD_POOL_THREADS == 4, "each= counts a module's own pool");
#define ETCS_WEB_EACH "7"
#endif
ETCS_WEB_TAKES("kb=3000 threads=5 pool=" ETCS_WEB_TEXT(DEFAULT_THREAD_POOL_THREADS)
               " each=" ETCS_WEB_EACH " stack=" ETCS_WEB_TEXT(ETCS_WEB_STACK_KB))
#endif

/*
 * WHAT IS TYPED ON THE PAGE. The page hands over a line; the thread at the
 * prompt takes it (lsh::read_line, ShellProvider/Web/WebTerminal.h). A line
 * that arrives is a crossing, so the thread asleep at the prompt wakes on it
 * and nothing looks at the queue in between.
 *
 * The lines stay here after they are taken, for the arrow keys.
 */
namespace {
std::mutex              g_typed_mu;
std::deque<std::string> g_typed;          // not taken yet
std::deque<std::string> g_recall;         // every line, newest last
size_t                  g_recall_at = 0;
bool                    g_at_prompt = false;

std::thread             g_script_thread;             // the start script's
void                  (*g_let_go_of_root)() = nullptr;
std::atomic<bool>       g_ending{false};             // etcs_web_end was asked for
}
extern "C" {

EMSCRIPTEN_KEEPALIVE
void etcs_web_type_line(const char* line)
{
    if (!line) return;
    {
        std::lock_guard<std::mutex> lock(g_typed_mu);
        g_typed.emplace_back(line);
        if (*line && (g_recall.empty() || g_recall.back() != line)) g_recall.emplace_back(line);
        if (g_recall.size() > 200) g_recall.pop_front();
        g_recall_at = g_recall.size();
    }
    ETCS::Cross();
}

// The line `step` away from the one last shown; past the newest is empty.
EMSCRIPTEN_KEEPALIVE
const char* etcs_web_recall_line(int step)
{
    static std::string held;
    std::lock_guard<std::mutex> lock(g_typed_mu);
    if (step < 0 && g_recall_at > 0)               --g_recall_at;
    if (step > 0 && g_recall_at < g_recall.size()) ++g_recall_at;
    held = g_recall_at < g_recall.size() ? g_recall[g_recall_at] : std::string();
    return held.c_str();
}

// Ctrl+C, for what is running. With nothing running the prompt is what is up,
// and a prompt with no other way back to it isn't ended.
EMSCRIPTEN_KEEPALIVE
void etcs_web_interrupt()
{
    {
        std::lock_guard<std::mutex> lock(g_typed_mu);
        if (g_at_prompt) return;
    }
    global_signal_handler(SIGINT);
}

/*
 * THE END OF THE RUN, where a process would leave main. A page can only drop a
 * runtime's threads and hope, and a browser may keep a thread that is asleep in
 * a wait, with the memory it sleeps on. So the runtime ends its own: every body
 * hears the signal and closes, the scripts and the prompt are waited for, the
 * Root goes, each module stops its threads, and the loader's go last.
 *
 * On a thread of its own, because it waits and the page's thread can't. When
 * it is through, the page's thread lets the workers go and the document hears
 * `etcsended`. Asked again, it goes on with the one end there is.
 */
EMSCRIPTEN_KEEPALIVE
void etcs_web_end()
{
    if (g_ending.exchange(true)) return;
    std::thread([]
    {
        ETCS::shutdown_detached_executors();
        if (g_script_thread.joinable()) g_script_thread.join();
#ifdef ETCS_REPL_SHELL
        if (web_repl_thread().joinable()) web_repl_thread().join();
#endif
        ETCS::await_scopes_closed();
        ETCS::PendingUnloadRegistry::getInstance().join_all();
        if (g_let_go_of_root) g_let_go_of_root();
        unload_modules();
        ETCS::EventNode::getInstance().stream.stop();
        ETCS::ThreadPool::getInstance().trigger_shutdown_drain();
        emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), [](void*)
        {
            EM_ASM({
                PThread.terminateAllThreads();
                window.dispatchEvent(new Event('etcsended'));
            });
        }, nullptr);
    }).detach();
}

/*
 * NOBODY WAITS FOR A RUNTIME THAT IS GONE. The page's thread always has one
 * Atomics.waitAsync open on its own mailbox, and Firefox keeps the memory and
 * the window of a wait that nobody wakes. So it is woken at both ends: when the
 * run has ended, and when the page is closed, left or loaded again. A page the
 * browser keeps for its back button (`persisted`) comes back and goes on.
 *
 * ABORT is what emscripten sets at an exit: a callback that comes after it does
 * nothing, so the wait isn't opened again.
 */
static void wake_the_page_at_the_end()
{
    EM_ASM({
        const wake = function (ev) {
            if (ev.persisted) return;
            ABORT = true;
            Atomics.notify(HEAP32, _pthread_self() >> 2);
        };
        window.addEventListener('etcsended', wake);
        window.addEventListener('pagehide', wake);
    });
}

// The start script stopped with an error, or never began. The document hears
// `etcsstopped`; the prompt is still there.
static void start_script_stopped()
{
    if (!g_ending.load()) MAIN_THREAD_ASYNC_EM_ASM({ window.dispatchEvent(new Event('etcsstopped')); });
}

// The next line, if there is one. The caller sleeps on the crossing word.
EMSCRIPTEN_KEEPALIVE
int etcs_web_take_line(char* out, int cap)
{
    if (!out || cap < 2) return 0;
    std::lock_guard<std::mutex> lock(g_typed_mu);
    g_at_prompt = g_typed.empty();
    if (g_at_prompt) return 0;
    std::string line = std::move(g_typed.front());
    g_typed.pop_front();
    if ((int)line.size() >= cap) line.resize((size_t)cap - 1);
    std::memcpy(out, line.data(), line.size());
    out[line.size()] = '\0';
    return 1;
}

/*
 * THE NAVIGATOR'S MENU, AS BUTTONS, which terminal.js shows in its button view.
 * Each carries the line it stands for, and pressing one types it.
 */
static void draw_menu(const std::vector<ReplMenuItem>& items)
{
    // One entry a line, its parts between tabs: none of them holds either.
    auto* text = new std::string;
    for (const auto& it : items)
        *text += it.send + "\t" + it.label + "\t" + (it.args ? it.hint : std::string()) + "\n";
    emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), [](void* arg)
    {
        std::unique_ptr<std::string> menu(static_cast<std::string*>(arg));
        EM_ASM({
            const keys = document.getElementById('etcs-keys');
            if (!keys) return;
            keys.replaceChildren();
            for (const row of UTF8ToString($0).trim().split('\n'))
            {
                const at = row.split('\t');
                const key = document.createElement('button');
                key.type = 'button';
                key.dataset.line = at[0];
                if (at[2]) key.dataset.more = at[2];
                key.textContent = at[1];
                keys.append(key);
            }
        }, menu->c_str());
    }, text);
}

/*
 * ONE SCRIPT LINE, CALLED FROM THE PAGE.
 *
 *     etcs_web_call("input", "Pointer", "412, 22")
 *
 * is the JS spelling of
 *
 *     input.Pointer(412, 22)
 *
 * and it goes through the same dispatch the executor uses for an ordinary action
 * -- resolve the name, build "<Tag>.<Work>", hand the argument text to the work
 * function to parse. Nothing here knows what any particular work function means,
 * which is the point: every verb a module exports is reachable from the page the
 * moment the module is loaded, with no per-verb glue to write and nothing to keep
 * in step.
 *
 * BY GLOBAL NAME, NOT BY RID, and that is not only convenience. A RID is a full
 * 64-bit hash; a JS number carries 53 bits, so a RID that crossed this boundary
 * as a number would arrive silently wrong for most values. Names are what the
 * script already introduced -- a boot script runs as root, so its names ARE the
 * globals (run_root_script sets is_root) -- and they are what a reader of the
 * page and a reader of the script can match up by eye.
 *
 * Returns 1 if the call was dispatched, 0 if the name does not resolve. It does
 * NOT report what the work function decided: a work function's answer is its own
 * business (it logs), and a bool here would suggest this layer knew.
 *
 * ON THE CALLING THREAD, which for a DOM handler is the main thread, and that
 * bounds what this is good for: discrete events -- a click, a key, a button --
 * not a stream. A call per pointer move would put the page's event loop behind
 * the module's stream for every sample; that traffic belongs on an edge
 * (ProducePointer -> ConsumePointer), which is why the window has one.
 */
EMSCRIPTEN_KEEPALIVE
int etcs_web_call(const char* name, const char* work, const char* args)
{
    if (!name || !*name || !work || !*work) return 0;
    if (g_ending.load() || !ETCS::EventNode::alive()) return 0;

    auto bound = ETCS::live_global(name);
    if (!bound)
    {
        ETCS_LOG("ETCS", "etcs_web_call: '" << name << "' is not a live global name. "
                 "A boot script's own names become the globals; anything else has to "
                 "be spawned before the page can reach it.");
        return 0;
    }
    ETCS::Entity* target = ETCS::resolve_bound_entity(*bound);
    if (!target)
    {
        ETCS_LOG("ETCS", "etcs_web_call: '" << name << "' (RID:" << bound->rid
                 << ") no longer resolves.");
        return 0;
    }

    ETCS::Buffer act;
    act.write((bound->tag + "." + work).c_str());
    ETCS::Buffer payload;
    if (args && *args) payload.write(args);

    try
    {
        target->call(act, payload, ETCS::RootSignalContext());
    }
    catch (const std::exception& ex)
    {
        ETCS_LOG("ETCS", "etcs_web_call: " << name << "." << work << " threw: "
                 << ex.what());
        return 0;
    }
    catch (...)
    {
        ETCS_LOG("ETCS", "etcs_web_call: " << name << "." << work
                 << " threw an unknown exception.");
        return 0;
    }
    return 1;
}

/*
 * ── what the runtime prints ──────────────────────────────────────────────
 *
 * A WRITE IS AN APPEND. Printing through the page costs the printing thread a
 * turn of the page's own thread, per line, and a start prints thousands. So
 * std::cout and std::cerr append to one string, and the first append after the
 * string was last taken asks the page's thread, once, to come and take it. What
 * is written until it comes goes in the same piece. With nothing printed nobody
 * asks and nobody looks.
 *
 * THE TERMINAL IS A SHELL'S (ShellProvider/Web/WebTerminal.h). It hands over
 * where to put the text when it opens (etcs_web_terminal) and gets everything
 * printed before that in its first piece. A runtime with no terminal keeps the
 * newest megabyte.
 *
 * std::cerr goes to the browser's console as well, for the last words of a
 * process that is about to stop.
 */
namespace {
using TerminalWrite = void (*)(const char* text, int size);

constexpr size_t PRINTED_CAP = 1u << 20;
std::mutex    g_printed_mu;
std::string   g_printed;
TerminalWrite g_terminal = nullptr;
bool          g_take_asked = false;

void take_printed(void*)
{
    std::string   text;
    TerminalWrite terminal;
    {
        std::lock_guard<std::mutex> lock(g_printed_mu);
        text.swap(g_printed);
        g_take_asked = false;
        terminal = g_terminal;
    }
    if (terminal && !text.empty()) terminal(text.data(), static_cast<int>(text.size()));
}

void print(const char* text, size_t n)
{
    {
        std::lock_guard<std::mutex> lock(g_printed_mu);
        g_printed.append(text, n);
        if (g_printed.size() > PRINTED_CAP) g_printed.erase(0, g_printed.size() - PRINTED_CAP);
        if (!g_terminal || g_take_asked) return;
        g_take_asked = true;
    }
    emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
                           take_printed, nullptr);
}

class PrintBuf : public ::std::streambuf
{
public:
    explicit PrintBuf(FILE* also = nullptr) : also_(also) {}
protected:
    int overflow(int c) override
    {
        if (c == traits_type::eof()) return traits_type::not_eof(c);
        const char ch = static_cast<char>(c);
        xsputn(&ch, 1);
        return c;
    }
    ::std::streamsize xsputn(const char* s, ::std::streamsize n) override
    {
        print(s, static_cast<size_t>(n));
        if (also_) ::std::fwrite(s, 1, static_cast<size_t>(n), also_);
        return n;
    }
private:
    FILE* also_;
};
}

EMSCRIPTEN_KEEPALIVE
void etcs_web_terminal(TerminalWrite terminal)
{
    {
        std::lock_guard<std::mutex> lock(g_printed_mu);
        g_terminal = terminal;
        if (!terminal || g_take_asked) return;
        g_take_asked = true;
    }
    emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
                           take_printed, nullptr);
}

} // extern "C"
#endif

static int run(int argc, char* argv[])
{
#if !defined(__EMSCRIPTEN__)
    // ace's questions for the loader that holds the key (core/Trust.h). Before
    // anything starts: they load no module and print one answer.
    if (const int rc = ETCS::trust::cli(argc, argv); rc >= 0) return rc;
#endif
    shell_startup();
    ETCS::trust::untrusted_banner();                // an untrusted build says so first (core/Trust.h)
#if defined(__EMSCRIPTEN__)
    /*
     * STATIC HERE, because main() does not outlive the session in a browser.
     *
     * drive_main_loop_then_exit hands the REPL to a Worker and returns, so main()
     * returns while that thread is still running and noExitRuntime keeps the page
     * alive around it. As ordinary locals these would take the SignalContext the
     * REPL thread uses, and the Root its entities are parented to, down with them.
     *
     * Otherwise identical to WIRE_CONTEXT, ctx included -- still parented to
     * RootSignalContext(), so signal authority is unchanged.
     */
    static ETCS::SignalContext ctx;
    ctx.setParent(&ETCS::RootSignalContext());
    static std::optional<ETCS::Root> held;
    ETCS::Root& root = held.emplace(ctx);
    g_let_go_of_root = [] { held.reset(); };
    static ETCS::ExecSource loader{"(loader)", 0};
    static ETCS::ExecutionContext env(&root, &ctx);
#else
    WIRE_CONTEXT();
#endif
#if defined(__EMSCRIPTEN__)
    // 1) Bind modules on THIS thread via attachModule (no ChangeModuleEvent).
    //    Ordering thread is still deferred — no concurrent LoaderStream consumer.
    ETCS::preload_web_modules(ctx);
    // 2) Then arm ThreadPool workers + loader ordering thread for the rest of the run.
    etcs_boot_runtime_threads();
#endif
    // drive_main_loop_then_exit (CommandExecutor.h) is what every path through
    // main() funnels through so that, once whichever top-level loop
    // applies actually returns -- the user leaving the REPL (`exit`/
    // `quit`, or Ctrl+C breaking repl_shell_loop's own signal check), or
    // wait_for_environment_drain unblocking (every detached job finished,
    // or an interrupt/terminate signal) -- any still-running `detach`ed
    // background scripts get signalled to stop and are joined before the
    // process exits, exactly once, regardless of which branch ran. It
    // takes ctx explicitly now rather than closing over it, since it no
    // longer lives here as a local lambda.
    // A re-sync's restart (core/Trust.h): etcs --resynced <kernel> ...
    if (argc >= 3 && std::string_view(argv[1]) == "--resynced")
    {
        ETCS::trust::resync_notice(std::string("re-synced to ") + argv[2] + ".");
        argv += 2;
        argc -= 2;
    }
    if (argc < 2)
    {
        // ── No script given ───────────────────────────────────────────────────
        // REPL build: load the Shell provider and prompt.
        // Drain build: nothing was ever run, so DetachedRegistry is empty and
        // wait_for_environment_drain returns immediately (see its own comment,
        // CommandExecutor.h, on why an empty registry is correct-and-trivial,
        // not an error) -- this is a legitimate, if uninteresting, no-op.
        return drive_main_loop_then_exit(ctx, 0);
    }
    // ── Script file mode ──────────────────────────────────────────────────────
    // Usage: etcs <script.etcs> [name=RID ...]
    // Example:
    //   etcs migrate.etcs source=42 dest=97
    // Check for quiet mode flag
    if (argc >= 2 && (std::string_view(argv[1]) == "-q" || std::string_view(argv[1]) == "--quiet"))
    {
        if (argc < 3) {
            std::cerr << COLOR_WARN << "etcs: -q requires a script file argument" << COLOR_RESET << "\n";
            return 1;
        }
        // `log all file`, ahead of the script. `log all term` brings them back.
        ETCS::set_log_destination(true);
        // Shift args down
        argv++;
        argc--;
    }
    // ── Control socket ────────────────────────────────────────────────────
    // etcs --listen <socket> [script.etcs] [name=RID ...]
    //
    // Flag-first, matching -q's own convention above. With a socket the
    // headless build accepts control sessions instead of draining, and stays
    // up until a signal with or without anything running (see
    // run_control_listener, CommandExecutor.h).
    std::string listen_path;
    if (argc >= 2 && std::string_view(argv[1]) == "--listen")
    {
        if (argc < 3)
        {
            std::cerr << COLOR_WARN << "etcs: --listen requires a socket path"
                      << COLOR_RESET << "\n";
            return 1;
        }
        listen_path = argv[2];
        argv += 2;
        argc -= 2;
    }

    // ── Resume ────────────────────────────────────────────────────────────
    // etcs --resume <script.etcs> [name=RID ...]
    //
    // Run the same start script, and let what was kept of its last run be put
    // back where the script says so: a stream from what kept it to a Shell
    // (Shell::Resume). Nothing here knows what keeps it. Without the flag that
    // line does nothing and the script starts a new run.
    if (argc >= 2 && std::string_view(argv[1]) == "--resume")
    {
        if (argc < 3)
        {
            std::cerr << COLOR_WARN << "etcs: --resume requires a script file argument"
                      << COLOR_RESET << "\n";
            return 1;
        }
        ETCS::getLoader().resume = true;
        argv++;
        argc--;
    }

    // A socket with no script is legitimate: an empty runtime that waits to
    // be told what to do.
    if (argc < 2)
        return drive_main_loop_then_exit(ctx, 0, listen_path);

    const std::string filepath = argv[1];

    std::ifstream file(filepath);
    if (!file.is_open())
    {
        std::cerr << COLOR_WARN << "etcs: cannot open script file '"
                  << filepath << "'" << COLOR_RESET << "\n";
        return drive_main_loop_then_exit(ctx, 1);
    }

    ETCS::getLoader().start_scripts = ETCS::start_scripts_of(filepath);

    ETCS::ExecutionContext script_ctx;
    script_ctx.sig = &ctx;
    script_ctx.root_entity = &root;

    // Parse name=RID injection arguments
    for (int i = 2; i < argc; ++i)
    {
        std::string arg = argv[i];
        auto eq = arg.find('=');
        if (eq == std::string::npos || eq == 0 || eq == arg.size() - 1)
        {
            std::cerr << COLOR_WARN << "etcs: invalid injection argument '"
                      << arg << "' -- expected name=RID" << COLOR_RESET << "\n";
            return drive_main_loop_then_exit(ctx, 1);
        }
        std::string name    = arg.substr(0, eq);
        std::string rid_str = arg.substr(eq + 1);
        // Validate name
        bool valid_name = true;
        for (char c : name)
            if (!std::isalnum((unsigned char)c) && c != '_') { valid_name = false; break; }
        if (!valid_name || name.empty())
        {
            std::cerr << COLOR_WARN << "etcs: invalid name '" << name
                      << "' in injection argument '" << arg << "'" << COLOR_RESET << "\n";
            return drive_main_loop_then_exit(ctx, 1);
        }
        // Parse RID
        try {
            size_t end;
            unsigned long long rid = std::stoull(rid_str, &end);
            if (end != rid_str.size()) throw std::invalid_argument("trailing chars");
            
            // Resolved HERE, not deferred. A binding carries its
            // Module::Tag now (action lines no longer state one), and
            // an injected RID is the one place that pair is not
            // already known -- so it is recovered from the entity
            // itself, which also settles liveness at capture time.
            ETCS::Entity* e = ETCS::resolve_entity_anywhere(static_cast<ETCS::RID>(rid));
            if (!e)
            {
                std::cerr << COLOR_WARN << "etcs: RID " << rid
                          << " (for '" << name << "') does not resolve to a "
                             "live entity." << COLOR_RESET << "\n";
                return drive_main_loop_then_exit(ctx, 1);
            }
            script_ctx.bind(name, ETCS::NameBinding{
                static_cast<ETCS::RID>(rid), 
                e->getSourceModule().toString(), 
                e->getSourceTag().toString()
            });
            ETCS_LOG("ETCS", "Injected: " << name << " -> RID:" << rid
                     << " (" << e->getSourceModule().toString()
                     << "::" << e->getSourceTag().toString() << ")");
        }
        catch (...) {
            std::cerr << COLOR_WARN << "etcs: invalid RID '" << rid_str
                      << "' in injection argument '" << arg << "'" << COLOR_RESET << "\n";
            return drive_main_loop_then_exit(ctx, 1);
        }
    }

    // Run the script. If the user hits Ctrl+C, global_signal_handler sets 
    // g_sig_int = 1, which causes blocking loops (like Listen) to gracefully break.
    //
    // run_script returning here means only THIS script's own lines are
    // exhausted — any `detach`ed background scripts it launched keep running
    // independently (see drive_main_loop_then_exit above and the comment on
    // run_script's return path in CommandExecutor.h). That's what lets a
    // script that detaches a long-running server and has nothing left to do
    // fall straight through to whichever top-level loop applies below,
    // instead of blocking here waiting for the server to stop -- on a REPL
    // build that's the interactive shell; on a drain build that's
    // wait_for_environment_drain, which is exactly the gserver.etcs shape
    // this whole switch was added for: run the two `detach` lines, then
    // block on the environment they set up, no prompt involved at all.
#if defined(__EMSCRIPTEN__)
    /*
     * THE SCRIPT RUNS ON A WORKER, so that the same .etcs file runs here and on
     * the OS side without being written differently for the browser.
     *
     * A top-level `->` edge, or a Window.Run, holds the thread that stated it for
     * as long as the edge lives -- which on the OS side is the point: the script
     * thread is where a session waits. In a browser the thread reading argv[1] is
     * the page's, and holding it stops the event loop that delivers every GLFW
     * event the script is waiting for, so the page freezes with the window half
     * built. Running the script off that thread makes the blocking form correct
     * again, and a script that returns immediately is unaffected.
     *
     * Not joined here for the same reason: joining would put the wait back on
     * the main thread. The runtime outlives main() here (see the static context
     * above), so the thread keeps its script's entities alive. The end of the
     * run waits for it (etcs_web_end).
     *
     * Modules are already open and the pool is already armed at this point.
     */
    {
        static std::string  s_script_path = filepath;
        static std::ifstream s_script_file(std::move(file));
        static ETCS::ExecutionContext s_script_ctx = script_ctx;
        ETCS_LOG("ETCS", "[trace] handing '" << s_script_path << "' to a worker");
        g_script_thread = std::thread([]() {
            ETCS_LOG("ETCS", "[trace] web script thread: entered for '" << s_script_path << "'");
            try
            {
                ETCS::carry(ETCS::main_script(s_script_file, s_script_path, s_script_ctx, [](ETCS::ExecuteStatus how)
                {
                    ETCS_LOG("ETCS", "[trace] web script thread: '" << s_script_path << "' returned");
                    if (how != ETCS::ExecuteStatus::Ok) start_script_stopped();
                }));
                ETCS::DetachedRegistry::getInstance().join_main();
            }
            catch (const std::exception& ex)
            {
                // An exception escaping a pthread is std::terminate, and in a
                // Worker that reaches the page with no message at all.
                ETCS_LOG("ETCS", "web script thread: '" << s_script_path
                         << "' threw -- " << ex.what());
            }
            catch (...)
            {
                ETCS_LOG("ETCS", "web script thread: '" << s_script_path
                         << "' threw a non-std exception.");
            }
        });
    }
    return drive_main_loop_then_exit(ctx, 0, listen_path);
#else
    /*
     * THIS THREAD MAKES WHAT THE SCRIPT MAKES BEFORE ITS FIRST DETACH, AND THEN
     * GOES ON WITH THAT DETACHED SCRIPT. What is left of the first one goes on on
     * another thread, and so does what comes after it. A window belongs to the
     * thread that made it, so the script that holds one is detached first.
     */
    int code = 0;
    ETCS::carry(ETCS::main_script(file, filepath, script_ctx, [&](ETCS::ExecuteStatus how)
    {
        // A prompt or a control socket goes on after a Ctrl+C that ended the
        // script, so there the flag is cleared. With neither, that Ctrl+C was for
        // the whole runtime, and whatever the script left running hears it too.
#ifdef ETCS_REPL_SHELL
        g_sig_int = 0;
#else
        if (!listen_path.empty()) g_sig_int = 0;
#endif
        // A script that could not run to its end is a failure. One that was told to
        // stop (Vanished) or asked to (Exit) is not.
        const bool failed = how == ETCS::ExecuteStatus::Error || how == ETCS::ExecuteStatus::Unmet
                         || how == ETCS::ExecuteStatus::Fatal;
        code = drive_main_loop_then_exit(ctx, failed ? 1 : 0, listen_path);
    }));
    ETCS::DetachedRegistry::getInstance().join_main();
    return code;
#endif
}

#if defined(__EMSCRIPTEN__)
/*
 * main RETURNS AT ONCE AND THE RUN BEGINS WHEN ITS FILES ARE HERE. The page
 * gives the arguments a command line would (Module.arguments); the script
 * among them is what WebStart reads.
 */
int main(int argc, char* argv[])
{
    static PrintBuf printed;
    static PrintBuf also_console(stderr);
    ::std::cout.rdbuf(&printed);
    ::std::cerr.rdbuf(&also_console);
    repl_menu_drawer = &draw_menu;
    wake_the_page_at_the_end();

    static std::vector<std::string> args(argv, argv + argc);
    std::string script;
    for (size_t i = 1; i < args.size() && script.empty(); ++i)
        if (args[i][0] != '-') script = args[i];

    WebStart::With(script, []
    {
        static std::vector<char*> argv_;
        for (auto& a : args) argv_.push_back(a.data());
        argv_.push_back(nullptr);
        if (run(static_cast<int>(args.size()), argv_.data()) != 0) start_script_stopped();
    });
    return 0;
}
#else
#ifdef _WIN32
// The console as the runtime writes to it: UTF-8, and colour by its escapes,
// which it takes once it is asked. At the end it is as it was.
struct ConsoleText
{
    HANDLE     out  = GetStdHandle(STD_OUTPUT_HANDLE);
    UINT       page = GetConsoleOutputCP();
    DWORD      mode = 0;
    const bool is   = GetConsoleMode(out, &mode) != 0;
    ConsoleText()  { if (is) { SetConsoleOutputCP(CP_UTF8); SetConsoleMode(out, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING); } }
    ~ConsoleText() { if (is) { SetConsoleOutputCP(page);    SetConsoleMode(out, mode); } }
};
#endif

int main(int argc, char* argv[])
{
#ifdef _WIN32
    const ConsoleText console;
#endif
    const int code = run(argc, argv);
    unload_modules();   // every Root is gone
    ETCS::trust::resync_exec();   // a re-sync ended this session: its successor starts in its place
    return code;
}
#endif
