#ifndef LMAXSEQUENTIALSHAREDPAGE_H__
#define LMAXSEQUENTIALSHAREDPAGE_H__

#include "MemoryArena.h"
#include "SignalContext.h"
#include "SharedPage.h"
#include "Buffer.h"

#include <atomic>
#include <cassert>
#include <cstring>
#include <cstdint>
#include <new>
#include <thread>
#include <chrono>
#include <type_traits>

// ---------------------------------------------------------------------------
// ETCS_CPU_RELAX — portable spin-loop hint.
//
// x86/x64 : PAUSE   (~140 cycles on Skylake+, de-pipelines the spin loop)
// aarch64 : YIELD   (architecturally a hint; a NOP on Cortex-A76/Pi 5)
// other   : no-op
//
// The inline asm form is used on the GCC/Clang ARM path rather than __yield()
// from <arm_acle.h>: same instruction, no header availability question, and it
// encodes as a NOP on pre-ARMv6K. The "memory" clobber is load-bearing — it
// stops the compiler hoisting the watched atomic load out of the spin loop.
//
// NOTE: this properly belongs in core_defs.h — ThreadPool and every other
// spinning site wants the same macro. It is defined here (guarded) only so
// this header stays self-contained; moving it up is then a no-op.
// ---------------------------------------------------------------------------
#ifndef ETCS_CPU_RELAX
  #if defined(_MSC_VER)
    #include <intrin.h>
    #if defined(_M_ARM) || defined(_M_ARM64)
      #define ETCS_CPU_RELAX() __yield()
    #else
      #define ETCS_CPU_RELAX() _mm_pause()
    #endif
  #elif defined(__x86_64__) || defined(__i386__)
    #include <xmmintrin.h>
    #define ETCS_CPU_RELAX() _mm_pause()
  #elif defined(__aarch64__) || defined(__arm__)
    #define ETCS_CPU_RELAX() __asm__ __volatile__("yield" ::: "memory")
  #else
    #define ETCS_CPU_RELAX() ((void)0)
  #endif
#endif

// ---------------------------------------------------------------------------
// Backoff thresholds.
//
// These are NOT arch-portable constants. On x86 each PAUSE burns real cycles,
// so a 64-iteration hint stage is a meaningful backoff. On aarch64 YIELD is
// effectively free, so the same count is a near-tight spin — more interconnect
// traffic, less actual waiting. Thresholds are scaled down accordingly.
// ---------------------------------------------------------------------------
#ifndef ETCS_SPIN_HINT_LIMIT
  #if defined(__aarch64__) || defined(__arm__) || defined(_M_ARM) || defined(_M_ARM64)
    #define ETCS_SPIN_HINT_LIMIT     8
    #define ETCS_SPIN_YIELD_LIMIT   32
  #else
    #define ETCS_SPIN_HINT_LIMIT    64
    #define ETCS_SPIN_YIELD_LIMIT  100
  #endif
#endif
// Looks before the caller of an event sleeps on its answer. More than a ring's
// reader takes: the event is on its way, so this covers the time that the thread
// which orders it needs to wake.
#ifndef ETCS_ANSWER_LOOKS
#define ETCS_ANSWER_LOOKS 600
#endif

namespace ETCS
{
/*
 * A FEW LOOKS BEFORE A SLEEP. True while the caller should look again at once:
 * the other side is usually mid-write, and a sleep costs more than the wait.
 * False once it has looked `limit` times, and from then on: sleep until the
 * other side wakes it. It counts looks and reads no clock, and all but the first
 * few give the processor up.
 *
 * On aarch64 the real idiom for the first stage is WFE after an LDXR on the
 * watched address -- the core sleeps until the exclusive monitor is cleared,
 * rather than spinning on a NOP.
 */
inline bool LookAgain(int& counter, int limit = ETCS_SPIN_YIELD_LIMIT) noexcept
{
    if (counter >= limit) return false;
    if (counter < ETCS_SPIN_HINT_LIMIT / 4) ETCS_CPU_RELAX();
    else                                    ::std::this_thread::yield();
    ++counter;
    return true;
}

/*
 * AN EVENT'S ANSWER, and what its caller sleeps on until the commit stores it. It
 * loads and stores as the atomic it holds, and takes one store. The caller looks
 * a few times, says that it sleeps, and sleeps; the store wakes it only if it
 * said so, so an event that is answered at once costs no system call.
 *
 * It stands on the caller's stack. The exchange is the last touch: the wake
 * after it only names the address.
 */
template<typename T>
struct Answer
{
    static constexpr uint32_t PENDING = 0, ASLEEP = 1, GIVEN = 2;
    ::std::atomic<T> value;
    CrossingWord     state{PENDING};

