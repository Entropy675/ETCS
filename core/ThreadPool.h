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

#include "Buffer.h"
#include "MemoryArena.h"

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
    Cancel      // cancel all pending ops on a given fd via io_uring_prep_cancel_fd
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
#if defined(ETCS_IO_URING)
    __kernel_timespec ts = {};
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
        // "pool" pools nothing: every submission permanently consumed
        // sizeof(IOSubmission) from the module root arena, which at three
        // submissions per HTTP request (accept + recv + send) is ~2KB per
        // request -- invisible per request, tens of MB over a day of polling,
        // and entirely independent of entity lifetime, which is why it
        // survived every entity-teardown fix.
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
        uint32_t signal_seen_at = 0;        // crossings() when the signal was first seen
        uint32_t dump_at = 0;               // crossings() when the dump was requested
        bool is_terminating = false;
        bool dump_requested = false;
        bool cancel_requested = false;
#ifdef _WIN32
        HANDLE native_handle = nullptr;   // a real handle, closed when the task ends
#else
        ::std::thread::native_handle_type native_handle;
#endif
    };

    /*
 * THE WATCHDOG COUNTS CROSSINGS. A crossing is one bump of the crossing word
 * (SignalContext.h): any raise anywhere, or any event the loader's ordering
 * thread handles. A signalled task is measured by how many crossings the rest
 * of the runtime has made since the one that first saw its signal -- causal
 * progress it has fallen behind, never a clock. The watchdog sleeps on the
 * word with no timeout and wakes only because it moved.
 *
 * Counted by difference of the word, not by watchdog wakes: several bumps
 * can land before the watchdog runs, and how many it sees per wake depends
 * on scheduling. The difference does not.
 *
 * The watchdog's own raises (the User1 dump request) bump the word too; they
 * are subtracted (own_raises_), so a dump never counts toward its own cancel.
 *
 * A body ignoring its signal while nothing else moves is not failed until the
 * next crossing. A second Ctrl-C is always one.
 */
    static constexpr uint32_t DUMP_AFTER_CROSSINGS   = 4;
    static constexpr uint32_t CANCEL_AFTER_CROSSINGS = 5;

    uint32_t own_raises_ = 0;   // watchdog thread only

    uint32_t crossings() const
    {
        return ETCS::Crossings().load(::std::memory_order_acquire) - own_raises_;
    }

    void watchdog_loop()
    {
        uint32_t seen = ETCS::Crossings().load(::std::memory_order_acquire);
        while (!watchdog_stop_)
        {
            ETCS::WaitCrossing(seen);
            seen = ETCS::Crossings().load(::std::memory_order_acquire);
            if (watchdog_stop_) break;

            ::std::unique_lock<::std::mutex> lock(active_tasks_mutex_);
            const uint32_t now = crossings();

            for (auto it = active_tasks_.begin(); it != active_tasks_.end(); )
            {
                TaskMetadata& meta = it->second;
                bool signal_active = meta.ctx.isInterrupted() || meta.ctx.isTerminated();

                if (!signal_active) { ++it; continue; }

                if (!meta.is_terminating)
                {
                    ETCS_LOG("ThreadPool:WATCHDOG", "Active signal detected for: " << meta.ctx.tag);
                    meta.is_terminating = true;
                    meta.signal_seen_at = now;
                    ++it;
                    continue;
                }

                const uint32_t crossed = now - meta.signal_seen_at;

                /*
 * Thresholds, not a window. Several crossings can land between two passes,
 * so `crossed` can jump from below DUMP to past CANCEL in one step; a
 * [DUMP, CANCEL) window would then skip the dump and cancel a body that was
 * never asked for its state. The dump comes first whenever it is reached,
 * and the cancel waits for at least one crossing AFTER it.
 */
                if (crossed >= DUMP_AFTER_CROSSINGS && meta.ctx.user1 && !meta.dump_requested)
                {
                    ++own_raises_;   // before the store: this raise is not a crossing for anyone here
                    meta.ctx.user1->store(1, ::std::memory_order_release);
                    meta.dump_requested = true;
                    meta.dump_at = now;
                    ETCS_LOG("ThreadPool:WATCHDOG", "Task '" << meta.ctx.tag << "' is hanging. Requested state dump (User1).");
                    ++it;
                    continue;
                }

                const bool past_dump = meta.dump_requested
                    ? (now - meta.dump_at) >= (CANCEL_AFTER_CROSSINGS - DUMP_AFTER_CROSSINGS)
                    : crossed >= CANCEL_AFTER_CROSSINGS;   // no User1 to ask: straight to the cancel threshold

                if (past_dump && !meta.cancel_requested)
                {
                    {
                        ::std::lock_guard<::std::mutex> err_lock(error_mutex_);
                        last_error_tag = meta.ctx.tag.toString();
                        has_error = true;
                    }

                    ETCS_LOG("ThreadPool:WATCHDOG", "CRITICAL: Task '" << meta.ctx.tag
                              << "' ignored signals for " << crossed << " crossings. Parent: " << meta.ctx.parent
                              << ". Requesting cancellation of thread " << it->first << " (one-shot).");
    #if defined(__linux__) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
                    pthread_cancel(meta.native_handle);   // bionic has no pthread_cancel
    #elif defined(_WIN32)
                    TerminateThread(meta.native_handle, 0);
    #endif
                    meta.cancel_requested = true;
                }

                ++it;
            }
        }
    }

