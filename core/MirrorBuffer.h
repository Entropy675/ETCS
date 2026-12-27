#ifndef MIRRORBUFFER_H__
#define MIRRORBUFFER_H__
#include <algorithm>
#include <fcntl.h>
#ifdef _WIN32
#  include <io.h>
#else
#  include <unistd.h>
#  include <sys/socket.h>
#  include <poll.h>
#  include <signal.h>
#  include <pthread.h>
#endif
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <cassert>
#include <iostream>
#include <thread>
#include <type_traits>
#ifdef __x86_64__
#  include <immintrin.h>
#endif
#include "Buffer.h"
#include "SignalContext.h"
#include "InterfaceWire.h"
#include "SharedPage.h"

// fdio::wait with no timeout, which a raise of `ctx` ends as well: an op of the
// pool's, so it is defined there (ThreadPool.h).
namespace ETCS { inline int etcs_wait_fd(int fd, short events, const SignalContext& ctx); }

// WaitWord, which a raise of `ctx` ends as well (ThreadPool.h).
namespace ETCS { inline void etcs_wait_word(CrossingWord& w, uint32_t seen, const SignalContext& ctx); }

/*
 * THE DESCRIPTOR CALLS THIS FILE MAKES, in one place, because they are not the
 * same calls everywhere. On POSIX each is the call of its name. Windows has no
 * poll over a pipe, no O_NONBLOCK on one, and read and write that do not say
 * "would block", so there each is answered for a CRT descriptor over an
 * anonymous pipe, from the pipe's own state: what is waiting to be read, how
 * much room is left, whether the other end has closed.
 *
 * A SOCKET IS NOT A DESCRIPTOR ON WINDOWS (it is a kernel handle, and read and
 * write do not take one), so shut answers ENOTSOCK there and the Socket
 * strategy closes instead, as it already does for a one-way fd. A provider
 * with real sockets on Windows hands them over as descriptors.
 */
namespace ETCS { namespace fdio {
#ifndef _WIN32
// The revents, 0 on a timeout, -1 on an error (errno). ms < 0 waits until ready.
inline int  wait(int fd, short events, int ms)
{
    pollfd p{ fd, events, 0 };
    const int r = ::poll(&p, 1, ms);
    return r > 0 ? (p.revents ? p.revents : events) : r;
}
inline void blocking(int fd, bool on)
{
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags != -1) fcntl(fd, F_SETFL, on ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK));
}
inline ssize_t read(int fd, void* buf, size_t n)        { return ::read(fd, buf, n); }
// A dropped reader is EPIPE on every strategy and every platform, never a
// signal: Windows already answers a broken pipe with EPIPE, and a POSIX write
// to a closed pipe or socket would otherwise raise SIGPIPE, whose default
// kills the process, so a far runtime closing its end would take this one
// with it unless the host happened to ignore SIGPIPE. Done here, for the one
// write every pair goes through, and not with a process-wide SIG_IGN: the
// host's own disposition stays as it set it.
//
// SIGPIPE is generated synchronously, on the writing thread. So the write runs
// with SIGPIPE blocked on this thread only, and a SIGPIPE this write raised is
// taken off the pending set before the mask is put back (sigwait returns at
// once: it is only called with the signal already pending). One that was
// pending before the write is left pending for whoever blocked it.
inline ssize_t write(int fd, const void* buf, size_t n)
{
    sigset_t pipe_set, old_mask, pending;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    sigpending(&pending);
    const bool was_pending = sigismember(&pending, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old_mask);
    const ssize_t r = ::write(fd, buf, n);
    const int saved = errno;
    if (r < 0 && saved == EPIPE && !was_pending)
    {
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE)) { int sig; sigwait(&pipe_set, &sig); }
    }
    pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
    errno = saved;
    return r;
}
inline int     close(int fd)                            { return ::close(fd); }
inline int     shut(int fd, bool write_side)            { return ::shutdown(fd, write_side ? SHUT_WR : SHUT_RD); }
inline int     pipe(int fds[2])                         { return ::pipe(fds); }
#else
// A pipe's state as the kernel keeps it (FilePipeLocalInformation): the one
// question that answers for either end without reading or writing.
// Asked of ntdll by name, so no image gains a library on its link line for it.
struct PipeState { ULONG type, config, max_instances, instances, in_quota, readable, out_quota, writable, state, end; };
inline HANDLE handle(int fd) { return reinterpret_cast<HANDLE>(_get_osfhandle(fd)); }
inline bool   state(int fd, PipeState& s)
{
    using Query = LONG (__stdcall*)(HANDLE, void*, void*, ULONG, int);
    static const Query query = reinterpret_cast<Query>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationFile")));
    struct { void* status; ULONG_PTR information; } io{};
    return query && query(handle(fd), &io, &s, sizeof(s), 24 /* FilePipeLocalInformation */) >= 0;
}
// No readiness to block on for an anonymous pipe, so its state is asked. The
// first millisecond yields (the other end is usually mid-write); after it, a
// millisecond's sleep a time -- which is 15.6 on a stock Windows timer.
inline int wait(int fd, short events, int ms)
{
    LARGE_INTEGER hz, t0, now;
    QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&t0);
    // The write end's quota reads 0 however full the pipe is, so a write is
    // told "try" after one pause: the write that does not wait is the test.
    for (bool paused = false;; paused = true)
    {
        PipeState s{};
        if (!state(fd, s)) return POLLNVAL;
        const bool closing = s.state != 3;   // 3: connected
        if (events & POLLIN)
        {
            if (s.readable) return POLLIN;
            if (closing)    return POLLHUP;
        }
        else
        {
            if (closing)    return POLLERR;
            if (paused)     return POLLOUT;
        }
        QueryPerformanceCounter(&now);
        const LONGLONG gone = now.QuadPart - t0.QuadPart;
        if (gone * 1000 >= LONGLONG(ms) * hz.QuadPart) return 0;
        if (gone * 1000 < hz.QuadPart) SwitchToThread();
        else                           Sleep(1);
    }
}
inline void blocking(int fd, bool on)
{
    DWORD mode = on ? PIPE_WAIT : PIPE_NOWAIT;
    SetNamedPipeHandleState(handle(fd), &mode, nullptr, nullptr);
}
inline ssize_t read(int fd, void* buf, size_t n)
{
    DWORD got = 0;
    if (ReadFile(handle(fd), buf, static_cast<DWORD>(n), &got, nullptr)) return static_cast<ssize_t>(got);
    const DWORD e = GetLastError();
    if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return 0;
    errno = (e == ERROR_NO_DATA) ? EAGAIN : EIO;
    return -1;
}
// No more at once than the pipe is sure to take whole when it has room: a
// write that does not wait takes all of what it is handed or none of it.
inline ssize_t write(int fd, const void* buf, size_t n)
{
    DWORD put = 0;
    const DWORD ask = static_cast<DWORD>(n < 4096 ? n : 4096);
    if (!WriteFile(handle(fd), buf, ask, &put, nullptr)) { errno = EPIPE; return -1; }
    if (put == 0 && ask) { errno = EAGAIN; return -1; }
    return static_cast<ssize_t>(put);
}
inline int close(int fd)            { return ::_close(fd); }
inline int shut(int, bool)          { errno = ENOTSOCK; return -1; }
inline int pipe(int fds[2])         { return ::_pipe(fds, 65536, _O_BINARY | _O_NOINHERIT); }
#endif
}}
#include "LMAXSequentialSharedPage.h"

// TODO/Warn: the LMAX wrap path is the least exercised of the three and the
// most used. Re-read emitWrapped and the scratch-pool reuse rule before
// trusting it under churn.

