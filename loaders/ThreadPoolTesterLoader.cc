// What the pool makes for itself is the pool's, and the guard's sweep leaves it alone.
//
// SandboxGuard records the descriptors an image opens and closes the ones still
// owed when the image goes. The pool's own wake descriptor is not such a debt:
// the pool is still using it when the guard sweeps, and its last wake goes out
// after. The last case here runs those two in that order, sweep then drain. A
// pool whose wake was swept never gets it, so that case does not fail: it does
// not return.
//
// And whom the watchdog cancels: a body that was told to stop three times, never
// one that is closing while the rest of the runtime is busy. One it
// cancels ends alone: it unwinds, the process goes on, and the pool has as many
// workers as before.
//
// Only the poll backend has a wake descriptor the hooks can see. With io_uring
// the first and last cases hold trivially, and the output says which was built.
#undef ETCS_PRODUCTION_BUILD
#ifndef ETCS_MODULE_NAME
#define ETCS_MODULE_NAME "ThreadPoolTester"
#endif
#include "../ETCS.h"
#include <atomic>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <string>
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
#include <sys/eventfd.h>
#include <unistd.h>
#endif

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const std::string& what)
{
    if (ok) { ++g_pass; std::cout << "  ok    " << what << "\n"; }
    else    { ++g_fail; std::cout << "  FAIL  " << what << "\n"; }
}

// How many handles of one kind the guard's record holds right now.
static size_t recorded(const std::string& kind)
{
    auto& reg = ETCS::SandboxRegistry::get();
    std::lock_guard<std::mutex> lock(reg.mtx);
    size_t n = 0;
    for (const auto& [h, held] : reg.handles) { (void)h; if (kind == held.kind) ++n; }
    return n;
}

#if defined(ETCS_THREAD_CANCEL)
// Counts what has arrived, and sleeps until enough has.
struct Count
{
    std::mutex              mu;
    std::condition_variable cv;
    size_t                  n = 0;
    void one()              { std::lock_guard<std::mutex> l(mu); ++n; cv.notify_all(); }
    bool any()              { std::lock_guard<std::mutex> l(mu); return n != 0; }
    void until(size_t want) { std::unique_lock<std::mutex> l(mu); cv.wait(l, [&] { return n >= want; }); }
};

// One that heard its signal and takes its time to close, in a busy runtime.
static void closing_body(ETCS::SignalContext& parent)
{
    static Count started, others, left;
    static std::atomic<bool>  whole{false};
    static ETCS::SignalFlag   flag{0};
    static ETCS::SignalContext ctx;
    ctx.tag = ETCS::Buffer("closing body");
    ctx.interrupt = &flag;
    ctx.setParent(&parent);

    ETCS::ThreadPool::getInstance().enqueue(ETCS::Priority::High, ctx, []
    {
        struct Leaves { ~Leaves() { left.one(); } } leaves;
        started.one();
        others.until(1);
        whole = true;
    });
    started.until(1);
    flag = 1;
    for (int i = 0; i < 20000; ++i) { ETCS::Cross(); std::this_thread::yield(); }
    others.one();
    left.until(1);
    check(whole, "a body told once closes in its own time, whatever crosses elsewhere");
}

static void cancelled_body(ETCS::SignalContext& parent)
{
    static Count started, unwound, together;
    static ETCS::SignalFlag   flag{0};
    static ETCS::SignalContext ctx;
    ctx.tag = ETCS::Buffer("deaf body");
    ctx.interrupt = &flag;
    ctx.setParent(&parent);

    ETCS::ThreadPool& pool = ETCS::ThreadPool::getInstance();
    pool.enqueue(ETCS::Priority::High, ctx, []
    {
        struct Leaves { ~Leaves() { unwound.one(); } } leaves;
        started.one();
        while (true) ::pause();   // looks at no signal
    });
    started.until(1);
    // One stop that comes down as several raises is still one.
    static ETCS::SignalFlag passed_on{0};
    ctx.terminate = &passed_on;   // read by the check below only: the task has its own copy
    flag = 1;
    flag.tell();
    passed_on.tell();
    check(ctx.told() == 1, "a stop that is passed on counts once");
    flag = 1;
    for (int i = 0; i < 20000; ++i) { ETCS::Cross(); std::this_thread::yield(); }
    check(!unwound.any(), "told twice it is still there, whatever crosses elsewhere");
    flag = 1;
    unwound.until(1);
    check(true, "the third stop cancels it, and it unwinds");

    // Each waits for all the others, so this ends only with a worker for each.
    for (size_t i = 0; i < DEFAULT_THREAD_POOL_THREADS; ++i)
        pool.enqueue(ETCS::Priority::High, ETCS::SignalContext{}, []
        { together.one(); together.until(DEFAULT_THREAD_POOL_THREADS); });
    together.until(DEFAULT_THREAD_POOL_THREADS);
    check(true, "the process goes on, and the pool still has " + std::to_string(DEFAULT_THREAD_POOL_THREADS) + " workers");
}