#if defined(ETCS_IO_URING)
    static constexpr unsigned RING_ENTRIES = 256;
    struct io_uring ring_;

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
                sub_pool_.release(sub);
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
            auto ctx = sub->ctx;
            {
                ::std::lock_guard<::std::mutex> lock(submit_mutex_);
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
            default: return -EINVAL;
        }
        return r < 0 ? -errno : static_cast<int>(r);
    }

    void complete(IOSubmission* sub, int result)   // called WITHOUT submit_mutex_ held
    {
        IOCompletion completion { sub->op, sub->fd, result, sub->buffer, sub->buffer_len, sub->ctx, sub->callback };
        auto cb = sub->callback; int pri = sub->priority; auto ctx = sub->ctx;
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
                        fds.push_back({ s->fd, static_cast<short>(s->op == IOOp::Send ? POLLOUT : POLLIN), 0 });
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
                    ::std::lock_guard<::std::mutex> lock(submit_mutex_);
                    pending_.push_back(s);                         // not really ready: keep waiting
                    continue;
                }
                complete(s, r);
            }
        }
    }

    void wake_io() { if (wake_fd_ >= 0) { uint64_t one = 1; (void)!::write(wake_fd_, &one, sizeof one); } }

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
#elif defined(__EMSCRIPTEN__)
    // No kernel async IO (io_uring / IOCP). The completion thread parks until
    // shutdown so the start/stop lifecycle still works; submit() refuses.
    ::std::mutex              io_park_mu_;
    ::std::condition_variable io_park_cv_;
    void io_completion_loop()
    {
        ::std::unique_lock<::std::mutex> lock(io_park_mu_);
        io_park_cv_.wait(lock, [this] { return io_stop_.load(); });
    }
    void wake_io() { ::std::lock_guard<::std::mutex> lock(io_park_mu_); io_park_cv_.notify_all(); }