    constexpr Answer(T pending = T{}) : value(pending) {}
    Answer(const Answer&)            = delete;
    Answer& operator=(const Answer&) = delete;

    void store(T v, ::std::memory_order = ::std::memory_order_release)
    {
        value.store(v, ::std::memory_order_release);
        if (state.exchange(GIVEN, ::std::memory_order_acq_rel) == ASLEEP) WakeCrossings(state);
    }
    T load(::std::memory_order o = ::std::memory_order_acquire) const { return value.load(o); }
    T await()
    {
        int looks = 0;
        while (state.load(::std::memory_order_acquire) != GIVEN)
        {
            if (LookAgain(looks, ETCS_ANSWER_LOOKS)) continue;
            uint32_t s = PENDING;
            if (state.compare_exchange_strong(s, ASLEEP, ::std::memory_order_acq_rel) || s == ASLEEP)
                WaitWord(state, ASLEEP);
        }
        return value.load(::std::memory_order_relaxed);
    }
};

/*
 * WHAT ONE SIDE OF A RING SLEEPS ON until the other side has moved. The side
 * that moves stores what it did and then rings; ring() is one load while nobody
 * is asleep.
 *
 * NO WAKE IS LOST. A sleeper counts itself in and then looks; a ringer stores and
 * then reads the count, with a full fence between the two on both sides. So
 * either the look finds what was stored, or the ringer finds the sleeper. The
 * word is read ahead of the look, so a ring that comes before the sleep ends it.
 *
 * A WORD BESIDE THE POSITIONS, and not a position itself. What ends a wait is a
 * position that moved, but also a close, a stop and a raise, and those move
 * none. A wake with nothing changed would be lost on a side that is about to
 * sleep. Nor is it the crossing word: a frame is news to one ring.
 */
struct RingBell
{
    CrossingWord             word{0};
    ::std::atomic<uint32_t>  asleep{0};

    void ring()              // after the store, and after a seq_cst fence
    {
        if (asleep.load(::std::memory_order_relaxed) == 0) return;
        word.fetch_add(1, ::std::memory_order_release);
        WakeCrossings(word);
    }

    // `wait(word, seen)` blocks until the word is not `seen` any more. It may
    // return early: the caller looks again.
    template<typename Ready, typename Wait>
    void sleep(Ready&& ready, Wait&& wait)
    {
        asleep.fetch_add(1, ::std::memory_order_relaxed);
        ::std::atomic_thread_fence(::std::memory_order_seq_cst);
        const uint32_t seen = word.load(::std::memory_order_acquire);
        if (!ready()) wait(word, seen);
        asleep.fetch_sub(1, ::std::memory_order_relaxed);
    }
    template<typename Ready>
    void sleep(Ready&& ready) { sleep(::std::forward<Ready>(ready), WaitWord); }
};

struct LMAXSequentialSharedPage : ProducerLiveness
{
    // -----------------------------------------------------------------------
    // Slot geometry
    //
    // A slot is [ SequentialFrame | LBuffer ]. Both sub-objects are reached by
    // pointer arithmetic from the slot base, so the stride must preserve the
    // alignment of whichever sub-object is stricter. Unrounded arithmetic
    // happens to work today (LBuffer is alignas(8), SequentialFrame's members
    // are 8-byte), but "happens to work" is the wrong guarantee here: on x86 a
    // misaligned slot degrades to a slow load, while on aarch64 LDXR/STXR
    // require natural alignment and fault with SIGBUS. Rounding makes the
    // property structural instead of incidental.
    // -----------------------------------------------------------------------
    static const long long PAGE_ALIGN;
    static constexpr long long SLOT_ALIGN =
        static_cast<long long>(alignof(SequentialFrame) > alignof(LBuffer)
                                   ? alignof(SequentialFrame)
                                   : alignof(LBuffer));

