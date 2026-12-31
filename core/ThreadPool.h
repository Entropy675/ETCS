#ifndef THREADPOOL_H__
#define THREADPOOL_H__

#include <vector>
#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <future>
#include <functional>
#include <atomic>
#include <unordered_map>
#include <chrono>
#include <iostream>
#include <string>

// THE KERNEL IO BACKEND. io_uring on Linux; a poll(2) loop where io_uring is
// absent or forbidden: Android (its app seccomp policy refuses io_uring), or a
// Linux build with ETCS_NO_IO_URING (a box without liburing, or a kernel or
// container that blocks it). Both keep one contract: an IOCompletion whose
// result is bytes or fd on success and -errno on failure, delivered through
// enqueue.
#if defined(__linux__) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(ETCS_NO_IO_URING)
#define ETCS_IO_URING 1
#elif (defined(__linux__) || defined(__ANDROID__)) && !defined(__EMSCRIPTEN__)
#define ETCS_IO_POLL 1
#endif

#if defined(ETCS_IO_URING)
#include <liburing.h>
#include <poll.h>
#include <cerrno>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#elif defined(ETCS_IO_POLL)
#include <poll.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <list>
#elif defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#elif defined(__EMSCRIPTEN__)
#include <unistd.h>
#endif

#if defined(__GLIBCXX__) && defined(__linux__) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
#include <cxxabi.h>
#include <pthread.h>
#define ETCS_THREAD_CANCEL 1
/*
 * Written above a catch (...) that a pool body can be inside of. The watchdog
 * ends a body with pthread_cancel, which unwinds the thread as an exception
 * that has to reach the thread's end: one that is caught and kept aborts the
 * process.
 */
#define ETCS_PASS_CANCEL catch (const ::abi::__forced_unwind&) { throw; }
#else
#define ETCS_PASS_CANCEL
#endif

#include "Buffer.h"
#include "MemoryArena.h"
#include "CoreOwned.h"
#include "SharedPage.h"

namespace ETCS
{

enum class Priority : int
{
    Low     = 10,
    Medium  = 50,
    High    = 100
};

enum class IOOp : uint8_t
{
    Accept,
    Recv,
    Send,
    Timeout,
    Close,
    Cancel,     // cancel all pending ops on a given fd via io_uring_prep_cancel_fd
    Poll        // until the fd is ready for `events`; the result is its revents
};

/*
 * WHAT A THREAD SLEEPS ON UNTIL ITS OWN OP ENDS (ThreadPool::wait_fd). The
 * completion loop writes the result here itself, so a body that sleeps on a
 * worker needs no other worker to wake it. The store is the last touch: the
 * sleeper may be gone with this right after it.
 *
 * A word of its own, and not the crossing word: an op that ends is news to one
 * thread. The op points at this until it ends, so whoever holds one stays until
 * then, or has it ended (ThreadPool::end_wait).
 */
struct IOWait
{
    CrossingWord ended{0};
    int          result = 0;

    virtual ~IOWait() = default;
    virtual void end(int r)   // on the completion loop: no wait in here
    {
        result = r;
        ended.store(1, ::std::memory_order_release);
        WakeCrossings(ended);
    }
    int sleep()
    {
        WaitWord(ended, 0);
        return result;
    }
};

// Nothing unwinds the thread while one of these stands: a cancel waits for it.
struct CancelHeld
{
#if defined(__linux__) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
    int was = 0;
    CancelHeld()  { pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &was); }
    ~CancelHeld() { pthread_setcancelstate(was, nullptr); }
#else
    CancelHeld() = default;
#endif
    CancelHeld(const CancelHeld&)            = delete;
    CancelHeld& operator=(const CancelHeld&) = delete;
};

struct IOCompletion
{
    IOOp        op;
    int         fd;
    int         result;
    void*       buffer;
    size_t      buffer_len;
    ETCS::SignalContext ctx;
    ::std::function<void(IOCompletion)> callback;
};

struct IOSubmission
{
#ifdef _WIN32
    OVERLAPPED  overlapped = {};
#endif

    IOOp        op;
    int         fd;
    void*       buffer     = nullptr;
    size_t      buffer_len = 0;
    int         priority;
    ETCS::SignalContext ctx;
    ::std::function<void(IOCompletion)> callback;

    uint64_t    timeout_ns = 0;
    short       events     = 0;         // Poll: what to wait for,
    IOWait*     wait       = nullptr;   // and who sleeps on it
#if defined(ETCS_IO_URING)
    __kernel_timespec ts = {};
    // Where it stands among the ops the kernel has (ThreadPool::parked_).
    IOSubmission* parked_prev = nullptr;
    IOSubmission* parked_next = nullptr;
    bool          told        = false;   // its cancel is on the way
#endif
};

class IOSubmissionPool
{
public:
    IOSubmission* acquire()
    {
        auto& arena = ETCS::MemoryArena::getInstance();
        // Free list FIRST -- these are all identically sized by construction
        // (one concrete type, never an array), so the bin always matches and
        // a released submission is always reusable by the next acquire.
        void* mem = arena.tryAcquireFromFreeList(
            static_cast<long long>(sizeof(IOSubmission)),
            static_cast<long long>(alignof(IOSubmission)));
        if (!mem)
            mem = arena.allocateRaw(sizeof(IOSubmission), alignof(IOSubmission));
        return new (mem) IOSubmission{};
    }

    void release(IOSubmission* p)
    {
        // Return the bytes, not just run the destructor. Without this the
        // "pool" pools nothing: every submission permanently consumes
        // sizeof(IOSubmission) from the module root arena, which at three
        // submissions per HTTP request (accept + recv + send) is ~2KB per
        // request -- invisible per request, tens of MB over a day of polling,
        // and entirely independent of entity lifetime, so no entity
        // teardown returns it.
        //
        // Destructor first, THEN release: releaseToFreeList memsets the
        // block, and the SignalContext/::std::function members must have
        // destructed before their storage is overwritten.
        auto& arena = ETCS::MemoryArena::getInstance();
        p->~IOSubmission();
        arena.releaseToFreeList(p,
            static_cast<long long>(sizeof(IOSubmission)),
            static_cast<long long>(alignof(IOSubmission)));
    }
};

class ThreadPool
{
private:
    ::std::atomic<bool> is_drained_{false};

    struct TaskMetadata
    {
        ETCS::SignalContext ctx;
        uint32_t told_before = 0;           // ctx.told() when it started
        bool is_terminating = false;
        bool dump_requested = false;
        bool cancel_requested = false;
#ifdef _WIN32
        HANDLE native_handle = nullptr;   // a real handle, closed when the task ends
#else
        ::std::thread::native_handle_type native_handle;
#endif
        void start_measuring(uint32_t told)
        { told_before = told; is_terminating = dump_requested = false; }
    };

