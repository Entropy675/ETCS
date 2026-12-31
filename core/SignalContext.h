#ifndef SIGNALCONTEXT_H__
#define SIGNALCONTEXT_H__
#include "Buffer.h"
#include "ScopeTracker.h"
#include <csignal>
#include <atomic>

// Signal flags. Atomic, not volatile: volatile gives no cross-thread
// ordering at all, so volatile works on x86 only by TSO accident (and
// by the optimizer choosing not to hoist ordinary loads across the volatile
// read, which it is always free to do). Costs nothing on x86-64 -- acquire
// and release both lower to plain mov -- and is required on aarch64. No
// architecture conditional on purpose: the happens-before requirement is
// identical everywhere, and an #ifdef would make causal exhaustion a
// property of the host ISA rather than of the module.
//
// Lock-free atomics are permitted in signal handlers ([support.signal]);
// the static_assert makes that precondition checked rather than assumed.
//
// inline: namespace-scope definitions in a header. Per-DSO copies are
// intentional and inert -- AdoptRootSignalContext repoints a module's slot
// at the loader's instance, so a module's own copies are never read.

#include <cstdint>
#if defined(__EMSCRIPTEN__)
#include <emscripten/threading.h>
#include <cmath>
#include <climits>
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <climits>
#elif defined(_WIN32)
#include <climits>
// WaitOnAddress / WakeByAddressAll live in Synchronization.lib (MinGW:
// -lsynchronization), Windows 8 and later.
#ifdef _MSC_VER
#pragma comment(lib, "Synchronization.lib")
#endif
#endif

namespace ETCS
{
/*
 * THE CROSSING WORD. One process-wide counter: every raise bumps it, and so
 * does every event the loader's ordering thread commits. Anything that wants
 * to sleep until the causal state may have moved waits on it -- the watchdog
 * first. Nothing here reads a clock; a wait ends only because the word moved.
 *
 * Loader-owned. A module image has its own copy of anything inline, so a
 * module's raises would bump a word nobody waits on; RegisterCrossingWord
 * (DynamicLoader.h) repoints the module's slot at the loader's word, the same
 * way AdoptRootSignalContext repoints the root context.
 *
 * 32 bits because that is what a futex (and WaitOnAddress, as used here)
 * waits on. Readers compare by difference, so wrap-around is harmless.
 */
using CrossingWord = ::std::atomic<uint32_t>;
static_assert(CrossingWord::is_always_lock_free,
              "the crossing word is bumped from a signal handler");

// The word in use: this image's own until the loader hands over its word.
// Atomic, and pointing somewhere from the start: a module's watchdog reads it
// while AdoptCrossingWord moves it, and must never write it back.
inline ::std::atomic<CrossingWord*>& CrossingWordSlot()
{
    static CrossingWord own{0};
    static ::std::atomic<CrossingWord*> slot{&own};
    return slot;
}

inline CrossingWord& Crossings()
{
    CrossingWord& w = *CrossingWordSlot().load(::std::memory_order_acquire);
    ETCS_TRACK(ScopeTracker::looks(w.load(::std::memory_order_acquire));)
    return w;
}

// Wake every waiter. Async-signal-safe on Linux (one syscall); Windows calls
// it from the console-control thread, never from a signal handler.
inline void WakeCrossings(CrossingWord& w)
{
#if defined(__EMSCRIPTEN__)
    emscripten_futex_wake(&w, INT_MAX);
#elif defined(__linux__)
    ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&w), FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
#elif defined(_WIN32)
    WakeByAddressAll(&w);
#endif
}

// One crossing: bump, then wake. Release so a waiter that sees the new value
// also sees what the bumping thread did before it (the raised flag above all).
inline void Cross()
{
    CrossingWord& w = *CrossingWordSlot().load(::std::memory_order_acquire);
    ETCS_TRACK(ScopeTracker::lands();)
    [[maybe_unused]] const uint32_t at = w.fetch_add(1, ::std::memory_order_release) + 1;
    WakeCrossings(w);
    ETCS_TRACK(ScopeTracker::crosses(at);)
}

