// What the pool makes for itself is the pool's, and the guard's sweep leaves it alone.
//
// SandboxGuard records the descriptors an image opens and closes the ones still
// owed when the image goes. The pool's own wake descriptor is not such a debt:
// the pool is still using it when the guard sweeps, and its last wake goes out
// after. The last case here runs those two in that order, sweep then drain. A
// pool whose wake was swept never gets it, so that case does not fail: it does
// not return.
//
// Only the poll backend has a wake descriptor the hooks can see. With io_uring
// the first and last cases hold trivially, and the output says which was built.
#undef ETCS_PRODUCTION_BUILD
#ifndef ETCS_MODULE_NAME
#define ETCS_MODULE_NAME "ThreadPoolTester"
#endif
#include "../ETCS.h"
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