    /*
 * THE WATCHDOG COUNTS HOW OFTEN A BODY WAS TOLD TO STOP, on its own context's
 * chain and since it started (SignalContext::told). The first stop asks, the
 * second prints where it was called from, the third cancels it. What the
 * watchdog sees when it looks adds nothing, and neither does what the rest of
 * the runtime does meanwhile, so a body that is closing has the time it takes,
 * however busy the others are. Never a clock: the watchdog sleeps on the
 * crossing word with no timeout and wakes only because it moved, and every raise
 * moves it.
 *
 * A body that ignores its signal is not failed until it is asked again. A
 * Delete that waits for it waits until then.
 */
    static constexpr uint32_t DUMP_AT_STOPS   = 2;
    static constexpr uint32_t CANCEL_AT_STOPS = 3;

    void watchdog_loop()
    {
        uint32_t seen = ETCS::Crossings().load(::std::memory_order_acquire);
        while (!watchdog_stop_)
        {
            ETCS::WaitCrossing(seen);
            seen = ETCS::Crossings().load(::std::memory_order_acquire);
            if (watchdog_stop_) break;

            cancel_signalled_io();
            ring_signalled_waits();

            ::std::lock_guard<::std::mutex> lock(active_tasks_mutex_);
            for (auto& [thread, meta] : active_tasks_)
            {
                const uint32_t told = meta.ctx.told();
                // A flag above it was taken down: it is measured from here.
                if (told < meta.told_before) meta.start_measuring(told);
                const uint32_t stops = told - meta.told_before;
                if (!stops) continue;

                if (!meta.is_terminating)
                {
                    ETCS_LOG("ThreadPool:WATCHDOG", "Active signal detected for: " << meta.ctx.tag);
                    meta.is_terminating = true;
                }

                // The count alone decides, so what it does doesn't hang on how
                // many stops land between two passes: at three, one that has
                // not been asked for its state is asked, and cancelled.
                if (stops >= DUMP_AT_STOPS && !meta.dump_requested)
                {
                    meta.dump_requested = true;
                    if (meta.ctx.user1) meta.ctx.user1->store(1, ::std::memory_order_release);   // for a body that can say more
                    const ::std::string unnamed = ETCS::SignalContext{}.tag.toString();
                    ::std::string       calls   = meta.ctx.tag.toString();
                    for (const ETCS::SignalContext* c = meta.ctx.up; c; c = c->up)
                        if (const ::std::string by = c->tag.toString(); by != unnamed) calls += " < " + by;
                    ETCS_LOG("ThreadPool:WATCHDOG", "Task '" << meta.ctx.tag << "' was told to stop twice and still runs, on thread "
                              << thread << ". Called from: " << calls << ". Requested its state (User1).");
                }

                if (stops < CANCEL_AT_STOPS || meta.cancel_requested) continue;
                {
                    ::std::lock_guard<::std::mutex> err_lock(error_mutex_);
                    last_error_tag = meta.ctx.tag.toString();
                    has_error = true;
                }

                ETCS_LOG("ThreadPool:WATCHDOG", "CRITICAL: Task '" << meta.ctx.tag
                          << "' was told to stop " << stops << " times. Parent: " << meta.ctx.parent
                          << ". Requesting cancellation of thread " << thread << " (one-shot).");
    #if defined(__linux__) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
                pthread_cancel(meta.native_handle);   // bionic has no pthread_cancel
    #elif defined(_WIN32)
                TerminateThread(meta.native_handle, 0);
    #endif
                meta.cancel_requested = true;
            }
        }
    }

    /*
 * A PARKED OP HEARS ITS SIGNAL HERE. A body that runs can look at its context;
 * an accept or a recv waiting in the kernel cannot, and nothing would complete
 * it but the peer. So a raise ends it: the watchdog, which wakes on every
 * crossing, cancels each op whose context is raised. It completes with
 * -ECANCELED, and its callback runs, sees the signal and closes what it holds,
 * as a body does.
 *
 * THAT CALLBACK IS NOT MEASURED (watched_as), nor is one whose op finished
 * just after the raise. It starts with the signal already up, so it is no body
 * ignoring one.
 *
 * NO OP SLIPS BETWEEN. submit() puts an op where this looks and then reads its
 * context, both under submit_mutex_. An op that is in before the look is found
 * by it; one that comes after finds the flag already up, and submit() ends it.
 */
    static bool signalled(const IOSubmission& s)
    {
        if (s.op == IOOp::Close || s.op == IOOp::Cancel) return false;   // these wait for nobody
        return raised(s.ctx);
    }
    static bool raised(const ETCS::SignalContext& ctx) { return ctx.isInterrupted() || ctx.isTerminated(); }

    /*
 * A THREAD ASLEEP ON A RING'S WORD HEARS ITS SIGNAL HERE TOO (wait_word). What
 * wakes it otherwise is the ring's other side, so there is no op to cancel: a
 * raise moves the word. It stands beside the parked ops, under the same lock and
 * by the same rule, so none slips between.
 */
    struct WordWait
    {
        CrossingWord&              word;
        const ETCS::SignalContext& ctx;
        WordWait*                  prev = nullptr;
        WordWait*                  next = nullptr;
    };
    WordWait* word_waits_ = nullptr;   // guarded by submit_mutex_

    void ring_signalled_waits()
    {
        ::std::lock_guard<::std::mutex> lock(submit_mutex_);
        for (WordWait* w = word_waits_; w; w = w->next)
            if (raised(w->ctx))
            {
                w->word.fetch_add(1, ::std::memory_order_release);
                WakeCrossings(w->word);
            }
    }

    // The context an op's callback is watched under.
    static ETCS::SignalContext watched_as(const IOSubmission& s)
    {
        return signalled(s) ? ETCS::SignalContext{} : s.ctx;
    }

#if defined(ETCS_IO_URING)
    static constexpr unsigned RING_ENTRIES = 256;
    struct io_uring ring_;

    IOSubmission* parked_ = nullptr;   // every op the kernel has; guarded by submit_mutex_

    void park(IOSubmission* s)         // caller holds submit_mutex_
    {
        s->parked_next = parked_;
        if (parked_) parked_->parked_prev = s;
        parked_ = s;
    }

    void unpark(IOSubmission* s)       // caller holds submit_mutex_
    {
        if (s->parked_prev)         s->parked_prev->parked_next = s->parked_next;
        else if (parked_ == s)      parked_ = s->parked_next;
        if (s->parked_next)         s->parked_next->parked_prev = s->parked_prev;
    }

    // Queued, not submitted. One that has completed meanwhile is not found by
    // the cancel, and its own completion stands. False: the ring has no room.
    bool cancel_op(IOSubmission* s)    // caller holds submit_mutex_
    {
        struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
        if (!sqe) { io_uring_submit(&ring_); sqe = io_uring_get_sqe(&ring_); }
        if (!sqe) return false;
        io_uring_prep_cancel(sqe, s, 0);
        io_uring_sqe_set_data(sqe, nullptr);   // its own completion says nothing
        s->told = true;
        return true;
    }