#endif

    struct Task
    {
        int priority;
        ETCS::SignalContext ctx;
        ::std::function<void()> func;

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
    ::std::atomic<bool> io_cleaned_up_{false};

    ::std::unordered_map<::std::thread::id, TaskMetadata> active_tasks_;
    ::std::thread watchdog_thread_;
    ::std::thread io_thread_;

    ::std::atomic<bool> has_error{false};
    ::std::string       last_error_tag{"none"};

    // io_uring_get_sqe bumps the SQ tail non-atomically and liburing gives no
    // thread-safety without SQPOLL. Every pool worker calls submit().
    ::std::mutex       submit_mutex_;
    // Used only on the io_uring paths, which are compiled out everywhere
    // io_uring is not (the browser included) -- so it is a live member of a
    // Linux build and a dead one of a wasm build, and only the second gets to
    // say so.
    [[maybe_unused]] IOSubmissionPool sub_pool_;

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
        // That's not a theoretical concern -- it's what a real, reproduced
        // SIGSEGV traced back to: at process exit, if MemoryArena ever
        // gets first-constructed AFTER ThreadPool (entirely possible,
        // depending on which singleton some unrelated static initializer
        // happens to touch first), MemoryArena is torn down FIRST at exit
        // -- while ThreadPool's own worker threads are still alive and
        // still capable of running a queued task that touches entity
        // memory, since ~ThreadPool() (the thing that actually stops and
        // joins them) hasn't run yet. The crash traced to exactly that: a
        // worker thread's own do_recv/send callback still executing,
        // concurrently, while ~MemoryArena()'s static destructor was
        // already mid-walk through the same arena's dtor chain.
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
        wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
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
            workers_.emplace_back([this]()
            {
                while (true)
                {
                    Task task;
                    {
                        ::std::unique_lock<::std::mutex> lock(queue_mutex_);
                        condition_.wait(lock, [this] { return stop_ || !task_queue_.empty(); });
                        if (stop_ && task_queue_.empty()) return;
                        task = ::std::move(task_queue_.top());
                        task_queue_.pop();
                    }

                    {
                        ::std::lock_guard<::std::mutex> lock(active_tasks_mutex_);
                        TaskMetadata meta;
                        meta.ctx                = task.ctx;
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
                    
                    try { task.func(); }
                    catch (const ::std::exception& e)
                    {
                        ETCS_LOG("ThreadPool", "Worker caught exception in '"
                                 << task.ctx.tag << "': " << e.what());
                    }
                    catch (...) {}

                    {
                        ::std::lock_guard<::std::mutex> lock(active_tasks_mutex_);
#ifdef _WIN32
                        auto done = active_tasks_.find(::std::this_thread::get_id());
                        if (done != active_tasks_.end() && done->second.native_handle)
                            CloseHandle(done->second.native_handle);
#endif
                        active_tasks_.erase(::std::this_thread::get_id());
                    }
                }
            });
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
        try { io_thread_ = ::std::thread(&ThreadPool::io_completion_loop, this); }
        catch (const ::std::exception& e)
        { ETCS_LOG("ThreadPool", "no io completion thread: " << e.what()
                   << " -- queued io will be submitted and never reaped."); }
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
    // below already solves intra-DSO by pinning MemoryArena ahead of itself.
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
    static ThreadPool& getInstance()
    {
        static ThreadPool instance;
        return instance;
    }

    bool submit(IOSubmission&& sub)
    {
#if defined(ETCS_IO_URING)
        ::std::lock_guard<::std::mutex> lock(submit_mutex_);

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
                // connection) but silently left the rest of a multi-deep accept
                // window (ConnectionManager::CloseConcrete, kAcceptWindow > 1)
                // permanently un-retired: inflight_ decremented by exactly one
                // and then never moved again, hanging the drain wait forever
                // with both io_completion_loop threads parked on cqes that
                // were never coming. IORING_ASYNC_CANCEL_ALL is what the
                // comment above always claimed this did.
                io_uring_prep_cancel_fd(sqe, heap_sub->fd, IORING_ASYNC_CANCEL_ALL);
                break;
        }

        io_uring_sqe_set_data(sqe, heap_sub);
        io_uring_submit(&ring_);

#elif defined(ETCS_IO_POLL)
        IOSubmission* heap_sub = nullptr;
        {
            ::std::lock_guard<::std::mutex> lock(submit_mutex_);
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
        {
            ::std::lock_guard<::std::mutex> lock(submit_mutex_);
            pending_.push_back(heap_sub);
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
            task_queue_.emplace(priority, ::std::move(ctx), [packaged]() { (*packaged)(); });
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
        cleanup_io();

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

} // namespace ETCS

#endif