// A module's pool starts its watchdog before the loader hands the module its
// word, so that watchdog is already parked on the module's own word -- which
// nothing bumps once the slot is repointed. Move it: repoint, then bump and
// wake the old word, so the waiter returns and its caller re-reads Crossings().
inline void AdoptCrossingWord(CrossingWord* loader_word)
{
    CrossingWord& old = *CrossingWordSlot().exchange(loader_word, ::std::memory_order_acq_rel);
    if (&old != loader_word)
    {
        old.fetch_add(1, ::std::memory_order_release);
        WakeCrossings(old);
    }
}

// Block until the word differs from `seen`. No timeout: returns only when it
// moved (or spuriously, which the caller's re-read covers). Never call from a
// signal handler.
inline void WaitWord(CrossingWord& w, uint32_t seen)
{
    while (w.load(::std::memory_order_acquire) == seen)
    {
#if defined(__EMSCRIPTEN__)
        emscripten_futex_wait(&w, seen, INFINITY);
#elif defined(__linux__)
        ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&w), FUTEX_WAIT_PRIVATE, seen, nullptr, nullptr, 0);
#elif defined(_WIN32)
        WaitOnAddress(&w, &seen, sizeof seen, INFINITE);
#else
#error "WaitWord: no address wait on this platform"
#endif
    }
}
inline void WaitCrossing(uint32_t seen)
{
    CrossingWord& w = *CrossingWordSlot().load(::std::memory_order_acquire);
    ETCS_TRACK(ScopeTracker::sleeps(seen, w.load(::std::memory_order_acquire));)
    WaitWord(w, seen);
}

/*
 * A SIGNAL FLAG. An atomic, plus two rules: a store that RAISES (nonzero) is a
 * crossing, and it adds one instead of setting a value. So the flag is up when
 * it is not zero, and what it holds is how often it was raised: that is what
 * the watchdog measures a body by (SignalContext::told). Same size and layout
 * as the bare atomic it wraps, and the same load / store / = every raise and
 * read site uses -- including the handler's and the testers'.
 *
 * ONE STOP IS ONE RAISE. Whoever asks for a stop raises: a signal from outside,
 * a kill, a Delete. Whoever passes one on calls tell(), which puts the flag up
 * if it is down and otherwise does nothing: a closure winding up its members,
 * the exit, a retire after its Delete.
 *
 * A clear (store of 0) is not a crossing: nothing that was waiting for a
 * raise has anything new to see. The count starts over with it.
 *
 * Lock-free atomics are permitted in signal handlers ([support.signal]);
 * the static_asserts make that precondition checked rather than assumed.
 */
struct SignalFlag
{
    ::std::atomic<sig_atomic_t> v;

    constexpr SignalFlag(sig_atomic_t init = 0) noexcept : v(init) {}
    SignalFlag(const SignalFlag&) = delete;
    SignalFlag& operator=(const SignalFlag&) = delete;

    static constexpr bool is_always_lock_free = ::std::atomic<sig_atomic_t>::is_always_lock_free;

    sig_atomic_t load(::std::memory_order o = ::std::memory_order_seq_cst) const noexcept { return v.load(o); }

    void store(sig_atomic_t x, ::std::memory_order o = ::std::memory_order_seq_cst) noexcept
    {
        if (x == 0) { v.store(0, o); return; }
        v.fetch_add(1, o);
        Cross();
    }

    void tell() noexcept
    {
        sig_atomic_t down = 0;
        if (v.compare_exchange_strong(down, 1, ::std::memory_order_release, ::std::memory_order_relaxed)) Cross();
    }

    sig_atomic_t operator=(sig_atomic_t x) noexcept { store(x); return x; }
    operator sig_atomic_t() const noexcept { return load(); }
};
}
static_assert(ETCS::SignalFlag::is_always_lock_free,
              "signal flags must be lock-free to be async-signal-safe");
static_assert(sizeof(ETCS::SignalFlag) == sizeof(::std::atomic<sig_atomic_t>),
              "SignalFlag crosses the DSO boundary by pointer; keep its layout");

extern "C" void global_signal_handler(int sig);

inline ETCS::SignalFlag g_sig_int {0};
inline ETCS::SignalFlag g_sig_term{0};
inline ETCS::SignalFlag g_sig_usr1{0};