    template<typename Which>
    void cancel_ops(Which which)
    {
        ::std::lock_guard<::std::mutex> lock(submit_mutex_);
        bool any = false;
        for (IOSubmission* s = parked_; s; s = s->parked_next)
            if (!s->told && which(*s)) { if (!cancel_op(s)) break; any = true; }
        if (any) io_uring_submit(&ring_);
    }

    // The ring is gone, and with it what would end these. A body that is still
    // asleep looks for itself from here on (wait_fd).
    void end_waits()                   // caller holds submit_mutex_
    {
        for (IOSubmission* s = parked_; s; )
        {
            IOSubmission* const next = s->parked_next;
            if (s->op == IOOp::Poll)
            {
                IOWait* const wait = s->wait;
                unpark(s);
                sub_pool_.release(s);
                wait->end(-ECANCELED);
            }
            s = next;
        }
        parked_ = nullptr;             // nor can a raise tell the ring anything
    }

    // Shutdown's wake: one NOP with no submission attached. The loop sees its
    // completion, finds no IOSubmission, and re-reads io_stop_.
    void wake_io()
    {
        ::std::lock_guard<::std::mutex> lock(submit_mutex_);
        struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
        if (!sqe) { io_uring_submit(&ring_); sqe = io_uring_get_sqe(&ring_); }
        if (!sqe) return;   // ring unusable: nothing left that could complete
        io_uring_prep_nop(sqe);
        io_uring_sqe_set_data(sqe, nullptr);
        io_uring_submit(&ring_);
    }

    void io_completion_loop()
    {
        while (!io_stop_)
        {
            // No timeout: a completion or wake_io()'s NOP (shutdown) is the
            // only thing that can change what this loop does next.
            struct io_uring_cqe* cqe = nullptr;
            int ret = io_uring_wait_cqe(&ring_, &cqe);

            if (ret == -EINTR)
                continue;

            if (ret < 0)
            {
                ETCS_LOG("ThreadPool:IO", "io_uring_wait_cqe error: " << ret);
                continue;
            }

            if (!cqe) continue;

            IOSubmission* sub = reinterpret_cast<IOSubmission*>(io_uring_cqe_get_data(cqe));
            int result = cqe->res;
            io_uring_cqe_seen(&ring_, cqe);

            if (!sub) continue;

            // Cancel completions have no meaningful callback — just release the sub
            if (sub->op == IOOp::Cancel)
            {
                ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                unpark(sub);
                sub_pool_.release(sub);
                continue;
            }

            if (sub->op == IOOp::Poll)
            {
                IOWait* const wait = sub->wait;
                {
                    ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                    unpark(sub);
                    sub_pool_.release(sub);
                }
                wait->end(result);
                continue;
            }

            IOCompletion completion
            {
                sub->op, sub->fd, result,
                sub->buffer, sub->buffer_len,
                sub->ctx, sub->callback
            };

            auto cb  = sub->callback;
            int  pri = sub->priority;
            auto ctx = watched_as(*sub);
            {
                ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                unpark(sub);
                sub_pool_.release(sub);
            }

            if (!cb) continue;
            // enqueue throws once stop_ is set; uncaught it unwinds the loop
            // into ::std::terminate during shutdown.
            try { enqueue(pri, ctx, [cb, completion]() mutable { cb(completion); }); }
            catch (const ::std::exception& e)
            { ETCS_LOG("ThreadPool:IO", "completion dropped: " << e.what()); }
        }
    }

#elif defined(ETCS_IO_POLL)
    // PENDING: every submission not yet complete, in arrival order. A poll(2)
    // pass watches each pending fd for the readiness its op needs (accept and
    // recv: in; send: out), plus an eventfd that submit() and shutdown write, so
    // a new op or a stop is seen at once. With no Timeout op pending the pass
    // waits without a timeout: nothing but an fd, a submit or a stop can change
    // what it should do. A ready op runs its syscall non-blocking (MSG_DONTWAIT;
    // accept on a non-blocking listener) and completes; EAGAIN keeps it pending.
    ::std::list<IOSubmission*> pending_;   // guarded by submit_mutex_
    int wake_fd_ = -1;