    static constexpr long long SLOT_SIZE =
        (static_cast<long long>(sizeof(SequentialFrame) + sizeof(LBuffer))
         + SLOT_ALIGN - 1) & ~(SLOT_ALIGN - 1);

    static_assert(sizeof(SequentialFrame) % alignof(LBuffer) == 0,
                  "LBuffer sub-object would be misaligned within the slot");
    static_assert(SLOT_SIZE % SLOT_ALIGN == 0,
                  "Slot stride does not preserve sub-object alignment");

    // LBuffer stays trivially copyable: asserted beside the aliases (Buffer.h).

    char*                  buffer;
    long long              slot_count_;
    long long              index_mask_;

    alignas(64) ::std::atomic<uint64_t>  sequence_;
    alignas(64) ::std::atomic<uint64_t>  publisher_cursor_;
    alignas(64) ::std::atomic<uint64_t>  consumer_cursor_;

    ::std::atomic<bool>      tombstoned;
    uint64_t               reader_rid;
    // Writers that have been handed the ring and not closed (openWriter).
    ::std::atomic<int>       writers_open{0};
    // Where the ring and its writers' frames stand, and go back to (release).
    MemoryArena*           arena_       = nullptr;
    long long              bytes_       = 0;
    void*                  frames_      = nullptr;
    long long              frame_bytes_ = 0;

    // THE BACK PRESSURE. An empty ring's reader sleeps on frame_bell until the
    // published position moves, a full ring's writers on room_bell until the
    // reader's does. The close rings both, and so does a raise for whoever's
    // context it is (ThreadPool::wait_word). One reader of two rings sleeps on one
    // bell (EventStream::start).
    alignas(64) RingBell     frame_bell_own;
    RingBell*                frame_bell = &frame_bell_own;
    alignas(64) RingBell     room_bell;

    static constexpr long long headerSize()
    {
        // Rounded to SLOT_ALIGN so that (mem + header_size) is slot-aligned.
        // PAGE_ALIGN is a multiple of SLOT_ALIGN (both powers of two), so an
        // allocation aligned to PAGE_ALIGN keeps that property.
        return (static_cast<long long>(sizeof(LMAXSequentialSharedPage))
                + SLOT_ALIGN - 1) & ~(SLOT_ALIGN - 1);
    }

private:
    static void* take(MemoryArena& arena, long long bytes, long long align)
    {
        void* mem = arena.tryAcquireFromFreeList(bytes, align);
        return mem ? mem : arena.allocateRaw(bytes, align);
    }
public:
    static LMAXSequentialSharedPage* allocate(
        MemoryArena& arena,
        uint64_t     reader_rid,
        long long    slot_count)
    {
        assert(slot_count > 0 && (slot_count & (slot_count - 1)) == 0);

        const long long header_size  = headerSize();
        const long long buffer_bytes = SLOT_SIZE * slot_count;
        const long long total        = header_size + buffer_bytes;

        void* mem = take(arena, total, PAGE_ALIGN);
        LMAXSequentialSharedPage* page = new (mem) LMAXSequentialSharedPage{};
        page->arena_              = &arena;
        page->bytes_              = total;

        page->buffer              = static_cast<char*>(mem) + header_size;
        page->slot_count_         = slot_count;
        page->index_mask_         = slot_count - 1;

        // ---------------------------------------------------------------
        // Construct every slot.
        //
        // Without this, the slot region is raw allocateRaw bytes: no
        // SequentialFrame and no LBuffer object exists there, so
        // frame->ready.load() and *dest = payload are both UB, and
        // tryAdvancePublisher reads frame->ready on slot 0 before anything
        // has ever been written to it.
        //
        // Fresh zeroed mmap pages cannot be assumed: with entity outer-shell
        // reclamation and the free-list, a ring can land on recycled
        // memory, where `ready` reads as garbage-true and the
        // `frame->sequence != next` lap guard is the only thing left
        // standing between that and a bad publish.
        //
        // Constructing LBuffer (not just the frame) also settles the
        // lifetime question in write(): LBuffer is trivially COPYABLE, but
        // its memset ctor makes it non-trivially-default-constructible, and
        // C++17 has no implicit object creation (P0593 is C++20). With the
        // object live, `*dest = payload` is an ordinary assignment.
        //
        // Side benefit for the SandboxGuard determinism goal: slot contents
        // become a function of the program rather than of whatever the arena
        // last held.
        // ---------------------------------------------------------------
        for (long long i = 0; i < slot_count; ++i)
        {
            char* slot = page->buffer + i * SLOT_SIZE;
            new (slot) SequentialFrame{};
            new (slot + sizeof(SequentialFrame)) LBuffer{};
        }

        page->sequence_.store(0, ::std::memory_order_relaxed);
        page->publisher_cursor_.store(UINT64_MAX, ::std::memory_order_relaxed);
        page->consumer_cursor_.store(0, ::std::memory_order_relaxed);

        page->tombstoned.store(false, ::std::memory_order_relaxed);
        page->reader_rid = reader_rid;
        page->producers_live.store(0, ::std::memory_order_relaxed);

        return page;
    }

