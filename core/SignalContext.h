#ifndef SIGNALCONTEXT_H__
#define SIGNALCONTEXT_H__
#include "Buffer.h"
#include <csignal>
#include <atomic>

// Signal flags. ::std::atomic, not volatile: volatile gives no cross-thread
// ordering at all, so the old form worked on x86 only by TSO accident (and
// by the optimizer choosing not to hoist ordinary loads across the volatile
// read, which it was always free to do). Costs nothing on x86-64 -- acquire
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

namespace ETCS { using SignalFlag = ::std::atomic<sig_atomic_t>; }
static_assert(ETCS::SignalFlag::is_always_lock_free,
              "signal flags must be lock-free to be async-signal-safe");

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
// All three dispositions use sigaction with SA_RESTART deliberately cleared.
// SA_RESTART controls only whether a blocked syscall restarts after the
// handler returns -- it does not affect whether the handler runs or the
// flag is set. The previous form used ::std::signal (implicit SA_RESTART on
// glibc) out of a mistaken concern: that an EINTR return would let the
// outermost blocking call "consume" the interrupt before the owning scope
// saw it. But the flag is already set by the handler; EINTR only controls
// when the thread wakes, not which scope handles it. With SA_RESTART, the
// thread stays asleep and the flag goes unnoticed until the next voluntary
// yield -- too late for prompt teardown. Without it, EINTR wakes the frame,
// the flag walk finds the raised global flag, and the interrupt propagates
// to the correct scope as designed.
//
// The non-TTY stdin case that originally motivated SA_RESTART -- read(2)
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
    } while (0)
#endif


namespace ETCS 
{

struct ActionFrame;   // core/Provenance.h

/*
 * WHO ASKED, OVER A LINK: the far runtime as its link proved it at the hello
 * (NetworkProvider's Edge: its loader's key signed the handshake, its chain
 * folded to an identity -- core/Trust.h, trust::recognize). Stamped by the
 * edge on every verb and stream half it runs for that side, and carried by
 * value from there, so a body credits a line to the key that sent it rather
 * than to a name it said. All zero for anything asked in this runtime.
 *
 * A LOCAL identity is a key alone: the same key as before, nothing more said.
 * A REGISTERED one climbs a chain to a root; `guild` says the root's active
 * key is this loader's own identity's too. Its `ace` is the identity one step
 * short of its key: the ACE identity that certified it (CryptProvider's
 * Registrar), derived from the member's key -- so the same for a member and
 * every browser tab it lends its standing to. Which keys share an ACCOUNT is
 * the registrar's alone to know (its rows are sealed): no link says it. The name is the far side's word,
 * a label for people, never what anything is keyed by.
 */
struct Peer
{
    uint8_t key[32]      = {};
    uint8_t identity[32] = {};
    uint8_t ace[32]      = {};   // what certified the key: its ACE identity; zero for a local one
    uint8_t registered   = 0;
    uint8_t guild        = 0;
    uint8_t lent         = 0;    // its standing was lent it by its ACE identity: a browser tab's -- degraded
    char    name[46]     = {};

    bool known() const
    {
        for (uint8_t b : key) if (b) return true;
        return false;
    }
    // The key's first eight bytes in hex.
    void fingerprint(char out[17]) const { print8(key, out); }
    // The ACE identity's first eight bytes in hex, for a registered key; its key's for a local one.
    void aceprint(char out[17]) const { print8(registered ? ace : key, out); }
private:
    static void print8(const uint8_t* b, char out[17])
    {
        static const char* d = "0123456789abcdef";
        for (int i = 0; i < 8; ++i) { out[2 * i] = d[b[i] >> 4]; out[2 * i + 1] = d[b[i] & 15]; }
        out[16] = '\0';
    }
};

// One level of signal authority plus a link to its parent.
//
// Previously seven local flags AND seven flattened *_parent slots. A single
// flat slot can only hold one ancestor, so setParent had to pick which --
// it picked the topmost, discarding every intermediate level. Result: a
// detached job's own flag was invisible to anything nested inside it, so
// `signal <id> interrupt` reached exactly one hop.
//
// LIFETIME: a SignalContext must outlive anything naming it as parent.
// Satisfied structurally at every tier, not by discipline:
//   root    function-local static, outlives everything.
//   run     stack, but CmdRun blocks on run_script -- the frame cannot
//           return while the child runs. That IS the guarantee.
//   detach  no such guarantee, so never parents to a stack scope.
//           DetachedExecutor is heap-owned until join_all, so
//           detach->detach is fine; detach from a run scope roots at
//           global instead (CmdDetach, CommandExecutor.h).
//   scope   Scope::Entry owns a SNAPSHOT of the caller's context and
//           parents to that -- DEFINE_STREAM_FUNC_PRODUCE moves its
//           ScopeTag into a pool lambda that outlives the trampoline
//           frame (Scope::registerContext, Bundles.h).
//
// ABI: sizeof changed, and this crosses the DSO boundary by value in
// WorkFunc/StreamFunc. Rebuild every module; the manifest hash enforces it.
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
 * THE ACTION THIS CALL IS PART OF (core/Provenance.h), carried across the
 * work function boundary so a module's body credits what it changes to the
 * script line that started the chain, not to itself. STAMPED AT EVERY
 * DISPATCH from the calling binary's current frame (WorkBundle::operator()),
 * and read once, by the trampoline, at entry -- never trusted from a stored
 * copy of a context, which may outlive the frame it named.
 */
    const ActionFrame* frame = nullptr;

