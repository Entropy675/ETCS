#include "../ETCS.h"
#include "../core/LMAXSequentialSharedPage.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <pthread.h>

// Memory order tester for the ring's LAST frame. A writer that finds a gap
// leaves the advance to whoever fills it, and any later write repairs an
// advance that nobody made. So an ordering fault between two writers shows only
// when nothing is written after them, and the testers that stream frames
// (LMAXTesterLoader, LMAXWrapperTesterLoader) step over it.
//
// Here every round is a whole burst: each writer publishes one frame and stops.
// Once all of them have returned from write(), every frame must be readable.
// That is an ordering claim and not a timing one: a writer's `done` is a release
// after its write, so a reader that acquired every `done` has every advance
// behind it. A frame it still cannot read is stranded, and no case waits on a
// clock to say so.
//
// Two shapes, since each reaches a fault the other can miss:
//
//   READER HELD   The reader looks only after the writers are done. Two writers
//                 on adjacent sequences each store their own ready and look at
//                 the other's; if both miss, nobody advances. This is what the
//                 seq_cst fence ahead of tryAdvancePublisher is for.
//
//   READER LIVE   The reader consumes each frame as it appears. Writer A moves
//                 publisher_cursor_ over frame n and looks at n+1; writer B
//                 stores n+1 and reads the cursor. If A's look goes ahead of its
//                 move, A misses n+1 and B reads the old cursor. B then looks at
//                 n, and while n is ready it does the advance itself. Only a
//                 reader that has consumed n by then, and cleared its ready,
//                 leaves B with a gap that is not there. Held, it cannot happen.
//
// A pass is evidence and not proof: it depends on the processor and on which
// instructions the compiler chose. On aarch64 an acquire load is ldar by
// default, which stays behind an earlier release, and ldapr with a -mcpu that
// has it (cortex-a76), which need not. Build with that to test the weaker one.
//
// Each case also checks that a ring with room refuses no write and is never
// called full: a round's frames are far fewer than the ring's slots.
//
//   Run_LMAXLastFrameTesterLoader [rounds per case]

// ── helpers ──────────────────────────────────────────────────────────────────

static int s_passed = 0;
static int s_failed = 0;

#define TEST(name, expr) \
    do { \
        if (expr) { \
            std::cout << "  [PASS] " << name << "\n"; \
            ++s_passed; \
        } else { \
            std::cout << "  [FAIL] " << name << "\n"; \
            ++s_failed; \
        } \
    } while(0)

static void section(const std::string& name)
{
    std::cout << "\n=== " << name << " ===\n";
}

using Ring = ETCS::LMAXSequentialSharedPage;

static int core_count()
{
    int n = static_cast<int>(std::thread::hardware_concurrency());
    return n > 0 ? n : 1;
}

static void pin_thread(int core_id)
{
#ifdef _WIN32
    if (core_id < 64) SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << core_id);
#else
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#endif
}

// Spins while every thread has a core of its own: a yield would cost the
// writers the common start the race needs. Gives the core up otherwise.
struct Spin
{
    bool own_core;
    int  count = 0;
    explicit Spin(bool own) : own_core(own) {}
    void operator()()
    {
        if (own_core) Ring::busySpin(count);
        else          Ring::relax(count);
    }
};

// Shifts the writers against each other, so the rounds cover many offsets.
struct Jitter
{
    uint32_t state;
    void operator()()
    {
        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        int unused = 0;
        // Half the rounds start together, the rest up to 63 hints apart.
        for (uint32_t n = (state & 64) ? (state & 63) : 0; n; --n) Ring::busySpin(unused);
    }
};

struct alignas(64) Flag { std::atomic<uint64_t> value{0}; };

struct Tally
{
    uint64_t rounds    = 0;
    uint64_t frames    = 0;
    uint64_t stranded  = 0;   // rounds that ended with a frame nobody published
    uint64_t repaired  = 0;   // of those, freed by one more write
    uint64_t wrong     = 0;   // frames that did not hold what was written
    uint64_t first_bad = 0;   // the first stranded round
    uint64_t refused   = 0;   // writes a ring with room turned away, and took again
    uint64_t full      = 0;   // times isFull() said so of a ring with room
};

// ── the rounds ───────────────────────────────────────────────────────────────