extern "C" inline void global_signal_handler(int sig)
{
    switch(sig) {
        case SIGINT:  g_sig_int .store(1, ::std::memory_order_release); break;
        case SIGTERM: g_sig_term.store(1, ::std::memory_order_release); break;
#ifndef _WIN32
        case SIGUSR1: g_sig_usr1.store(1, ::std::memory_order_release); break;
        // The terminal is gone, which ends what a SIGTERM ends: every body
        // looks for terminate and none for a hangup of its own. A closing
        // console does the same on Windows. Told and not raised, because one
        // closing terminal can send several, and the stop is one.
        case SIGHUP:  g_sig_term.tell(); break;
#endif
    }
}

#ifdef _WIN32
// Windows has no sigaction and no SIGUSR1. What a console sends is a control
// event, delivered on a thread of its own: Ctrl-C interrupts, and the
// console closing (or Ctrl-Break, logoff, shutdown) terminates. Handled, so
// the default -- ExitProcess -- does not run under the scopes.
inline BOOL WINAPI global_console_handler(DWORD event)
{
    if (event == CTRL_C_EVENT) g_sig_int.store(1, ::std::memory_order_release);
    else                       g_sig_term.store(1, ::std::memory_order_release);
    return TRUE;
}
#endif

// Loader scope ONLY, once, in _core_init. Modules get authority via
// AdoptRootSignalContext instead -- see below.
//
// Every disposition uses sigaction with SA_RESTART deliberately cleared.
// SA_RESTART controls only whether a blocked syscall restarts after the
// handler returns -- it does not affect whether the handler runs or the
// flag is set. ::std::signal is not used (implicit SA_RESTART on glibc),
// and there is no need for the restart: an EINTR return does not let the
// outermost blocking call "consume" the interrupt before the owning scope
// sees it. The flag is already set by the handler; EINTR only controls
// when the thread wakes, not which scope handles it. With SA_RESTART, the
// thread stays asleep and the flag goes unnoticed until the next voluntary
// yield -- too late for prompt teardown. Without it, EINTR wakes the frame,
// the flag walk finds the raised global flag, and the interrupt propagates
// to the correct scope as designed.
//
// The non-TTY stdin case that would otherwise want SA_RESTART -- read(2)
// returning -1/EINTR on SIGINT instead of delivering the typed line -- is
// fixed by polling (lsh::get_char, modules/ShellProvider/Linux/LinuxTerminal.h)
// and does not
// need global syscall restart.
#ifdef _WIN32
#define WIRE_ROOT_SIGNAL_CONTEXT()                              \
    do {                                                        \
        ETCS::SignalContext& root = ETCS::RootSignalContext();  \
        root.interrupt = &g_sig_int;                            \
        root.terminate = &g_sig_term;                           \
        root.user1     = &g_sig_usr1;                           \
        SetConsoleCtrlHandler(global_console_handler, TRUE);    \
    } while (0)
#else
#define WIRE_ROOT_SIGNAL_CONTEXT()                              \
    do {                                                        \
        ETCS::SignalContext& root = ETCS::RootSignalContext();  \
        root.interrupt = &g_sig_int;                            \
        root.terminate = &g_sig_term;                           \
        root.user1     = &g_sig_usr1;                           \
                                                                \
        struct sigaction sa {};                                  \
        sa.sa_handler = global_signal_handler;                  \
        sigemptyset(&sa.sa_mask);                               \
        sa.sa_flags = 0; /* no SA_RESTART */                    \
        sigaction(SIGINT,  &sa, nullptr);                       \
        sigaction(SIGTERM, &sa, nullptr);                       \
        sigaction(SIGUSR1, &sa, nullptr);                       \
        /* Ignored already (nohup): it stays up when the terminal goes. */ \
        struct sigaction hup {};                                \
        sigaction(SIGHUP, nullptr, &hup);                       \
        if (hup.sa_handler != SIG_IGN) sigaction(SIGHUP, &sa, nullptr); \
    } while (0)
#endif