    /*
     * One frame of the writers' own for each slot, from the arena the ring came
     * from. The reader copies a frame out of it after its writer has gone, so it
     * stands where the ring stands and not on the writer's entity.
     */
    template<typename Frame>
    void* makeFrames()
    {
        frame_bytes_ = static_cast<long long>(sizeof(Frame)) * slot_count_;
        frames_      = take(*arena_, frame_bytes_, PAGE_ALIGN);
        Frame* pool  = static_cast<Frame*>(frames_);
        for (long long i = 0; i < slot_count_; ++i) new (&pool[i]) Frame();
        return pool;
    }

    /*
     * GIVES THE RING AND ITS FRAMES BACK to their arena, for the next one of the
     * same size. For whoever opened it, once the reader has returned and the last
     * produce body has left: nothing may touch the page after.
     */
    static void release(LMAXSequentialSharedPage* page)
    {
        MemoryArena&    arena = *page->arena_;
        const long long bytes = page->bytes_;
        arena.releaseToFreeList(page->frames_, page->frame_bytes_, PAGE_ALIGN);
        page->~LMAXSequentialSharedPage();
        arena.releaseToFreeList(page, bytes, PAGE_ALIGN);
    }

    /*
     * A WRITE IS TWO STEPS, and a writer may take them apart.
     *
     * claim() gives this writer the next sequence, and with it everything
     * indexed by that sequence: the ring's slot, and slot (seq & index_mask_)
     * of any array of slot_count_ entries the writers keep beside the ring.
     * It succeeds only once the consumer is done with that slot's last use
     * (markConsumed), so what is there may be overwritten without a lock.
     * publish() hands the sequence to the consumer.
     *
     * EVERY CLAIM IS PUBLISHED. The consumer reads in order, so a sequence
     * claimed and then dropped stops the ring for every writer after it.
     * Whatever can refuse a write is asked before the claim, and nothing
     * between the two waits or fails.
     */
    uint64_t write(uint64_t writer_rid, const LBuffer& payload)
    {
        const uint64_t seq = claim();
        if (seq != UINT64_MAX) publish(seq, writer_rid, payload);
        return seq;
    }

