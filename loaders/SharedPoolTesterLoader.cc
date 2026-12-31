// SharedPoolTesterLoader -- a module leaves a pool that is not its own.
//
//     make -C loaders FILE=etcs SharedPoolTesterLoader EMSCRIPTEN=1 ETCS_WEB_LINK=-sMAIN_MODULE=1
//     cd loaders && node Run_SharedPoolTesterLoader.js
//
// The pool of a browser build belongs to the loader, and every module puts its
// bodies in it (ETCS_SHARED_THREAD_POOL, core/ETCS_API.h). So a module that goes
// has to know that none of its own is left there. This file is one image that
// adopts a pool it holds beside it, as a module adopts the loader's.
#ifndef ETCS_MODULE_NAME
#define ETCS_MODULE_NAME "SharedPoolTester"
#endif
#include "../ETCS.h"
#include <iostream>

#if ETCS_SHARED_THREAD_POOL
#include <emscripten/emscripten.h>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

// emscripten's own (threading_internal.h): node stays while this thread runs.
extern "C" void _emscripten_thread_set_strongref(pthread_t thread);

namespace
{
int passed = 0, failed = 0;
void check(bool ok, const std::string& what)
{
    std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
    ++(ok ? passed : failed);
}

// A door that one side opens and the other waits at.
struct Door
{
    std::mutex mu; std::condition_variable cv; bool open = false;
    void let()  { std::lock_guard<std::mutex> l(mu); open = true; cv.notify_all(); }
    void wait() { std::unique_lock<std::mutex> l(mu); cv.wait(l, [this] { return open; }); }
};

// What a body holds. A module's memory is under it until it is let go of.
struct Held
{
    std::atomic<bool>* gone;
    explicit Held(std::atomic<bool>* g) : gone(g) {}
    Held(Held&& o) noexcept : gone(o.gone) { o.gone = nullptr; }
    ~Held() { if (gone) { for (volatile int i = 0; i < 2000000; ++i) {} gone->store(true); } }
};

void run()
{
    using ETCS::ThreadPool;
    const ETCS::SignalContext ctx;
    ThreadPool own(3);                        // the loader's, as far as this image is concerned
    ThreadPool::adopt(&own);
    check(ThreadPool::is_shared() && &ThreadPool::getInstance() == &own, "getInstance() answers with the adopted pool");
    check(ThreadPool::getInstance().enqueue(ETCS::Priority::High, ctx, [] { return 7; }).get() == 7, "a body runs in it");

    Door started, end;
    std::atomic<bool> let_go{false}, queued_ran{false}, left{false}, was_all{false};
    // One that stands until it is told, holding something of the module's.
    ThreadPool::getInstance().enqueue(ETCS::Priority::Medium, ctx, [&, held = Held(&let_go)]() mutable { started.let(); end.wait(); });
    started.wait();
    // Three more, so that one at least is still in the queue when the module goes.
    for (int i = 0; i < 3; ++i)
        ThreadPool::getInstance().enqueue(ETCS::Priority::Low, ctx, [&, i] { end.wait(); if (i == 2) queued_ran = true; });

    std::thread going([&] { ThreadPool::leave(); was_all = let_go.load() && queued_ran.load(); left = true; });
    // It has said that it is going once a new body is refused.
    for (bool refused = false; !refused;)
        try { ThreadPool::getInstance().enqueue(ETCS::Priority::High, ctx, [] {}); std::this_thread::yield(); }
        catch (const std::exception&) { refused = true; }
    check(true, "a module that is going puts nothing more in");
    check(!left.load(), "it waits while a body of its own stands");
    end.let();
    going.join();
    check(was_all.load(), "and went after every body, queued ones too, and what they held");

    own.trigger_shutdown_drain();
    ThreadPool::leave();
    check(true, "leaving a pool that has ended waits for nothing");

    std::cout << "=== shared pool: " << passed << " passed, " << failed << " failed ===" << std::endl;
    emscripten_force_exit(failed ? 1 : 0);
}
}

int main()
{
    // On a thread: the page's own has to be free for a thread to start at all.
    etcs_boot_runtime_threads();
    std::thread all(run);
    _emscripten_thread_set_strongref(all.native_handle());
    all.detach();
    emscripten_exit_with_live_runtime();
}
#else
int main()
{
    std::cout << "Every image has a pool of its own in this build: nothing to test." << std::endl;
}
#endif