    // The far runtime this call came over a link from (Peer, above); zero
    // for anything asked here. By value: a stream's body outlives the edge
    // thread that started it.
    Peer peer{};

    /*
 * IS THIS LEVEL THE OUTER EDGE OF A CLOSURE?
 *
 * raiseClosure means "end the closure this call belongs to", and until this
 * existed it could not: the walk ran to the end of the ACTIVE chain, every
 * chain in the system is pinned to RootSignalContext() by construction (four
 * setParent sites -- WIRE_CONTEXT, CmdDetach, module signals,
 * ThreadBase::Signals), and the root's interrupt IS g_sig_int. So the
 * outermost authority had exactly one reachable value and every closure raise
 * from anywhere was a process-wide SIGINT. Closing a window ended the runtime.
 *
 * A closure needs an OUTER EDGE to be a closure rather than the process, and
 * nothing named one. This is that name. Set by whatever is the local-to-global
 * boundary -- today ThreadBase::Signals(), because a Thread is a control
 * structure and a Shell is the entry point for lifetimes: everything a Shell
 * runs, and every job it detaches, belongs to its closure and stops at it.
 *
 * READS ARE UNAFFECTED. walk() still crosses this level and keeps going, up
 * and provider both: a boundary bounds who a raise REACHES, never who hears
 * one. A process-wide terminate must still stop everything inside every
 * closure, which is exactly what shutdown_detached_executors depends on.
 *
 * Default false, so a context that says nothing behaves as it always did --
 * the raise runs to the root, which is still correct for anything genuinely
 * outside a closure.
 */
    bool closure_root = false;

    // PASSIVE edge -- the ownership chain. Which entity structurally owns
    // the entity this context belongs to. Static across an entity's life,
    // rewritten in exactly one place (Entity::reparentChildrenTo) when the
    // ownership graph itself changes.
    //
    // Two edges rather than one because they answer different questions and
    // a single slot can only hold one answer -- the same failure the flat
    // *_parent slots had before `up` replaced them, one level up. "My caller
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
    // -O2 still inlines and tail-calls this exactly as the old per-getter
    // form did.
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
    bool isPaused()      const { return walk(&SignalContext::pause);     }
    bool isResumed()     const { return walk(&SignalContext::resume);    }
    bool isUser1()       const { return walk(&SignalContext::user1);     }
    bool isUser2()       const { return walk(&SignalContext::user2);     }

    // RAISING, as against reading -- and the two are deliberately NOT
    // symmetric, because "stop" has two different scopes and only one of
    // them was ever expressible.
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
 * OUTERMOST WITHIN THIS CLOSURE. The walk still keeps the LAST authority it
 * saw rather than the first -- nearest is the call's own scope again, the
 * thing this verb exists not to be -- but it now stops at a closure_root
 * instead of running to the process root.
 *
 * The boundary level is INCLUDED before stopping: a Shell holds real
 * interrupt authority (ThreadBase::ensureFlag) and is the right place for a
 * closure to end, so its flag is the answer, not the last one below it.
 *
 * A chain with no boundary anywhere behaves exactly as before and ends at
 * g_sig_int -- which is correct for a raise that genuinely is outside every
 * closure, and is what a bare `etcs script.etcs` with no Shell in the chain
 * still gets.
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
        outermost->store(1, ::std::memory_order_release);
        return true;
    }

    /*
 * The closure this context belongs to, or null if it is not inside one.
 *
 * What anything wanting to JOIN a closure parents to, rather than reaching
 * for RootSignalContext() and landing outside every boundary -- which is what
 * CmdDetach did, and why a detached job was structurally not part of the
 * Shell that started it even once boundaries existed.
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
    // Longest path to a root along EITHER edge. Was unambiguous with one
    // edge; now it answers "how far can a signal have to travel to reach
    // me", which is the question this was ever actually asked for.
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