    // The next sequence, or UINT64_MAX when the ring is full or closed.
    uint64_t claim()
    {
        // Refused, not asserted: a reader can close (tombstone) between a
        // writer's own check and this call. UINT64_MAX is what the writer's
        // retry loop already reads, and it rechecks the tombstone there.
        if (tombstoned.load(::std::memory_order_acquire)) return UINT64_MAX;

        uint64_t seq;
        uint64_t consumer;

        while (true)
        {
            seq      = sequence_.load(::std::memory_order_relaxed);
            consumer = consumer_cursor_.load(::std::memory_order_acquire);

            // As a sum: the reader may have passed the seq loaded above, and a
            // difference would wrap and read as full. The seq is only stale
            // then: the CAS below fails and the loop loads both again.
            if (seq >= consumer + static_cast<uint64_t>(slot_count_))
                return UINT64_MAX;

            if (sequence_.compare_exchange_weak(
                    seq,
                    seq + 1,
                    ::std::memory_order_acq_rel,
                    ::std::memory_order_relaxed))
            {
                return seq;
            }
        }
    }

    // `seq` is one this writer claimed and has not published.
    void publish(uint64_t seq, uint64_t writer_rid, const LBuffer& payload)
    {
        long long slot_index = static_cast<long long>(seq & index_mask_);
        char* slot = buffer + slot_index * SLOT_SIZE;

        SequentialFrame* frame = reinterpret_cast<SequentialFrame*>(slot);

        // Clear the ready flag FIRST, then fill the fields, then release.
        //
        // Writing frame->sequence and friends before re-clearing ready would
        // work only incidentally (markConsumed() has already cleared it),
        // and it would leave a window where the fields are new while the
        // flag has not been re-cleared, with the lap guard as the sole
        // defence. Clearing first makes the invariant structural:
        // ready==true implies every field below is visible.
        frame->ready.store(false, ::std::memory_order_relaxed);

        frame->sequence     = seq;
        frame->writer_rid   = writer_rid;
        frame->payload_size = static_cast<long long>(payload.written);

        LBuffer* dest = reinterpret_cast<LBuffer*>(slot + sizeof(SequentialFrame));
        copyPayload(dest, payload);

        frame->ready.store(true, ::std::memory_order_release);

        // STORE -> LOAD, and it must not reorder. Producers on adjacent
        // sequences are a Dekker pair: each stores its own ready, then reads
        // the other's (the higher one's fast path reads the lower frame, the
        // lower one's walk reads the higher). Release/acquire does not order a
        // store before a later load (x86's store buffer reorders exactly this,
        // ARM more freely), so both can miss each other and neither advances
        // publisher_cursor_ past the gap. A later write heals it; the last
        // write of a burst has none, and its frame is never consumed. With a
        // seq_cst fence on every producer, at least one of the pair sees the
        // other's frame and does the advance.
        ::std::atomic_thread_fence(::std::memory_order_seq_cst);

        tryAdvancePublisher(seq);
        ::std::atomic_thread_fence(::std::memory_order_seq_cst);   // RingBell
        frame_bell->ring();
    }

    // The ring closes behind its LAST writer. Each writer is opened before
    // any of them starts, so one that finishes early cannot be the last. A
    // writer nobody opened closes the ring at once.
    void openWriter() { writers_open.fetch_add(1, ::std::memory_order_relaxed); }
    void closeWriter()
    {
        // acq_rel: whoever closes the ring has every other writer's frames
        // behind it, so a consumer that sees the tombstone sees them too.
        if (writers_open.fetch_sub(1, ::std::memory_order_acq_rel) <= 1) tombstone();
    }

    const LBuffer* acquireRead(uint64_t expected_seq) const
    {
        uint64_t pub = publisher_cursor_.load(::std::memory_order_acquire);

        // NOTE: plain comparison, not isSequenceAhead(). Correct given the
        // UINT64_MAX sentinel is screened on the same line, and uint64 seq
        // wraparound is not a practical concern. isSequenceAhead() below is
        // currently unused — either route this through it or drop it.
        if (pub < expected_seq || pub == UINT64_MAX)
            return nullptr;

        long long slot_index = static_cast<long long>(expected_seq & index_mask_);
        const char* slot = buffer + slot_index * SLOT_SIZE;

        const SequentialFrame* frame =
            reinterpret_cast<const SequentialFrame*>(slot);

        if (frame->sequence != expected_seq)
            return nullptr;

        return reinterpret_cast<const LBuffer*>(slot + sizeof(SequentialFrame));
    }