namespace ETCS
{
// ---------------------------------------------------------------------------
// Strategy tag types — selection is a compile-time decision at the entity
// call site. The base makePair/teardownPair templates are intentionally left
// undefined; an invalid (Strategy, PageType) combination is a linker error,
// not a runtime assertion.
// ---------------------------------------------------------------------------
struct StrategyLMAX   {};   // in-process ring     — frame pointer in LBuffer slot, frame in the scratch pool
struct StrategyPipe   {};   // same-machine OOP    — SharedPage staging buffer + fd pair
struct StrategySocket {};   // the other half is in another runtime — SharedPage staging + one connected fd (makeRemoteHalf)
// ---------------------------------------------------------------------------
// EntityLocale — runtime locale tag carried on Entity instances.
// Not used for compile-time strategy resolution (that is StrategyFor's job);
// retained for runtime inspection and logging.
// ---------------------------------------------------------------------------
enum class EntityLocale : uint8_t
{
    InProcess,
    OutOfProcess,
    Networked
};
// ---------------------------------------------------------------------------
// Remote — trivial base struct.
// Any tag type whose entity lives on a remote VM inherits from this.
// StrategyFor detects it via ::std::is_base_of — no macro changes required.
//
// Usage:
//   struct MyRemoteTag : ETCS::Remote { static constexpr const char* TAG = "MyRemote"; };
// ---------------------------------------------------------------------------
struct Remote {};
// ---------------------------------------------------------------------------
// IsRemote<T> — true_type iff T publicly inherits Remote.
// ---------------------------------------------------------------------------
template<typename T>
using IsRemote = ::std::is_base_of<Remote, T>;
// ---------------------------------------------------------------------------
// StrategyFor<CallerTag, CalleeTag> — compile-time transport selection.
//
// Priority order — Remote wins unconditionally so a remote entity of the
// same tag type is still routed over a socket, not a ring:
//
//   1. IsRemote<either tag>                       → StrategySocket
//   2. is_same<CallerTag, CalleeTag> && !Remote   → StrategyLMAX
//   3. otherwise                                  → StrategyPipe
//
// Either side, not only the callee: the far half can be the producer or the
// consumer, and the pair is one edge whichever end is out of the runtime.
// Both Remote is refused at the call (Entity::call<P,C>): neither half would
// run here, so this runtime has no frame to own.
// ---------------------------------------------------------------------------
// Base case: different non-remote tags, same machine → Pipe
template<typename CallerTag, typename CalleeTag, typename = void>
struct StrategyFor { using type = StrategyPipe; };
// Same tag type, not remote → LMAX (in-process, pointer exchange)
template<typename CallerTag, typename CalleeTag>
struct StrategyFor<CallerTag, CalleeTag,
    ::std::enable_if_t<
        ::std::is_same<CallerTag, CalleeTag>::value &&
        !IsRemote<CalleeTag>::value>>
{ using type = StrategyLMAX; };
// Either tag inherits Remote → Socket (beats same-type match)
template<typename CallerTag, typename CalleeTag>
struct StrategyFor<CallerTag, CalleeTag,
    ::std::enable_if_t<IsRemote<CallerTag>::value || IsRemote<CalleeTag>::value>>
{ using type = StrategySocket; };
// ---------------------------------------------------------------------------
// PageFor<Strategy> — maps a strategy to its page type.
//
//   StrategyLMAX   → LMAXSequentialSharedPage   (zero-copy; see the LMAX path
//                    on the MirrorBuffer class comment for why that is safe)
//
//   StrategyPipe   → SharedPage
//                    Staging buffer for fd writes — decouples logical payload
//                    size from OS pipe buffer limits.
//
//   StrategySocket → SharedPage
//                    Same staging role as Pipe, for socket sends.
// ---------------------------------------------------------------------------
template<typename Strategy> struct PageFor;
template<> struct PageFor<StrategyLMAX>   { using type = LMAXSequentialSharedPage; };
template<> struct PageFor<StrategyPipe>   { using type = SharedPage; };
template<> struct PageFor<StrategySocket> { using type = SharedPage; };
// Hard ceiling on tag-stack depth for a single MirrorBuffer pair. Lives
// here (not Wrapper.h) since MirrorBuffer is what actually owns the fixed
// arrays this bounds — no allocation anywhere in this file, per its own
// long-standing rule, so this ceiling is load-bearing, not a style choice.
static constexpr size_t MAX_WRAP_STAGES = 8;
// One capability-identity entry in the wire manifest — a wrapper stage's
// own (module, tag) pair, exactly what a LoadEvent needs to bootstrap it
// on the far side. Built once, on the wrap (producer) side, from each
// surviving child's getSourceModule()/getSourceTag(); carried over the
// wire unconditionally (both packProducer and packConsumer serialize the
// same manifest) even though only the unwrap side ever actually consumes
// it for resolution — see resolveWrapChain's own comment (DynamicLoader.h)
// for why the wrap side re-derives its own chain directly from its own
// entity instead of trusting this copy.
struct WrapStageIdentity
{
    ETCS::Buffer module;
    ETCS::Buffer tag;
};
// ---------------------------------------------------------------------------
// MirrorBuffer
//
// Universal transport primitive. Strategy is fixed at makePair time.
//
// LMAX path (in-process):
//   writeRaw(Buffer&) — copies the frame into the ring-indexed scratch pool
//                       and writes its address into a ring LBuffer slot.
//   readRaw(Buffer&)  — reads the address from the ring slot and copies out
//                       before marking the slot consumed.
//
// Pipe / Socket path (cross-process / networked):
//   writeRaw(Buffer&) — stages Buffer into SharedPage, flushes to fd in chunks.
//   readRaw(Buffer&)  — fills from fd into in_, copies one Buffer out.
//
// closeWrite() — signals EOF to the consumer on all three strategies.
//
// MirrorBuffer never allocates. The page is its opener's, and teardownPair is the
// symmetric release point: it gives a ring back to the arena it came from.
//
// ---------------------------------------------------------------------------
// SIGNAL AUTHORITY NOTE (applies to every blocking loop in this file)
//
// Every wait here tests ctx.isInterrupted() / ctx.isTerminated(), NOT
// `ctx.interrupt && *ctx.interrupt`. The direct-member form reads LOCAL
// authority only, which for a `run` scope or a detached job is a PER-JOB
// flag that Ctrl+C never touches -- the real &g_sig_int lives in
// interrupt_parent for any context more than zero hops from root. The
// is*() getters exist precisely to merge local and inherited authority
// (see SignalContext.h), and reading the raw member instead silently
// discards global signals for exactly the nested cases setParent's own
// comment describes. If a new blocking wait is added below, it must use
// the getters too.
// ---------------------------------------------------------------------------
//
// ABI-boundary note (pack/unpack):
//   packProducer/packConsumer serialize this object's transport state into a
//   Buffer that crosses the DSO/thread-pool boundary; unpack() reconstructs a
//   *new* MirrorBuffer on the other side from that Buffer. For LMAX, the ring
//   pointer is round-tripped through the rid_or_ptr field. For Pipe/Socket,
//   the staging SharedPage* must ALSO be round-tripped through that same
//   field — it is not implied by the fds, and the stub-side object has no
//   other way to recover it. Losing this pointer leaves shared_page_ null on
//   the unpacked side and writeRaw/readRaw will assert.
//
// Wire-protocol note (wrap/unwrap):
//   A MirrorBuffer pair can carry an ordered stack of IWireWrapper stages —
//   TLS, WebSocket framing, access control, etc — resolved once at
//   makePair/unpack time (never per packet) and applied transparently
//   inside writeRaw/readRaw. From the developer's own stream-function
//   frame, the data is always plaintext going in and plaintext coming
//   out; wrap/unwrap are purely a transport-layer concern, symmetric by
//   construction (Wrap walks the chain in attach order, Unwrap walks it
//   in reverse). See resolveWrapChain's own out-of-line definition
//   (DynamicLoader.h) for the two genuinely different resolution paths
//   (direct entity walk on the wrap side, LoadEvent-bootstrapped
//   capability negotiation on the unwrap side) and WHY they differ.
//
//   LMAX frames, wrapped or not: the ring carries a pointer, and the
//   frame it points at has to outlive writeRaw() (the consumer reads it
//   after writeRaw has returned, from another thread). The caller's own
//   Buffer can't be that frame -- the produce body runs on a pool thread
//   and may reuse it at once -- and a wrapper may grow the payload past
//   Buffer::bufsize anyway. wrap_scratch_pool_ solves
//   this WITHOUT any new synchronization: the pool has one frame per ring
//   slot, and a write claims its sequence from the ring before it copies
//   (LMAXSequentialSharedPage::claim). The claim is what makes the pool
//   slot at that sequence this writer's, and it is given only once the
//   consumer has copied the slot's last frame out.
//
//   Several producer halves, one consumer: each half is packed once by the
//   call, claims its own slots, and the stream ends when the last of them
//   closes. Their frames interleave whole, each half's own in its order.
//   A stage on such a pair has to judge one frame at a time: the halves run
//   it from their own threads, and the consumer's one copy of it sees the
//   frames in ring order, not in the order any half wrapped them.
// ---------------------------------------------------------------------------
// IWireWrapper and WireScope live in core/InterfaceWire.h, with every
// other slot the runtime calls an ontology family through. They are the same
// pattern -- declared in core, inherited first by Wrapper_, reinterpreted
// from the registered interface pointer -- and sitting next to the others
// is what makes it a standard rather than one file's arrangement. The
// offset-zero requirement on Wrapper_'s base order is stated there.
struct MirrorBuffer
{
    // config carries the action's parameter payload (query string, args…).
    // in_/out_ are scratch buffers for Pipe/Socket operator<</>>; unused on LMAX.
    //
    // MBuffer, not Buffer — so a wrapped/framed wire payload (TLS record
    // overhead, WS framing) has headroom past a plaintext Buffer's own
    // capacity. An un-wrapped caller (wrap_chain_len_ == 0) just has slack
    // it doesn't strictly need.
    MBuffer in_;
    MBuffer out_;
    Buffer  config;
private:
    int  read_fd_  = -1;
    int  write_fd_ = -1;
    LMAXSequentialSharedPage* lmax_page_    = nullptr;
    SharedPage*               shared_page_  = nullptr;
    bool         is_producer_   = true;
    uint64_t     writer_rid_    = 0;
    /*
     * THE OTHER END. Every makePair specialization is passed both RIDs of
     * the edge (writer_rid, reader_rid), and these fields keep them.
     *
     * Keeping it makes the pair say WHO as well as WHICH WAY: is_producer_
     * already answers "which half am I", and this answers "who is the other
     * half", so either side can name its peer. peerRid() below composes the
     * two, and the stream-boundary requirement gate (ETCS_API.h) is the first
     * caller that needs it -- a consume body checking what produces into it
     * has to be able to ask.
     *
     * SEPARATE FIELDS RATHER THAN REUSING writer_rid_, which looks like it
     * already holds this and does not: unpack() assigns it the RING POINTER
     * on the LMAX path ("for ring slot attribution", below), so after a
     * round trip it is not a RID at all. Two identity fields that nothing
     * else writes are the only way to make the answer trustworthy on both
     * sides of a pack.
     *
     * ON THE SOCKET STRATEGY each runtime holds only its own half
     * (makeRemoteHalf). Its own end is its own RID; the far end is the RID
     * the far runtime sent in the offer -- an identity in THAT runtime, never
     * resolvable here. peerRid() on a remote half names the far node, it
     * does not point at a local entity.
     */
    uint64_t     edge_from_rid_ = 0;   // the producer end
    uint64_t     edge_to_rid_   = 0;   // the consumer end
    uint64_t     next_read_seq_ = 0;
    bool         debug_         = false;
    SignalContext bound_ctx_;
    enum class ActiveStrategy : uint8_t { LMAX, Pipe, Socket } active_ = ActiveStrategy::Pipe;
    // --- Wrap/unwrap chain state -------------------------------------------
    //
    // wrap_chain_ — resolved, LIVE IWireWrapper* stages, in WRAP order
    // (writeRaw walks 0..len_-1; readRaw walks len_-1..0, the reverse).
    // Populated exactly once, by resolveWrapChain (declared below, defined
    // in DynamicLoader.h where Entity/LoadEvent are complete), called from
    // unpack(). A fixed array, not a vector — no allocation, matching this
    // struct's own long-standing rule.
    //
    // wrap_manifest_ — the WIRE form: (module, tag) identities only, no
    // live pointers (a live pointer means nothing on the other side of a
    // real process boundary). Computed once on the wrap side (buildWrapManifest,
    // also declared below / defined in DynamicLoader.h, called from
    // makePair), mirrored onto BOTH producer and consumer objects, and
    // serialized by both packProducer/packConsumer identically.
    //
    // ephemeral_entities_ — entities this SPECIFIC MirrorBuffer instance
    // bootstrapped via LoadEvent during unpack()'s unwrap branch (never
    // populated on the wrap side, which uses entities it doesn't own).
    // Torn down in ~MirrorBuffer() via DestroyEvent — see that comment.
    IWireWrapper*     wrap_chain_[MAX_WRAP_STAGES]   = {};
    size_t            wrap_chain_len_                = 0;
    WrapStageIdentity wrap_manifest_[MAX_WRAP_STAGES];
    size_t            wrap_manifest_len_              = 0;
    Entity*           ephemeral_entities_[MAX_WRAP_STAGES] = {};
    size_t            ephemeral_count_                = 0;
    // LMAX only: the ring's own frames, one for each slot, which
    // buildWrapManifest asks it for once the walk has said how wide they are.
    // nullptr on Pipe/Socket, which never touch it.
    //
    // UNTYPED, because a pair's frames are one of two sizes: MBuffer when a
    // stage may grow the payload, Buffer when none will. wideFrames() says
    // which, from the manifest, which both halves carry -- so the two ends
    // of the pointer in the ring cannot disagree about what it points at.
    //
    // Which frame is whose is the ring's to say: a write uses the one at the
    // sequence it claimed (emitWrapped).
    void* wrap_scratch_pool_ = nullptr;
    bool wideFrames() const { return wrap_manifest_len_ > 0; }
    // Copies one frame, which fits, into pool slot `idx`.
    template<typename Frame, size_t N>
    const void* stageFrame(size_t idx, const TBuffer<N>& from)
    {
        Frame& scratch = static_cast<Frame*>(wrap_scratch_pool_)[idx];
        scratch.reset();
        scratch.writeRaw(from.buf, from.written);
        return &scratch;
    }
    // TAG SCOPE. The connected types' closures, from streamPairMask<P,C>
    // (Entity.h) -- the only place both types are known. Empty from the untyped
    // overload. The trampolines hand it to the ScopeTag, so the call's
    // active_scope flag orders against ops on EITHER side, not just self's.
    //
    // Tag bits crossing a DSO boundary is safe HERE only: TAG_MASK is assigned
    // solely by its own module's ETCS_TAG_DECLARE, so both halves reading
    // non-empty proves the caller declares both types -- one bit space on both
    // ends. Anything else reads empty and degrades to all().
    ETCS::TagMask pair_tag_mask_;
    // MODULE SCOPE. The same pair in loader bits, from
    // Entity::resolvePairModuleMask; all() if either side is unresolved. The
    // half that survives leaving the module: the trampolines publish it into
    // the thread-local PairScope for the call's duration, so an event stepping
    // up from inside carries both modules -- which is what stops an unload of
    // the far side commuting past a call still using it.
    ETCS::TagMask pair_module_mask_;
    // Set by resolveWrapChain: on the unwrap side if any stage's LoadEvent
    // bootstrap fails (missing module/type — the far side lacks the
    // capability the manifest asked for), on the wrap side if the producer's
    // stages are not the manifest's. unpack() surfaces this as its
    // own bool return, which the DEFINE_STREAM_FUNC_PRODUCE/_CONSUME
    // trampolines (ETCS_API.h) check and bail on BEFORE ever invoking the
    // developer's own _implProduce_/_implConsume_ body.
    bool unwrap_failed_ = false;
    bool closed_ = false;
    const char* sideStr() const { return is_producer_ ? "PRODUCER" : "CONSUMER"; }
    /*
     * THE LENGTH IN FRONT OF EVERY FD FRAME is four bytes, little-endian, on
     * every build. A size_t is eight bytes natively and four in wasm32 --
     * invisible while both ends of an fd are one process, and a corrupt
     * stream as soon as a Socket pair's far end is a browser.
     * Every target this builds for is little-endian, so the native layout IS
     * the wire layout. A frame is capped by in_ anyway.
     */
    using FrameLen = uint32_t;
    /*
     * An fd that would block is WAITED on, not spun on: a loop that
     * `continue`s straight back into read/write is a busy core for as long as
     * the peer is slow. A Socket fd is non-blocking whatever its flags say
     * when it is an emscripten socket (recv answers EAGAIN until data
     * arrives), so there it would be a spin for the life of the connection.
     *
     * NO TIMEOUT. The wait blocks in the kernel until the fd is ready or its
     * own context is raised, whoever raised it: a Delete, a kill or a signal
     * from outside (ThreadPool::wait_fd). The flag walk below then sees it.
     * HUP and ERR count as ready; the read or write that follows reports them.
     *
     * Windows is the exception: an anonymous pipe there has no readiness to
     * block on and no EINTR, so fdio::wait asks the pipe's state, and this
     * checks the signals between asks.
     *
     * Answers the revents (0 when a signal or an error ended the wait),
     * because a read side needs to see a hang-up: emscripten's pipe answers
     * EAGAIN to a read at EOF instead of 0 and says so only through POLLHUP,
     * so a reader that saw HUP and then EAGAIN is at the end.
     */
    static short waitFd(int fd, short events, const SignalContext& ctx)
    {
        while (true)
        {
            // A look, and no wait: a frame sent before the raise is still read.
            if (ctx.isInterrupted() || ctx.isTerminated())
                return static_cast<short>(::std::max(fdio::wait(fd, events, 0), 0));
#ifdef _WIN32
            const int r = fdio::wait(fd, events, 1);
#else
            const int r = etcs_wait_fd(fd, events, ctx);
#endif
            if (r > 0) return static_cast<short>(r);
            if (r < 0 && errno != EINTR) return 0;
        }
    }
    static void setNonBlocking(int fd) { fdio::blocking(fd, false); }
    // This strategy's own WireScope bit — the mask a stage's Scope()
    // result gets tested against at resolution time. No Entity/ontology
    // dependency at all, so (unlike resolveWrapChain/buildWrapManifest)
    // this stays inline here.
    WireScope currentScopeBit() const
    {
        switch (active_)
        {
            case ActiveStrategy::LMAX:   return WireScope::LMAX;
            case ActiveStrategy::Pipe:   return WireScope::Pipe;
            case ActiveStrategy::Socket: return WireScope::Socket;
        }
        return WireScope::None;
    }
    static bool scopeApplies(WireScope stageScope, WireScope active)
    {
        return (static_cast<uint8_t>(stageScope) & static_cast<uint8_t>(active)) != 0;
    }
    // Asleep until the next LMAX frame is published, EOF is reached, or a
    // signal is raised, whoever raised it: after a few looks this sleeps on the
    // ring's bell, and a raise rings it (ThreadPool::wait_word).
    //
    // The tombstone check is the LMAX equivalent of Pipe's read()==0 --
    // closeWrite() tombstones the ring, and without testing it here a
    // consumer whose producer has closed spins forever: on an LMAX pair the
    // Pipe EOF path is not involved.
    //
    // The tombstone only says no more will come, so the ring is asked once
    // more after it is seen: a frame can be published, and the ring closed
    // behind it, between an acquireRead that found nothing and this load.
    // The close is a release after the last publish, so that second answer
    // is final. This ordering requires that
    // LMAXSequentialSharedPage::acquireRead NOT assert on tombstoned --
    // reading already-published frames after close is legitimate. (write()
    // after close is refused there: it returns UINT64_MAX.) A raise is asked the
    // same way, so a frame sent before it is read.
    const LBuffer* lmaxAcquireBlocking(const SignalContext& ctx)
    {
        int retries = 0;
        while (true)
        {
            const LBuffer* buf = lmax_page_->acquireRead(next_read_seq_);
            if (buf) return buf;
            if (lmax_page_->tombstoned.load(::std::memory_order_acquire) || ctx.isInterrupted() || ctx.isTerminated())
                return lmax_page_->acquireRead(next_read_seq_); // nullptr: closed or told to stop, and drained
            if (!LookAgain(retries))
                lmax_page_->frame_bell->sleep(
                    [this] { return lmax_page_->acquireRead(next_read_seq_) || lmax_page_->tombstoned.load(::std::memory_order_acquire); },
                    [&ctx](CrossingWord& w, uint32_t seen) { etcs_wait_word(w, seen, ctx); });
        }
    }
public:
    MirrorBuffer() = default;
    MirrorBuffer(const Buffer& data, SignalContext ctx)
        : config(data), bound_ctx_(ctx) {}
    void bindContext(SignalContext ctx) { bound_ctx_ = ctx; }
    // -----------------------------------------------------------------------
    // makePair<Strategy, PageType> / teardownPair<Strategy, PageType>
    //
    // Primary templates intentionally undefined — only the two explicit
    // specializations below are valid. C++17 requires specializations to be
    // defined outside the class body in namespace scope.
    //
    // owner — the entity whose live addTag'd children get walked for
    // wrapper stages (buildWrapManifest, below). None means an empty
    // wrap_manifest_ (no wrapping).
    // Deliberately NOT gated by Strategy — an All-scope wrapper (access
    // control, say) applies even to an LMAX pair, so the walk itself
    // must run regardless of which strategy this particular pair uses;
    // only each STAGE's own Scope() decides whether it survives into
    // wrap_manifest_ for THIS pair.
    // -----------------------------------------------------------------------
    template<typename Strategy, typename PageType>
    static void makePair(MirrorBuffer& producer,
                         MirrorBuffer& consumer,
                         PageType*     page,
                         uint64_t      writer_rid,
                         uint64_t      reader_rid,
                         Entity*       owner = nullptr);
    template<typename Strategy, typename PageType>
    static void teardownPair(MirrorBuffer& producer,
                             MirrorBuffer& consumer,
                             PageType*     page);
    // -----------------------------------------------------------------------
    // The remote half — StrategySocket.
    //
    // A pair whose other half runs in ANOTHER runtime is one MirrorBuffer
    // here, not two: this runtime builds, owns and tears down only its own
    // half, on one connected fd the broker opened (IWireRemote::RemoteStream
    // on the asking side, the broker's accept on the serving side). Nothing
    // here opens or connects a socket; a RID is never an fd.
    //
    // The far half is described to the far runtime by an OFFER: one frame on
    // the fd before any stream frame, answered by one frame back. A packed
    // half (packProducer/packConsumer) cannot be the offer -- it carries this
    // process's page and pool pointers and its fd numbers -- so the offer is
    // the pointer-free remainder: the far work function as "Tag.action", that
    // tag's hash as the asking side has it, which role the far half plays,
    // the edge's two RIDs, the wrap manifest, and config. The far runtime
    // builds its own half from it and packs THAT for its own trampoline, so
    // both work functions see exactly the contract they see in-process.
    //
    // The tag hash is what makes "same name, same code" a checked fact rather
    // than an assumption between two unsigned runtimes: a far side whose
    // loaded tag hashes differently refuses the offer, and both sides log why.
    // -----------------------------------------------------------------------
    static void makeRemoteHalf(MirrorBuffer& half,
                               bool          produces,
                               SharedPage*   page,
                               int           fd,
                               uint64_t      producer_rid,
                               uint64_t      consumer_rid,
                               Entity*       owner = nullptr);
    static void teardownRemoteHalf(MirrorBuffer& half, SharedPage* page);
    // Asking side: send the offer for the far half and read the answer.
    // False with `why` filled when the far side refused or the link failed.
    bool offerRemote(const Buffer& far_action, HASH_TYPE far_tag_hash,
                     ::std::string& why);
    // Serving side: read an offer off `fd` into this half's edge, manifest
    // and config. Fills the far work function and the hash it was offered
    // with, and whether THIS side produces. False if no whole offer arrived.
    bool takeOffer(int fd, ::std::string& action, HASH_TYPE& tag_hash,
                   bool& produces, const SignalContext& ctx);
    // Serving side: the answer. Empty `why` accepts, and the accept carries
    // this half's wrap manifest: when the far (asking) half consumes, the
    // stages are the ones on THIS producer's entity, and only this side can
    // name them. An asking producer already sent its own and ignores it.
    bool answerOffer(int fd, const ::std::string& why, const SignalContext& ctx) const;
    // Asking side, far half consuming: blocks until the far runtime closes
    // its end (its consumer returned), a signal ends the wait, or the link
    // fails. Reads and discards: the far consumer sends nothing on this fd.
    static void awaitFarClose(int fd, const SignalContext& ctx);
    // The fd this half carries, whichever direction it is.
    int remoteFd() const { return is_producer_ ? write_fd_ : read_fd_; }
    // -----------------------------------------------------------------------
    // buildWrapManifest(owner) — walks owner's typed_child_order_ (via
    // getTypedChildren/getTypedChild), filters to children tagged
    // "Wrapper" whose Scope() includes this pair's own currentScopeBit(),
    // and records each survivor's (module, tag) identity into
    // wrap_manifest_/wrap_manifest_len_ on THIS object. Called once per
    // makePair, on the producer object; the caller then copies the
    // resulting array (and, for LMAX, wrap_scratch_pool_ — see below)
    // over to the consumer object directly (no reason to repeat the walk
    // — see makePair's own definition).
    //
    // On an LMAX pair, wrapped or not, it then asks the ring for
    // wrap_scratch_pool_ (LMAXSequentialSharedPage::makeFrames): MBuffers if the
    // walk found a stage, Buffers if not (wideFrames).
    //
    // Declared here, DEFINED in DynamicLoader.h — needs Entity complete
    // (getTypedChildren/getTypedChild/hasTag/getInterfacePointer/getArena),
    // which is structurally impossible in this file. Same out-of-line
    // split Module/LifetimeOwner/ScopeTag already use elsewhere in this
    // codebase, for the identical reason.
    // -----------------------------------------------------------------------
    void buildWrapManifest(Entity* owner);
    // -----------------------------------------------------------------------
    // resolveWrapChain(handler) — populates wrap_chain_/wrap_chain_len_
    // (and, on the unwrap side only, ephemeral_entities_/ephemeral_count_)
    // from wrap_manifest_, which by the time this runs has already been
    // deserialized off the wire inside unpack(). Branches on is_producer_:
    //
    //   Wrap side (is_producer_ == true): re-walks handler's OWN typed
    //   children directly (identical logic to buildWrapManifest, just
    //   resolving live IWireWrapper* instead of recording identities) —
    //   handler is already known, in-process, nothing to bootstrap. Stages
    //   that are not the manifest's refuse the stream (unwrap_failed_).
    //
    //   Unwrap side (is_producer_ == false): treats wrap_manifest_ as a
    //   capability manifest and fires one LoadEvent per entry, in order,
    //   against a single shared, reused stack-local Root (safe to reuse
    //   across every stage: each LoadEvent's own attachModule call hands
    //   the lifetime token off to whatever it spawns, so the Root never
    //   ends up actually holding a module's token between stages). Any
    //   stage failing to load sets unwrap_failed_ and aborts the chain —
    //   this IS the graceful capability-negotiation failure path.
    //
    // Out-of-line in DynamicLoader.h for the reason above, plus LoadEvent's
    // real operator()() body.
    // -----------------------------------------------------------------------
    void resolveWrapChain(Entity* handler);
    // -----------------------------------------------------------------------
    // writeRaw — public I/O surface, Buffer on all paths.
    //
    // LMAX:        copies the frame into the ring-indexed scratch pool and
    //              writes its address into a ring LBuffer slot.
    //
    // Pipe/Socket: stages Buffer into SharedPage, flushes to fd in chunks.
    //              When wrap_chain_len_ > 0, the plaintext Buffer is first
    //              copied into a wider local MBuffer and Wrap() is applied
    //              once per stage, in ATTACH order, before staging — so
    //              e.g. a [WebsocketWrapper, TLSWrapper] attach order
    //              frames the payload first, then encrypts the frame,
    //              exactly matching real wss:// layering.
    // -----------------------------------------------------------------------
    bool writeRaw(const Buffer& slot)
    {
        switch (active_)
        {
            case ActiveStrategy::LMAX:
            {
                assert(lmax_page_ && "writeRaw: null LMAX page");
                // Tombstone as EOF, NOT an assert. This is the exact mirror
                // of lmaxAcquireBlocking's own tombstone check (above) --
                // that one exists because the ring has no fd-level EOF for
                // the CONSUMER to discover a dead producer; this one exists
                // because it equally has none for the PRODUCER to discover a
                // dead consumer.
                //
                // On Pipe this direction is handled by the fd: ::write to a
                // closed fd fails, flushStaged returns false, the producer's
                // own loop unwinds. An assert here, where Pipe has an error
                // path, would abort the process in the identical situation
                // instead of returning.
                //
                // Reachable by ordinary use, not just by a bug: `kill`
                // on a consumer (Entity::interruptScopeAt) collapses the pair
                // while the producer is still looping. Aborting on a user
                // typing a valid command is not a defensible response.
                // Returning false is what a producer body already handles --
                // the same thing a full ring or an interrupted write returns.
                //
                // acquire, not relaxed: the tombstone is a happens-before
                // edge (everything the consumer did before closing must be
                // visible), and a relaxed load cannot carry that.
                if (lmax_page_->tombstoned.load(::std::memory_order_acquire))
                    return false;
                if (wrap_chain_len_ == 0)
                {
                    // Copied into the ring-indexed scratch pool, the same
                    // as the wrap path below. The ring cannot carry a
                    // pointer to the CALLER's own Buffer: the call() frame
                    // does not block until it is read. The produce body
                    // runs on a pool thread, so this returns before the
                    // consumer copies out, and the caller is free to reuse
                    // or leave that Buffer.
                    return emitWrapped(slot);
                }
                // Wrap path — see this struct's own wire-protocol comment
                // for the full reasoning. The caller's own slot can't be
                // pointed at directly: Wrap() may grow it past
                // Buffer::bufsize, and in any case the result needs to
                // live somewhere the RING's own lifetime discipline
                // covers, not writeRaw()'s own stack frame.
                if (!directionAllows(true, "Wrap")) return false;
                MBuffer staged;
                staged.writeRaw(slot.buf, slot.written);
                if (!wrapFrame(staged, 0)) return false;
                return emitWrapped(staged);
            }
            case ActiveStrategy::Pipe:
            case ActiveStrategy::Socket:
            {
                assert(shared_page_ && "writeRaw: null staging SharedPage");
                if (wrap_chain_len_ == 0)
                    return stageAndFlush(slot); // fast path — nothing to wrap
                if (!directionAllows(true, "Wrap")) return false;
                MBuffer staged;
                staged.writeRaw(slot.buf, slot.written);
                if (!wrapFrame(staged, 0)) return false;
                return emitWrapped(staged);
            }
        }
        return false;
    }
    // -----------------------------------------------------------------------
    // readRaw — public I/O surface, Buffer on all paths.
    //
    // LMAX:        reads the frame's address from the ring slot, copies it out, marks consumed.
    //              Blocks (spinning) until the frame is published, the ring
    //              is tombstoned (EOF), or a signal fires — see
    //              lmaxAcquireBlocking.
    //
    // Pipe/Socket: reads from fd, copies one Buffer out. Blocking by fd flags.
    //              When wrap_chain_len_ > 0, the wire frame is extracted
    //              into a wider local MBuffer first, Unwrap() is applied
    //              once per stage in REVERSE attach order (peeling layers
    //              off in the opposite order they went on), and only the
    //              final, fully-unwrapped plaintext is copied into the
    //              caller's Buffer& slot.
    // -----------------------------------------------------------------------
    bool readRaw(Buffer& slot)
    {
        switch (active_)
        {
            case ActiveStrategy::LMAX:
            {
                assert(lmax_page_ && "readRaw: null LMAX page");
                const LBuffer* lbuf = lmaxAcquireBlocking(bound_ctx_);
                if (!lbuf) return false;
                // The ring carries a pointer into wrap_scratch_pool_, wrapped
                // or not (see writeRaw's mirror-image comment). Copy out
                // BEFORE markConsumed, so the pool slot is free to be reused
                // by a later write the instant this call returns.
                const void* ptr = nullptr;
                ::std::memcpy(&ptr, lbuf->buf, sizeof(ptr));
                if (!wideFrames())
                {
                    // No stage on this pair, so nothing to unwrap: the pool's
                    // frame is the caller's Buffer, straight across.
                    const Buffer& plain = *static_cast<const Buffer*>(ptr);
                    slot.reset();
                    slot.writeRaw(plain.buf, plain.written);
                    lmax_page_->markConsumed(next_read_seq_);
                    ++next_read_seq_;
                    return true;
                }
                MBuffer frame = *static_cast<const MBuffer*>(ptr);
                lmax_page_->markConsumed(next_read_seq_);
                ++next_read_seq_;
                if (wrap_chain_len_ && !directionAllows(false, "Unwrap")) return false;
                if (!unwrapFrame(frame)) return false;
                if (frame.written > Buffer::bufsize)
                {
                    ::std::cerr << "[MirrorBuffer] readRaw: unwrapped LMAX payload ("
                              << frame.written << "B) exceeds Buffer capacity ("
                              << Buffer::bufsize << "B) -- cannot deliver to caller.\n";
                    return false;
                }
                slot.reset();
                slot.writeRaw(frame.buf, frame.written);
                return true;
            }
            case ActiveStrategy::Pipe:
            case ActiveStrategy::Socket:
            {
                if (wrap_chain_len_ == 0)
                    return fillAndCopyInto(slot, bound_ctx_); // fast path, nothing to unwrap
                if (!directionAllows(false, "Unwrap")) return false;
                MBuffer frame;
                if (!fillAndCopyInto(frame, bound_ctx_)) return false;
                if (!unwrapFrame(frame)) return false;
                if (frame.written > Buffer::bufsize)
                {
                    ::std::cerr << "[MirrorBuffer] readRaw: unwrapped payload ("
                              << frame.written << "B) exceeds Buffer capacity ("
                              << Buffer::bufsize << "B) -- cannot deliver to caller.\n";
                    return false;
                }
                slot.reset();
                slot.writeRaw(frame.buf, frame.written);
                return true;
            }
        }
        return false;
    }
    /*
     * Peels the chain off one frame, in reverse attach order, and ends the
     * stream at a frame a stage refused (Unwrap answered false) rather than
     * delivering it: the far side cannot get a frame past a stage this side
     * holds, and a codec handed a corrupt frame does not pass on garbage.
     */
    /*
     * Puts the chain on one frame, in attach order from `first`, and ends the
     * stream at a frame a stage refused (Wrap answered false) rather than
     * sending it: the mirror of unwrapFrame, so a frame leaves only past every
     * stage that would let it. A refused write is the same false a producer
     * body already handles from a full ring or a gone reader.
     */
    bool wrapFrame(MBuffer& frame, size_t first)
    {
        for (size_t i = first; i < wrap_chain_len_; ++i)
        {
            if (!wrap_chain_[i]->Wrap(frame, bound_ctx_))
            {
                ETCS_LOG("MirrorBuffer", "[" << sideStr() << "] a wrap stage refused a frame -- ending the stream.");
                return false;
            }
        }
        return true;
    }
    bool unwrapFrame(MBuffer& frame)
    {
        for (size_t i = wrap_chain_len_; i-- > 0; )
        {
            if (!wrap_chain_[i]->Unwrap(frame, bound_ctx_))
            {
                ETCS_LOG("MirrorBuffer", "[" << sideStr() << "] a wrap stage refused a frame -- ending the stream.");
                return false;
            }
        }
        return true;
    }
    // -----------------------------------------------------------------------
    // closeWrite — signals EOF to the consumer.
    //
    // LMAX:   this half leaves the ring, and the last one to leave tombstones
    //         it; the consumer's lmaxAcquireBlocking sees that after its next
    //         failed acquireRead and returns nullptr.
    // Pipe:   closes write_fd_; consumer sees read() == 0.
    // Socket: shuts down send direction without closing the fd.
    //
    // Idempotent on every strategy -- calling it twice (e.g. a producer
    // that already closed explicitly, plus StreamWriteGuard below) is a
    // no-op the second time.
    // -----------------------------------------------------------------------
    void closeWrite()
    {
        // Stages get their terminator out BEFORE the transport goes away --
        // after the tombstone or the ::close there is nothing left to write
        // through. Forward order, matching Wrap: an outer stage's terminator
        // is itself payload to the stages beneath it.
        //
        // Guarded on wrap_chain_len_ so the ordinary no-wrapper case skips
        // all of this, and on is_producer_ because a consumer's
        // write_fd_ is the Pipe ack channel, not this stream.
        if (wrap_chain_len_ > 0 && is_producer_ && !closed_)
        {
            for (size_t i = 0; i < wrap_chain_len_; ++i)
            {
                MBuffer tail;
                wrap_chain_[i]->Close(tail, bound_ctx_);
                if (tail.written == 0) continue;
                // Wrapped by every stage BELOW this one, exactly as ordinary
                // payload entering at this depth would be.
                // A stage below that refuses the terminator keeps it in: the
                // stream ends here either way, and nothing leaves past a
                // stage that would not let it.
                if (!wrapFrame(tail, i + 1)) break;
                // emitWrapped, not stageAndFlush: this is a frame like any
                // other and has to go out on whichever transport this pair
                // actually is. See emitWrapped's own comment.
                emitWrapped(tail);
            }
        }
        closed_ = true;
        switch (active_)
        {
            case ActiveStrategy::LMAX:
                if (lmax_page_) { lmax_page_->closeWriter(); lmax_page_ = nullptr; }
                break;
            case ActiveStrategy::Pipe:
                closeFd(write_fd_);
                break;
            case ActiveStrategy::Socket:
                // A one-way fd (a link channel's pipe, NetworkProvider/Edge.h)
                // has no direction to shut down: this half is its only user,
                // so the end of the stream is closing it.
                if (write_fd_ != -1 && fdio::shut(write_fd_, true) != 0 && errno == ENOTSOCK)
                    closeFd(write_fd_);
                break;
        }
    }
    // -----------------------------------------------------------------------
    // closeRead — the mirror of closeWrite: says the READER is gone.
    //
    // A producer blocked in flushStaged is waiting on pipe space that only a
    // reader can free, and without this its only escape is
    // ctx.isInterrupted(). A consumer that ends on its own terms --
    // Surface::ConsumeFrames returning because its surface retired -- raises
    // no interrupt, so the producer would wait on a reader that will never
    // read again.
    //
    // Closing the read end turns that wait into EPIPE, which every produce
    // body already handles: writeRaw returns false and the loop ends. An
    // explicit fail state instead of a deadline.
    //
    // Pipe:   closes read_fd_; the producer's next write fails EPIPE.
    // Socket: closes read_fd_ too. Shutting down only the receive direction
    //         is NOT the same effect on the peer: over TCP the far side is
    //         never told, its writes keep succeeding into a socket that
    //         discards them, and a remote producer streams forever. Closing
    //         answers its next writes with a reset (EPIPE / ECONNRESET), the
    //         same refusal a Pipe or LMAX producer gets. A Socket half is
    //         one direction (makeRemoteHalf), so nothing else uses the fd.
    // LMAX:   tombstones the ring; it has no fd to close, and a writer
    //         reads the tombstone as EOF (writeRaw / emitWrapped).
    //
    // A PRODUCER WITH NOTHING TO WRITE MEETS NONE OF THOSE. So the departure
    // is on the page too, where isOpen reads it, and it is a crossing: a
    // produce body asleep in WaitCrossing wakes and asks. Only while a body is
    // live, so a stream that ended from its own side crosses nothing.
    //
    // Idempotent, like closeWrite. Leaves write_fd_ alone -- on a Pipe
    // consumer that is the ack channel, not this stream.
    // -----------------------------------------------------------------------
    void closeRead()
    {
        switch (active_)
        {
            case ActiveStrategy::LMAX:
                // The ring has no fd to close; its tombstone is the same
                // fact. A writer reads it as EOF (writeRaw / emitWrapped).
                if (lmax_page_) lmax_page_->tombstone();
                break;
            case ActiveStrategy::Pipe:
            case ActiveStrategy::Socket:
                closeFd(read_fd_);
                if (shared_page_) shared_page_->tombstone();
                break;
        }
        if (producerBusy()) ETCS::Cross();
    }
    /*
 * Producer-body liveness. See SharedPage::producers_live for what this
 * exists to make observable and why it lives on the page rather than
 * here. Three thin accessors rather than exposing the page: the only
 * two call sites are the produce trampoline (enter/leave, ETCS_API.h)
 * and the pair's own frame (busy, Entity::call), and neither has any
 * business reaching further into the transport than this.
 *
 * Both page types carry the count (ProducerLiveness, SharedPage.h): the
 * produce trampoline enqueues its body for every strategy, LMAX included.
 * A pair with no page at all is one that failed to build, and answers
 * `not busy`.
 */
    // Returns the page it raised the count on -- the TOKEN, which
    // ProducerLiveGuard holds rather than re-reading this MirrorBuffer on the
    // way out. It has to: a produce body may hand `stream` onward mid-body
    // (HTTPParser::Listen moving it into an arena-allocated ListenState), and
    // the move constructor nulls the source's transport handles by design.
    // Re-reading would then find no page and never decrement, and the pair's
    // frame would never be woken for a body that had in fact returned. What is being counted is the BODY, not the ownership.
    ProducerLiveness* livePage() const
    {
        if (shared_page_) return shared_page_;
        return lmax_page_;
    }
    ProducerLiveness* producerEnter()
    {
        ProducerLiveness* p = livePage();
        if (p) p->producers_live.fetch_add(1, ::std::memory_order_acq_rel);
        return p;
    }
    static void producerLeave(ProducerLiveness* token)
    {
        if (token) token->producerLeft();
    }
    bool producerBusy() const
    {
        ProducerLiveness* p = livePage();
        return p && p->producers_live.load(::std::memory_order_acquire) > 0;
    }
    // Blocks until every produce body on this pair has left. No-op without a
    // page: a pair with none is one that failed to build.
    void awaitProducers()
    {
        if (ProducerLiveness* p = livePage()) p->awaitProducers();
    }
    // Non-advancing liveness check.
    bool hasData()
    {
        switch (active_)
        {
            case ActiveStrategy::LMAX:
                // A closed ring still holds what was written before the close.
                return lmax_page_ != nullptr
                    && lmax_page_->acquireRead(next_read_seq_) != nullptr;
            case ActiveStrategy::Pipe:
            case ActiveStrategy::Socket:
            {
                if (read_fd_ == -1) return false;
                if (in_.read_offset < in_.written) return true;
                in_.reset();
                ssize_t bytes = fdio::read(read_fd_, in_.buf, MBuffer::bufsize - 1);
                if (bytes > 0)
                {
                    in_.written    = static_cast<size_t>(bytes);
                    in_.buf[bytes] = '\0';
                    return true;
                }
                return false;
            }
        }
        return false;
    }
    // False on a producing half once its reader has left (closeRead). A reader
    // in another runtime is not on this page: its leaving is the next write's
    // to find. A reading half is open until it has read what was written before
    // the close: the tombstone is asked first, so the look after it is final.
    bool isOpen() const
    {
        switch (active_)
        {
            case ActiveStrategy::LMAX:
                return lmax_page_ != nullptr
                    && (!lmax_page_->tombstoned.load(::std::memory_order_acquire)
                        || (!is_producer_ && lmax_page_->acquireRead(next_read_seq_) != nullptr));
            case ActiveStrategy::Pipe:
            case ActiveStrategy::Socket:
                if (is_producer_ && shared_page_
                    && shared_page_->tombstoned.load(::std::memory_order_acquire)) return false;
                return read_fd_ != -1 || write_fd_ != -1;
        }
        return false;
    }
    // Small-value streaming operators — Pipe/Socket operator<< flushes per call.
    // On LMAX accumulate into a Buffer and call writeRaw instead.
    template<typename T>
    MirrorBuffer& operator<<(const T& val)
    {
        out_ << val;
        flush(bound_ctx_);
        return *this;
    }
    template<typename T>
    MirrorBuffer& operator>>(T& val)
    {
        if (in_.read_offset >= in_.written)
            if (!fill(bound_ctx_)) return *this;
        in_ >> val;
        return *this;
    }
    // Pack transport Buffer for cross-ABI handoff into the stub macro.
    //
    // Layout (read by unpack on the other side of the ABI boundary):
    //   int      strategy    — ActiveStrategy: LMAX, Pipe or Socket
    //   bool     is_producer — true when packed by packProducer
    //   int      read_fd     — -1 on LMAX
    //   int      write_fd    — -1 on LMAX
    //   uint64_t rid_or_ptr  — LMAX ring pointer, or staging SharedPage*
    //                          on Pipe/Socket. Always meaningful — never 0
    //                          unless the page genuinely is null.
    //   uint64_t wrap_scratch_ptr — wrap_scratch_pool_'s address. 0 unless
    //                          this is an LMAX pair (see that member's own
    //                          comment) — Pipe/Socket never populate it.
    //   int      wrap_count  — wrap_manifest_len_
    //   [string module, string tag] * wrap_count — the capability manifest,
    //                          quoted/token-delimited via the existing
    //                          ::std::string operator<</>>, so ordinary
    //                          space-delimited extraction on the far side
    //                          just works, same as every other field above it.
    //   Buffer   config      — action parameter payload, ALWAYS LAST — see
    //                          the raw write() below for why this one
    //                          field uses plain write() instead of operator<<.
    //
    // call() in Entity packs the consumer side via packConsumer (blocking)
    // and the producer side via packProducer (non-blocking). The stub macro
    // calls unpack on whichever Buffer it received; is_producer drives the
    // fd blocking mode so each side reconstructs the correct behaviour.
    // On LMAX blocking mode is irrelevant — the ring and lmaxAcquireBlocking
    // handle pacing on the consumer side.
    void packConsumer(MBuffer& transport) const
    {
        const bool is_lmax = (active_ == ActiveStrategy::LMAX);
        // The strategy, not "is it LMAX": an unpack that folds Socket into
        // Pipe closes a socket on closeWrite (the pair's fd, closed
        // again at teardown) and asserts on the -1 a socket half has.
        transport << static_cast<int>(active_) << false; // is_producer = false
        transport << read_fd_ << write_fd_;
        transport << (is_lmax ? reinterpret_cast<uint64_t>(lmax_page_)
                               : reinterpret_cast<uint64_t>(shared_page_));
        transport << reinterpret_cast<uint64_t>(wrap_scratch_pool_);
        // Fixed-width, ahead of the variable-length manifest and of config,
        // which must stay terminal for restAsString().
        for (size_t i = 0; i < ETCS::TAG_WORDS; ++i) transport << pair_tag_mask_.w[i];
        for (size_t i = 0; i < ETCS::TAG_WORDS; ++i) transport << pair_module_mask_.w[i];
        // The edge, both ends, in producer-then-consumer order on BOTH halves
        // -- the direction is the field order, so it survives the wire without
        // needing is_producer_ to interpret it.
        transport << edge_from_rid_ << edge_to_rid_;
        packWrapManifest(transport);
        // Plain write(), not operator<<, for this last field specifically:
        // config is always the terminal field, and unpack() reconstructs
        // it via restAsString() -- a whole-remainder grab, not a
        // delimiter-scanned >> extraction the way every field above this
        // one is read. operator<<'s own trailing space (there to prime
        // the NEXT token-based >> extraction) has nothing after it to
        // serve that purpose here, and restAsString() has no delimiter-
        // stripping step of its own -- so that space would survive
        // straight into the reconstructed config verbatim, corrupting
        // any consumer that reads its own config as a raw string rather
        // than token-by-token (e.g. a disk path).
        transport.write(config.c_str());
    }
    // On LMAX, call it once per producer half, and for all of them before any
    // is dispatched: each is a writer the ring stays open for (closeWrite).
    void packProducer(MBuffer& transport) const
    {
        const bool is_lmax = (active_ == ActiveStrategy::LMAX);
        if (is_lmax) lmax_page_->openWriter();
        transport << static_cast<int>(active_) << true; // is_producer = true; see packConsumer
        transport << read_fd_ << write_fd_;
        transport << (is_lmax ? reinterpret_cast<uint64_t>(lmax_page_)
                               : reinterpret_cast<uint64_t>(shared_page_));
        transport << reinterpret_cast<uint64_t>(wrap_scratch_pool_);
        // Fixed-width, ahead of the variable-length manifest and of config,
        // which must stay terminal for restAsString().
        for (size_t i = 0; i < ETCS::TAG_WORDS; ++i) transport << pair_tag_mask_.w[i];
        for (size_t i = 0; i < ETCS::TAG_WORDS; ++i) transport << pair_module_mask_.w[i];
        // The edge, both ends, in producer-then-consumer order on BOTH halves
        // -- the direction is the field order, so it survives the wire without
        // needing is_producer_ to interpret it.
        transport << edge_from_rid_ << edge_to_rid_;
        packWrapManifest(transport);
        transport.write(config.c_str()); // see packConsumer's own comment
    }
    // unpack — called by DEFINE_STREAM_FUNC_PRODUCE and DEFINE_STREAM_FUNC_CONSUME
    // stubs to rehydrate the MirrorBuffer from the packed transport Buffer.
    //
    // The strategy and all transport state were decided by makePair in call().
    // unpack is purely reconstructive — it reads what call() wrote and restores
    // the correct MirrorBuffer state for whichever side this stub represents.
    //
    // handler — the stub trampoline's own Entity* (same parameter
    // DEFINE_STREAM_FUNC_PRODUCE/_CONSUME already receive and pass through
    // as `self`/`handler`). Used only by resolveWrapChain's wrap-side
    // branch (direct child walk); the unwrap-side branch never touches it,
    // bootstrapping fresh entities instead — see resolveWrapChain's own
    // comment for why that asymmetry is correct rather than an oversight.
    //
    // Returns false iff resolveWrapChain's unwrap branch failed to
    // bootstrap some required capability (unwrap_failed_) — the caller
    // (the stub trampoline, ETCS_API.h) checks this and bails WITHOUT
    // ever invoking the developer's own _implProduce_/_implConsume_ body.
    bool unpack(MBuffer& transport, Entity* handler = nullptr)
    {
        int      strategy       = static_cast<int>(ActiveStrategy::Pipe);
        bool     is_producer    = false;
        int      r              = -1;
        int      w              = -1;
        uint64_t rid_or_ptr     = 0;
        uint64_t wrap_scratch_p = 0;
        transport >> strategy >> is_producer >> r >> w >> rid_or_ptr >> wrap_scratch_p;
        const bool is_lmax = (strategy == static_cast<int>(ActiveStrategy::LMAX));
        is_producer_       = is_producer;
        next_read_seq_     = 0;
        wrap_scratch_pool_ = reinterpret_cast<MBuffer*>(wrap_scratch_p); // nullptr if 0, as intended
        for (size_t i = 0; i < ETCS::TAG_WORDS; ++i) transport >> pair_tag_mask_.w[i];
        for (size_t i = 0; i < ETCS::TAG_WORDS; ++i) transport >> pair_module_mask_.w[i];
        transport >> edge_from_rid_ >> edge_to_rid_;
        unpackWrapManifest(transport);
        config.writeString(transport.restAsString().c_str());
        if (is_lmax)
        {
            // Ring pointer packed by call() as uint64_t — safe because the
            // call() frame is still live (consumer stub blocks until complete,
            // producer stub runs on pool thread within that window).
            active_     = ActiveStrategy::LMAX;
            lmax_page_  = reinterpret_cast<LMAXSequentialSharedPage*>(rid_or_ptr);
            writer_rid_ = rid_or_ptr; // for ring slot attribution
            assert(lmax_page_ && "[MirrorBuffer] unpack: null LMAX ring pointer");
        }
        else
        {
            shared_page_ = reinterpret_cast<SharedPage*>(rid_or_ptr);
            read_fd_     = r;
            write_fd_    = w;
            assert(shared_page_ && "[MirrorBuffer] unpack: null staging SharedPage");
            if (strategy == static_cast<int>(ActiveStrategy::Socket))
            {
                // One direction per half (the other fd is -1), non-blocking,
                // and closeWrite/closeRead shut a direction down rather than
                // closing the socket both halves share -- see makePair.
                active_ = ActiveStrategy::Socket;
                assert((is_producer_ ? w : r) != -1 && "[MirrorBuffer] unpack: invalid socket fd");
                if (read_fd_  != -1) setNonBlocking(read_fd_);
                if (write_fd_ != -1) setNonBlocking(write_fd_);
            }
            else
            {
                assert(r != -1 && w != -1 && "[MirrorBuffer] unpack: invalid fds");
                active_ = ActiveStrategy::Pipe;
                // Non-blocking on every end, a reader's too: what waits is
                // waitFd, which a raise ends, and never the read itself.
                setNonBlocking(read_fd_);
                setNonBlocking(write_fd_);
            }
        }
        resolveWrapChain(handler);
        return !unwrap_failed_;
    }
    Buffer getConfig()     { return config; }
    // Set by Entity::call on both halves right after makePair, whose two
    // specializations don't know the tags -- threading them through to carry
    // two values would be worse than setting them alongside.
    void   setPairMasks(const ETCS::TagMask& tag_scope, const ETCS::TagMask& module_scope)
    { pair_tag_mask_ = tag_scope; pair_module_mask_ = module_scope; }
    const ETCS::TagMask& pairTagMask()    const { return pair_tag_mask_; }
    const ETCS::TagMask& pairModuleMask() const { return pair_module_mask_; }
    /*
     * WRAP IS THE PRODUCE SIDE. UNWRAP IS THE CONSUME SIDE.
     *
     * True by construction today -- the Wrap walks are in writeRaw and the
     * Unwrap walks in readRaw, and a producer writes while a consumer reads --
     * but true only as a consequence of where the calls happen to sit, which
     * is a convention rather than a check. Stated here so it is one.
     *
     * The stages are ordered: writeRaw walks 0..len-1 and readRaw walks
     * len-1..0, so a stage that ran on the wrong side would not merely be
     * misplaced, it would unwrap in wrap order. Encryption applied by the
     * reader, compression reversed by the writer -- both produce a payload
     * that is structurally valid and semantically garbage, which is the worst
     * shape a transport bug can have.
     *
     * NOT an assert: this returns false and logs, the same refusal every other
     * failure on this path takes (see unpack()'s capability negotiation). A
     * transport that has become directionally confused should stop carrying
     * bytes, not take the process down.
     */
    bool directionAllows(bool want_producer, const char* what) const
    {
        if (is_producer_ == want_producer) return true;
        ETCS_LOG("MirrorBuffer",
                 what << " attempted on the " << (is_producer_ ? "PRODUCE" : "CONSUME")
                 << " half of the pair, which only the "
                 << (want_producer ? "PRODUCE" : "CONSUME") << " half may do. "
                 "Producer RID:" << edge_from_rid_ << " -> consumer RID:" << edge_to_rid_
                 << ". Refusing rather than running the wrap chain backwards.");
        return false;
    }