namespace ETCS 
{

// One level of signal authority plus a link to its parent.
//
// A link, not flattened *_parent slots beside the local flags. A single
// flat slot can only hold one ancestor, so setParent would have to pick
// which, and picking the topmost discards every intermediate level: a
// detached job's own flag would be invisible to anything nested inside it,
// and `signal <id> interrupt` would reach exactly one hop.
//
// LIFETIME: a SignalContext must outlive anything naming it as parent.
// Satisfied structurally at every tier, not by discipline:
//   root    function-local static, outlives everything.
//   run     a ScopeRecord, as for a scope below: what the script made may
//           outlive the `run`, a server for one, and it carries a copy of
//           this context (RunSignalScope, CommandExecutor.h).
//   detach  no such guarantee, so never parents to a stack scope.
//           DetachedExecutor is heap-owned until join_all, so
//           detach->detach is fine; detach from a run scope roots at
//           global instead (CmdDetach, CommandExecutor.h).
//   scope   a ScopeRecord owns a SNAPSHOT of the caller's context and
//           parents to that -- DEFINE_STREAM_FUNC_PRODUCE moves its
//           ScopeTag into a pool lambda that outlives the trampoline
//           frame (Scope::registerContext, Bundles.h). The record stays
//           while any context made from it does (ScopeHold).
//
// ABI: this crosses the DSO boundary by value in WorkFunc/StreamFunc, so a
// change to sizeof means rebuilding every module; the manifest hash enforces
// it.
struct ScopeRecord;

/*
 * A HOLD ON ONE OPEN CALL'S RECORD: its flags, and the context it was called
 * with. The call's own context points at both, and it is copied by value into
 * whatever the call starts, so it can outlast the call: the body that closes a
 * scope is still a task of the pool until it returns, and the watchdog reads its
 * flag until then. The last hold to go frees the record.
 *
 * Counted by hand rather than with a shared_ptr: that one calls back into the
 * image that made it, and a context can outlast the module it came from.
 */
struct ScopeHold
{
    ScopeRecord* of = nullptr;

    ScopeHold() = default;
    explicit ScopeHold(ScopeRecord* r);
    ScopeHold(const ScopeHold& o) : ScopeHold(o.of) {}
    ScopeHold(ScopeHold&& o) noexcept : of(o.of) { o.of = nullptr; }
    ScopeHold& operator=(ScopeHold o) noexcept { ScopeRecord* t = of; of = o.of; o.of = t; return *this; }
    ~ScopeHold();
    ScopeRecord* operator->() const { return of; }
};

struct SignalContext
{
    ETCS::Buffer tag    = "invalid_tag_signal_context";
    ETCS::Buffer parent = "invalid_parent_signal_context";

    // Local authority. Null means this level has none for that signal --
    // the chain is still walked.
    SignalFlag* interrupt = nullptr;
    SignalFlag* terminate = nullptr;
    SignalFlag* hangup    = nullptr;
    SignalFlag* pause     = nullptr;
    SignalFlag* resume    = nullptr;
    SignalFlag* user1     = nullptr;
    SignalFlag* user2     = nullptr;

    // ACTIVE edge -- the call chain. Who invoked the work this context
    // governs (global -> detach -> run -> scope). Dynamic, per-call,
    // rebuilt every time a context is forwarded.
    const SignalContext* up = nullptr;

    /*
 * IS THIS LEVEL THE OUTER EDGE OF A CLOSURE?
 *
 * raiseClosure means "end the closure this call belongs to", and without an
 * outer edge it cannot: the walk runs to the end of the ACTIVE chain, every
 * chain in the system is pinned to RootSignalContext() by construction
 * (WIRE_CONTEXT, CmdDetach, module signals), and the root's interrupt IS
 * g_sig_int. So the outermost authority has exactly one reachable value and
 * every closure raise from anywhere is a process-wide SIGINT.
 *
 * A closure needs an OUTER EDGE to be a closure rather than the process, and
 * this is what names one. Set by whatever is the local-to-global
 * boundary: the thing that runs a script and means to outlive it. Everything
 * that script runs, and every job it detaches, belongs to the closure and
 * stops at it.
 *
 * WHOEVER SETS IT OWES THE LIFETIME. A detached member parents its chain to
 * this context's ADDRESS (DetachedRegistry::create) and may run on after the
 * script that detached it has returned. So a context marked closure_root, and
 * the flags it names, live where they outlive every member: never on the
 * stack of the call that runs the script, never in an entity's shell (which a
 * reclaim zeroes and hands to the next entity of that type).
 *
 * READS ARE UNAFFECTED. walk() still crosses this level and keeps going, up
 * and provider both: a boundary bounds who a raise REACHES, never who hears
 * one. A process-wide terminate must still stop everything inside every
 * closure, which is exactly what shutdown_detached_executors depends on.
 *
 * Default false, so a context that says nothing bounds nothing -- the raise
 * runs to the root, which is correct for anything genuinely outside a
 * closure.
 */
    bool closure_root = false;