static Tally run_rounds(ETCS::MemoryArena& arena, int writers, bool live, uint64_t rounds)
{
    Ring*      ring     = Ring::allocate(arena, 1, 64);
    const bool own_core = core_count() > writers;

    Flag                    go;
    std::unique_ptr<Flag[]> done(new Flag[writers]);
    std::unique_ptr<Flag[]> refused(new Flag[writers]);
    std::unique_ptr<Flag[]> full(new Flag[writers]);
    std::atomic<bool>       stop{false};

    std::vector<std::thread> threads;
    for (int w = 0; w < writers; ++w)
        threads.emplace_back([&, w] {
            if (own_core) pin_thread(w + 1);
            Jitter jitter{0x9E3779B9u * static_cast<uint32_t>(w + 1)};
            for (uint64_t round = 1;; ++round)
            {
                Spin spin(own_core);
                while (go.value.load(std::memory_order_acquire) < round) spin();
                if (stop.load(std::memory_order_relaxed)) return;
                ETCS::LBuffer b; b << w;
                jitter();
                // The ring always has room: it is empty when a round starts, and
                // holds more than one round's frames. So a refusal is a fault of its
                // own, counted, and the write is asked again so that it does not
                // pass for a stranded frame.
                while (ring->write(static_cast<uint64_t>(w + 1), b) == UINT64_MAX)
                    refused[w].value.fetch_add(1, std::memory_order_relaxed);
                // awaitRoom() sleeps on this, so it has the same ring to judge.
                if (ring->isFull()) full[w].value.fetch_add(1, std::memory_order_relaxed);
                done[w].value.store(round, std::memory_order_release);
            }
        });

    // The reader is a thread of its own, so that its pin leaves with it.
    Tally t;
    std::thread reader([&] {
        if (own_core) pin_thread(0);
        uint64_t next = 0;
        uint32_t seen = 0;   // the writers whose frame came this round

        auto all_done = [&](uint64_t round) {
            for (int w = 0; w < writers; ++w)
                if (done[w].value.load(std::memory_order_acquire) < round) return false;
            return true;
        };
        // One frame, if the ring shows it.
        auto take = [&] {
            const ETCS::LBuffer* r = ring->acquireRead(next);
            if (!r) return false;
            const int w = r->buf[0] - '0';
            if (w < 0 || w >= writers || (seen & (1u << w))) ++t.wrong;
            else seen |= 1u << w;
            ring->markConsumed(next++);
            ++t.frames;
            return true;
        };

        for (uint64_t round = 1; round <= rounds; ++round)
        {
            const uint64_t end = next + static_cast<uint64_t>(writers);
            seen = 0;
            go.value.store(round, std::memory_order_release);

            Spin spin(own_core);
            bool settled = false;                // every writer is done
            while (next != end)
            {
                if ((live || settled) && take()) continue;
                if (settled) break;              // looked after the last writer was done
                settled = all_done(round);
                if (!settled) spin();
            }
            ++t.rounds;

            if (next != end)
            {
                if (t.stranded++ == 0) t.first_bad = round;
                // Every writer is done, so this write is alone: the later one
                // that the end of a burst lacks.
                ETCS::LBuffer b; b << 0;
                ring->write(1, b);
                while (next != end && take()) {}
                if (next != end || !ring->acquireRead(next)) break;   // stuck for good
                ring->markConsumed(next++);
                ++t.repaired;
            }
            // The next round starts from an empty ring that nobody is writing.
            Spin leave(own_core);
            while (!all_done(round)) leave();
        }
        stop.store(true, std::memory_order_relaxed);
        go.value.store(UINT64_MAX, std::memory_order_release);
    });

    reader.join();
    for (auto& th : threads) th.join();
    for (int w = 0; w < writers; ++w)
    {
        t.refused += refused[w].value.load(std::memory_order_relaxed);
        t.full    += full[w].value.load(std::memory_order_relaxed);
    }
    return t;
}

// ── cases ────────────────────────────────────────────────────────────────────

// The verdict itself: a frame behind one that was claimed and not published is
// not readable, though its own write returned, and is once the gap is filled.
static void test_verdict(ETCS::MemoryArena& arena)
{
    section("A stranded frame is seen as one");
    Ring* ring = Ring::allocate(arena, 1, 64);
    ETCS::LBuffer b; b << 1;
    const uint64_t gap  = ring->claim();
    const uint64_t last = ring->write(2, b);
    TEST("a frame behind a gap is not readable after its write returned",
         last == gap + 1 && !ring->acquireRead(gap) && !ring->acquireRead(last));
    ring->publish(gap, 1, b);
    TEST("both are readable once the gap is published",
         ring->acquireRead(gap) && ring->acquireRead(last));
}

static void test_last_frame(ETCS::MemoryArena& arena, int writers, bool live, uint64_t rounds)
{
    const std::string name = std::to_string(writers) + " writers, reader " + (live ? "live" : "held");
    section(name);
    if (core_count() <= writers)
        std::cout << "  " << core_count() << " cores for " << writers + 1
                  << " threads: they take turns, so this says little about ordering\n";

    const Tally t = run_rounds(arena, writers, live, rounds);

    std::cout << "  rounds: " << t.rounds << "  frames: " << t.frames
              << "  stranded: " << t.stranded;
    if (t.stranded)
        std::cout << "  (first in round " << t.first_bad << ", " << t.repaired
                  << " freed by one more write)";
    std::cout << "\n";
    TEST(name + ": every frame is readable once its writers are done",
         t.stranded == 0 && t.rounds == rounds);
    TEST(name + ": each writer's frame arrives once, as written", t.wrong == 0);
    if (t.refused) std::cout << "  refused: " << t.refused << "\n";
    TEST(name + ": a ring with room refuses no write", t.refused == 0);
    if (t.full) std::cout << "  called full: " << t.full << "\n";
    TEST(name + ": a ring with room is never called full", t.full == 0);
}

int main(int argc, char* argv[])
{
    uint64_t rounds = 5000000;
    if (argc >= 2)
    {
        const long long n = std::atoll(argv[1]);
        if (n <= 0) { std::cerr << "usage: " << argv[0] << " [rounds per case]\n"; return 2; }
        rounds = static_cast<uint64_t>(n);
    }

    WIRE_CONTEXT();

    ETCS::MemoryArena& arena = ETCS::MemoryArena::getInstance();
    std::cout << "LMAXSequentialSharedPage last frame test suite\n";
    std::cout << "cores: " << core_count() << "  rounds per case: " << rounds << "\n";
#if defined(__aarch64__)
  #if defined(__ARM_FEATURE_RCPC)
    std::cout << "acquire loads: this build may use ldapr\n";
  #else
    std::cout << "acquire loads: ldar only (-mcpu=cortex-a76 tests ldapr)\n";
  #endif
#endif

    test_verdict(arena);
    test_last_frame(arena, 2, false, rounds);
    test_last_frame(arena, 2, true,  rounds);
    test_last_frame(arena, 3, false, rounds);
    test_last_frame(arena, 3, true,  rounds);

    std::cout << "\n────────────────────────────────────\n";
    std::cout << "passed: " << s_passed << "\n";
    std::cout << "failed: " << s_failed << "\n";
    return s_failed == 0 ? 0 : 1;
}