    // Closes one of this half's fds, unless another copy of it already has
    // (SharedPage::take).
    void closeFd(int& fd)
    {
        if (fd != -1 && (!shared_page_ || shared_page_->take(fd))) fdio::close(fd);
        fd = -1;
    }
    int    readFd()  const { return read_fd_; }
    int    writeFd() const { return write_fd_; }
    bool   isProducer() const { return is_producer_; }
    uint64_t producerRid() const { return edge_from_rid_; }
    uint64_t consumerRid() const { return edge_to_rid_; }
    // The end that is NOT me. The whole reason both rids are kept: a body
    // knows itself and cannot otherwise name what it was wired to. Zero means
    // unavailable (a socket pair, or a half built before makePair ran).
    uint64_t peerRid() const { return is_producer_ ? edge_to_rid_ : edge_from_rid_; }
    MirrorBuffer(const MirrorBuffer&)            = delete;
    MirrorBuffer& operator=(const MirrorBuffer&) = delete;
    MirrorBuffer(MirrorBuffer&& o) noexcept
        : in_(o.in_), out_(o.out_), config(o.config),
          read_fd_(o.read_fd_), write_fd_(o.write_fd_),
          lmax_page_(o.lmax_page_), shared_page_(o.shared_page_),
          is_producer_(o.is_producer_),
          writer_rid_(o.writer_rid_),
          edge_from_rid_(o.edge_from_rid_), edge_to_rid_(o.edge_to_rid_),
          next_read_seq_(o.next_read_seq_),
          debug_(o.debug_), bound_ctx_(o.bound_ctx_),
          active_(o.active_),
          wrap_chain_len_(o.wrap_chain_len_),
          wrap_manifest_len_(o.wrap_manifest_len_),
          ephemeral_count_(o.ephemeral_count_),
          wrap_scratch_pool_(o.wrap_scratch_pool_),
          pair_tag_mask_(o.pair_tag_mask_),
          pair_module_mask_(o.pair_module_mask_),
          unwrap_failed_(o.unwrap_failed_), 
          closed_(o.closed_)
    {
        for (size_t i = 0; i < wrap_chain_len_; ++i)      wrap_chain_[i] = o.wrap_chain_[i];
        for (size_t i = 0; i < wrap_manifest_len_; ++i)   wrap_manifest_[i] = o.wrap_manifest_[i];
        for (size_t i = 0; i < ephemeral_count_; ++i)     ephemeral_entities_[i] = o.ephemeral_entities_[i];
        // Nulling the transport handles on the source is what gives
        // StreamWriteGuard (below) its disarm-on-handoff semantics for
        // free: a producer that moves `stream` onward (Listen -> ListenState)
        // leaves a husk whose closeWrite() is a no-op, so the guard cannot
        // close a stream this object no longer owns.
        o.read_fd_     = -1;
        o.write_fd_    = -1;
        o.lmax_page_   = nullptr;
        o.shared_page_ = nullptr;
        // Ownership of any bootstrapped ephemeral entities moves with the
        // object — zero out the source so ~MirrorBuffer() on the moved-from
        // husk doesn't ALSO fire DestroyEvent for entities this object no
        // longer owns (double-destroy).
        o.ephemeral_count_   = 0;
        // wrap_scratch_pool_ is arena-owned (reclaimed with the arena, not
        // individually freed by this object), so nulling it on the source
        // isn't load-bearing the way ephemeral_count_ is above — done
        // anyway for hygiene, so a moved-from husk can't be mistaken for
        // still holding a usable pool.
        o.wrap_scratch_pool_ = nullptr;
        // Same disarm as the transport handles above: the husk must not emit
        // terminators the new owner is going to emit.
        o.closed_ = true;
    }
    // Not `= default`: out-of-line in DynamicLoader.h, same circularity as
    // the wrap helpers above, here because it needs DestroyEvent.
    // Tears down every entity THIS
    // instance bootstrapped via LoadEvent during unpack()'s unwrap branch
    // — never the wrap side, which never owns what it points at.
    ~MirrorBuffer();
private:
    // -----------------------------------------------------------------------
    // emitWrapped — puts one ALREADY-WRAPPED frame on the wire, whichever wire
    // this is. The single place that knows how a wrapped frame leaves. An LMAX
    // pair with no stage sends its plain Buffer through here too.
    //
    // Both callers go through it: writeRaw, and closeWrite's terminator loop
    // -- the stage Close() tails, which are payload exactly like any other
    // frame. That loop calling stageAndFlush directly would be Pipe-only by
    // accident: on an LMAX pair shared_page_ is null and write_fd_ is -1
    // (makePair<StrategyLMAX> sets lmax_page_ and nothing else), so the first
    // stage with a non-empty terminator -- a TLS close_notify, a compression
    // flush -- would dereference null inside acquireWrite, at close, on a
    // path with no error return to report through.
    //
    // Every other strategy-dependent operation in this file switches on
    // active_. This is that switch, reachable from both callers.
    // -----------------------------------------------------------------------
    template<size_t N>
    bool emitWrapped(const TBuffer<N>& staged)
    {
        switch (active_)
        {
            case ActiveStrategy::LMAX:
            {
                assert(lmax_page_ && "emitWrapped: null LMAX page");
                assert(wrap_scratch_pool_ &&
                    "emitWrapped: LMAX pair has no scratch pool -- "
                    "buildWrapManifest should have allocated one alongside the ring.");
                if (!lmax_page_ || !wrap_scratch_pool_) return false;
                // The frame must outlive this stack frame: the ring carries a
                // POINTER, and the consumer reads it after this returns. So it
                // goes in the pool, in the slot of the sequence claimed here:
                // this writer's alone until it is published.
                uint64_t seq;
                int retries = 0;
                while ((seq = lmax_page_->claim()) == UINT64_MAX)
                {
                    // A full ring with its reader gone never drains: the
                    // tombstone is the reader's EOF (closeRead), checked
                    // here as well as the signals.
                    if (lmax_page_->tombstoned.load(::std::memory_order_acquire)
                        || bound_ctx_.isInterrupted() || bound_ctx_.isTerminated())
                        return false;
                    if (!LookAgain(retries))
                        lmax_page_->room_bell.sleep(
                            [this] { return !lmax_page_->isFull() || lmax_page_->tombstoned.load(::std::memory_order_acquire); },
                            [this](CrossingWord& w, uint32_t seen) { etcs_wait_word(w, seen, bound_ctx_); });
                }
                const size_t idx = static_cast<size_t>(seq)
                                 & static_cast<size_t>(lmax_page_->index_mask_);
                const void* ptr = wideFrames() ? stageFrame<MBuffer>(idx, staged)
                                               : stageFrame<Buffer>(idx, staged);
                LBuffer ptr_slot;
                ::std::memcpy(ptr_slot.buf, &ptr, sizeof(ptr));
                ptr_slot.written = sizeof(ptr);
                lmax_page_->publish(seq, writer_rid_, ptr_slot);
                return true;
            }
            case ActiveStrategy::Pipe:
            case ActiveStrategy::Socket:
                if (!shared_page_) return false;
                return stageAndFlush(staged);
        }
        return false;
    }
    // -----------------------------------------------------------------------
    // stageAndFlush<N> — stages a TBuffer<N> payload (plaintext Buffer on
    // the fast path, or the wrapped MBuffer on the wrap path) into
    // shared_page_ as [FrameLen len][payload], then flushes to write_fd_.
    // Generic over N so both callers in writeRaw share one implementation
    // rather than duplicating the staging logic per payload width.
    //
    // Pipe/Socket only, and reached through emitWrapped on the wrap path --
    // see its comment for what calling this directly breaks.
    // -----------------------------------------------------------------------
    template<size_t N>
    bool stageAndFlush(const TBuffer<N>& payload)
    {
        const FrameLen len = static_cast<FrameLen>(payload.written);
        size_t total = sizeof(FrameLen) + len;
        char* dest = shared_page_->acquireWrite(static_cast<long long>(total));
        if (!dest)
        {
            // Two reasons, and the page distinguishes them: no room left, or
            // the pair was torn down while this body was still writing
            // (SharedPage::acquireWrite). Both end the stream for this
            // producer, which is why one return serves.
            if (debug_)
                ETCS_LOG("MirrorBuffer", "[PRODUCER] cannot stage -- "
                         << (shared_page_->tombstoned.load(::std::memory_order_acquire)
                             ? "the pair was torn down under this write." : "staging page full."));
            return false;
        }
        ::std::memcpy(dest, &len, sizeof(FrameLen));
        if (len > 0) ::std::memcpy(dest + sizeof(FrameLen), payload.buf, len);
        return flushStaged(bound_ctx_);
    }
    // Drain shared_page_ to write_fd_ in chunks until empty or signal fires.
    bool flushStaged(const SignalContext& ctx)
    {
        if (write_fd_ == -1)
        {
            ::std::cerr << "[" << sideStr() << "] flushStaged: write_fd is -1\n";
            return false;
        }
        long long   total = shared_page_->written.load(::std::memory_order_acquire);
        if (total == 0) return true;
        const char* src  = shared_page_->buffer;
        long long   sent = 0;
        while (sent < total)
        {
            ssize_t n = fdio::write(write_fd_, src + sent, static_cast<size_t>(total - sent));
            if (n > 0) { sent += n; continue; }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                if (!waitFd(write_fd_, POLLOUT, ctx)) return false;
                continue;
            }
            ::std::cerr << "[" << sideStr() << "] flushStaged write error: "
                      << ::std::strerror(errno) << "\n";
            return false;
        }
        shared_page_->reset();
        return true;
    }
    // -----------------------------------------------------------------------
    // tryExtractInto<N> — attempts to extract a length-prefixed frame from
    // in_ into `out` (a TBuffer<N> of whatever width the caller needs —
    // plaintext Buffer on the fast path, wider MBuffer on the wrap path,
    // since a wrapped/framed wire payload can exceed Buffer::bufsize even
    // though the plaintext underneath it does not). Returns true if
    // successful, false if more data is needed.
    //
    // Parameterized over the output width so wrapping doesn't need a
    // second, hand-duplicated copy of this function.
    // -----------------------------------------------------------------------
    template<size_t N>
    bool tryExtractInto(TBuffer<N>& out)
    {
        if (in_.read_offset + sizeof(FrameLen) > in_.written) return false;
        FrameLen len = 0;
        ::std::memcpy(&len, in_.buf + in_.read_offset, sizeof(FrameLen));
        in_.read_offset += sizeof(FrameLen);
        if (in_.read_offset + len > in_.written)
        {
            in_.read_offset -= sizeof(FrameLen); // Rollback and wait for more data
            return false;
        }
        if (len > N)
        {
            ::std::cerr << "[MirrorBuffer] tryExtractInto: wire frame (" << len
                      << "B) exceeds output capacity (" << N << "B).\n";
            in_.read_offset += len; // still consume it -- stream stays in sync
            out.reset();
            return false;
        }
        out.reset();
        if (len > 0)
        {
            ::std::memcpy(out.buf, in_.buf + in_.read_offset, len);
            out.written = len;
        }
        in_.read_offset += len;
        return true;
    }
    // Fill in_ from fd, extract one frame into `out`. Handles partial
    // reads cleanly. Generic over the output width, for the identical
    // reason tryExtractInto is generic.
    template<size_t N>
    bool fillAndCopyInto(TBuffer<N>& out, const SignalContext& ctx)
    {
        // Fast path: we already buffered enough data from a previous read
        if (tryExtractInto(out)) return true;
        if (read_fd_ == -1)
        {
            ::std::cerr << "[" << sideStr() << "] fillAndCopyInto: read_fd is -1\n";
            return false;
        }
        bool hung_up = false;
        while (true)
        {
            // Compact the buffer: move any unread trailing data to the front
            if (in_.read_offset > 0 && in_.written > in_.read_offset)
            {
                size_t remaining = in_.written - in_.read_offset;
                ::std::memmove(in_.buf, in_.buf + in_.read_offset, remaining);
                in_.written = remaining;
                in_.read_offset = 0;
            }
            else if (in_.read_offset >= in_.written)
            {
                in_.reset();
            }
            // Calculate available space at the end of the buffer
            size_t space = MBuffer::bufsize - 1 - in_.written;
            if (space == 0) return false; // Buffer full but still can't extract? Stream corrupt.
            // Read a chunk from the fd
            ssize_t bytes = fdio::read(read_fd_, in_.buf + in_.written, space);
            if (bytes > 0)
            {
                in_.written += static_cast<size_t>(bytes);
                in_.buf[in_.written] = '\0';
                // Try to extract now that we have more data
                if (tryExtractInto(out)) return true;
                continue; // Need more data to complete the frame
            }
            if (bytes == 0)
            {
                ETCS_LOG("MirrorBuffer", "[" << sideStr() << "] Read EOF.");
                return false;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                if (hung_up)
                {
                    ETCS_LOG("MirrorBuffer", "[" << sideStr() << "] Read EOF (hung up).");
                    return false;
                }
                const short ev = waitFd(read_fd_, POLLIN, ctx);
                if (!ev) return false;
                hung_up = (ev & POLLHUP) != 0;
                continue;
            }
            ::std::cerr << "[" << sideStr() << "] fillAndCopyInto read error: "
                      << ::std::strerror(errno) << "\n";
            return false;
        }
    }
    // packWrapManifest / unpackWrapManifest — the wire form of
    // wrap_manifest_. Token-delimited via the existing ::std::string
    // operator<</>> (quoted, space-terminated), so this slots in ahead of
    // config's own raw, unconditional write()/restAsString() pair without
    // disturbing that field's own delimiter-free contract.
    void packWrapManifest(MBuffer& transport) const
    {
        transport << static_cast<int>(wrap_manifest_len_);
        for (size_t i = 0; i < wrap_manifest_len_; ++i)
        {
            transport << wrap_manifest_[i].module.toString();
            transport << wrap_manifest_[i].tag.toString();
        }
    }
    void unpackWrapManifest(MBuffer& transport)
    {
        int count = 0;
        transport >> count;
        wrap_manifest_len_ = 0;
        for (int i = 0; i < count; ++i)
        {
            ::std::string mod, tag;
            transport >> mod >> tag;
            if (wrap_manifest_len_ < MAX_WRAP_STAGES)
            {
                wrap_manifest_[wrap_manifest_len_].module = ETCS::Buffer(mod.c_str());
                wrap_manifest_[wrap_manifest_len_].tag    = ETCS::Buffer(tag.c_str());
                ++wrap_manifest_len_;
            }
            else
            {
                ::std::cerr << "[MirrorBuffer] unpackWrapManifest: manifest entry "
                          << i << " dropped -- MAX_WRAP_STAGES (" << MAX_WRAP_STAGES
                          << ") exceeded.\n";
            }
        }
    }
    bool flush(const SignalContext& ctx)
    {
        if (write_fd_ == -1) return false;
        if (out_.written == 0) return true;
        while (true)
        {
            ssize_t n = fdio::write(write_fd_, out_.buf, out_.written);
            if (n > 0) { out_.reset(); return true; }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                if (!waitFd(write_fd_, POLLOUT, ctx)) return false;
                continue;
            }
            ::std::cerr << "[" << sideStr() << "] flush error: "
                      << ::std::strerror(errno) << "\n";
            return false;
        }
    }
    bool fill(const SignalContext& ctx)
    {
        if (read_fd_ == -1) return false;
        bool hung_up = false;   // see waitFd
        while (true)
        {
            in_.reset();
            ssize_t bytes = fdio::read(read_fd_, in_.buf, MBuffer::bufsize - 1);
            if (bytes > 0)
            {
                in_.written    = static_cast<size_t>(bytes);
                in_.buf[bytes] = '\0';
                return true;
            }
            if (bytes == 0)
            {
                ETCS_LOG("MirrorBuffer", "[" << sideStr() << "] Read EOF (pipe closed).");
                return false;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                if (hung_up) return false;
                const short ev = waitFd(read_fd_, POLLIN, ctx);
                if (!ev) return false;
                hung_up = (ev & POLLHUP) != 0;
                continue;
            }
            ::std::cerr << "[" << sideStr() << "] fill error: "
                      << ::std::strerror(errno) << "\n";
            return false;
        }
    }
};
// ---------------------------------------------------------------------------
// The two produce-side guards. ProducerLiveGuard is defined first and
// destructs last; StreamWriteGuard follows it, below.
//
// StreamWriteGuard — closes a producer's write end when its body returns by
// ANY path: normal completion, an early `return`, or an exception.
//
// Constructed by DEFINE_STREAM_FUNC_PRODUCE's own trampoline (ETCS_API.h),
// around the developer's body, for the same reason ScopeTag is auto-injected
// there: "the write end is closed when the producer finishes" is a contract
// of the produce/consume pairing, not something each producer author should
// have to re-implement correctly on every branch.
//
// Without it, a producer body with an early return that does not close the
// stream leaves its consumer blocked forever on a producer that has already
// given up.
//
// Disarm is automatic, via MirrorBuffer's move constructor: a producer that
// hands ownership onward (Listen moving `stream` into an arena-allocated
// ListenState) leaves behind a husk with lmax_page_/write_fd_ nulled, so this
// destructor's closeWrite() is a no-op and the new owner's own teardown stays
// authoritative. No explicit release() call needed, and nothing to forget.
//
// Producers that already call closeWrite() explicitly keep working: it is
// idempotent.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// ProducerLiveGuard — marks the produce BODY as gone when it returns by any
// path, so the pair's own frame can wait for it.
//
// Constructed by DEFINE_STREAM_FUNC_PRODUCE's trampoline (ETCS_API.h) OUTSIDE
// StreamWriteGuard, so it destructs last: the count drops only after the write
// end has actually been closed, and a consumer woken by that close cannot
// observe "no producers live" while one is still inside closeWrite().
//
// ADOPTS a token the trampoline already raised; it does not raise its own.
// The raise has to happen before the enqueue -- the pair's frame can reach its
// own teardown before a worker picks the task up, and a flag raised inside the
// lambda would be the very race it exists to remove. So the two halves are
// deliberately in different frames: raise at the enqueue, release at the body.
//
// Holds the token, not the MirrorBuffer -- see MirrorBuffer::producerEnter.
// ---------------------------------------------------------------------------
struct ProducerLiveGuard
{
    ProducerLiveness* token;
    explicit ProducerLiveGuard(ProducerLiveness* t) noexcept : token(t) {}
    ~ProducerLiveGuard() { MirrorBuffer::producerLeave(token); }
    ProducerLiveGuard(const ProducerLiveGuard&)            = delete;
    ProducerLiveGuard& operator=(const ProducerLiveGuard&) = delete;
    ProducerLiveGuard(ProducerLiveGuard&&)                 = delete;
    ProducerLiveGuard& operator=(ProducerLiveGuard&&)      = delete;
};
struct StreamWriteGuard
{
    MirrorBuffer& s;
    explicit StreamWriteGuard(MirrorBuffer& m) noexcept : s(m) {}
    ~StreamWriteGuard() { s.closeWrite(); }
    StreamWriteGuard(const StreamWriteGuard&)            = delete;
    StreamWriteGuard& operator=(const StreamWriteGuard&) = delete;
    StreamWriteGuard(StreamWriteGuard&&)                 = delete;
    StreamWriteGuard& operator=(StreamWriteGuard&&)      = delete;
};
// ===========================================================================
// makePair explicit specializations — namespace scope (C++17).
// ===========================================================================
// ---- StrategyLMAX -----------------------------------------------------------
// Ring carries frame pointers into wrap_scratch_pool_, which stands beside the
// ring, in the arena the page came from (buildWrapManifest). `owner` is whose
// wrappers the frames go through; a pair without one has none.
template<>
inline void MirrorBuffer::makePair<StrategyLMAX, LMAXSequentialSharedPage>(
    MirrorBuffer&             producer,
    MirrorBuffer&             consumer,
    LMAXSequentialSharedPage* page,
    uint64_t                  writer_rid,
    uint64_t                  reader_rid,
    Entity*                   owner)
{
    assert(page && "[MirrorBuffer] LMAX makePair: null page");
    producer.active_        = MirrorBuffer::ActiveStrategy::LMAX;
    producer.lmax_page_     = page;
    producer.is_producer_   = true;
    producer.writer_rid_    = writer_rid;
    producer.edge_from_rid_ = writer_rid;
    producer.edge_to_rid_   = reader_rid;
    producer.next_read_seq_ = 0;
    consumer.bound_ctx_     = producer.bound_ctx_;
    consumer.active_        = MirrorBuffer::ActiveStrategy::LMAX;
    consumer.lmax_page_     = page;
    consumer.is_producer_   = false;
    consumer.writer_rid_    = writer_rid;
    consumer.edge_from_rid_ = writer_rid;
    consumer.edge_to_rid_   = reader_rid;
    consumer.next_read_seq_ = 0;
    // See buildWrapManifest's own comment -- runs regardless of strategy,
    // since an All-scope wrapper legitimately applies to LMAX too. Only
    // computed on producer, then copied verbatim -- both sides must
    // serialize the identical manifest. wrap_scratch_pool_ is a POINTER
    // into arena memory shared by both sides of this pair (same relationship
    // as lmax_page_ itself) -- copied here, not re-allocated, so producer
    // and consumer index the identical pool.
    producer.buildWrapManifest(owner);
    consumer.wrap_manifest_len_ = producer.wrap_manifest_len_;
    for (size_t i = 0; i < producer.wrap_manifest_len_; ++i)
        consumer.wrap_manifest_[i] = producer.wrap_manifest_[i];
    consumer.wrap_scratch_pool_ = producer.wrap_scratch_pool_;
    if (producer.debug_ || consumer.debug_)
        ETCS_LOG("MirrorBuffer", "LMAX Pair Created."
                 << " writer=" << writer_rid
                 << " reader=" << reader_rid
                 << " slots="  << page->slot_count_);
}
// ---- StrategyPipe -----------------------------------------------------------
// SharedPage stages payloads; fd pair carries them cross-process.
template<>
inline void MirrorBuffer::makePair<StrategyPipe, SharedPage>(
    MirrorBuffer& producer,
    MirrorBuffer& consumer,
    SharedPage*   page,
    uint64_t      writer_rid,
    uint64_t      reader_rid,
    Entity*       owner)
{
    assert(page && "[MirrorBuffer] Pipe makePair: null staging page");
    int fds_data[2], fds_ack[2];
    if (fdio::pipe(fds_data) < 0 || fdio::pipe(fds_ack) < 0)
        throw ::std::runtime_error("[MirrorBuffer] Pipe makePair: pipe() failed");
    for (const int fd : { fds_data[0], fds_data[1], fds_ack[0], fds_ack[1] }) page->opened(fd);
 
    producer.active_      = MirrorBuffer::ActiveStrategy::Pipe;
    producer.shared_page_ = page;
    producer.is_producer_ = true;
    producer.writer_rid_  = writer_rid;
    producer.edge_from_rid_ = writer_rid;
    producer.edge_to_rid_   = reader_rid;
    producer.read_fd_     = fds_ack[0];
    producer.write_fd_    = fds_data[1];
    MirrorBuffer::setNonBlocking(producer.read_fd_);
    MirrorBuffer::setNonBlocking(producer.write_fd_);
    consumer.bound_ctx_   = producer.bound_ctx_;
    consumer.active_      = MirrorBuffer::ActiveStrategy::Pipe;
    consumer.shared_page_ = page;
    consumer.is_producer_ = false;
    consumer.writer_rid_  = writer_rid;
    consumer.edge_from_rid_ = writer_rid;
    consumer.edge_to_rid_   = reader_rid;
    consumer.read_fd_     = fds_data[0];
    consumer.write_fd_    = fds_ack[1];
    MirrorBuffer::setNonBlocking(consumer.read_fd_);
    MirrorBuffer::setNonBlocking(consumer.write_fd_);
    if (owner)
    {
        producer.buildWrapManifest(owner);
        consumer.wrap_manifest_len_ = producer.wrap_manifest_len_;
        for (size_t i = 0; i < producer.wrap_manifest_len_; ++i)
            consumer.wrap_manifest_[i] = producer.wrap_manifest_[i];
    }
    if (producer.debug_ || consumer.debug_)
        ETCS_LOG("MirrorBuffer", "Pipe Pair Created."
                 << " P(r:" << producer.read_fd_ << " w:" << producer.write_fd_ << ")"
                 << " C(r:" << consumer.read_fd_ << " w:" << consumer.write_fd_ << ")"
                 << " writer=" << writer_rid << " reader=" << reader_rid);
}
// ===========================================================================
// teardownPair explicit specializations — namespace scope (C++17).
// ===========================================================================
 
