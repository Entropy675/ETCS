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
#include <emscripten/threading.h>
#endif
#include "../ETCS.h"
#include <fstream>
#include <iostream>
#include <string>

// COLOR_WARN/COLOR_RESET (and every other COLOR_* macro) come from
// core/CommandExecutor.h, which arrives with ETCS.h in any executor host.
// They are RUNTIME conditionals now rather than build-mode literals: real
// ANSI codes when stdout is a terminal, empty strings when it is a pipe or a
// file, in either binary. No fallback needed here.


#if defined(__EMSCRIPTEN__)
// Force a line to the page terminal even when main is spinning (no stop-script needed).
inline void etcs_web_trace(const char* msg)
{
    EM_ASM({
        var s = UTF8ToString($0);
        if (typeof Module !== 'undefined' && Module.print)
            Module.print(s + (s.endsWith('\n') ? "" : '\n'));
        else
            console.log(s);
    }, msg);
    ::std::fflush(stdout);
    ::std::fflush(stderr);
}
#else
inline void etcs_web_trace(const char*) {}
#endif

#if defined(__EMSCRIPTEN__)
/*
 * Browser line queue on MAIN so Module.ccall hits real symbols (not side-module
 * stubs). Polling + emscripten_sleep live in CommandExecutor's ReplLineSource
 * as *direct* calls from the main module -- ASYNCIFY cannot unwind through
 * WorkBundle's indirect Shell.ReadLine path (unreachable on rewind).
 */