    // PASSIVE edge -- the ownership chain. Which entity structurally owns
    // the entity this context belongs to. Static across an entity's life,
    // rewritten in exactly one place (Entity::reparentChildrenTo) when the
    // ownership graph itself changes.
    //
    // Two edges rather than one because they answer different questions and
    // a single slot can only hold one answer -- the same failure flat
    // *_parent slots would have in place of `up`, one level up. "My caller
    // was interrupted" and "the entity hosting me is being torn down" are
    // both reasons to stop, and neither implies the other: a detached job's
    // caller may be long gone while its host entity is fine, and a host can
    // be deleted mid-call while the caller is still happily blocked.
    //
    // LIFETIME, and this one is sharper than `up`'s: a provider normally
    // points at an Entity's own ctx_, which lives in that entity's OUTER
    // SHELL -- and reclaimEntity (MemoryArena.h) zeroes those bytes and
    // pushes them onto the exact-(size, alignment) free list, where the next
    // allocate<T> of the same concrete type takes them. A stale provider is
    // therefore not a dangling pointer that crashes; it is a valid pointer
    // to a DIFFERENT live entity's ctx_, silently rerouting signal authority
    // into an unrelated subtree. Every path that reclaims an entity must
    // repoint its children's providers first.
    const SignalContext* provider = nullptr;

    // The call this is the context of, kept as long as this is (ScopeHold).
    // Null for a context that is no call's.
    ScopeHold scope{};

    // Self-check only. Re-registering under an occupied key is the one way
    // a caller plausibly hands this its own address, and a self-link makes
    // every getter recurse forever. Longer cycles need two deliberate
    // setParent calls forming a loop; every construction site parents to
    // something strictly older, so they aren't reachable. (The getters
    // short-circuit on a raised flag, but the common case is a poll finding
    // nothing -- so unreachability is what protects the walk, not the flag
    // semantics.)
    void setParent(const SignalContext* parent_ptr)
    {
        if (parent_ptr == this) return;
        up = parent_ptr;
    }

    // Same self-check, same reasoning -- see setParent above. The cycle
    // argument extends cleanly: a provider always points at a strictly
    // OLDER entity (a child's provider is its parent, set where parent_
    // itself is set; a reparent only ever moves it further up the same
    // tree, never down). Mixed cycles across the two edges would need an
    // Entity's own ctx_.up to point at a descendant, which never happens --
    // Entity::call() sets up on a COPY it forwards, never on the entity's
    // own stored ctx_.
    void setProvider(const SignalContext* provider_ptr)
    {
        if (provider_ptr == this) return;
        provider = provider_ptr;
    }

    bool isNull() const
    {
        return !interrupt && !terminate && !hangup && !pause
            && !resume    && !user1     && !user2  && !up && !provider;
    }

    // Acquire, not relaxed: every observer ACTS on these -- tears down a
    // scope, unwinds a job, aborts a read -- so the read must order what
    // follows it.
    static bool raised(const SignalFlag* flag)
    {
        return flag && flag->load(::std::memory_order_acquire) != 0;
    }