template<>
inline void MirrorBuffer::teardownPair<StrategyLMAX, LMAXSequentialSharedPage>(
    MirrorBuffer&             producer,
    MirrorBuffer&             consumer,
    LMAXSequentialSharedPage* page)
{
    // Symmetric lifetime is explicit for this pairing: consumer determines
    // the frame, and when either side goes down the other must follow. On
    // Pipe/Socket that happens for free -- closing an fd is observable at
    // the OS level from the other end, which IS the network connection-drop
    // behavior. LMAX has no such mechanism, so the equivalent has to be
    // raised deliberately here.
    //
    // No signal raised here. The frame's own producer and consumer hold the
    // ctx the call was given, not the pair's scopes (the trampolines rebind
    // their own unpacked copies), so a raise here would reach whoever made the
    // call. The frame has already waited for the produce body
    // (awaitProducers) by the time it tears down.
    if (producer.debug_ || consumer.debug_)
        ETCS_LOG("MirrorBuffer", "LMAX teardown."
                 << " slots=" << (page ? page->slot_count_ : 0));
 
    producer.lmax_page_     = nullptr;
    consumer.lmax_page_     = nullptr;
    producer.next_read_seq_ = 0;
    consumer.next_read_seq_ = 0;
    producer.wrap_scratch_pool_ = nullptr;
    consumer.wrap_scratch_pool_ = nullptr;
    if (!page) return;
    // A body that is still in would write into the next stream's ring.
    page->tombstone();
    page->awaitProducers();
    LMAXSequentialSharedPage::release(page);
}
 