    // Only for IOOp::Timeout, which asks for a duration by its own definition.
    static uint64_t now_ns()
    {
        return static_cast<uint64_t>(::std::chrono::duration_cast<::std::chrono::nanoseconds>(
            ::std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    static int run_op(IOSubmission* s)
    {
        ssize_t r = -1;
        switch (s->op)
        {
            case IOOp::Accept: r = ::accept(s->fd, nullptr, nullptr); break;
            case IOOp::Recv:   r = ::recv(s->fd, s->buffer, s->buffer_len, MSG_DONTWAIT); break;
            case IOOp::Send:   r = ::send(s->fd, s->buffer, s->buffer_len, MSG_DONTWAIT | MSG_NOSIGNAL); break;
            case IOOp::Poll:
            {
                pollfd p{ s->fd, s->events, 0 };
                r = ::poll(&p, 1, 0);
                if (r == 0) return -EAGAIN;
                if (r > 0)  r = p.revents;
                break;
            }
            default: return -EINVAL;
        }
        return r < 0 ? -errno : static_cast<int>(r);
    }

    void complete(IOSubmission* sub, int result)   // called WITHOUT submit_mutex_ held
    {
        if (sub->op == IOOp::Poll)
        {
            IOWait* const wait = sub->wait;
            { ::std::lock_guard<::std::mutex> lock(submit_mutex_); sub_pool_.release(sub); }
            wait->end(result);
            return;
        }
        IOCompletion completion { sub->op, sub->fd, result, sub->buffer, sub->buffer_len, sub->ctx, sub->callback };
        auto cb = sub->callback; int pri = sub->priority; auto ctx = watched_as(*sub);
        { ::std::lock_guard<::std::mutex> lock(submit_mutex_); sub_pool_.release(sub); }
        if (!cb) return;
        try { enqueue(pri, ctx, [cb, completion]() mutable { cb(completion); }); }
        catch (const ::std::exception& e) { ETCS_LOG("ThreadPool:IO", "completion dropped: " << e.what()); }
    }

    void io_completion_loop()
    {
        ::std::vector<struct pollfd> fds;
        ::std::vector<IOSubmission*> watched;
        while (!io_stop_)
        {
            fds.clear(); watched.clear();
            fds.push_back({ wake_fd_, POLLIN, 0 }); watched.push_back(nullptr);
            int wait_ms = -1;
            const uint64_t now = now_ns();
            ::std::vector<IOSubmission*> due;
            {
                ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                for (auto it = pending_.begin(); it != pending_.end(); )
                {
                    IOSubmission* s = *it;
                    if (s->op == IOOp::Timeout)
                    {
                        if (s->timeout_ns <= now) { due.push_back(s); it = pending_.erase(it); continue; }
                        uint64_t left = (s->timeout_ns - now) / 1'000'000 + 1;
                        if (left > static_cast<uint64_t>(INT_MAX)) left = INT_MAX;
                        if (wait_ms < 0 || left < static_cast<uint64_t>(wait_ms)) wait_ms = static_cast<int>(left);
                    }
                    else
                    {
                        fds.push_back({ s->fd, static_cast<short>(s->op == IOOp::Poll ? s->events
                                                                : s->op == IOOp::Send ? POLLOUT : POLLIN), 0 });
                        watched.push_back(s);
                    }
                    ++it;
                }
            }
            for (IOSubmission* s : due) complete(s, -ETIME);
            if (!due.empty()) continue;

            const int n = ::poll(fds.data(), fds.size(), wait_ms);
            if (n <= 0) continue;   // EINTR, or a Timeout op came due
            if (fds[0].revents & POLLIN) { uint64_t v; (void)!::read(wake_fd_, &v, sizeof v); }
            for (size_t i = 1; i < fds.size(); ++i)
            {
                if (!fds[i].revents) continue;
                IOSubmission* s = watched[i];
                {
                    ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                    auto it = ::std::find(pending_.begin(), pending_.end(), s);
                    if (it == pending_.end()) continue;           // cancelled meanwhile
                    pending_.erase(it);
                }
                const int r = run_op(s);
                if (r == -EAGAIN || r == -EWOULDBLOCK)
                {
                    // not really ready: keep waiting, unless told to stop while it was out of the list
                    ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                    if (!signalled(*s)) { pending_.push_back(s); continue; }
                }
                complete(s, r == -EAGAIN || r == -EWOULDBLOCK ? -ECANCELED : r);
            }
        }
    }

    // The loop has ended, and with it what would end these. A body that is still
    // asleep looks for itself from here on (wait_fd).
    void end_waits()                   // caller holds submit_mutex_
    {
        for (auto it = pending_.begin(); it != pending_.end(); )
        {
            IOSubmission* const s = *it;
            if (s->op != IOOp::Poll) { ++it; continue; }
            IOWait* const wait = s->wait;
            it = pending_.erase(it);
            sub_pool_.release(s);
            wait->end(-ECANCELED);
        }
    }

    void wake_io() { if (wake_fd_ >= 0) { uint64_t one = 1; (void)!::write(wake_fd_, &one, sizeof one); } }

    template<typename Which>
    void cancel_ops(Which which)
    {
        ::std::vector<IOSubmission*> gone;
        {
            ::std::lock_guard<::std::mutex> lock(submit_mutex_);
            for (auto it = pending_.begin(); it != pending_.end(); )
                if (which(**it)) { gone.push_back(*it); it = pending_.erase(it); }
                else ++it;
        }
        for (IOSubmission* s : gone) complete(s, -ECANCELED);
        if (!gone.empty()) wake_io();
    }

#elif defined(_WIN32)
    HANDLE iocp_        = INVALID_HANDLE_VALUE;
    bool   iocp_closed_ = false;

    void io_completion_loop()
    {
        while (!io_stop_)
        {
            DWORD     bytes_transferred = 0;
            ULONG_PTR completion_key    = 0;
            OVERLAPPED* overlapped      = nullptr;

            // INFINITE: a completion or wake_io()'s empty post (shutdown) is
            // the only thing that can change what this loop does next.
            BOOL ok = GetQueuedCompletionStatus(
                iocp_, &bytes_transferred, &completion_key, &overlapped, INFINITE);

            if (!ok && !overlapped) continue;

            IOSubmission* sub = reinterpret_cast<IOSubmission*>(overlapped);
            if (!sub) continue;   // wake_io's empty post: re-read io_stop_

            IOCompletion completion
            {
                sub->op,
                static_cast<int>(completion_key),
                static_cast<int>(bytes_transferred),
                sub->buffer, sub->buffer_len,
                sub->ctx, sub->callback
            };

            auto cb  = sub->callback;
            int  pri = sub->priority;
            auto ctx = sub->ctx;
            {
                ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                sub_pool_.release(sub);
            }

            if (!cb) continue;
            try { enqueue(pri, ctx, [cb, completion]() mutable { cb(completion); }); }
            catch (const ::std::exception& e)
            { ETCS_LOG("ThreadPool:IO", "completion dropped: " << e.what()); }
        }
    }
    // Shutdown's wake: an empty completion packet, no OVERLAPPED attached.
    void wake_io() { if (iocp_ != INVALID_HANDLE_VALUE) PostQueuedCompletionStatus(iocp_, 0, 0, nullptr); }
    template<typename Which> void cancel_ops(Which) {}   // accept has no backend here, so no server parks an op
    void end_waits() {}
#elif defined(__EMSCRIPTEN__)
    // No kernel async IO: submit() refuses, so nothing ever completes and no
    // thread waits for it (start_workers).
    void wake_io() {}
    template<typename Which> void cancel_ops(Which) {}   // nothing is ever submitted
    void end_waits() {}
#endif

    void cancel_signalled_io() { cancel_ops(signalled); }

#if ETCS_SHARED_THREAD_POOL
    /*
 * WHOSE BODIES ARE IN A SHARED POOL. A body is its module's code and may stand
 * on its module's memory, so a module goes only once none of its own is left
 * here (leave). Each image counts what it put in, on the count a stream pair
 * keeps of its producers. The worker takes one off when the body is gone, with
 * everything it held.
 */
    inline static ProducerLiveness bodies_;        // this image's
    inline static bool             left_ = false;  // this image puts in no more; under the pool's queue_mutex_

    struct BodyGone
    {
        ProducerLiveness* of = nullptr;
        ~BodyGone() { if (of) of->producerLeft(); }
    };
#endif

    struct Task
    {
        int priority;
        ETCS::SignalContext ctx;
        ::std::function<void()> func;
#if ETCS_SHARED_THREAD_POOL
        ProducerLiveness* of = &bodies_;   // of the image that put it in
#endif

        Task() : priority(0), ctx({}), func(nullptr) {}
        Task(int p, ETCS::SignalContext c, ::std::function<void()> f)
            : priority(p), ctx(c), func(::std::move(f)) {}
    };

    struct CompareTask
    {
        bool operator()(const Task& a, const Task& b) const
        {
            return a.priority < b.priority;
        }
    };

    ::std::vector<::std::thread> workers_;
    bool workers_started_ = false;
    size_t deferred_thread_count_ = 0;
    ::std::priority_queue<Task, ::std::vector<Task>, CompareTask> task_queue_;

    ::std::mutex              queue_mutex_;
    ::std::mutex              active_tasks_mutex_;
    ::std::mutex              error_mutex_;
    ::std::condition_variable condition_;

    ::std::atomic<bool> stop_;
    ::std::atomic<bool> watchdog_stop_;
    ::std::atomic<bool> io_stop_;
    ::std::atomic<bool> io_missing_{false};   // its thread could not be made
    ::std::atomic<bool> io_cleaned_up_{false};

    ::std::unordered_map<::std::thread::id, TaskMetadata> active_tasks_;
    ::std::thread watchdog_thread_;
    ::std::thread io_thread_;

    ::std::atomic<bool> has_error{false};
    ::std::string       last_error_tag{"none"};

    // io_uring_get_sqe bumps the SQ tail non-atomically and liburing gives no
    // thread-safety without SQPOLL. Every pool worker calls submit().
    ::std::mutex       submit_mutex_;
    // Used only on the kernel IO backend paths, which are compiled out where
    // there is none (the browser included) -- so it is a live member of a
    // Linux build and a dead one of a wasm build, and only the second gets to
    // say so.
    [[maybe_unused]] IOSubmissionPool sub_pool_;

    // Whether an op that a thread sleeps on would be ended. The caller holds
    // submit_mutex_, as the drain does when it ends the last ones.
    [[maybe_unused]] bool waits_end() const { return !io_stop_ && !io_missing_; }

    void cleanup_io()
    {
        bool expected = false;
        if (!io_cleaned_up_.compare_exchange_strong(expected, true))
            return;
#if defined(ETCS_IO_URING)
        io_uring_queue_exit(&ring_);
#elif defined(ETCS_IO_POLL)
        if (wake_fd_ >= 0) { ::close(wake_fd_); wake_fd_ = -1; }
#elif defined(_WIN32)
        if (iocp_ != INVALID_HANDLE_VALUE)
        {
            CloseHandle(iocp_);
            iocp_ = INVALID_HANDLE_VALUE;
        }
#endif
    }

    // The task this worker ran is over: the watchdog looks at it no more.
    void forget_task()
    {
        ::std::lock_guard<::std::mutex> lock(active_tasks_mutex_);
#ifdef _WIN32
        auto done = active_tasks_.find(::std::this_thread::get_id());
        if (done != active_tasks_.end() && done->second.native_handle)
            CloseHandle(done->second.native_handle);
#endif
        active_tasks_.erase(::std::this_thread::get_id());
    }

    // One more worker, unless the pool is stopping: the drain joins what is in
    // workers_ after it has set stop_ under this lock. The thread that ended
    // stays in there until then.
    void replace_worker()
    {
        ::std::lock_guard<::std::mutex> lock(queue_mutex_);
        if (stop_) return;
        try { workers_.emplace_back(&ThreadPool::work, this); }
        catch (const ::std::exception& e)
        { ETCS_LOG("ThreadPool", "no worker in place of the cancelled one: " << e.what()); }
    }

    void work()
    {
        while (true)
        {
#if ETCS_SHARED_THREAD_POOL
            BodyGone gone;   // above the task, so it is said once the task is gone
#endif
            Task task;
            {
                ::std::unique_lock<::std::mutex> lock(queue_mutex_);
                condition_.wait(lock, [this] { return stop_ || !task_queue_.empty(); });
                if (stop_ && task_queue_.empty()) return;
                task = ::std::move(task_queue_.top());
                task_queue_.pop();
            }
#if ETCS_SHARED_THREAD_POOL
            gone.of = task.of;
#endif

            {
                ::std::lock_guard<::std::mutex> lock(active_tasks_mutex_);
                TaskMetadata meta;
                meta.ctx                = task.ctx;
                meta.told_before        = task.ctx.told();
#ifdef _WIN32
                // GetCurrentThread() is a pseudo-handle: used by the
                // watchdog it would name the watchdog.
                DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                                &meta.native_handle, THREAD_TERMINATE, FALSE, 0);
#else
                meta.native_handle = pthread_self();
#endif
                active_tasks_[::std::this_thread::get_id()] = ::std::move(meta);
            }
            
#ifdef ETCS_THREAD_CANCEL
            try
            {
#endif
                try { task.func(); }
                catch (const ::std::exception& e)
                {
                    ETCS_LOG("ThreadPool", "Worker caught exception in '"
                             << task.ctx.tag << "': " << e.what());
                }
                ETCS_PASS_CANCEL
                catch (...) {}

                forget_task();
#ifdef ETCS_THREAD_CANCEL
                ::pthread_testcancel();   // one sent as the body ended lands here, not in the next body
            }
            catch (const ::abi::__forced_unwind&)
            {
                // The watchdog cancelled it. This thread ends here, and
                // another takes its place, so the pool keeps its size.
                forget_task();
                replace_worker();
                throw;
            }
#endif
        }
    }

public:
    explicit ThreadPool(size_t threads = DEFAULT_THREAD_POOL_THREADS)
        : stop_(false), watchdog_stop_(false), io_stop_(false)
    {
        // ---------------------------------------------------------------
        // Static-destruction-order guard. MemoryArena::getInstance() and
        // ThreadPool::getInstance() are two independent Meyers-singleton
        // function-local statics with no ordering relationship between
        // them otherwise -- C++ only guarantees teardown happens in the
        // REVERSE of first-construction order, and nothing enforces which
        // of the two the rest of the codebase happens to touch first.
        //
        // If MemoryArena were first-constructed AFTER ThreadPool (entirely
        // possible, depending on which singleton some unrelated static
        // initializer happens to touch first), it would be torn down FIRST
        // at exit -- while ThreadPool's own worker threads are still alive
        // and still capable of running a queued task that touches entity
        // memory, since ~ThreadPool() (the thing that actually stops and
        // joins them) has not run yet.
        //
        // This line forces MemoryArena to always be constructed (and, by
        // the reverse rule, always destructed AFTER) before ThreadPool's
        // own constructor finishes -- the standard "construct-on-first-
        // use dependency" idiom for pinning relative order between two
        // otherwise-unrelated Meyers singletons. Whichever caller first
        // triggers ThreadPool::getInstance() now transitively guarantees
        // MemoryArena::getInstance() already exists first, regardless of
        // what either singleton's own constructor body actually does.
        // Safe regardless of how early this runs: Meyers singletons are
        // designed to be first-constructed at any point, by any caller.
        ETCS::MemoryArena::getInstance();

#if defined(ETCS_IO_URING)
        if (io_uring_queue_init(RING_ENTRIES, &ring_, 0) < 0)
            throw ::std::runtime_error("[IO] Failed to init io_uring");
#elif defined(ETCS_IO_POLL)
        // The pool's, not the module's: the guard's sweep runs before this
        // pool's last wake, and a swept wake fd is a wake that never lands.
        { ETCS::CoreOwned mine; wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); }
        if (wake_fd_ < 0)
            throw ::std::runtime_error("[IO] Failed to create the poll wake fd");
#elif defined(_WIN32)
        iocp_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (!iocp_ || iocp_ == INVALID_HANDLE_VALUE)
            throw ::std::runtime_error("[IO] Failed to create IOCP");
#endif

#if defined(__EMSCRIPTEN__)
        deferred_thread_count_ = threads;
        if (!g_etcs_runtime_threads_started.load(::std::memory_order_acquire))
        {
            ETCS_LOG("ThreadPool", "emscripten: deferring " << threads
                     << " workers until etcs_boot_runtime_threads()");
            s_alive.store(true, ::std::memory_order_release);
            return;
        }
#endif
        start_workers(threads);
    }

    void start_workers(size_t threads)
    {
        if (workers_started_) return;
        workers_started_ = true;
        ETCS_LOG("ThreadPool", "Initializing with hardware threads: " << threads);
        workers_.reserve(threads);
        for (size_t i = 0; i < threads; ++i)
        {
            /*
 * A THREAD THAT WAS NOT CREATED IS REPORTED HERE, because this is the only
 * point that knows the number. ::std::thread's constructor throws when the
 * platform refuses; escaping, it surfaces on the web inside a module's static
 * init as a bare `unreachable` with no count and no name.
 *
 * IT CARRIES ON WITH WHAT IT GOT rather than unwinding. A pool of six where
 * eight were asked for still runs every queued task, with less overlap; a pool
 * that threw here leaves workers_started_ true and no workers at all, so every
 * later enqueue waits on a condition variable nobody will signal.
 */
            try
            {
            workers_.emplace_back(&ThreadPool::work, this);
            }
            catch (const ::std::exception& e)
            {
                ETCS_LOG("ThreadPool", "worker " << (i + 1) << " of " << threads
                         << " could not be created: " << e.what()
                         << " -- running with " << workers_.size() << ".");
                break;
            }
        }
        ETCS_LOG("ThreadPool", "workers started: " << workers_.size() << " of "
                 << threads << " requested.");

        // The watchdog and the io loop are not optional the way a worker is:
        // one notices a wedged task, the other brings completions back. A
        // failure is reported as the degradation it is.
        try { watchdog_thread_ = ::std::thread(&ThreadPool::watchdog_loop, this); }
        catch (const ::std::exception& e)
        { ETCS_LOG("ThreadPool", "no watchdog thread: " << e.what()
                   << " -- a task that wedges will not be noticed."); }
#if !defined(__EMSCRIPTEN__)
        try { io_thread_ = ::std::thread(&ThreadPool::io_completion_loop, this); }
        catch (const ::std::exception& e)
        { io_missing_ = true;
          ETCS_LOG("ThreadPool", "no io completion thread: " << e.what()
                   << " -- queued io will be submitted and never reaped."); }
#endif
        s_alive.store(true, ::std::memory_order_release);
    }

    void arm_emscripten_workers()
    {
#if defined(__EMSCRIPTEN__)
        if (deferred_thread_count_ > 0 && !workers_started_)
            start_workers(deferred_thread_count_);
#endif
    }

    // Liveness, readable AFTER this object has been destroyed. Same hazard
    // and same shape as EventNode::s_alive -- see there for the full
    // reasoning. Constant-initialized and trivially destructible, so it has
    // no destructor of its own to be ordered against and stays valid for as
    // long as this DSO is mapped.
    //
    // This is the CROSS-DSO half of the ordering problem the constructor
    // above already solves intra-DSO by pinning MemoryArena ahead of itself.
    // That trick works because both singletons are ours; it cannot reach the
    // loader's statics, which register with __cxa_atexit before this module
    // was ever dlopen'd and are therefore torn down after it.
    inline static ::std::atomic<bool> s_alive{false};
    static bool alive() { return s_alive.load(::std::memory_order_acquire); }

    ~ThreadPool()
    {
        s_alive.store(false, ::std::memory_order_release);
        ETCS_LOG("ThreadPool", "dtor called, trigger_shutdown_drain...");
        trigger_shutdown_drain();
    }
#if ETCS_SHARED_THREAD_POOL
    /*
 * THE LOADER'S POOL IS THIS MODULE'S TOO. Called once, as the module registers
 * and before anything in it has asked for a pool, so a module never makes one
 * of its own. getInstance() answers with the loader's from then on, and nothing
 * that says getThreadPool() knows the difference.
 *
 * Adopted and not owned: the loader starts it and ends it. alive() is about a
 * pool of this image's own, so in a module it stays false.
 */
    static void adopt(ThreadPool* pool) { shared_slot() = pool; }
    static bool is_shared()             { return shared_slot() != nullptr; }

    // This module is about to go. It puts nothing more in, and what it put in
    // runs to its end first, as when it ends a pool of its own. A pool that has
    // ended has nobody's bodies in it.
    static void leave()
    {
        ThreadPool* pool = shared_slot();
        if (!pool) return;
        { ::std::lock_guard<::std::mutex> lock(pool->queue_mutex_); left_ = true; }
        if (!pool->isDrained()) bodies_.awaitProducers();
    }
private:
    static ThreadPool*& shared_slot() { static ThreadPool* slot = nullptr; return slot; }
public:
#else
    static bool is_shared() { return false; }
    static void leave() {}
#endif
    static ThreadPool& getInstance()
    {
#if ETCS_SHARED_THREAD_POOL
        if (ThreadPool* pool = shared_slot()) return *pool;
#endif
        static ThreadPool instance;
        return instance;
    }

    bool submit(IOSubmission&& sub)
    {
#if defined(ETCS_IO_URING)
        ::std::lock_guard<::std::mutex> lock(submit_mutex_);
        if (sub.op == IOOp::Poll && !waits_end()) return false;

        IOSubmission* heap_sub = sub_pool_.acquire();
        *heap_sub = ::std::move(sub);

        struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
        if (!sqe)
        {
            ETCS_LOG("ThreadPool:IO", "SQE ring full, submission REFUSED -- caller must retry");
            sub_pool_.release(heap_sub);
            return false;
        }

        switch (heap_sub->op)
        {
            case IOOp::Accept:
                io_uring_prep_accept(sqe, heap_sub->fd, nullptr, nullptr, 0);
                break;

            case IOOp::Recv:
                io_uring_prep_recv(sqe, heap_sub->fd, heap_sub->buffer, heap_sub->buffer_len, 0);
                break;

            case IOOp::Send:
                io_uring_prep_send(sqe, heap_sub->fd, heap_sub->buffer, heap_sub->buffer_len, 0);
                break;

            case IOOp::Timeout:
                heap_sub->ts =
                {
                    .tv_sec  = static_cast<long long>(heap_sub->timeout_ns / 1'000'000'000),
                    .tv_nsec = static_cast<long long>(heap_sub->timeout_ns % 1'000'000'000)
                };
                io_uring_prep_timeout(sqe, &heap_sub->ts, 0, 0);
                break;

            case IOOp::Close:
                io_uring_prep_close(sqe, heap_sub->fd);
                break;

            case IOOp::Cancel:
                // Cancel EVERY pending io_uring operation on this fd, not just
                // the first match -- plain flags=0 only retires one, which is
                // fine for SocketConnectionState (at most one op in flight per
                // connection) but silently leaves the rest of a multi-deep
                // accept window (ConnectionManager::CloseConcrete,
                // kAcceptWindow > 1) permanently un-retired: inflight_
                // decrements by exactly one and then never moves again,
                // hanging the drain wait forever with both io_completion_loop
                // threads parked on cqes that are never coming.
                io_uring_prep_cancel_fd(sqe, heap_sub->fd, IORING_ASYNC_CANCEL_ALL);
                break;

            case IOOp::Poll:
                io_uring_prep_poll_add(sqe, heap_sub->fd, static_cast<unsigned short>(heap_sub->events));
                break;
        }

        io_uring_sqe_set_data(sqe, heap_sub);
        park(heap_sub);
        // Submitted under a raised signal: what can finish at once still does,
        // and what would wait is ended.
        if (signalled(*heap_sub))
        {
            io_uring_submit(&ring_);
            cancel_op(heap_sub);
        }
        io_uring_submit(&ring_);

#elif defined(ETCS_IO_POLL)
        IOSubmission* heap_sub = nullptr;
        {
            ::std::lock_guard<::std::mutex> lock(submit_mutex_);
            if (sub.op == IOOp::Poll && !waits_end()) return false;
            heap_sub = sub_pool_.acquire();
            *heap_sub = ::std::move(sub);
        }
        switch (heap_sub->op)
        {
            case IOOp::Close:
                complete(heap_sub, ::close(heap_sub->fd) < 0 ? -errno : 0);
                return true;
            case IOOp::Cancel:
            {
                // every pending op on this fd completes with -ECANCELED
                // (IORING_ASYNC_CANCEL_ALL's meaning); the cancel itself has no
                // callback, as on io_uring
                ::std::vector<IOSubmission*> gone;
                {
                    ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                    for (auto it = pending_.begin(); it != pending_.end(); )
                        if ((*it)->op != IOOp::Timeout && (*it)->fd == heap_sub->fd) { gone.push_back(*it); it = pending_.erase(it); }
                        else ++it;
                    sub_pool_.release(heap_sub);
                }
                for (IOSubmission* g : gone) complete(g, -ECANCELED);
                wake_io();
                return true;
            }
            case IOOp::Timeout:
                heap_sub->timeout_ns += now_ns();   // relative -> a deadline
                break;
            case IOOp::Accept:
            {
                const int fl = ::fcntl(heap_sub->fd, F_GETFL, 0);   // a ready listener must not block a second accept
                if (fl >= 0 && !(fl & O_NONBLOCK)) ::fcntl(heap_sub->fd, F_SETFL, fl | O_NONBLOCK);
                break;
            }
            default: break;
        }
        bool ended = false;
        {
            ::std::lock_guard<::std::mutex> lock(submit_mutex_);
            ended = signalled(*heap_sub);
            if (!ended) pending_.push_back(heap_sub);
        }
        if (ended)
        {
            // Submitted under a raised signal: what can finish at once still
            // does, and what would wait is ended.
            const int r = heap_sub->op == IOOp::Timeout ? -ECANCELED : run_op(heap_sub);
            complete(heap_sub, r == -EAGAIN || r == -EWOULDBLOCK ? -ECANCELED : r);
            return true;
        }
        wake_io();

#elif defined(_WIN32)
        ::std::lock_guard<::std::mutex> lock(submit_mutex_);
        IOSubmission* heap_sub = sub_pool_.acquire();
        *heap_sub = ::std::move(sub);
        heap_sub->overlapped = {};

        switch (heap_sub->op)
        {
            case IOOp::Recv:
            {
                WSABUF buf { static_cast<ULONG>(heap_sub->buffer_len), static_cast<char*>(heap_sub->buffer) };
                DWORD flags = 0, received = 0;
                WSARecv(static_cast<SOCKET>(heap_sub->fd), &buf, 1,
                    &received, &flags,
                    reinterpret_cast<OVERLAPPED*>(heap_sub), nullptr);
                break;
            }
            case IOOp::Send:
            {
                WSABUF buf { static_cast<ULONG>(heap_sub->buffer_len), static_cast<char*>(heap_sub->buffer) };
                DWORD sent = 0;
                WSASend(static_cast<SOCKET>(heap_sub->fd), &buf, 1,
                    &sent, 0,
                    reinterpret_cast<OVERLAPPED*>(heap_sub), nullptr);
                break;
            }
            case IOOp::Accept:
            case IOOp::Close:
            case IOOp::Timeout:
            case IOOp::Cancel:
            case IOOp::Poll:
                break;
        }
#else
        // Web / other: no kernel async IO backend. Refuse so callers retry
        // or use a synchronous path rather than believing a submission stuck.
        (void)sub;
        return false;
#endif
        return true;
    }

    // Ends the op `w` stands on, if it still stands on one, and returns once it
    // has: nothing the op pointed at is read again.
    void end_wait(IOWait& w)
    {
        cancel_ops([&w](const IOSubmission& s) { return s.wait == &w; });
        w.sleep();
    }

#if defined(ETCS_IO_URING) || defined(ETCS_IO_POLL)
    /*
 * ASLEEP UNTIL `fd` IS READY: its revents. 0 once ctx is raised, -1 on an error
 * (errno).
 *
 * AN OP LIKE ANY OTHER, so a raise ends it where it ends an accept or a read
 * (cancel_signalled_io), and none slips between for the same reason.
 *
 * One look first: a descriptor that is ready costs no trip through the loop. And
 * with no loop to end the wait, before it is up or once it has stopped, the
 * thread waits by itself, as long as the descriptor takes.
 */
    int wait_fd(int fd, short events, const ETCS::SignalContext& ctx)
    {
        pollfd p{ fd, events, 0 };
        int r = ::poll(&p, 1, 0);
        if (r != 0) return r < 0 ? -1 : p.revents;

        bool ends = false;
        {
            const CancelHeld held;   // `wait` is on this stack, and a raise ends the op
            IOWait wait;
            IOSubmission sub{};
            sub.op       = IOOp::Poll;
            sub.fd       = fd;
            sub.priority = 0;
            sub.events   = events;
            sub.ctx      = ctx;
            sub.wait     = &wait;
            ends = submit(::std::move(sub));
            if (ends) r = wait.sleep();
        }
        if (!ends)
        {
            r = ::poll(&p, 1, -1);
            return r < 0 ? -1 : p.revents;
        }
        if (r >= 0)          return r;
        if (r == -ECANCELED) return 0;
        if (r == -EBADF)     return POLLNVAL;   // closed: what poll() would say of it
        errno = -r;
        return -1;
    }
#endif

    /*
 * ASLEEP UNTIL `word` IS NOT `seen` ANY MORE, or ctx is raised. May return
 * early: the caller looks again. Nothing in it unwinds, so the entry on this
 * stack is off the list before the frame goes.
 */
    void wait_word(CrossingWord& word, uint32_t seen, const ETCS::SignalContext& ctx)
    {
        WordWait me{ word, ctx };
        {
            ::std::lock_guard<::std::mutex> lock(submit_mutex_);
            if (raised(ctx)) return;
            me.next = word_waits_;
            if (word_waits_) word_waits_->prev = &me;
            word_waits_ = &me;
        }
        WaitWord(word, seen);
        ::std::lock_guard<::std::mutex> lock(submit_mutex_);
        if (me.prev) me.prev->next = me.next; else word_waits_ = me.next;
        if (me.next) me.next->prev = me.prev;
    }

#ifdef _WIN32
    void associateHandle(HANDLE handle, ULONG_PTR completion_key)
    {
        CreateIoCompletionPort(handle, iocp_, completion_key, 0);
    }
#endif

    template<class F, class... Args>
    auto enqueue(ETCS::Priority priority, ETCS::SignalContext ctx, F&& f, Args&&... args)
        -> ::std::future<::std::invoke_result_t<F, Args...>>
    {
        return enqueue(static_cast<int>(priority), ::std::move(ctx),
                       ::std::forward<F>(f), ::std::forward<Args>(args)...);
    }

    template<class F, class... Args>
    auto enqueue(int priority, ETCS::SignalContext ctx, F&& f, Args&&... args)
        -> ::std::future<::std::invoke_result_t<F, Args...>>
    {
        using return_type = ::std::invoke_result_t<F, Args...>;

        auto packaged = ::std::make_shared<::std::packaged_task<return_type()>>(
            [
                f_func = ::std::forward<F>(f),
                f_args = ::std::make_tuple(::std::forward<Args>(args)...)
            ]() mutable -> return_type
            {
                return ::std::apply(::std::move(f_func), ::std::move(f_args));
            }
        );

        ::std::future<return_type> res = packaged->get_future();
        {
            ::std::unique_lock<::std::mutex> lock(queue_mutex_);
            if (stop_.load(::std::memory_order_relaxed))
                throw ::std::runtime_error("ThreadPool stopped");
#if ETCS_SHARED_THREAD_POOL
            if (left_) throw ::std::runtime_error("ThreadPool left");
#endif
            task_queue_.emplace(priority, ::std::move(ctx), [packaged]() { (*packaged)(); });
#if ETCS_SHARED_THREAD_POOL
            bodies_.producers_live.fetch_add(1, ::std::memory_order_acq_rel);
#endif
        }
        condition_.notify_one();
        return res;
    }

    void trigger_shutdown_drain()
    {
        bool expected = false;
        if (!is_drained_.compare_exchange_strong(expected, true))
        {
            ETCS_LOG("ThreadPool", "static drain triggered - but already drained, skipping.");
            return;
        }

        ETCS_LOG("ThreadPool", "static drain triggered...");
        io_stop_ = true;
        wake_io();   // every backend's completion loop waits with no timeout
        if (io_thread_.joinable()) io_thread_.join();
        {
            ::std::lock_guard<::std::mutex> lock(submit_mutex_);
            cleanup_io();
            end_waits();
        }

        watchdog_stop_ = true;
        ETCS::Cross();   // a bump, not a bare wake: a wake that lands between the
                         // watchdog's stop check and its wait would be lost
        if (watchdog_thread_.joinable()) watchdog_thread_.join();

        {
            ::std::unique_lock<::std::mutex> lock(queue_mutex_);
            stop_ = true;
        }
        condition_.notify_all();

        // No cushion before the joins: a worker leaves only once stop_ is set
        // AND the queue is empty, so every queued task still runs, and the
        // joins below wait for it. An unload recheck in transit is not ours
        // to wait for: PendingUnloadRegistry::join_all on the exit path joins
        // those threads.

        /*
 * NEVER JOIN THE THREAD WE ARE RUNNING ON, and this is not a theoretical
 * guard -- it is the whole of a crash on exit.
 *
 * Any path that reaches exit() from inside a pool worker runs the static
 * destructors on that worker, which reaches here, which joins the worker
 * itself. pthread_join on self returns EDEADLK, libstdc++ turns that into a
 * ::std::system_error, and an exception leaving a destructor during exit is
 * ::std::terminate -- an abort, with the real cause four frames of unwinder
 * below anything recognisable.
 *
 * Reached in practice through Xlib: its default error handler calls exit()
 * directly, and PollEvents runs on a pool worker, so one X protocol error
 * (a window destroyed out from under the poll loop) becomes an abort with a
 * "Resource deadlock avoided" that names nothing involved.
 *
 * DETACHING IS THE ONLY OPTION FOR THAT ONE THREAD. It cannot be joined by
 * itself and it cannot finish before the object it is draining, so the
 * choice is between detaching it and aborting; and by the time static
 * destructors are running, the process is leaving anyway. Every OTHER worker
 * is still joined normally, so this is not a weakening of the shutdown -- it
 * is the one case where the shutdown is being run BY the thing it is
 * shutting down.
 */
        const ::std::thread::id self_id = ::std::this_thread::get_id();
        for (::std::thread& worker : workers_)
        {
            if (!worker.joinable()) continue;
            if (worker.get_id() == self_id)
            {
                ETCS_LOG("ThreadPool", "drain is running ON a pool worker -- detaching it "
                         "rather than joining self (would be EDEADLK, then terminate). "
                         "Something called exit() from inside a work function.");
                worker.detach();
                continue;
            }
            worker.join();
        }
    }
    
    bool isDrained() const { return is_drained_.load(::std::memory_order_acquire); }

    bool getLastError(::std::string& out_tag)
    {
        ::std::lock_guard<::std::mutex> lock(error_mutex_);
        if (!has_error) return false;
        out_tag = last_error_tag;
        has_error = false;
        return true;
    }
};

inline int etcs_wait_fd(int fd, short events, const SignalContext& ctx)
{
#if defined(ETCS_IO_URING) || defined(ETCS_IO_POLL)
    return ThreadPool::getInstance().wait_fd(fd, events, ctx);
#else
    (void)ctx;
    return fdio::wait(fd, events, -1);
#endif
}

inline void etcs_wait_word(CrossingWord& w, uint32_t seen, const SignalContext& ctx)
{
    ThreadPool::getInstance().wait_word(w, seen, ctx);
}

} // namespace ETCS

#endif