#if defined(__linux__)
// Told three times at once while it is asleep on a descriptor, so that the end of
// its wait and its cancel mostly land in one look of the watchdog. The pool has
// the wait among its ops, on the body's own stack: the body must not be unwound
// out of it before the pool is through with it.
static void cancelled_in_a_wait(ETCS::SignalContext& parent)
{
    int ends[2];
    if (::pipe(ends) != 0) { check(false, "a pipe to sleep on"); return; }
    ETCS::ThreadPool& pool = ETCS::ThreadPool::getInstance();
    size_t cancelled = 0;
    for (int round = 0; round < 20; ++round)
    {
        // Each round's own, and there for good: a cancelled body's task had copies.
        struct Round { Count started, left; std::atomic<bool> whole{false}; ETCS::SignalFlag flag{0}; ETCS::SignalContext ctx; };
        Round& r = *new Round;
        r.ctx.tag = ETCS::Buffer("sleeper");
        r.ctx.interrupt = &r.flag;
        r.ctx.setParent(&parent);
        pool.enqueue(ETCS::Priority::High, r.ctx, [&r, fd = ends[0]]
        {
            struct Leaves { Round& r; ~Leaves() { r.left.one(); } } leaves{r};
            r.started.one();
            ETCS::ThreadPool::getInstance().wait_fd(fd, POLLIN, r.ctx);
            r.whole = true;
        });
        r.started.until(1);
        for (int i = 0; i < 2000; ++i) std::this_thread::yield();   // most are asleep by then
        r.flag = 1; r.flag = 1; r.flag = 1;
        r.left.until(1);
        if (!r.whole) ++cancelled;   // on its way to sleep, which is the thread's last chance to be
    }
    ::close(ends[0]);
    ::close(ends[1]);
    check(true, "20 bodies told three times in their sleep woke and left (" + std::to_string(cancelled) + " cancelled ahead of it)");
}
#endif
#endif

// A call's flag is there as long as a context of that call is.
static void flag_outlives_call(ETCS::SignalContext& parent)
{
    ETCS::Scope calls;
    ETCS::Scope::Registration call = calls.registerContext("call", parent);
    const uint32_t before = call.ctx.told();
    calls.interruptAll();
    calls.unregisterContext(call.id);
    check(calls.empty() && call.ctx.told() == before + 1 && call.ctx.isInterrupted(),
          "a call that is over can still be read through its context");
}

// A closing terminal sends SIGHUP, and often more than one. Without the
// handler the first would be the end of this process.
static void hangup_terminates(ETCS::SignalContext& ctx)
{
#ifndef _WIN32
    struct sigaction now {};
    sigaction(SIGHUP, nullptr, &now);
    if (now.sa_handler == SIG_IGN)
    {
        std::cout << "  ...   started with SIGHUP ignored (nohup), and left that way\n";
        return;
    }
    std::raise(SIGHUP);
    std::raise(SIGHUP);
    check(ctx.isTerminated() && ctx.told() == 1, "a closed terminal terminates, and is one stop however often it is said");
    g_sig_term.store(0);
#endif
}

int main()
{
    WIRE_CONTEXT();
    ETCS::ThreadPool::getInstance();   // the pool is up, its completion thread parked

#if defined(ETCS_IO_POLL)
    std::cout << "=== ThreadPool: its own descriptors (poll backend) ===\n";
#else
    std::cout << "=== ThreadPool: its own descriptors (no wake descriptor the hooks see in this build) ===\n";
#endif

    // Nothing in this loader has made an eventfd yet, so any on the record is the pool's.
    check(recorded("eventfd") == 0, "the pool's wake descriptor is not on the guard's record");

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
    // The guard still does its own job: what this image opens for itself is recorded until closed.
    const size_t before = recorded("eventfd");
    const int mine = ::eventfd(0, EFD_CLOEXEC);
    check(mine >= 0 && recorded("eventfd") == before + 1, "a descriptor this image opens is on the record");
    if (mine >= 0) ::close(mine);
    check(recorded("eventfd") == before, "...and off it once closed");
#endif

    flag_outlives_call(ctx);
    hangup_terminates(ctx);
#if defined(ETCS_THREAD_CANCEL)
    closing_body(ctx);
    std::cout << "  ...   a body ignores its signal (kept from its thread's end, the cancel would abort here)\n" << std::flush;
    cancelled_body(ctx);
    #if defined(__linux__)
    cancelled_in_a_wait(ctx);
    #endif
#endif

    std::cout << "=== Summary so far: " << g_pass << " passed, " << g_fail << " failed ===\n";
    std::cout << "  ...   the guard sweeps, then the pool drains (a swept wake never lands: this line would be the last)\n"
              << std::flush;

    // The order an image's teardown runs them in: the guard first, the pool after.
    SandboxGuard::getInstance().cleanup();
    ETCS::ThreadPool::getInstance().trigger_shutdown_drain();
    check(true, "the pool's last wake landed after the guard's sweep: the drain returned");

    std::cout << "=== Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
    return g_fail == 0 ? 0 : 1;
}