template<>
inline void MirrorBuffer::teardownPair<StrategyPipe, SharedPage>(
    MirrorBuffer& producer,
    MirrorBuffer& consumer,
    SharedPage*   page)
{
    if (producer.debug_ || consumer.debug_)
        ETCS_LOG("MirrorBuffer", "Pipe teardown.");
 
    producer.closeFd(producer.read_fd_);
    producer.closeFd(producer.write_fd_);
    consumer.closeFd(consumer.read_fd_);
    consumer.closeFd(consumer.write_fd_);
 
    if (page) page->tombstone();
    producer.shared_page_ = nullptr;
    consumer.shared_page_ = nullptr;
}
 
// ===========================================================================
// The remote half — see the declarations' comment.
// ===========================================================================
namespace remote_detail
{
    // One frame each way, the same [FrameLen len][bytes] the stream frames
    // use, so the offer is the first frame of the connection and not a
    // second protocol. Blocking by wait, not by flags: the fd is already
    // non-blocking, and a wait is what a signal can end.
    inline bool sendAll(int fd, const char* p, size_t n, const SignalContext& ctx,
                        short (*wait)(int, short, const SignalContext&))
    {
        while (n > 0)
        {
            ssize_t w = fdio::write(fd, p, n);
            if (w > 0) { p += w; n -= static_cast<size_t>(w); continue; }
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            {
                if (!wait(fd, POLLOUT, ctx)) return false;
                continue;
            }
            return false;
        }
        return true;
    }
    inline bool recvAll(int fd, char* p, size_t n, const SignalContext& ctx,
                        short (*wait)(int, short, const SignalContext&))
    {
        while (n > 0)
        {
            ssize_t r = fdio::read(fd, p, n);
            if (r > 0) { p += r; n -= static_cast<size_t>(r); continue; }
            if (r == 0) return false;   // the far end closed mid-frame
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            {
                if (!wait(fd, POLLIN, ctx)) return false;
                continue;
            }
            return false;
        }
        return true;
    }
}