#include <deque>
#include <mutex>
#include <cstring>
#include "../core/ThreadPool.h"
namespace {
std::mutex g_etcs_web_line_mu;
std::deque<std::string> g_etcs_web_lines;
}
extern "C" {

EMSCRIPTEN_KEEPALIVE
void etcs_web_shell_push_line(const char* line)
{
    if (!line) return;
    std::lock_guard<std::mutex> lock(g_etcs_web_line_mu);
    g_etcs_web_lines.emplace_back(line);
}

EMSCRIPTEN_KEEPALIVE
int etcs_web_shell_try_pop_line(char* out, int cap)
{
    if (!out || cap < 2) return 0;
    std::lock_guard<std::mutex> lock(g_etcs_web_line_mu);
    if (g_etcs_web_lines.empty()) return 0;
    std::string line = std::move(g_etcs_web_lines.front());
    g_etcs_web_lines.pop_front();
    if ((int)line.size() >= cap) line.resize((size_t)cap - 1);
    std::memcpy(out, line.data(), line.size());
    out[line.size()] = '\0';
    return 1;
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
/*
 * IS THAT NAME UP YET -- the same question etcs_web_call answers as a side
 * effect, asked without making a call and without logging a complaint.
 *
 * WHY IT EARNS ITS OWN ENTRY POINT. A boot script's `spawn` is not on any clock
 * the page can see, so a page that wants to state something the moment the
 * runtime can hear it has to poll -- and polling with a real call means every
 * attempt before the script gets there prints "is not a live global name". The
 * paint page's own size statement does exactly this, correctly, and paid for it
 * with fourteen identical lines at the top of every boot log: a normal wait
 * wearing the costume of an error, which is worse than silence because it
 * trains a reader to skip the one time it means something.
 *
 * So the complaint stays loud in etcs_web_call, where a dead name really is a
 * mistake, and a page that means "not yet" says that instead.
 */
EMSCRIPTEN_KEEPALIVE
int etcs_web_has(const char* name)
{
    if (!name || !*name) return 0;
    if (!ETCS::EventNode::alive()) return 0;
    auto bound = ETCS::live_global(name);
    if (!bound) return 0;
    return ETCS::resolve_bound_entity(*bound) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE
int etcs_web_call(const char* name, const char* work, const char* args)
{
    if (!name || !*name || !work || !*work) return 0;
    if (!ETCS::EventNode::alive()) return 0;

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
 * THE SAME CALL, WITH AN ANSWER -- ANSWERED OFF THE ONE THREAD THAT CANNOT
 * AFFORD TO WAIT.
 *
 *     etcs_web_call_async(7, "game", "Request", "game/white/local/move/e2e4")
 *     // later, from C++: window.__etcs_call_done(7, 1, "<fen> ...")
 *
 * is the async spelling of `game.Request("game/white/local/move/e2e4")`: it
 * exists for the same reason `etcs_web_call` was not enough for chess -- a
 * move's whole point is the FEN it produces, and a fire-and-forget verb has
 * nowhere for that answer to go. An earlier version of this function
 * (`etcs_web_call_result`, same signature idea, a result buffer instead of a
 * callback) got the shape right and the thread wrong: it ran the resolve-
 * and-call sequence below INLINE, on whatever thread's `Module.ccall`
 * reached it, which for a DOM click handler is the browser's one real main
 * thread. That is fine for a verb with no wait behind it, and fatal for one
 * that has: ChessGame's `Request` blocks on `ChessOpEvent` until its
 * EventStream's ordering thread answers, exactly like HttpServer's own
 * `routeRequest` already does for every native request -- but HttpServer
 * only ever calls that from a ThreadPool worker (see ConnectionManager.h's
 * `enqueue`-then-`call` pattern), never from the one thread a browser page
 * cannot let block: the thread pumping window messages, which every pthread
 * worker this runtime depends on needs pumped to make progress at all.
 * Empirically, on this build, routing one `move` through the blocking
 * version froze the tab and then killed it -- not a hang to tune the
 * timeout on, a real deadlock: nothing left running that could ever
 * satisfy the wait.
 *
 * The fix is not to avoid the block -- `ChessOpEvent`'s wait is correct and
 * necessary -- it is to put it back on a thread built to survive it. This
 * function only ENQUEUES: `ETCS::ThreadPool::getInstance().enqueue(...)`
 * returns as soon as the task is queued, the same non-blocking push every
 * other ThreadPool caller in this codebase already relies on, so it is as
 * safe to call from the real main thread as `etcs_web_call` itself. The
 * resolve-act-call sequence -- unchanged from `etcs_web_call_result`, still
 * the same `Entity::call` every native caller uses -- now runs on the pool
 * worker that task lands on, where blocking is exactly what that thread is
 * for. When it returns (answer in hand, or not: name unresolved, threw), the
 * worker reaches back into the page the same way `etcs_web_shell_write`
 * already does from off-main-thread output: `MAIN_THREAD_EM_ASM`, which
 * proxies to the real browser main thread regardless of which thread calls
 * it, and invokes `window.__etcs_call_done(handle, ok, text)`.
 *
 * `handle` is the caller's own correlation id -- JS picks it (an
 * incrementing counter is enough) and this side only echoes it back, which
 * is what lets the JS wrapper resolve the right pending Promise when several
 * calls are in flight. `ok` is 0/1, matching `etcs_web_call`'s own return
 * convention (0: name never resolved, or the work function threw); `text`
 * is `restAsString()` when `ok`, empty otherwise -- there is no capacity
 * argument here because there is no caller-owned buffer to bound: the
 * string crosses back as an ordinary `UTF8ToString` argument, sized by
 * itself, not by a guess made before the answer existed.
 */
EMSCRIPTEN_KEEPALIVE
void etcs_web_call_async(int handle, const char* name, const char* work, const char* args)
{
    const std::string n = name ? name : "";
    const std::string w = work ? work : "";
    const std::string a = args ? args : "";

    ETCS::ThreadPool::getInstance().enqueue(
        ETCS::Priority::High, ETCS::RootSignalContext(),
        [handle, n, w, a]()
        {
            bool ok = false;
            std::string text;

            if (!n.empty() && !w.empty() && ETCS::EventNode::alive())
            {
                auto bound = ETCS::live_global(n);
                if (!bound)
                {
                    ETCS_LOG("ETCS", "etcs_web_call_async: '" << n << "' is not a "
                             "live global name. A boot script's own names become "
                             "the globals; anything else has to be spawned before "
                             "the page can reach it.");
                }
                else if (ETCS::Entity* target = ETCS::resolve_bound_entity(*bound))
                {
                    ETCS::Buffer act;
                    act.write((bound->tag + "." + w).c_str());
                    ETCS::Buffer payload;
                    if (!a.empty()) payload.write(a.c_str());

                    try
                    {
                        target->call(act, payload, ETCS::RootSignalContext());
                        text = payload.restAsString();
                        ok = true;
                    }
                    catch (const std::exception& ex)
                    {
                        ETCS_LOG("ETCS", "etcs_web_call_async: " << n << "." << w
                                 << " threw: " << ex.what());
                    }
                    catch (...)
                    {
                        ETCS_LOG("ETCS", "etcs_web_call_async: " << n << "." << w
                                 << " threw an unknown exception.");
                    }
                }
                else
                {
                    ETCS_LOG("ETCS", "etcs_web_call_async: '" << n << "' (RID:"
                             << bound->rid << ") no longer resolves.");
                }
            }

            MAIN_THREAD_EM_ASM({
                var handle = $0;
                var ok = $1;
                var text = UTF8ToString($2);
                if (typeof window.__etcs_call_done === 'function')
                    window.__etcs_call_done(handle, ok, text);
            }, handle, ok ? 1 : 0, text.c_str());
        });
}

/*
 * ── the terminal's output, in chunks rather than in lines ────────────────
 *
 * A LINE OF LOG USED TO COST A CROSS-THREAD PROXY AND A REFLOW. Every
 * ETCS_LOG reaching the browser went through MAIN_THREAD_EM_ASM, which BLOCKS
 * the calling thread until the main thread runs the body; then the page
 * postMessage'd it to the terminal frame, which built spans for it, appended
 * them to a live document and read scrollHeight to follow the tail -- a forced
 * synchronous layout, per line. Boot prints several thousand lines (the
 * manifest handshake alone is ~900 rows per module), so the terminal was not
 * showing the boot, it was pacing it.
 *
 * SO THE WRITERS ONLY ACCUMULATE. Appending to a string under a mutex is what
 * a write costs now -- no proxy, no DOM, no layout. The page drains the buffer
 * on its own clock (etcs_web_shell_drain) and hands the whole chunk to the
 * terminal in one go, so a hundred lines that arrive inside one frame are one
 * postMessage and one reflow instead of a hundred of each.
 *
 * NOTHING PUSHES PER WRITE, so the drain is the only way out and order holds.
 * A writer that finds no recent pull (a page that does not drain, a drain
 * starved by a busy main thread, or the hard cap) queues ONE drain on the main
 * thread and returns: an async request, never a wait -- a worker parked on a
 * busy main thread is the stall this buffer exists to remove. A writer ON the
 * main thread queues nothing; main() writes the whole module handshake before
 * it returns, and the page's timer drains it the moment it does.
 */
namespace {
std::mutex  g_shell_out_mu;
std::string g_shell_out;
double      g_shell_last_pull = 0.0;   // emscripten_get_now() of the last drain
bool        g_shell_pull_queued = false;

// How stale a pull has to be before a writer asks for one, and how much may
// pile up before it asks anyway (a hidden tab's timers are throttled, not
// stopped, so this is a ceiling and not the usual path).
constexpr double  SHELL_PULL_STALE_MS = 750.0;
constexpr size_t  SHELL_HARD_CAP      = 1u << 20;
}

namespace {
// The one place that decides, shared by the stdout redirect and by
// etcs_web_shell_write.
void shell_out_append(const char* text, size_t n)
{
    if (!text || n == 0) return;
    {
        std::lock_guard<std::mutex> lock(g_shell_out_mu);
        g_shell_out.append(text, n);
        if (g_shell_pull_queued || emscripten_is_main_browser_thread()) return;
        const bool nobody_pulling = (emscripten_get_now() - g_shell_last_pull) > SHELL_PULL_STALE_MS;
        if (!nobody_pulling && g_shell_out.size() < SHELL_HARD_CAP) return;
        g_shell_pull_queued = true;
    }
    // Queued after the lock is released: the drain takes it.
    MAIN_THREAD_ASYNC_EM_ASM({
        var t = UTF8ToString(_etcs_web_shell_drain());
        if (!t) return;
        if (typeof window.etcsTermWrite === 'function')
            window.etcsTermWrite(t);
        else if (typeof Module !== 'undefined' && Module.print)
            Module.print(t);
    });
}

/*
 * ── std::cout, into the same buffer ──────────────────────────────────────
 *
 * AND THIS IS THE ONE THAT MATTERED. ETCS_LOG's default sink is std::cout and
 * it flushes per line (Log.h says why: one line, one write, so a transcript
 * cannot interleave mid-line). Under emscripten that flush is a write to
 * stdout, stdout is emscripten's `out()`, and out() calls Module.print -- and
 * from a pthread the whole path is PROXIED TO THE MAIN THREAD, which blocks
 * the logging thread until the main thread gets a turn. Measured: the boot
 * script's output arrived at a flat ~54 lines a second, about 18ms each --
 * one main-thread turn per line -- and the paint page took ~60s to draw a
 * canvas the runtime had finished building in 0.6s. The terminal was not
 * showing the boot, it was pacing it.
 *
 * So cout goes here instead: an append under a mutex, no FS, no proxy, no DOM.
 * The page drains it (etcs_web_shell_drain) and hands the terminal one chunk
 * per tick. Nothing about WHAT is logged changes, and the per-line flush stays
 * exactly as atomic as it was -- a flush now costs a string append.
 *
 * stderr is left alone: it is rare, it is what an abort has time to say, and a
 * buffered channel is the wrong place for the last words of a dying process.
 */
class ShellOutBuf : public ::std::streambuf
{
protected:
    int overflow(int c) override
    {
        if (c == traits_type::eof()) return traits_type::not_eof(c);
        const char ch = static_cast<char>(c);
        shell_out_append(&ch, 1);
        return c;
    }
    ::std::streamsize xsputn(const char* s, ::std::streamsize n) override
    {
        shell_out_append(s, static_cast<size_t>(n));
        return n;
    }
};
}

/*
 * The navigator's current menu, as JSON (CommandExecutor.h, repl_menu_publish):
 * what the page draws as buttons when it is showing buttons rather than a
 * command line. Polled on the drain's clock; a serial inside says whether it
 * moved. Main thread only, same string-lifetime bargain as the drain.
 */
extern "C" EMSCRIPTEN_KEEPALIVE
const char* etcs_web_shell_menu()
{
    static std::string held;
    held = repl_menu_json();
    return held.c_str();
}

/*
 * The runtime's latest notice (CommandExecutor.h, repl_notice_publish), for a
 * page to show above its loading mark while that is up: a re-sync. Polled on
 * the drain's clock; a serial inside says whether it is new.
 */
extern "C" EMSCRIPTEN_KEEPALIVE
const char* etcs_web_notice()
{
    static std::string held;
    held = repl_notice_json();
    return held.c_str();
}

/*
 * A MEMBER'S STANDING LENT TO THIS TAB (core/Trust.h, take_lent). The page
 * asks for the key its links are vouched for with -- a session key, made for
 * this tab and forgotten with it -- has the portal lend it a member's
 * standing (CryptProvider's Registrar, portal/lend), and hands the chain in:
 * "" when taken, else why not. Same string-lifetime bargain as the drain.
 */
extern "C" EMSCRIPTEN_KEEPALIVE
const char* etcs_web_link_key()
{
    static std::string held;
    std::string why;
    if (!ETCS::trust::session_link_pub(held, why)) held.clear();
    return held.c_str();
}
// The epoch this loader runs in, hex: what a lending is asked for.
extern "C" EMSCRIPTEN_KEEPALIVE
const char* etcs_web_epoch()
{
    static std::string held;
    held = ETCS::trust::hex(ETCS::trust::loader_epoch().data(), 32);
    return held.c_str();
}
extern "C" EMSCRIPTEN_KEEPALIVE
const char* etcs_web_lend(const char* chain_hex)
{
    static std::string held;
    held = ETCS::trust::take_lent(chain_hex ? chain_hex : "");
    return held.c_str();
}

extern "C" EMSCRIPTEN_KEEPALIVE
const char* etcs_web_shell_drain()
{
    // MAIN THREAD ONLY, and the string outlives the call because ccall's
    // 'string' return copies it out before anything can run again here.
    static std::string held;
    std::lock_guard<std::mutex> lock(g_shell_out_mu);
    held.swap(g_shell_out);
    g_shell_out.clear();
    g_shell_last_pull = emscripten_get_now();
    g_shell_pull_queued = false;
    return held.c_str();
}

/*
 * The explicit write, through the same buffer as everything else. The drain
 * request inside shell_out_append is a MAIN_THREAD_ form because callers
 * include the REPL thread, and a Worker's JS scope has no window and no
 * etcsTermWrite.
 */
EMSCRIPTEN_KEEPALIVE
void etcs_web_shell_write(const char* text)
{
    if (!text) return;
    shell_out_append(text, ::std::strlen(text));
}

} // extern "C"
#endif

#if !defined(__EMSCRIPTEN__) && !defined(_WIN32)
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
/*
 * etcs --attach <socket> [line...]  -- ONE OBSERVER MORE, without a terminal.
 *
 * The navigator's own `attach` is a terminal relay: it lends a running
 * daemon this process's line editor, and refuses when there is no console.
 * Anything that drives a daemon from a script, a hook or another program has
 * no console to lend. This is the same connection, line-at-a-time: send each
 * line (the arguments after the socket, joined as one line; or, with none,
 * every line of stdin), print what the session answers, and exit. No module
 * is loaded and no runtime starts here -- the daemon does the work, and this
 * process only carries the lines to its door and the replies back.
 *
 * A reply has no end marker, so it is read until the session goes quiet:
 * ETCS_ATTACH_QUIET_MS (default 1500) after the last byte, the line is
 * taken as answered.
 */
static int attach_lines(int argc, char* argv[])
{
    if (argc < 2 || std::string_view(argv[1]) != "--attach") return -1;
    // Stdout is the session's reply. This process's own log is not muted: it
    // goes to its log file (logs/<binary>.log), where it is kept, so the
    // reply is not mixed with it and nothing is lost.
    ETCS::set_log_to_file(true);
    if (argc < 3) { std::cerr << "etcs: --attach requires a socket path\n"; return 2; }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string path = argv[2];
    if (path.size() >= sizeof(addr.sun_path)) { std::cerr << "etcs: --attach: socket path too long\n"; return 2; }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0)
    {
        std::cerr << "etcs: --attach: cannot reach " << path << ": " << std::strerror(errno) << "\n";
        if (fd >= 0) ::close(fd);
        return 2;
    }

    int quiet_ms = 1500;
    if (const char* q = std::getenv("ETCS_ATTACH_QUIET_MS"); q && *q) quiet_ms = std::max(50, std::atoi(q));

    // Read until the session has said nothing for `idle` ms; print as it comes.
    auto drain = [&](int idle, bool print)
    {
        char buf[65536];
        for (;;)
        {
            pollfd p{ fd, POLLIN, 0 };
            const int r = ::poll(&p, 1, idle);
            if (r <= 0) return true;
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n <= 0) return false;                   // the session closed
            if (print) std::cout.write(buf, n), std::cout.flush();
        }
    };

    drain(800, false);                                  // the session's greeting: the menu, not an answer

    std::vector<std::string> lines;
    if (argc > 3)
    {
        std::string joined;
        for (int i = 3; i < argc; ++i) { if (i > 3) joined += ' '; joined += argv[i]; }
        lines.push_back(std::move(joined));
    }
    else
        for (std::string l; std::getline(std::cin, l);) if (!l.empty()) lines.push_back(l);

    for (const auto& l : lines)
    {
        const std::string out = l + "\n";
        if (::write(fd, out.data(), out.size()) != static_cast<ssize_t>(out.size())) break;
        if (!drain(quiet_ms, true)) break;
    }
    ::close(fd);
    return 0;
}
#endif