    // Single-consumer. consumer_cursor_ is advanced by a bare store, so a
    // second attached consumer would clobber rather than contend — this is
    // MPSC by construction, and fails silently if that assumption breaks.
    void markConsumed(uint64_t seq)
    {
        long long slot_index = static_cast<long long>(seq & index_mask_);

        SequentialFrame* frame =
            reinterpret_cast<SequentialFrame*>(buffer + slot_index * SLOT_SIZE);

        frame->ready.store(false, ::std::memory_order_relaxed);

        consumer_cursor_.store(seq + 1, ::std::memory_order_release);
        ::std::atomic_thread_fence(::std::memory_order_seq_cst);   // RingBell
        room_bell.ring();
    }

    bool isFull() const
    {
        uint64_t seq      = sequence_.load(::std::memory_order_relaxed);
        uint64_t consumer = consumer_cursor_.load(::std::memory_order_acquire);

        return seq >= consumer + static_cast<uint64_t>(slot_count_);   // a sum, as in claim()
    }

    uint64_t frameCount() const
    {
        return sequence_.load(::std::memory_order_acquire);
    }

    uint64_t publishedUpTo() const
    {
        return publisher_cursor_.load(::std::memory_order_acquire);
    }

    void tombstone()
    {
        tombstoned.store(true, ::std::memory_order_release);
        ::std::atomic_thread_fence(::std::memory_order_seq_cst);   // RingBell
        frame_bell->ring();
        room_bell.ring();
    }

    // shutdown() and tombstone() are causally identical operations, so this
    // is only a forwarder, kept so existing call sites still compile;
    // collapse the call sites and delete it.
    void shutdown()
    {
        tombstone();
    }

    void reset()
    {
        assert(!tombstoned.load(::std::memory_order_relaxed));

        sequence_.store(0, ::std::memory_order_relaxed);
        publisher_cursor_.store(UINT64_MAX, ::std::memory_order_relaxed);
        consumer_cursor_.store(0, ::std::memory_order_relaxed);
    }

    // -----------------------------------------------------------------------
    // Spin strategies
    // -----------------------------------------------------------------------

    // Default: hardware hint, then fall back to the scheduler.
    static inline void relax(int& counter) noexcept
    {
        if (counter < ETCS_SPIN_HINT_LIMIT)
            ETCS_CPU_RELAX();
        else
            ::std::this_thread::yield();
        counter++;
    }

    static inline void busySpin(int& counter) noexcept
    {
        ETCS_CPU_RELAX();
        counter++;
    }

    // A writer whose claim was refused: asleep until a frame was read or the ring
    // closed. `retry` starts at 0 and is the caller's for the one wait.
    void awaitRoom(int& retry)
    {
        if (!LookAgain(retry))
            room_bell.sleep([this] { return !isFull() || tombstoned.load(::std::memory_order_acquire); });
    }

    // -----------------------------------------------------------------------
    // Sizing helpers
    // -----------------------------------------------------------------------

    static constexpr long long calculateRequiredMemory(long long slot_count)
    {
        return headerSize() + SLOT_SIZE * slot_count;
    }

    static constexpr long long roundUpToPowerOfTwo(long long v)
    {
        if (v <= 0) return 1;
        v--;
        v |= v >> 1;
        v |= v >> 2;
        v |= v >> 4;
        v |= v >> 8;
        v |= v >> 16;
        v |= v >> 32;
        v++;
        return v;
    }

    static constexpr uint64_t calculateBatchSize(uint64_t expected, uint64_t available)
    {
        return (available >= expected) ? (available - expected) : 0;
    }

    static constexpr bool isSequenceAhead(uint64_t seq_a, uint64_t seq_b)
    {
        return static_cast<int64_t>(seq_a - seq_b) > 0;
    }

private:

