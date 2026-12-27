// Shutdown joins a member that is still at work.
//
// A detached member's last act is DetachedRegistry::finish(), and a member may
// still be creating members of its own when shutdown comes. Both take the
// registry's lock. So shutdown must not hold that lock while it joins: the
// member it is waiting for would be waiting for it. The member here is parked
// on the crossing word until the terminate that shutdown raises, then creates
// and finishes rows in a run long enough that shutdown is joining before it is
// through. A shutdown that joins under the lock does not fail this: it never
// returns.
#undef ETCS_PRODUCTION_BUILD
#ifndef ETCS_MODULE_NAME
#define ETCS_MODULE_NAME "DetachedJoinTester"
#endif
#include "../ETCS.h"
#include <iostream>
#include <string>
#include <thread>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const std::string& what)
{
    if (ok) { ++g_pass; std::cout << "  ok    " << what << "\n" << std::flush; }
    else    { ++g_fail; std::cout << "  FAIL  " << what << "\n" << std::flush; }
}

int main()
{
    WIRE_CONTEXT();
    std::cout << "=== Detached members: joined at shutdown ===\n";

    auto& reg = ETCS::DetachedRegistry::getInstance();
    ETCS::DetachedExecutor* exec = reg.create("held until shutdown", &ctx);
    check(exec != nullptr, "a member in the registry");

    std::thread member([exec, &reg]()
    {
        ETCS::tl_detached_self = exec;
        uint32_t seen = ETCS::Crossings().load(std::memory_order_acquire);
        while (!exec->local_sig.isTerminated())
        {
            ETCS::WaitCrossing(seen);
            seen = ETCS::Crossings().load(std::memory_order_acquire);
        }
        // Still creating as it is told to end: every row here takes the lock twice.
        for (int i = 0; i < 2000; ++i) reg.finish(reg.create("made on the way out", &exec->local_sig));
        reg.finish(exec);
    });
    reg.set_thread(exec, std::move(member));

    std::cout << "  ...   shutdown raises terminate and joins it (joined under the registry's lock, this line would be the last)\n"
              << std::flush;
    ETCS::shutdown_detached_executors();
    check(true, "the member finished and was joined: shutdown returned");

    std::cout << "=== Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
    return g_fail == 0 ? 0 : 1;
}