inline void MirrorBuffer::makeRemoteHalf(
    MirrorBuffer& half,
    bool          produces,
    SharedPage*   page,
    int           fd,
    uint64_t      producer_rid,
    uint64_t      consumer_rid,
    Entity*       owner)
{
    assert(page && "[MirrorBuffer] makeRemoteHalf: null staging page");
    assert(fd >= 0 && "[MirrorBuffer] makeRemoteHalf: no connected fd");
    half.active_        = ActiveStrategy::Socket;
    half.shared_page_   = page;
    half.is_producer_   = produces;
    half.writer_rid_    = producer_rid;
    half.edge_from_rid_ = producer_rid;
    half.edge_to_rid_   = consumer_rid;
    // One direction per half, as unpack expects for Socket: the other fd is
    // -1, so closeWrite/closeRead shut one direction of the one socket.
    half.read_fd_       = produces ? -1 : fd;
    half.write_fd_      = produces ? fd : -1;
    page->opened(fd);
    setNonBlocking(fd);
    // The wrap manifest is resolved on the PRODUCE side's entity, as makePair
    // does; a serving consumer takes it from the offer instead.
    if (owner && produces) half.buildWrapManifest(owner);
    if (half.debug_)
        ETCS_LOG("MirrorBuffer", "Remote half created. " << half.sideStr()
                 << " fd=" << fd << " edge " << producer_rid << " -> " << consumer_rid);
}