    // Width-aware payload copy.
    //
    // `*dest = payload` copies all N bytes of the LBuffer regardless of how
    // many are live. Two problems, both worse on a Pi 5 than on x86:
    //
    //   1. Bandwidth scales with capacity, not message size — even though
    //      frame->payload_size already records the real length.
    //   2. The bytes between `written` and N come along too. reset() only
    //      writes buf[0], so a producer that resets and refills with a short
    //      payload publishes the tail of its PREVIOUS message into shared
    //      memory. Under the marketplace model a third-party signed module
    //      and a core module can sit on opposite ends of the same ring, which
    //      makes that a cross-module read of data that was never payload.
    //      (Same reasoning as the comment on TBuffer::clear().)
    //
    // Residual bytes in the slot after this call are prior RING contents, not
    // prior PRODUCER contents — same trust domain as the ring itself.
    static inline void copyPayload(LBuffer* dest, const LBuffer& src) noexcept
    {
        const size_t n = src.written < LBuffer::bufsize ? src.written
                                                        : LBuffer::bufsize;
        ::std::memcpy(dest->buf, src.buf, n);
        if (n < LBuffer::bufsize) dest->buf[n] = '\0';

        dest->written     = n;
        dest->read_offset = src.read_offset <= n ? src.read_offset : n;
    }

    void tryAdvancePublisher(uint64_t my_seq)
    {
        // Fast path: if the cursor isn't immediately behind us,
        // we're not the blocker — bail and let whoever holds
        // the gap sequence do the sweep when they publish.
        uint64_t current = publisher_cursor_.load(::std::memory_order_acquire);

        if (current != my_seq && current + 1 != my_seq)
        {
            uint64_t next = current + 1;
            long long slot_index = static_cast<long long>(
                next & static_cast<uint64_t>(index_mask_));
            const SequentialFrame* frame = reinterpret_cast<const SequentialFrame*>(
                buffer + slot_index * SLOT_SIZE);

            if (!frame->ready.load(::std::memory_order_acquire) ||
                 frame->sequence != next)
                return; // gap still open, not our problem
        }

        // Walk forward from current as long as slots are ready.
        //
        // The happens-before chain here does hold on a weak memory model:
        // producer B's acquire-load of A's frame->ready synchronises with A's
        // release-store, and B's subsequent release-CAS on publisher_cursor_
        // gives the consumer transitive visibility of A's field writes. This
        // part is correct by construction, not by x86's TSO.
        while (true)
        {
            uint64_t cur  = publisher_cursor_.load(::std::memory_order_relaxed);
            uint64_t next = cur + 1;

            long long slot_index = static_cast<long long>(
                next & static_cast<uint64_t>(index_mask_));
            const SequentialFrame* frame = reinterpret_cast<const SequentialFrame*>(
                buffer + slot_index * SLOT_SIZE);

            if (!frame->ready.load(::std::memory_order_acquire))
                return; // gap — whoever fills this will advance past us

            if (frame->sequence != next)
                return; // lap guard

            if (!publisher_cursor_.compare_exchange_weak(
                    cur, next,
                    ::std::memory_order_release,
                    ::std::memory_order_relaxed))
                continue;

            // Advanced — keep walking. This is the sweep that covers all the
            // fast producers who published while we were the blocker.
        }
    }
}; 


inline constexpr long long LMAXSequentialSharedPage::PAGE_ALIGN =
    static_cast<long long>(alignof(LMAXSequentialSharedPage)) > SLOT_ALIGN
        ? static_cast<long long>(alignof(LMAXSequentialSharedPage))
        : SLOT_ALIGN;
static_assert(alignof(LMAXSequentialSharedPage) >= 64,
    "cacheline separation on the alignas(64) cursors requires 64-byte page alignment");
    
// uses compile time tuning parameters to auto allocate slot size
#include "../LMAXAutotuneParams.h"
#ifdef ETCS_AUTOTUNE_DEFS
inline LMAXSequentialSharedPage* allocateTunedRing(MemoryArena& arena, uint64_t rid, int producer_count)
{
    long long slots = producer_count > ETCS_RING_LARGE_THRESHOLD
        ? ETCS_RING_LARGE_SLOTS
        : ETCS_RING_SMALL_SLOTS;

    return LMAXSequentialSharedPage::allocate(arena, rid, slots);
}
#endif

} // namespace ETCS

#endif