int main(int argc, char* argv[])
{
#if defined(__EMSCRIPTEN__)
    /*
     * BEFORE ANYTHING LOGS. Redirecting cout is what takes the per-line proxy
     * off every ETCS_LOG in the process (see ShellOutBuf); doing it after
     * shell_startup would leave the first few hundred lines on the slow path,
     * and those are the ones somebody is watching for.
     */
    static ShellOutBuf etcs_web_cout_buf;
    ::std::cout.rdbuf(&etcs_web_cout_buf);
    // A page its heal loaded again (heal_page, CommandExecutor.h) resumes
    // where it was: the mark is the tab's, and taken once.
    if (MAIN_THREAD_EM_ASM_INT({
            try {
                const r = sessionStorage.getItem('etcs-resume') === '1';
                sessionStorage.removeItem('etcs-resume');
                return r ? 1 : 0;
            } catch (x) { return 0; }
        }))
        page_resuming().store(true);
#else
    // ace's questions for the loader that holds the key (core/Trust.h). Before
    // anything starts: they load no module and print one answer.
    if (const int rc = ETCS::trust::cli(argc, argv); rc >= 0) return rc;
#if !defined(_WIN32)
    // --attach speaks to a daemon's Unix socket (attach_lines, above): no such door on Windows yet.
    if (const int rc = attach_lines(argc, argv); rc >= 0) return rc;   // a line carrier, not a runtime
#endif
    ETCS::trust::swap_at_start(argv);               // a staged epoch goes in place before anything loads
#endif
    // -q before anything logs: the modules take it as they load
    // (ETCS_GetLoaderLogEnabled), and on the web they load before the flag's
    // own parse below. A flag counts only ahead of the script.
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view a(argv[i]);
        if (a == "-q" || a == "--quiet") { ETCS::set_log_enabled(false); break; }
        if (a.size() > 5 && a.substr(a.size() - 5) == ".etcs") break;
    }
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
    static ETCS::Root root(ctx);
    static ETCS::ExecSource loader{"(loader)", 0};
    static ETCS::ExecutionContext env(&root, &ctx);