inline void MirrorBuffer::teardownRemoteHalf(MirrorBuffer& half, SharedPage* page)
{
    if (half.debug_) ETCS_LOG("MirrorBuffer", "Remote half teardown.");
    // This runtime owns its end of the connection: closing it is what the
    // far half observes (EOF on its reads, EPIPE/reset on its writes), the
    // same connection-drop behaviour a Pipe pair gets from its fds.
    half.closeFd(half.read_fd_);
    half.closeFd(half.write_fd_);
    if (page) page->tombstone();
    half.shared_page_ = nullptr;
}

inline bool MirrorBuffer::offerRemote(const Buffer& far_action, HASH_TYPE far_tag_hash,
                                      ::std::string& why)
{
    const int fd = remoteFd();
    // The far half plays the other role: this side producing means the far
    // side consumes. Field order matches takeOffer; config stays terminal.
    MBuffer offer;
    offer << ::std::string(far_action.c_str()) << far_tag_hash << !is_producer_;
    offer << edge_from_rid_ << edge_to_rid_;
    packWrapManifest(offer);
    offer.write(config.c_str());
    const FrameLen len = static_cast<FrameLen>(offer.written);
    if (!remote_detail::sendAll(fd, reinterpret_cast<const char*>(&len), sizeof(len), bound_ctx_, &waitFd)
        || !remote_detail::sendAll(fd, offer.buf, offer.written, bound_ctx_, &waitFd))
    { why = "the link failed while sending the offer"; return false; }
    FrameLen alen = 0;
    if (!remote_detail::recvAll(fd, reinterpret_cast<char*>(&alen), sizeof(alen), bound_ctx_, &waitFd))
    { why = "the far side closed without answering the offer"; return false; }
    if (alen == 0 || alen >= MBuffer::bufsize) { why = "the far side's answer is malformed"; return false; }
    MBuffer answer;
    if (!remote_detail::recvAll(fd, answer.buf, alen, bound_ctx_, &waitFd))
    { why = "the far side closed mid-answer"; return false; }
    answer.buf[alen] = '\0';
    answer.written   = alen;
    // '+' then the far producer's manifest, or '-' then the reason.
    if (answer.buf[0] == '-')
    {
        why = ::std::string("the far side refused: ") + (answer.buf + 1);
        return false;
    }
    if (answer.buf[0] != '+') { why = "the far side's answer is malformed"; return false; }
    answer.read_offset = 1;
    if (!is_producer_) unpackWrapManifest(answer);
    return true;
}