    // Raised here, or anywhere above. Each level answers for its own flag
    // and delegates the rest. Tail position, so -O2 turns these into a
    // loop; real chains are 3-4 deep (global -> detach -> run -> scope).
    // One walk, seven thin wrappers -- deliberately, rather than seven
    // hand-written traversals. With two edges each getter would repeat the
    // identical three-way disjunction, and a second edge added later (or a
    // getter added later) is exactly the drift this codebase keeps writing
    // out of existence elsewhere: one getter silently missing the provider
    // check would produce a signal that reaches six of seven kinds, which
    // is far harder to notice than one that reaches none.
    //
    // The member pointer is a compile-time constant at every call site, so
    // -O2 inlines and tail-calls this exactly as it would a hand-written
    // per-getter traversal.
    //
    // Branching cost: both edges are followed, so a context with two
    // distinct chains visits both. Not a blowup in practice -- an Entity's
    // own ctx_ carries a provider and no up, so the passive chain is linear;
    // only a scope context has both, and it branches once into two linear
    // walks of 3-4. A diamond (both chains reaching the same root) revisits
    // that root once, which is a redundant atomic load, not a correctness
    // problem.
    bool walk(SignalFlag* const SignalContext::* flag) const
    {
        if (raised(this->*flag))          return true;
        if (up       && up->walk(flag))       return true;
        if (provider && provider->walk(flag)) return true;
        return false;
    }

    bool isInterrupted() const { return walk(&SignalContext::interrupt); }
    bool isTerminated()  const { return walk(&SignalContext::terminate); }
    bool isHungup()      const { return walk(&SignalContext::hangup);    }
    /*
 * HOW OFTEN THIS CALL HAS BEEN TOLD TO STOP. Nothing in the runtime moves it but
 * a raise on its own chain.
 *
 * The one flag on the chain that was raised most often, not all of them added
 * up: a single stop comes down the chain as several flags (Ctrl-C is the root's
 * interrupt, then the exit's terminate; a Delete raises the calls on a server
 * and on what it owns), and that is one stop.
 */
    uint32_t told() const
    {
        uint32_t most = 0;
        const auto look = [&most](uint32_t n) { if (n > most) most = n; };
        if (interrupt) look(static_cast<uint32_t>(interrupt->load(::std::memory_order_acquire)));
        if (terminate) look(static_cast<uint32_t>(terminate->load(::std::memory_order_acquire)));
        if (up)        look(up->told());
        if (provider)  look(provider->told());
        return most;
    }

    bool isPaused()      const { return walk(&SignalContext::pause);     }
    bool isResumed()     const { return walk(&SignalContext::resume);    }
    bool isUser1()       const { return walk(&SignalContext::user1);     }
    bool isUser2()       const { return walk(&SignalContext::user2);     }

    // RAISING, as against reading -- and the two are deliberately NOT
    // symmetric, because "stop" has two different scopes.
    //
    //   *ctx.interrupt = 1   ends THIS CALL. Local authority belongs to the
    //                        one in-flight work function: registerContext
    //                        (Scope, Bundles.h) points ctx.interrupt at that
    //                        entry's own flag before the body runs. So the
    //                        write is invisible the instant the call returns
    //                        -- exactly right for Window.Run breaking its own
    //                        poll loop, and inert for anything outside it.
    //                        Worse, a context with no local authority at all
    //                        (WIRE_CONTEXT's, whose .interrupt is null) makes
    //                        it a silent no-op: a raise no reader can observe.
    //
    //   raiseClosure*()      ends the CLOSURE the call belongs to. Walks the
    //                        ACTIVE edge to its OUTERMOST authority and raises
    //                        there, so every member of that closure sees it
    //                        through walk() -- detached scripts included,
    //                        since DetachedRegistry::create parents each one
    //                        to the root precisely so it sits inside the
    //                        closure of the entry-point script that started
    //                        it. Validity of RIDs is grouped the same way, so
    //                        the set that stops is the set that was granted
    //                        together.
    //
    // Outermost rather than nearest: nearest is the call's own scope again,
    // which is the thing this verb exists NOT to be. Active edge only --
    // `provider` answers "which entity owns me", a different question, and
    // raising along it would end an ownership subtree instead of a call
    // closure. Those are not the same set, and reads follow both only
    // because either is a reason to stop.
    //
    // Returns false when NO level on the chain holds authority for that
    // signal. That is a wiring bug at the caller, not a quiet nothing, and
    // the bool is there so the caller can say so.
    // const: the walk reads pointers-to-flag, and writing THROUGH one of them
    // does not modify any SignalContext -- the flags live outside, which is
    // also why a const chain can still be signalled at all.
    /*
 * OUTERMOST WITHIN THIS CLOSURE. The walk keeps the LAST authority it
 * saw rather than the first -- nearest is the call's own scope again, the
 * thing this verb exists not to be -- but it stops at a closure_root
 * instead of running to the process root.
 *
 * The boundary level is INCLUDED before stopping: it holds real interrupt
 * authority and is the right place for a closure to end, so its flag is the
 * answer, not the last one below it.
 *
 * A chain with no boundary anywhere ends at g_sig_int -- which is correct
 * for a raise that genuinely is outside every closure, and is what a bare
 * `etcs script.etcs` with no boundary in the chain gets.
 */
    bool raiseClosure(SignalFlag* const SignalContext::* flag) const
    {
        SignalFlag* outermost = nullptr;
        for (const SignalContext* c = this; c; c = c->up)
        {
            if (c->*flag) outermost = c->*flag;
            if (c->closure_root) break;
        }
        if (!outermost) return false;
        outermost->tell();
        return true;
    }