#else
    WIRE_CONTEXT();
#endif
#if defined(__EMSCRIPTEN__)
    // 1) Bind modules on THIS thread via attachModule (no ChangeModuleEvent).
    //    Ordering thread is still deferred — no concurrent LoaderStream consumer.
    etcs_web_trace("[trace] before preload_web_modules");
    ETCS::preload_web_modules(ctx);
    etcs_web_trace("[trace] after preload_web_modules");
    // 2) Then arm ThreadPool workers + loader ordering thread for the rest of the run.
    etcs_web_trace("[trace] before etcs_boot_runtime_threads");
    etcs_boot_runtime_threads();
    etcs_web_trace("[trace] after etcs_boot_runtime_threads");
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
    // ── Continue where you left off ──────────────────────────────────────
    // etcs [--resume | --fresh] [--from <line>] [--heal] ...
    //
    // Flag-first, like -q. An interactive start with no script asks
    // (offer_resume, CommandExecutor.h); a script, or a build with no prompt,
    // starts fresh unless told --resume, which replays the last scene BEFORE
    // the script runs, so the script can use what it brings back.
    while (argc >= 2 && (std::string_view(argv[1]) == "--resume" || std::string_view(argv[1]) == "--fresh"
                         || std::string_view(argv[1]) == "--resynced" || std::string_view(argv[1]) == "--from"
                         || std::string_view(argv[1]) == "--heal"))
    {
        if (std::string_view(argv[1]) == "--heal")
        {
            // Its owner asks: at its first quiet point this loader asks its
            // remotes for what is newer (core/Trust.h, heal_reason).
#if defined(__EMSCRIPTEN__)
            // A browser loader's body is its page's: it does not heal itself
            // (core/Trust.h, heal_page). Taken, and said, not hidden.
            ETCS_LOG("ETCS", "--heal: not done by the WASM runtime -- its page loads it again from the site.");
#else
            ETCS::trust::heal_asked().store(true);
#endif
            argv++;
            argc--;
            continue;
        }
        if (std::string_view(argv[1]) == "--from")
        {
            // A heal's wind-back (core/Trust.h, heal_place): the script given
            // runs from this line, after the scene it left is replayed.
            const int line = argc >= 3 ? std::atoi(argv[2]) : 0;
            for (int i = 3; line > 0 && i < argc; ++i)
                if (std::string_view(argv[i]).size() > 5
                    && std::string_view(argv[i]).substr(std::string_view(argv[i]).size() - 5) == ".etcs")
                {
#if defined(__EMSCRIPTEN__)
                    ETCS_LOG("ETCS", "--from " << line << ": not done by the WASM runtime -- a heal's wind-back is "
                             "a native loader's; " << argv[i] << " runs from its first line.");
#else
                    ETCS::trust::continue_place() = ETCS::trust::Place{ ETCS::trust::place_path(argv[i]), line };
#endif
                    break;
                }
            const int used = argc >= 3 ? 2 : 1;
            argv += used;
            argc -= used;
            continue;
        }
        if (std::string_view(argv[1]) == "--resynced")
        {
            // A re-sync's restart (core/Trust.h): asks resume or menu; with no
            // prompt, runs as launched with the place kept.
            resync_note() = argc >= 3 ? argv[2] : "a newer kernel";
            resume_choice().store(0);
            const int used = argc >= 3 ? 2 : 1;
            argv += used;
            argc -= used;
            continue;
        }
        resume_choice().store(std::string_view(argv[1]) == "--resume" ? 1 : -1);
        argv++;
        argc--;
    }
    {
        bool has_script = false;
        for (int i = 1; i < argc; ++i)
            if (std::string_view(argv[i]).size() > 5
                && std::string_view(argv[i]).substr(std::string_view(argv[i]).size() - 5) == ".etcs")
                has_script = true;
        if (has_script && resume_choice().load() == 0) resume_choice().store(-1);
#if !defined(ETCS_REPL_SHELL)
        if (resume_choice().load() == 0) resume_choice().store(-1);
#endif
        // Nothing will ask: a re-sync is said now -- in colour, and as a notice
        // over the page's loading mark -- and the place is left in the store.
        if (resume_choice().load() < 0 && announce_resync() && !resume_summary().empty())
            repl_err() << COLOR_DIR << "Your place stays in the store; etcs --resume replays it." << COLOR_RESET << "\n";
#if !defined(__EMSCRIPTEN__)
        // In a browser this waits for the worker that runs the script or the
        // REPL: a replay must not hold the page's thread.
        if (resume_choice().load() == 1)
        {
            resume_choice().store(-1);
            announce_resync();                      // a swap's successor says what it became, then winds back
            resume_last_scene(ctx);
        }
#endif
    }
    if (argc < 2)
    {
        // ── No script given ───────────────────────────────────────────────────
        // REPL build: load the Shell provider and prompt.
        // Drain build: nothing was ever run, so DetachedRegistry is empty and
        // wait_for_environment_drain returns immediately (see its own comment,
        // CommandExecutor.h, on why an empty registry is correct-and-trivial,
        // not an error) -- this is a legitimate, if uninteresting, no-op.
        etcs_web_trace("[trace] before drive_main_loop_then_exit");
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
        // Shift args down
        argv++;
        argc--;
    }
    // ── Control socket ────────────────────────────────────────────────────
    // etcs --listen <socket> [script.etcs] [name=RID ...]
    //
    // Flag-first, matching -q's own convention above. With a socket the
    // headless build accepts control sessions instead of draining, which is
    // also what keeps a server process alive past the trace that started it
    // (see run_control_listener, CommandExecutor.h).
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
     * Detached rather than joined for the same reason: joining would put the wait
     * back on the main thread. The runtime outlives main() here (see the static
     * context above), so the thread keeps its script's entities alive.
     *
     * Modules are already open and the pool is already armed at this point.
     */
    {
        static std::string  s_script_path = filepath;
        static std::ifstream s_script_file(std::move(file));
        static ETCS::ExecutionContext s_script_ctx = script_ctx;
        ETCS_LOG("ETCS", "[trace] handing '" << s_script_path << "' to a worker");
        // What the page ran after it is run again only once it is done
        // (page_journal_take, CommandExecutor.h).
        page_boot_pending().store(true);
        std::thread([]() {
            ETCS_LOG("ETCS", "[trace] web script thread: entered for '" << s_script_path << "'");
            struct BootDone { ~BootDone() { page_boot_pending().store(false); } } boot_done;
            try
            {
                // A heal's reload: the scene first, if one is kept, as --resume does.
                const bool scene = resume_choice().exchange(-1) == 1
                                || (page_resuming().load() && !resume_summary().empty());
                if (scene) resume_last_scene(ctx);
                ETCS::run_script(s_script_file, s_script_path, s_script_ctx);
                ETCS_LOG("ETCS", "[trace] web script thread: '" << s_script_path << "' returned");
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
        }).detach();
    }
#else
    ETCS::run_script(file, filepath, script_ctx);
    heal_at_quiet_point(ctx);                       // the script is done: a heal it asked for happens now
#endif
    // Clear the interrupt flag so the following loop doesn't instantly exit
    g_sig_int = 0;
    // Drop into whichever top-level loop applies after script completion or
    // interruption.
    return drive_main_loop_then_exit(ctx, 0, listen_path);
}