inline bool MirrorBuffer::takeOffer(int fd, ::std::string& action, HASH_TYPE& tag_hash,
                                    bool& produces, const SignalContext& ctx)
{
    setNonBlocking(fd);
    FrameLen len = 0;
    if (!remote_detail::recvAll(fd, reinterpret_cast<char*>(&len), sizeof(len), ctx, &waitFd))
        return false;
    if (len >= MBuffer::bufsize) return false;
    MBuffer offer;
    if (len && !remote_detail::recvAll(fd, offer.buf, len, ctx, &waitFd)) return false;
    offer.buf[len] = '\0';
    offer.written  = len;
    offer >> action >> tag_hash >> produces;
    offer >> edge_from_rid_ >> edge_to_rid_;
    unpackWrapManifest(offer);
    config.writeString(offer.restAsString().c_str());
    return !action.empty();
}

inline bool MirrorBuffer::answerOffer(int fd, const ::std::string& why, const SignalContext& ctx) const
{
    MBuffer answer;
    if (why.empty())
    {
        answer.writeRaw("+", 1);
        packWrapManifest(answer);
    }
    else
    {
        answer.writeRaw("-", 1);
        answer.writeRaw(why.data(), ::std::min(why.size(), Buffer::bufsize - 2));
    }
    const FrameLen len = static_cast<FrameLen>(answer.written);
    return remote_detail::sendAll(fd, reinterpret_cast<const char*>(&len), sizeof(len), ctx, &waitFd)
        && remote_detail::sendAll(fd, answer.buf, answer.written, ctx, &waitFd);
}

inline void MirrorBuffer::awaitFarClose(int fd, const SignalContext& ctx)
{
    char sink[256];
    while (true)
    {
        ssize_t r = fdio::read(fd, sink, sizeof(sink));
        if (r > 0) continue;
        if (r == 0) return;
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        {
            if (!waitFd(fd, POLLIN, ctx)) return;
            continue;
        }
        return;   // reset: the far side is gone either way
    }
}

} // namespace ETCS
 
#endif // MIRRORBUFFER_H__