    /*
 * The closure this context belongs to, or null if it is not inside one.
 *
 * What anything wanting to JOIN a closure parents to, rather than reaching
 * for RootSignalContext() and landing outside every boundary -- a detached
 * job parented there is structurally not part of the closure that started
 * it.
 */
    const SignalContext* closureRoot() const
    {
        for (const SignalContext* c = this; c; c = c->up)
            if (c->closure_root) return c;
        return nullptr;
    }

    bool raiseClosureInterrupt() const { return raiseClosure(&SignalContext::interrupt); }
    bool raiseClosureTerminate() const { return raiseClosure(&SignalContext::terminate); }

    // Diagnostic: "why did this interrupt not reach here" without a debugger.
    // Longest path to a root along EITHER edge, which answers "how far can a
    // signal have to travel to reach me".
    // providerDepth() separately reports the passive chain alone, since
    // "which entity generation am I" is a genuinely different diagnostic
    // than "how deep is the call stack".
    int chainDepth() const
    {
        int a = up       ? up->chainDepth()       : 0;
        int b = provider ? provider->chainDepth() : 0;
        return 1 + (a > b ? a : b);
    }

    int providerDepth() const { return 1 + (provider ? provider->providerDepth() : 0); }
};

// One open call: a stream body (Scope::registerContext, Bundles.h) or a `run`
// (RunSignalScope, CommandExecutor.h).
struct ScopeRecord
{
    ::std::atomic<uint32_t> holds{0};
    SignalFlag    flag{0};
    SignalFlag    terminate{0};  // these two are a run's
    SignalFlag    user1{0};
    SignalContext called_with;   // a copy: the caller's frame may return first
};

inline ScopeHold::ScopeHold(ScopeRecord* r) : of(r)
{
    if (of) of->holds.fetch_add(1, ::std::memory_order_relaxed);
}
inline ScopeHold::~ScopeHold()
{
    if (of && of->holds.fetch_sub(1, ::std::memory_order_acq_rel) == 1) delete of;
}

// Indirection cell for "the one true root". Null means RootSignalContext()
// lazily allocates a local static -- correct in the LOADER binary.
//
// In a module .so that same path would create a second, disconnected
// instance (RTLD_LOCAL guarantees no symbol merging). AdoptRootSignalContext
// overwrites this slot with the loader's real instance so every
// RootSignalContext() call inside the module resolves there instead. That is
// also what makes the chain's root tier safe across the DSO boundary: a
// module context whose `up` reaches the root points at loader-static storage.
inline SignalContext*& RootSignalContextSlot()
{
    static SignalContext* slot = nullptr;
    return slot;
}

inline SignalContext& RootSignalContext()
{
    SignalContext*& slot = RootSignalContextSlot();
    if (!slot)
    {
        static SignalContext instance;
        slot = &instance;
    }
    return *slot;
}

// Module-scope entry point; loader side is RegisterRootSignalContext
// (DynamicLoader.h). Must run before anything in this module has called
// RootSignalContext() and locked in a local instance -- RegisterDynamicLoader
// is always the module's first entry point and this follows it immediately,
// so that ordering holds naturally.
inline void AdoptRootSignalContext(SignalContext* loader_root)
{
    RootSignalContextSlot() = loader_root;
}

}

#endif