#undef ETCS_PRODUCTION_BUILD
#include "../ETCS.h"
#include "../core/SharedPage.h"
#include "../core/LMAXSequentialSharedPage.h"
#include "../core/MirrorBuffer.h"
#if defined(__linux__)
#include <sys/resource.h>
#endif
#include <array>
#include <future>
#include <thread>
#include <atomic>
#include <iostream>
#include <string>
#include <cstring>
#include <csignal>
#include <functional>
#include <deque>
#include <vector>
#ifndef _WIN32
#include <poll.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#endif
#include <unistd.h>

// MirrorBuffer pair tester. LMAXTesterLoader drives the ring itself and
// LMAXWrapperTesterLoader the EventStream wrapper over it; neither builds a
// MirrorBuffer pair, and nothing in the tree calls the typed
// call<ProducerTag, ConsumerTag> that does. Each case below collapses one
// fact the LMAX pair has to hold.
//
// Pairs are built the way the typed call builds them: makePair with an owner
// Entity, whose arena the scratch pool comes from. The cases on the pool's
// frames also cross both halves through pack and unpack, as the trampolines
// do, since the pool's address and what its frames are travel that way.
// Threads stand in for the produce body the trampoline enqueues on the module
// pool. No case waits on a clock: every hand-off is a flag the other side
// sets.

// ── helpers ──────────────────────────────────────────────────────────────────

static int s_passed = 0;
static int s_failed = 0;

#define TEST(name, expr) \
    do { \
        if (expr) { \
            std::cout << "  [PASS] " name "\n"; \
            ++s_passed; \
        } else { \
            std::cout << "  [FAIL] " name "\n"; \
            ++s_failed; \
        } \
    } while(0)

static void section(const char* name)
{
    std::cout << "\n=== " << name << " ===\n";
}

// The pair's owner. Its arena holds the ring and the pool; its typed children
// are what buildWrapManifest walks for wrap stages, and it starts with none.
struct PairOwner : virtual public ETCS::Entity { WIRE_TYPE_IDENTITY(PairOwner); };

static constexpr long long SLOTS = 64;   // what Entity::openRing gives a stream call

struct LmaxPair
{
    ETCS::LMAXSequentialSharedPage* page = nullptr;
    ETCS::MirrorBuffer producer;
    ETCS::MirrorBuffer consumer;

    LmaxPair(PairOwner& owner, ETCS::SignalContext ctx = {})
        : producer(ETCS::Buffer(""), ctx), consumer(ETCS::Buffer(""), ctx)
    {
        page = ETCS::LMAXSequentialSharedPage::allocate(owner.getArena(), 2, SLOTS);
        ETCS::MirrorBuffer::makePair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(
            producer, consumer, page, /*writer*/ 1, /*reader*/ 2, &owner);
    }
    ~LmaxPair()
    {
        ETCS::MirrorBuffer::teardownPair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(
            producer, consumer, page);
    }
};

static std::string text(const ETCS::Buffer& b)
{
    return std::string(b.buf, b.written);
}

// ── 1. the producer's Buffer is not what the ring points at ─────────────────
//
// The ring carries a pointer, and the produce body runs on a pool thread, so
// it may reuse its Buffer before the consumer has read. One Buffer, rewritten
// for every frame before any is read: each frame must still arrive as it was
// written.

static void test_producer_buffer_reuse(PairOwner& owner)
{
    section("Producer reuses its Buffer before the consumer reads");
    LmaxPair p(owner);

    constexpr int N = 32;
    ETCS::Buffer frame;
    bool all_written = true;
    for (int i = 0; i < N; ++i)
    {
        frame.reset();
        std::string s = "frame " + std::to_string(i);
        frame.writeRaw(s.data(), s.size());
        all_written &= p.producer.writeRaw(frame);
    }
    // Scribble over it once more, as a body that moved on would.
    frame.reset();
    frame.writeRaw("gone", 4);

    bool all_intact = true;
    for (int i = 0; i < N; ++i)
    {
        ETCS::Buffer got;
        if (!p.consumer.readRaw(got) || text(got) != "frame " + std::to_string(i))
            all_intact = false;
    }
    TEST("every write accepted", all_written);
    TEST("every frame arrives as written, in order", all_intact);
}

// ── 2. awaitProducers holds the frame until the body has left ───────────────
//
// The frame's wait for its produce body (wait_for_producer, Entity::call):
// closeRead, then awaitProducers. The ring carries the count on LMAX.

static void test_await_producers(PairOwner& owner)
{
    section("awaitProducers blocks until the produce body leaves");
    LmaxPair p(owner);

    std::atomic<bool> body_entered{false};
    std::atomic<bool> release{false};
    std::atomic<bool> awaited{false};
    std::atomic<bool> woke_early{false};

    // Entered on the caller's side, as the trampoline does before enqueueing,
    // so the count is up before anyone can wait on it.
    ETCS::ProducerLiveness* token = p.producer.producerEnter();
    TEST("producerEnter finds the LMAX page", token != nullptr);
    TEST("producerBusy once entered", p.producer.producerBusy());

    std::thread body([&] {
        ETCS::ProducerLiveGuard live(token);
        body_entered.store(true);
        while (!release.load()) std::this_thread::yield();
    });
    while (!body_entered.load()) std::this_thread::yield();

    // The body cannot leave before `release`, so a frame that wakes while
    // `release` is still false woke with the body inside. Read on the frame's
    // own thread, as it returns: an ordering, not a race.
    std::atomic<bool> calling{false};
    std::thread frame([&] {
        calling.store(true);
        p.consumer.awaitProducers();
        woke_early.store(!release.load());
        awaited.store(true);
    });

    // Give a frame that does NOT block room to show it: hold the body until
    // the frame thread is at the call, then for a run of yields. A count, not
    // a clock -- a correct frame stays blocked however long this is, so the
    // length only decides how surely a broken one is caught.
    while (!calling.load()) std::this_thread::yield();
    for (int i = 0; i < 100000 && !awaited.load(); ++i) std::this_thread::yield();
    release.store(true);
    body.join();
    frame.join();
    TEST("frame did not wake while the body was inside", !woke_early.load());
    TEST("frame woken once the body left", awaited.load());
    TEST("producerBusy false after", !p.producer.producerBusy());
}

// ── 3. closeRead ends a producer stuck on a full ring ───────────────────────
//
// A full ring only drains when its reader reads. A reader that is gone never
// will, so closeRead tombstones the ring and the stuck write returns false.
// If it did not, this case would not fail: it would not return.

static void test_close_read_frees_full_ring(PairOwner& owner)
{
    section("closeRead ends a producer stuck on a full ring");
    LmaxPair p(owner);

    ETCS::Buffer frame;
    frame.writeRaw("x", 1);
    bool filled = true;
    for (long long i = 0; i < SLOTS; ++i) filled &= p.producer.writeRaw(frame);
    TEST("ring filled to its slot count", filled);

    std::atomic<bool> started{false};
    std::atomic<int>  result{-1};
    std::thread body([&] {
        started.store(true);
        result.store(p.producer.writeRaw(frame) ? 1 : 0);
    });
    while (!started.load()) std::this_thread::yield();

    p.consumer.closeRead();
    body.join();
    TEST("stuck write returns false after closeRead", result.load() == 0);
    TEST("a later write is refused too", !p.producer.writeRaw(frame));
}

// ── 4. a tombstoned ring refuses a write ────────────────────────────────────
//
// writeRaw checks the tombstone before calling write(), and one can land
// between the two, so write() has to refuse it itself.

static void test_write_on_tombstone(PairOwner& owner)
{
    section("write() on a tombstoned ring refuses");
    auto* ring = ETCS::LMAXSequentialSharedPage::allocate(owner.getArena(), 1, 8);
    ring->tombstone();
    ETCS::LBuffer b("after tombstone");
    TEST("write returns UINT64_MAX", ring->write(1, b) == UINT64_MAX);
}

// ── 5. teardown raises nothing on the caller's context ──────────────────────
//
// The pair's halves hold the ctx the call was given, so a raise at teardown
// would signal whoever made the call.

static void test_teardown_raises_nothing(PairOwner& owner)
{
    section("Teardown leaves the caller's context alone");
    ETCS::SignalFlag interrupt{0};
    ETCS::SignalContext ctx;
    ctx.interrupt = &interrupt;
    {
        LmaxPair p(owner, ctx);
        ETCS::Buffer frame;
        frame.writeRaw("y", 1);
        p.producer.writeRaw(frame);
        ETCS::Buffer got;
        p.consumer.readRaw(got);
    }
    TEST("caller's interrupt flag untouched", interrupt.load() == 0);
}

// ── 6. a drop looks the same on every strategy ──────────────────────────────
//
// One pair, three transports: Pipe (fd pair), LMAX (ring), Socket (a remote
// half on each end of a 127.0.0.1 TCP connection, as two runtimes hold it).
// The far end going away has to read identically whichever one carries the
// stream:
//   reader gone -> the producer's writes return false; the process lives
//                  (SIGPIPE is left at its default here, which kills).
//   writer gone -> the consumer reads every frame written before the drop,
//                  then readRaw returns false.
// A stream body only sees writeRaw/readRaw, so these two facts are all it
// can depend on, and they must not change with the strategy under it.

struct PipePair
{
    ETCS::SharedPage* page;
    ETCS::MirrorBuffer producer{ETCS::Buffer(""), {}}, consumer{ETCS::Buffer(""), {}};
    PipePair(PairOwner& owner)
    {
        page = ETCS::SharedPage::allocate(owner.getArena(), 2);
        ETCS::MirrorBuffer::makePair<ETCS::StrategyPipe, ETCS::SharedPage>(producer, consumer, page, 1, 2);
    }
    ~PipePair() { ETCS::MirrorBuffer::teardownPair<ETCS::StrategyPipe, ETCS::SharedPage>(producer, consumer, page); }
};

// Two remote halves over one loopback TCP connection: what callRemote and
// serveRemoteStream build, without the offer. Not on Windows, where a socket is
// no descriptor (fdio, core/MirrorBuffer.h).
#ifndef _WIN32
struct SocketPair
{
    ETCS::SharedPage *pp, *cp;
    ETCS::MirrorBuffer producer{ETCS::Buffer(""), {}}, consumer{ETCS::Buffer(""), {}};
    bool ok = false;
    SocketPair(PairOwner& owner)
    {
        int l = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        if (::bind(l, (sockaddr*)&a, sizeof(a)) || ::listen(l, 1) || ::getsockname(l, (sockaddr*)&a, &len)) return;
        int w = ::socket(AF_INET, SOCK_STREAM, 0);
        if (::connect(w, (sockaddr*)&a, sizeof(a))) return;
        int r = ::accept(l, nullptr, nullptr);
        ::close(l);
        pp = ETCS::SharedPage::allocate(owner.getArena(), 2);
        cp = ETCS::SharedPage::allocate(owner.getArena(), 2);
        ETCS::MirrorBuffer::makeRemoteHalf(producer, true,  pp, w, 1, 2, nullptr);
        ETCS::MirrorBuffer::makeRemoteHalf(consumer, false, cp, r, 1, 2, nullptr);
        ok = true;
    }
    ~SocketPair()
    {
        if (!ok) return;
        ETCS::MirrorBuffer::teardownRemoteHalf(producer, pp);
        ETCS::MirrorBuffer::teardownRemoteHalf(consumer, cp);
    }
};
#endif

// Reader gone: one frame read first (the pair worked), then the producer
// writes until refused. The bound is far past any kernel buffer or ring, so
// running out of it means the drop was never seen.
static void reader_drop(const char* name, ETCS::MirrorBuffer& prod, ETCS::MirrorBuffer& cons)
{
    ETCS::Buffer frame;
    std::string payload(200, 'r');   // a Buffer holds MAX_TAG_BUFFER_SIZE (255)
    frame.writeRaw(payload.data(), payload.size());
    bool first = prod.writeRaw(frame);
    ETCS::Buffer got;
    const bool read1 = cons.readRaw(got) && text(got) == payload;
    cons.closeRead();
    long long n = 0;
    bool refused = false;
    for (; n < (1 << 17); ++n) if (!prod.writeRaw(frame)) { refused = true; break; }
    std::string label = std::string(name) + ": reader gone -> writes refused, process alive";
    std::cout << "    (" << name << " refused after " << n << " more frames)\n";
    TEST("frame read before the drop", first && read1);
    if (refused) { std::cout << "  [PASS] " << label << "\n"; ++s_passed; }
    else         { std::cout << "  [FAIL] " << label << "\n"; ++s_failed; }
}

// Writer gone: three frames, closeWrite, then all three arrive and the next
// read ends the stream.
static void writer_drop(const char* name, ETCS::MirrorBuffer& prod, ETCS::MirrorBuffer& cons)
{
    bool wrote = true;
    for (int i = 0; i < 3; ++i)
    {
        ETCS::Buffer f;
        std::string t = "w" + std::to_string(i);
        f.writeRaw(t.data(), t.size());
        wrote &= prod.writeRaw(f);
    }
    prod.closeWrite();
    std::string seen;
    int count = 0;
    ETCS::Buffer got;
    while (count < 4 && cons.readRaw(got)) { seen += text(got); ++count; got = ETCS::Buffer(); }
    const bool ok = wrote && count == 3 && seen == "w0w1w2";
    std::string label = std::string(name) + ": writer gone -> earlier frames read, then end";
    if (ok) { std::cout << "  [PASS] " << label << "\n"; ++s_passed; }
    else    { std::cout << "  [FAIL] " << label << " (" << count << " read: " << seen << ")\n"; ++s_failed; }
}

static void test_identical_drop(PairOwner& owner)
{
    section("A drop reads the same on Pipe, LMAX and Socket");
    { PipePair p(owner);   reader_drop("Pipe",   p.producer, p.consumer); }
    { LmaxPair p(owner);   reader_drop("LMAX",   p.producer, p.consumer); }
#ifndef _WIN32
    { SocketPair p(owner); TEST("loopback connection up", p.ok);
      if (p.ok) reader_drop("Socket", p.producer, p.consumer); }
#endif
    { PipePair p(owner);   writer_drop("Pipe",   p.producer, p.consumer); }
    { LmaxPair p(owner);   writer_drop("LMAX",   p.producer, p.consumer); }
#ifndef _WIN32
    { SocketPair p(owner); if (p.ok) writer_drop("Socket", p.producer, p.consumer); }
#endif
}

// ── the pool's frames: what the cases below share ───────────────────────────
//
// A stage that grows every frame eightfold, so a full Buffer leaves as 2048
// bytes. Unwrap wants all eight copies of every byte to agree, so a frame cut
// short, or written into by its neighbour, is refused rather than delivered.

static constexpr size_t GROWTH = 8;
static constexpr const char* HOST = "MirrorBufferTester";

class GrowSkin : public WrapperBase<GrowSkin>
{
public:
    WIRE_TYPE_IDENTITY(GrowSkin)

    bool OpenConcrete(const ETCS::Buffer&) override { m_open = true;  return true; }
    bool CloseConcrete() override                   { m_open = false; return true; }
    bool IsOpenConcrete() const override            { return m_open; }
    ETCS::WireScope ScopeConcrete() const override  { return ETCS::WireScope::All; }
    void CloseConcrete(ETCS::MBuffer&, ETCS::SignalContext) override {}

    bool WrapConcrete(ETCS::MBuffer& io, ETCS::SignalContext) override
    {
        ETCS::MBuffer out;
        for (size_t i = 0; i < io.written; ++i)
        {
            char copies[GROWTH];
            std::memset(copies, io.buf[i], GROWTH);
            if (!out.writeRaw(copies, GROWTH)) return false;
        }
        io = out;
        return true;
    }
    bool UnwrapConcrete(ETCS::MBuffer& io, ETCS::SignalContext) override
    {
        if (io.written % GROWTH) return false;
        ETCS::MBuffer out;
        for (size_t i = 0; i < io.written; i += GROWTH)
        {
            for (size_t c = 1; c < GROWTH; ++c)
                if (io.buf[i + c] != io.buf[i]) return false;
            out.writeRaw(&io.buf[i], 1);
        }
        io = out;
        return true;
    }
private:
    bool m_open = true;
};

static ETCS::Entity* make_grow_skin(ETCS::Buffer&)
{
    return ETCS::MemoryArena::getInstance().allocate<GrowSkin>();
}

// The consume half makes its own copy of each stage the manifest names, by
// "module:tag" (resolveWrapChain). No module here provides a Wrapper, so this
// image stands in for one: a registry row whose catalog makes a GrowSkin.
// Written before anything is loaded, so the ordering thread is not reading.
static void host_grow_skin()
{
    auto& arena  = ETCS::MemoryArena::getInstance();
    auto* module = arena.allocate<ETCS::Module>(std::string(HOST));
    module->module_arena = &arena;
    module->type_catalog = arena.allocate<std::unordered_map<std::string, ETCS::ModuleBundle>>();
    module->type_catalog->emplace("GrowSkin",
        ETCS::ModuleBundle{"GrowSkin", module, 1, &make_grow_skin, nullptr, nullptr, {}, {}, {}});
    ETCS::getLoader().stream.module_registry[HOST] = module;
}

// A stage on `owner`, naming the row above as where it came from: what a
// module's own type gets from the loader when it is attached.
static void attach_stage(PairOwner& owner)
{
    owner.addTag<GrowSkin>()->setModuleSource("GrowSkin", HOST);
}

// Both halves of a pair as the two stream bodies hold them: unpacked from what
// the call's own halves packed. `between` runs after the call packed and
// before either side unpacks.
struct CrossedPair
{
    LmaxPair           call;
    ETCS::MirrorBuffer producer, consumer;
    bool               ok = false;

    template<typename Between>
    CrossedPair(PairOwner& owner, Between&& between) : call(owner)
    {
        ETCS::MBuffer to_producer, to_consumer;
        call.producer.packProducer(to_producer);
        call.consumer.packConsumer(to_consumer);
        between();
        const bool p = producer.unpack(to_producer, &owner);
        const bool c = consumer.unpack(to_consumer, &owner);
        ok = p && c;
    }
    explicit CrossedPair(PairOwner& owner) : CrossedPair(owner, []{}) {}

    // Where the ring says frame `seq` is. Read off the ring, not asked of the
    // pair, so it is the address the consumer will follow.
    const char* frameAt(uint64_t seq) const
    {
        const ETCS::LBuffer* slot = call.page->acquireRead(seq);
        const char* at = nullptr;
        if (slot) std::memcpy(&at, slot->buf, sizeof(at));
        return at;
    }
};

// A full Buffer, every byte a function of the frame it belongs to.
static ETCS::Buffer full_frame(uint64_t n)
{
    ETCS::Buffer b;
    for (size_t i = 0; i < ETCS::Buffer::bufsize; ++i)
    {
        const char c = static_cast<char>((n * 31 + i) & 0xff);
        b.writeRaw(&c, 1);
    }
    return b;
}

static void check(const char* pair, const std::string& what, bool good)
{
    std::cout << (good ? "  [PASS] " : "  [FAIL] ") << pair << ": " << what << "\n";
    ++(good ? s_passed : s_failed);
}

// ── 7. a frame is as wide as the pair needs ─────────────────────────────────
//
// The pool is one frame per ring slot. A pair with a stage reserves an MBuffer
// each, since the stage may grow the payload; a pair with none reserves a
// Buffer each. The spacing of a whole lap's addresses is the frame's size.

static void test_frame_size(const char* name, PairOwner& owner, size_t want)
{
    CrossedPair p(owner);
    check(name, "both halves unpacked", p.ok);
    if (!p.ok) return;
    ETCS::Buffer b("x");
    bool wrote = true;
    for (long long i = 0; i < SLOTS; ++i) wrote &= p.producer.writeRaw(b);
    bool spaced = wrote;
    for (long long i = 0; spaced && i < SLOTS; ++i)
        spaced = p.frameAt(i) == p.frameAt(0) + i * static_cast<long long>(want);
    std::cout << "    (" << name << ": " << SLOTS << " frames of " << want << " bytes, "
              << SLOTS * static_cast<long long>(want) << " in all)\n";
    check(name, "one lap of frames, each that size", spaced);
}

// ── 8. a whole lap of the largest payload arrives as written ────────────────
//
// Every slot full to the last byte of a Buffer before any is read, so a frame
// that ran past its slot would show in its neighbour. With the stage on, each
// is 2048 bytes in the pool, eight times what a Buffer holds.

static void test_full_lap(const char* name, PairOwner& owner, size_t in_pool)
{
    CrossedPair p(owner);
    if (!p.ok) { check(name, "both halves unpacked", false); return; }
    bool wrote = true;
    for (long long i = 0; i < SLOTS; ++i) wrote &= p.producer.writeRaw(full_frame(i));
    check(name, "a lap of 256-byte payloads accepted", wrote);

    // `written` follows the bytes in a Buffer and in an MBuffer alike.
    const char* first = p.frameAt(0);
    size_t held = 0;
    if (first) held = in_pool > ETCS::Buffer::bufsize
        ? reinterpret_cast<const ETCS::MBuffer*>(first)->written
        : reinterpret_cast<const ETCS::Buffer*>(first)->written;
    check(name, std::to_string(in_pool) + " bytes each in the pool", held == in_pool);

    bool whole = wrote;
    for (long long i = 0; whole && i < SLOTS; ++i)
    {
        ETCS::Buffer got;
        whole = p.consumer.readRaw(got) && got == full_frame(i);
    }
    check(name, "every one arrives whole", whole);
}

// ── 9. a slot is not reused while its frame is unread ───────────────────────
//
// The pool is indexed by the ring's own sequence, so with the ring full the
// next write's slot is the oldest unread frame's. The reader here waits for a
// full ring before every read and gives the writer room to be inside its next
// write, so a write that copied before there was room is caught each time. A
// correct pair passes however the two are scheduled.

static void test_slot_reuse(const char* name, PairOwner& owner)
{
    static constexpr uint64_t FRAMES = SLOTS * 3 + 7;
    CrossedPair p(owner);
    if (!p.ok) { check(name, "both halves unpacked", false); return; }

    std::atomic<uint64_t> written{0};
    std::atomic<bool>     refused{false};
    std::thread body([&] {
        for (uint64_t i = 0; i < FRAMES; ++i)
        {
            if (!p.producer.writeRaw(full_frame(i))) { refused.store(true); break; }
            written.store(i + 1);
        }
        p.producer.closeWrite();
    });
    uint64_t wrong = 0;
    for (uint64_t i = 0; i < FRAMES; ++i)
    {
        const uint64_t lap = std::min<uint64_t>(i + SLOTS, FRAMES);
        while (written.load() < lap && !refused.load()) std::this_thread::yield();
        for (int y = 0; y < 2000 && written.load() == lap; ++y) std::this_thread::yield();
        ETCS::Buffer got;
        if (!p.consumer.readRaw(got)) { wrong = FRAMES; break; }
        if (got != full_frame(i)) ++wrong;
    }
    p.consumer.closeRead();
    body.join();
    if (wrong) std::cout << "    (" << name << ": " << wrong << " of " << FRAMES << " frames wrong)\n";
    check(name, "three laps with the writer always a full ring ahead", wrong == 0 && !refused.load());
}

// The same reuse with nobody held back: both sides run flat out.
static void test_free_running(const char* name, PairOwner& owner)
{
    static constexpr uint64_t FRAMES = 20000;
    CrossedPair p(owner);
    if (!p.ok) { check(name, "both halves unpacked", false); return; }
    std::thread body([&] {
        for (uint64_t i = 0; i < FRAMES; ++i) if (!p.producer.writeRaw(full_frame(i))) break;
        p.producer.closeWrite();
    });
    uint64_t n = 0, wrong = 0;
    ETCS::Buffer got;
    while (p.consumer.readRaw(got)) { if (got != full_frame(n)) ++wrong; ++n; }
    p.consumer.closeRead();
    body.join();
    check(name, "20000 frames flat out, all in order", n == FRAMES && wrong == 0);
}

// ── 10. a close does not outrun the frames before it ────────────────────────
//
// A short run of frames, then the close, at a reader that keeps the ring empty.
// The last frame and the close can both land between the reader finding nothing
// and the reader asking whether the ring is closed. That gap is a few
// instructions wide, so this runs a stream of that shape many times.

static void test_close_after_last_frame(PairOwner& owner)
{
    static constexpr int      STREAMS = 3000;
    static constexpr uint64_t FRAMES  = 12;
    std::atomic<CrossedPair*> turn{nullptr};
    std::atomic<int>          ended{0};      // streams the writer is through with
    std::atomic<bool>         done{false};
    std::thread body([&] {
        while (!done.load())
        {
            CrossedPair* p = turn.exchange(nullptr);
            if (!p) { std::this_thread::yield(); continue; }
            ETCS::Buffer b("x");
            for (uint64_t i = 0; i < FRAMES; ++i) p->producer.writeRaw(b);
            p->producer.closeWrite();
            ended.fetch_add(1);
        }
    });
    int lost = 0;
    for (int i = 0; i < STREAMS; ++i)
    {
        CrossedPair p(owner);
        turn.store(&p);
        ETCS::Buffer got;
        uint64_t n = 0;
        while (p.consumer.readRaw(got)) ++n;
        if (n != FRAMES) ++lost;
        while (ended.load() <= i) std::this_thread::yield();
    }
    done.store(true);
    body.join();
    if (lost) std::cout << "    (" << lost << " of " << STREAMS << " streams ended short)\n";
    TEST("every frame before a close is read", lost == 0);
}

// ── 11. a stage that came or went after the pair was made ───────────────────
//
// The manifest is built once, by makePair: the pool is sized by it, and the
// consumer unwraps by it. The produce half walks its entity's children again
// when it unpacks. Stages that differ from the manifest refuse the stream, and
// what the reader then gets is its end, not a frame it cannot take apart.

static void test_stages_changed()
{
    PairOwner* owner = new PairOwner();
    const auto refused = [&](const char* what, auto&& between)
    {
        CrossedPair p(*owner, between);
        const bool no = !p.ok;
        if (no) p.producer.closeWrite();     // the produce trampoline's answer
        ETCS::Buffer got;
        check(what, "the stream is refused, and its reader ends", no && !p.consumer.readRaw(got));
    };
    refused("a stage that came late", [&]{ attach_stage(*owner); });
    {
        CrossedPair p(*owner);
        check("the same stage, there from the start", "both halves unpacked", p.ok);
    }
    refused("a second one that came late", [&]{ attach_stage(*owner); });
}

// ── 12. several producer halves on one ring ─────────────────────────────────
//
// The call packs the producer once per half, all of them before any starts,
// and each half claims its slots from the ring as it writes. One consumer.

struct FanIn
{
    LmaxPair                       call;
    std::deque<ETCS::MirrorBuffer> producers;
    ETCS::MirrorBuffer             consumer;
    bool                           ok = true;

    // `before(i)` runs before half i unpacks.
    template<typename Before>
    FanIn(PairOwner& owner, int halves, Before&& before) : call(owner)
    {
        std::vector<ETCS::MBuffer> packed(halves);
        ETCS::MBuffer to_consumer;
        for (auto& t : packed) call.producer.packProducer(t);
        call.consumer.packConsumer(to_consumer);
        for (int i = 0; i < halves; ++i)
        {
            before(i);
            ok &= producers.emplace_back().unpack(packed[i], &owner);
        }
        ok &= consumer.unpack(to_consumer, &owner);
    }
    FanIn(PairOwner& owner, int halves) : FanIn(owner, halves, [](int){}) {}
};

// Frame `n` of writer `w`, a full Buffer: the two numbers, then bytes that
// follow from both, so a frame made of two writers' bytes matches neither.
static ETCS::Buffer writer_frame(uint32_t w, uint32_t n)
{
    ETCS::Buffer b;
    b.writeRaw(&w, sizeof(w));
    b.writeRaw(&n, sizeof(n));
    while (b.written < ETCS::Buffer::bufsize)
    {
        const char c = static_cast<char>((w * 89 + n * 31 + b.written) & 0xff);
        b.writeRaw(&c, 1);
    }
    return b;
}

// What the consumer has had from each writer: whole, once, in that writer's order.
struct Tally
{
    std::vector<uint32_t> next;
    uint64_t              wrong = 0;
    explicit Tally(int writers) : next(writers, 0) {}
    void take(const ETCS::Buffer& got)
    {
        uint32_t w = 0;
        if (got.written == ETCS::Buffer::bufsize) std::memcpy(&w, got.buf, sizeof(w));
        if (w < next.size() && got == writer_frame(w, next[w])) ++next[w];
        else ++wrong;
    }
    bool all(uint32_t each) const
    {
        for (uint32_t n : next) if (n != each) return false;
        return wrong == 0;
    }
};

// Reads the stream to its end. `held`: a full ring before every read while
// anyone is still writing, with room for the writers to be inside their next
// write, so a slot handed to two of them, or taken too soon, shows each time.
static void test_fan_in(const char* name, PairOwner& owner, int halves, uint32_t each, bool held)
{
    FanIn f(owner, halves);
    if (!f.ok) { check(name, "every half unpacked", false); return; }
    std::atomic<int>  writing{halves};
    std::atomic<bool> refused{false};
    std::vector<std::thread> bodies;
    for (int w = 0; w < halves; ++w) bodies.emplace_back([&, w] {
        for (uint32_t n = 0; n < each; ++n)
            if (!f.producers[w].writeRaw(writer_frame(w, n))) { refused.store(true); break; }
        writing.fetch_sub(1);
        f.producers[w].closeWrite();
    });
    Tally tally(halves);
    ETCS::Buffer got;
    while (true)
    {
        if (held)
        {
            while (!f.call.page->isFull() && writing.load() > 0) std::this_thread::yield();
            for (int y = 0; y < 200 && writing.load() > 0; ++y) std::this_thread::yield();
        }
        if (!f.consumer.readRaw(got)) break;
        tally.take(got);
    }
    f.consumer.closeRead();
    for (auto& b : bodies) b.join();
    if (tally.wrong) std::cout << "    (" << name << ": " << tally.wrong << " frames wrong)\n";
    check(name, std::to_string(halves) + " writers, " + std::to_string(each) + " frames each"
                + (held ? ", the ring kept full" : ", flat out") + ": every one once, whole, in its writer's order",
          tally.all(each) && !refused.load());
}

// One half finishes and closes before the others have written anything. The
// stream is over when the last of them closes, not the first.
static void test_one_closes_early(const char* name, PairOwner& owner)
{
    FanIn f(owner, 3);
    if (!f.ok) { check(name, "every half unpacked", false); return; }
    Tally tally(3);
    ETCS::Buffer got;
    bool wrote = true;
    for (uint32_t n = 0; n < 5; ++n) wrote &= f.producers[0].writeRaw(writer_frame(0, n));
    f.producers[0].closeWrite();
    for (uint32_t n = 0; n < 5; ++n)
    {
        wrote &= f.producers[1].writeRaw(writer_frame(1, n));
        wrote &= f.producers[2].writeRaw(writer_frame(2, n));
    }
    f.producers[1].closeWrite();
    check(name, "the others write on after one half closes", wrote && f.consumer.isOpen());
    f.producers[2].closeWrite();
    while (f.consumer.readRaw(got)) tally.take(got);
    check(name, "all three writers' frames read, then the end", tally.all(5));
}

// Three halves write a few frames and close together, many times over. The end
// has to come once, from whichever is last, with every frame ahead of it. If
// none of them took itself for the last, this case would not return.
static void test_close_together(PairOwner& owner)
{
    static constexpr int      HALVES = 3, STREAMS = 1500;
    static constexpr uint32_t EACH   = 4;
    std::atomic<FanIn*> stream{nullptr};
    std::atomic<int>    round{0}, written{0}, through{0};
    std::vector<std::thread> bodies;
    for (int w = 0; w < HALVES; ++w) bodies.emplace_back([&, w] {
        for (int r = 1; r <= STREAMS; ++r)
        {
            while (round.load() < r) std::this_thread::yield();
            ETCS::MirrorBuffer& mine = stream.load()->producers[w];
            for (uint32_t n = 0; n < EACH; ++n) mine.writeRaw(writer_frame(w, n));
            // Every other stream, all three reach the close before any takes it.
            written.fetch_add(1);
            while (r % 2 && written.load() < r * HALVES) ETCS_CPU_RELAX();
            mine.closeWrite();
            through.fetch_add(1);
        }
    });
    int short_ones = 0;
    for (int r = 1; r <= STREAMS; ++r)
    {
        FanIn f(owner, HALVES);
        stream.store(&f);
        round.store(r);
        Tally tally(HALVES);
        ETCS::Buffer got;
        while (f.consumer.readRaw(got)) tally.take(got);
        if (!tally.all(EACH)) ++short_ones;
        while (through.load() < r * HALVES) std::this_thread::yield();
    }
    for (auto& b : bodies) b.join();
    if (short_ones) std::cout << "    (" << short_ones << " of " << STREAMS << " streams ended wrong)\n";
    TEST("three halves closing together end the stream once, after every frame", short_ones == 0);
}

// Half 1 finds a stage the pair was not made with; half 0 found none. The half
// that is refused has claimed no slot, so the other's frames still arrive, and
// the stream ends when both have left.
static void test_one_half_refused()
{
    PairOwner* owner = new PairOwner();
    FanIn f(*owner, 2, [&](int half) { if (half == 1) attach_stage(*owner); });
    const bool refused = !f.ok;
    if (refused) f.producers[1].closeWrite();
    const bool wrote = f.producers[0].writeRaw(full_frame(0));
    f.producers[0].closeWrite();
    ETCS::Buffer got;
    TEST("one half refused, and the other's frame arrives",
         refused && wrote && f.consumer.readRaw(got) && got == full_frame(0) && !f.consumer.readRaw(got));
}

// Four halves stuck on a full ring when the reader leaves: each write ends.
static void test_reader_leaves_fan_in(PairOwner& owner)
{
    FanIn f(owner, 4);
    ETCS::Buffer b("x");
    bool filled = f.ok;
    for (long long i = 0; i < SLOTS; ++i) filled &= f.producers[i % 4].writeRaw(b);
    std::atomic<int> started{0}, ended{0};
    std::vector<std::thread> bodies;
    for (int w = 0; w < 4; ++w) bodies.emplace_back([&, w] {
        started.fetch_add(1);
        if (!f.producers[w].writeRaw(b)) ended.fetch_add(1);
    });
    while (started.load() < 4) std::this_thread::yield();
    f.consumer.closeRead();
    for (auto& t : bodies) t.join();
    TEST("four halves stuck on a full ring all end when the reader leaves", filled && ended.load() == 4);
}

// The call's frame waits for every body, not for the first to leave.
static void test_await_every_producer(PairOwner& owner)
{
    FanIn f(owner, 2);
    ETCS::ProducerLiveness* a = f.producers[0].producerEnter();
    ETCS::ProducerLiveness* b = f.producers[1].producerEnter();
    std::atomic<bool> second_left{false}, woke_early{false};
    std::thread frame([&] { f.call.producer.awaitProducers(); woke_early.store(!second_left.load()); });
    ETCS::MirrorBuffer::producerLeave(a);
    for (int i = 0; i < 100000; ++i) std::this_thread::yield();
    const bool busy = f.call.producer.producerBusy();
    second_left.store(true);
    ETCS::MirrorBuffer::producerLeave(b);
    frame.join();
    TEST("the frame waits for the second body after the first has left", busy && !woke_early.load());
}

// ── 12b. what a stream inside the runtime may count on ───────────────────────

static void test_ring_of_a_call(PairOwner& owner)
{
    section("A stream inside the runtime is a ring, and gives it back");
    {   // the loop most consume bodies are written as
        LmaxPair p(owner);
        ETCS::MBuffer half;
        p.producer.packProducer(half);
        ETCS::MirrorBuffer writer;
        writer.unpack(half, &owner);
        for (uint32_t n = 0; n < 5; ++n) { ETCS::Buffer f; f.writeRaw(&n, sizeof n); writer.writeRaw(f); }
        writer.closeWrite();
        TEST("closed with frames in it, it still has data", p.consumer.hasData());
        uint32_t read = 0;
        while (p.consumer.isOpen()) { ETCS::Buffer b; if (!p.consumer.readRaw(b)) break; ++read; }
        TEST("while (isOpen()) reads what was written before the close", read == 5);
        TEST("read to its end, it is closed", !p.consumer.isOpen() && !p.consumer.hasData());
    }
    {
        const void* first = nullptr, *frames = nullptr;
        bool same = true, clean = true;
        for (int i = 0; i < 1000; ++i)
        {
            LmaxPair p(owner);
            if (!i) { first = p.page; frames = p.page->frames_; }
            same &= p.page == first && p.page->frames_ == frames;
            ETCS::Buffer f, b;
            clean &= !p.consumer.hasData();
            f.writeRaw(&i, sizeof i);
            p.producer.writeRaw(f);
            int got = -1;
            if (p.consumer.readRaw(b)) std::memcpy(&got, b.buf, sizeof got);
            clean &= got == i;
        }
        TEST("a thousand streams, one after another, on one ring's memory", same);
        TEST("each of them starts empty and carries its own frame", clean);
    }
    {   // an entity with no wrappers, or none at all: a pair needs only its ring
        ETCS::MirrorBuffer w, r;
        auto* page = ETCS::LMAXSequentialSharedPage::allocate(owner.getArena(), 0, 4);
        ETCS::MirrorBuffer::makePair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(w, r, page, 0, 0);
        ETCS::Buffer f, b;
        f.writeRaw("x", 1);
        w.writeRaw(f);
        w.closeWrite();
        const bool got = r.readRaw(b) && b.written == 1 && !r.readRaw(b);
        ETCS::MirrorBuffer::teardownPair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(w, r, page);
        TEST("a pair with no owner", got);
    }
}

// ── 13. a type's own array beside the ring ──────────────────────────────────
//
// What MirrorBuffer does with its pool, any type can do with its own events: an
// array of the ring's length, written at a claimed sequence and read at the
// same one. The event never goes through the ring; the ring says whose it is.

static void test_own_events(PairOwner& owner)
{
    struct Event { uint32_t writer; uint32_t n; uint64_t body[32]; };
    static constexpr int      WRITERS = 4;
    static constexpr uint32_t EACH    = 20000;
    auto* ring = ETCS::LMAXSequentialSharedPage::allocate(owner.getArena(), 0, SLOTS);
    std::vector<Event> events(SLOTS);
    for (int w = 0; w < WRITERS; ++w) ring->openWriter();

    std::vector<std::thread> bodies;
    for (int w = 0; w < WRITERS; ++w) bodies.emplace_back([&, w] {
        for (uint32_t n = 0; n < EACH; ++n)
        {
            uint64_t seq;
            int retries = 0;
            while ((seq = ring->claim()) == UINT64_MAX)
            {
                if (ring->tombstoned.load(std::memory_order_acquire)) return;
                ETCS::LMAXSequentialSharedPage::relax(retries);
            }
            Event& e = events[seq & ring->index_mask_];
            e.writer = w;
            e.n      = n;
            for (uint64_t& x : e.body) x = uint64_t(w) << 32 | n;
            ring->publish(seq, w, ETCS::LBuffer());
        }
        ring->closeWriter();
    });
    uint32_t next[WRITERS] = {};
    uint64_t seq = 0, wrong = 0;
    int retries = 0;
    while (true)
    {
        const bool closed = ring->tombstoned.load(std::memory_order_acquire);
        if (!ring->acquireRead(seq))
        {
            if (closed) break;
            ETCS::LMAXSequentialSharedPage::relax(retries);
            continue;
        }
        retries = 0;
        const Event& e = events[seq & ring->index_mask_];
        bool good = e.writer < WRITERS && e.n == next[e.writer];
        for (uint64_t x : e.body) good &= x == (uint64_t(e.writer) << 32 | e.n);
        if (good) ++next[e.writer]; else ++wrong;
        ring->markConsumed(seq++);
    }
    for (auto& b : bodies) b.join();
    TEST("four writers' own typed events, each once and whole",
         wrong == 0 && seq == uint64_t(WRITERS) * EACH);
}

// ── 14. a guard that leaves before its twin is said ─────────────────────────
//
// Only where the tracker is built in (core/ScopeTracker.h). Each rule is broken
// once on purpose, and each has the same thing done right beside it.

#ifdef ETCS_TRACK_SCOPES
static uint64_t in(const std::map<std::string, uint64_t>& all, const std::string& what)
{
    ETCS::ScopeTracker* t = ETCS::ScopeTracker::get();
    std::lock_guard<std::mutex> lk(t->mu);
    uint64_t n = 0;
    for (const auto& a : all) if (a.first.find(what) != std::string::npos) n += a.second;
    return n;
}
static uint64_t early(const std::string& what) { return in(ETCS::ScopeTracker::get()->reported, what); }
static uint64_t still(const std::string& what) { return in(ETCS::ScopeTracker::get()->counted, what); }

// A call makes a crossing, a body asleep on the word writes a frame for it, and
// a reader takes that: three stacks.
struct SetOff
{
    enum class Land { Never, Crosses, ReadsOn };
    PipePair          p;
    std::atomic<int>  asleep{0}, work{0}, may_write{0}, in_hand{0}, landed{0};
    std::atomic<bool> let_go{false}, over{false};
    std::thread       follower, keeper;

    SetOff(PairOwner& owner, Land land) : p(owner)
    {
        follower = std::thread([this] {
            ETCS::ScopeCallGuard call("Test.Follow", 2, nullptr, false);
            for (int done = 0;;)
            {
                const uint32_t seen = ETCS::Crossings().load(std::memory_order_acquire);
                if (over.load()) break;
                if (work.load() == done) { ++asleep; ETCS::WaitCrossing(seen); continue; }
                while (may_write.load() <= done) std::this_thread::yield();
                ++done;
                ETCS::Buffer b;
                b.writeRaw("x", 1);
                p.producer.writeRaw(b);
            }
            p.producer.closeWrite();
        });
        keeper = std::thread([this, land] {
            ETCS::ScopeCallGuard call("Test.Keep", 3, nullptr, false);
            ETCS::Buffer b;
            while (p.consumer.readRaw(b))
            {
                ++in_hand;
                if (land == Land::Crosses) { ETCS::Cross(); ++landed; }
                if (land == Land::ReadsOn) continue;
                while (!let_go.load()) std::this_thread::yield();
            }
        });
        while (!asleep.load()) std::this_thread::yield();
    }
    ~SetOff()
    {
        let_go.store(true);
        over.store(true);
        ETCS::Cross();
        follower.join();
        keeper.join();
    }
    static void until(const std::atomic<int>& a, int n) { while (a.load() < n) std::this_thread::yield(); }
};

static void test_tracker(PairOwner& owner)
{
    const std::string pair = "Test.Say before Test.Keep (by way of Test.Follow)";
    auto say = [](ETCS::Buffer& answer, bool answers, auto&& between)
    {
        ETCS::ScopeCallGuard call("Test.Say", 1, &answer, true);
        between();
        if (answers) answer.writeString("OK");
    };
    {
        SetOff s(owner, SetOff::Land::Never);
        s.may_write.store(1);
        ETCS::Buffer a;
        say(a, true, [&] { s.work.store(1); ETCS::Cross(); SetOff::until(s.in_hand, 1); });
        TEST("answered while the reader still has it: said", early(pair) == 1);
    }
    {
        SetOff s(owner, SetOff::Land::Never);
        ETCS::Buffer a;
        say(a, true, [&] { s.work.store(1); ETCS::Cross(); });
        TEST("answered before anybody took it up: nothing to say yet", early(pair) == 1);
        s.may_write.store(1);
        SetOff::until(s.in_hand, 1);
        TEST("said once somebody does", early(pair) == 2);
    }
    {
        SetOff s(owner, SetOff::Land::Never);
        s.may_write.store(1);
        ETCS::Buffer a;
        say(a, false, [&] { s.work.store(1); ETCS::Cross(); SetOff::until(s.in_hand, 1); });
        TEST("told nobody anything: counted, not said", early(pair) == 2 && still(pair) == 1);
    }
    {
        SetOff s(owner, SetOff::Land::Crosses);
        s.may_write.store(1);
        ETCS::Buffer a;
        say(a, true, [&] { s.work.store(1); ETCS::Cross(); SetOff::until(s.landed, 1); });
        TEST("answered after the reader's own crossing: right, not said", early(pair) == 2);
    }
    {
        SetOff s(owner, SetOff::Land::Never);
        s.may_write.store(1);
        ETCS::Buffer a;
        say(a, true, [&] {
            s.work.store(1);
            ETCS::Cross();
            while (!s.in_hand.load()) { ETCS::Crossings().load(std::memory_order_acquire); std::this_thread::yield(); }
        });
        TEST("waited on the word itself: counted, not said", early(pair) == 2 && still("having waited itself") == 1);
    }
    {
        SetOff s(owner, SetOff::Land::ReadsOn);
        const int slept = s.asleep.load();
        ETCS::Buffer a;
        say(a, true, [&] { ETCS::Cross(); });
        SetOff::until(s.asleep, slept + 1);
        ETCS::ScopeTracker* t = ETCS::ScopeTracker::get();
        for (bool kept = true; kept; ) { std::lock_guard<std::mutex> lk(t->mu); kept = !t->closed.empty(); }
        TEST("a crossing nobody had work for: not said, and forgotten", early(pair) == 2);
    }
    {
        const ETCS::TagMask m = ETCS::TagMask::all();
        auto* outer = new ETCS::PairScope(m);
        auto* inner = new ETCS::PairScope(ETCS::TagMask{});
        delete outer;
        TEST("a PairScope closed with one inside it open: said", early("PairScope") == 1);
        delete inner;
    }
    {
        std::atomic<uint64_t> w[ETCS::TAG_WORDS]{};
        std::atomic<bool>     set{false};
        auto* outer = new ETCS::CausalScope(w, &set);
        auto* inner = new ETCS::CausalScope(w, &set);
        delete outer;
        TEST("a CausalScope the same", early("CausalScope") == 1);
        delete inner;
        ETCS::ActiveCausalEdgeRef() = nullptr;
    }
    {
        auto* hold = new ETCS::LifetimeHold(&owner);
        std::thread([&] { delete hold; }).join();
        TEST("a LifetimeHold let go on another thread: said", early("LifetimeHold") == 1);
        --ETCS::lifetime_hold_depth;
    }
    {
        PipePair  p(owner);
        ETCS::ProducerLiveness* live = p.producer.producerEnter();
        ETCS::ScopeTracker::gone(p.page->track, p.producer.producerBusy());
        TEST("a teardown under a live produce body: said", early("teardown") == 1);
        ETCS::MirrorBuffer::producerLeave(live);
    }
    {
        PairOwner* gone = new PairOwner();
        { ETCS::ScopeTag scope(gone, "Unlisted", {}); }
        TEST("a ScopeTag whose entity can't be found any more: said", early("ScopeTag closed after") == 1);
    }
    {
        PairOwner*        on = new PairOwner();
        std::atomic<int>  running{0};
        std::atomic<bool> leave{false};
        std::thread body([&] {
            ETCS::ScopeCallGuard call("Test.Plain", on->getRID(), nullptr, true);
            running.store(1);
            while (!leave.load()) std::this_thread::yield();
        });
        SetOff::until(running, 1);
        ETCS::drainEntityScopes(on, "test");
        TEST("a Delete that goes on under a plain call: said", early("a Delete before Test.Plain") == 1);
        leave.store(true);
        body.join();
        ETCS::drainEntityScopes(on, "test");
        TEST("not once the call is over", early("a Delete before Test.Plain") == 1);
    }
}
#endif

// ── 6b. a reader leaving wakes a producer that has nothing to write ─────────
//
// No write meets the drop, so the body sleeps on the crossing word and asks
// whether its stream is open. If closeRead were no crossing, this case would
// not fail: it would not return.

static void reader_wakes(const char* name, ETCS::MirrorBuffer& prod, ETCS::MirrorBuffer& cons)
{
    std::atomic<int>  asked{0};
    std::atomic<bool> left{false}, woke_early{false};
    ETCS::ProducerLiveness* token = prod.producerEnter();
    std::thread body([&] {
        ETCS::ProducerLiveGuard live(token);
        for (;;)
        {
            const uint32_t seen = ETCS::Crossings().load(std::memory_order_acquire);
            if (!prod.isOpen()) { woke_early.store(!left.load()); return; }
            ++asked;
            ETCS::WaitCrossing(seen);
        }
    });
    while (!asked.load()) std::this_thread::yield();
    for (int i = 0; i < 100000; ++i) std::this_thread::yield();   // room to fall asleep
    left.store(true);
    cons.closeRead();
    cons.awaitProducers();
    body.join();
    std::cout << "    (" << name << ")\n";
    TEST("open until its reader left, then awake and gone", !woke_early.load());
}

static void test_reader_wakes_idle_producer(PairOwner& owner)
{
    section("A reader leaving wakes a producer that has nothing to write");
    { PipePair p(owner); reader_wakes("Pipe", p.producer, p.consumer); }
    { LmaxPair p(owner); reader_wakes("LMAX", p.producer, p.consumer); }
}

// ── 6c. a raise ends a wait on a descriptor ─────────────────────────────────
//
// Raised by another thread, with no frame, no close and no signal from outside,
// which is what a Delete of a waiting reader is. If the raise did not reach the
// wait, this case would not fail: it would not return.

template<typename Pair, typename Wait>
static void raise_ends(const char* name, PairOwner& owner, Wait wait)
{
    ETCS::SignalFlag    raised{0};
    ETCS::SignalContext ctx;
    ctx.interrupt = &raised;
    Pair p(owner);
    p.producer.bindContext(ctx);
    p.consumer.bindContext(ctx);
    std::atomic<int>  at{0};
    std::atomic<bool> early{false};
    std::thread body([&] { wait(p, at); early.store(raised.load() == 0); });
    while (!at.load()) std::this_thread::yield();
    for (int i = 0; i < 100000; ++i) std::this_thread::yield();   // room to fall asleep
    raised.store(1);
    body.join();
    std::cout << "    (" << name << ")\n";
    TEST("waits until the raise, then returns", !early.load());
}

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
// Every worker of the pool asleep on a descriptor at once. What wakes one must
// not need a worker: if it did, this would not return.
static void test_every_worker_asleep()
{
    section("Every worker of the pool waits on a descriptor");
    for (const bool by_raise : {true, false})
    {
        ETCS::SignalFlag    raised{0};
        ETCS::SignalContext ctx;
        ctx.interrupt = &raised;
        std::atomic<size_t> asleep{0}, ready{0};
        std::vector<std::array<int, 2>> pipes(DEFAULT_THREAD_POOL_THREADS);
        std::vector<std::future<void>>  bodies;
        for (auto& p : pipes)
        {
            if (::pipe(p.data()) != 0) { TEST("a pipe for each worker", false); return; }
            bodies.push_back(ETCS::ThreadPool::getInstance().enqueue(ETCS::Priority::High, ctx, [&, fd = p[0]]
            {
                ++asleep;
                if (ETCS::ThreadPool::getInstance().wait_fd(fd, POLLIN, ctx) & POLLIN) ++ready;
            }));
        }
        while (asleep.load() < pipes.size()) std::this_thread::yield();
        for (int i = 0; i < 20000; ++i) std::this_thread::yield();   // room to fall asleep
        if (by_raise) raised.store(1);
        else for (auto& p : pipes) (void)!::write(p[1], "x", 1);
        for (auto& b : bodies) b.get();
        for (auto& p : pipes) { ::close(p[0]); ::close(p[1]); }
        if (by_raise) TEST("one raise wakes them all, with nothing to read", ready.load() == 0);
        else          TEST("a byte wakes each of them", ready.load() == pipes.size());
    }
}
#endif

// A frame, then the raise, while the reader is anywhere on its way to sleep.
template<typename Pair>
static void frame_before_a_raise(const char* name, PairOwner& owner)
{
    int lost = 0;
    for (int i = 0; i < 3000; ++i)
    {
        ETCS::SignalFlag    raised{0};
        ETCS::SignalContext ctx;
        ctx.interrupt = &raised;
        Pair p(owner);
        p.consumer.bindContext(ctx);
        std::atomic<bool> at{false};
        bool got = false;
        std::thread body([&] { ETCS::Buffer b; at.store(true); got = p.consumer.readRaw(b); });
        while (!at.load()) {}
        for (volatile int k = 0; k < i % 600; k = k + 1) {}
        ETCS::Buffer f;
        f.writeRaw("last", 4);
        p.producer.writeRaw(f);
        raised.store(1);
        body.join();
        lost += !got;
    }
    check(name, "3000 times, whatever the reader was at", lost == 0);
    if (lost) std::cout << "    lost " << lost << "\n";
}

static void test_frame_before_a_raise(PairOwner& owner)
{
    section("A frame sent before the raise is read");
    frame_before_a_raise<PipePair>("Pipe", owner);
    frame_before_a_raise<LmaxPair>("LMAX", owner);
}

static void test_raise_ends_a_wait(PairOwner& owner)
{
    section("A raise from another thread ends a wait on a descriptor");
    auto reads = [](auto& p, std::atomic<int>& at)
    { ETCS::Buffer b; at.store(1); p.consumer.readRaw(b); };
    auto writes = [](auto& p, std::atomic<int>& at)
    {
        ETCS::Buffer b;
        const std::string some(200, 'w');
        b.writeRaw(some.data(), some.size());
        at.store(1);
        while (p.producer.writeRaw(b)) {}
    };
    raise_ends<PipePair>("Pipe, a reader with nothing to read", owner, reads);
    raise_ends<LmaxPair>("LMAX, a reader with nothing to read", owner, reads);
#ifndef _WIN32
    raise_ends<SocketPair>("Socket, a reader with nothing to read", owner, reads);
#endif
    raise_ends<PipePair>("Pipe, a writer with no room", owner, writes);
    raise_ends<LmaxPair>("LMAX, a writer with no room", owner, writes);
    raise_ends<PipePair>("Pipe, once more after a raise", owner, reads);
}

// ── 6e. an idle ring sleeps, and nothing that wakes it is lost ──────────────
//
// If a wake were lost, these cases would not fail: they would not return.

static void test_ring_sleeps(PairOwner& owner)
{
    section("A ring with nothing to read sleeps until there is");
#if defined(__linux__)
    {
        LmaxPair p(owner);
        std::atomic<bool> at{false};
        long woke = 0;
        std::thread body([&] {
            ETCS::Buffer b;
            at.store(true);
            p.consumer.readRaw(b);
            rusage u{};
            getrusage(RUSAGE_THREAD, &u);
            woke = u.ru_nvcsw;
        });
        while (!at.load()) std::this_thread::yield();
        for (int i = 0; i < 300000; ++i) std::this_thread::yield();   // room to fall asleep, and to look again
        ETCS::Buffer f;
        f.writeRaw("one", 3);
        p.producer.writeRaw(f);
        body.join();
        TEST("a long while of nothing, and it woke for the frame alone", woke < 20);
        if (woke >= 20) std::cout << "    woke " << woke << " times\n";
    }
#endif
    {   // the reader is anywhere on its way to sleep when the frame comes
        LmaxPair p(owner);
        static constexpr uint32_t N = 20000;
        std::atomic<uint32_t> seen{0};
        uint32_t wrong = 0;
        std::thread body([&] {
            ETCS::Buffer b;
            for (uint32_t n = 0; n < N; ++n)
            {
                uint32_t got = ~0u;
                if (p.consumer.readRaw(b)) std::memcpy(&got, b.buf, sizeof got);
                wrong += got != n;
                seen.store(n + 1, std::memory_order_release);
            }
        });
        for (uint32_t n = 0; n < N; ++n)
        {
            ETCS::Buffer f;
            f.writeRaw(&n, sizeof n);
            p.producer.writeRaw(f);
            while (seen.load(std::memory_order_acquire) <= n) std::this_thread::yield();
            for (volatile uint32_t k = 0; k < n % 4000; k = k + 1) {}
        }
        body.join();
        TEST("20000 frames, each into a ring on its way to sleep", wrong == 0);
    }
    {   // the same for a raise
        int early = 0;
        for (int i = 0; i < 3000; ++i)
        {
            ETCS::SignalFlag    raised{0};
            ETCS::SignalContext ctx;
            ctx.interrupt = &raised;
            LmaxPair p(owner);
            p.consumer.bindContext(ctx);
            std::atomic<bool> at{false};
            std::thread body([&] { ETCS::Buffer b; at.store(true); p.consumer.readRaw(b); early += raised.load() == 0; });
            while (!at.load()) {}
            for (volatile int k = 0; k < (i % 300) * 100; k = k + 1) {}
            raised.store(1);
            body.join();
        }
        TEST("3000 raises, whatever the reader was at", early == 0);
    }
}

// ── 6d. nothing gets on an entity that is leaving ────────────────────────────

static void test_no_edge_on_leaving(PairOwner& owner)
{
    section("A stream call does not get on an entity that is being deleted");
    {
        const ETCS::Entity::EdgeFrame before(&owner);
        TEST("it does before the Delete", static_cast<bool>(before));
    }
    owner.closeForDelete();
    const ETCS::Entity::EdgeFrame after(&owner);
    TEST("not once the Delete is asked for", !after);
}

int main()
{
    WIRE_CONTEXT();
    std::cout << std::unitbuf;   // a case that does not return is the last one printed

    std::cout << "MirrorBuffer pair test suite\n";

    PairOwner* owner = new PairOwner();

    test_producer_buffer_reuse(*owner);
    test_await_producers(*owner);
    test_close_read_frees_full_ring(*owner);
    test_write_on_tombstone(*owner);
    test_teardown_raises_nothing(*owner);
    test_identical_drop(*owner);
    test_reader_wakes_idle_producer(*owner);
    test_raise_ends_a_wait(*owner);
    test_ring_sleeps(*owner);
    test_ring_of_a_call(*owner);
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
    test_every_worker_asleep();
#endif
    test_frame_before_a_raise(*owner);
    test_no_edge_on_leaving(*new PairOwner());

    host_grow_skin();
    PairOwner* wrapped = new PairOwner();
    attach_stage(*wrapped);

    section("The pool's frames are as wide as the pair needs");
    test_frame_size("plain",   *owner,   sizeof(ETCS::Buffer));
    test_frame_size("wrapped", *wrapped, sizeof(ETCS::MBuffer));

    section("A full lap of the largest payload");
    test_full_lap("plain",   *owner,   ETCS::Buffer::bufsize);
    test_full_lap("wrapped", *wrapped, ETCS::Buffer::bufsize * GROWTH);

    section("Pool slots reused past one lap");
    test_slot_reuse("plain",   *owner);
    test_slot_reuse("wrapped", *wrapped);
    test_free_running("plain",   *owner);
    test_free_running("wrapped", *wrapped);

    section("A close straight after the last frame");
    test_close_after_last_frame(*owner);

    section("A stage attached after the pair was built");
    test_stages_changed();

    section("Several producer halves on one ring");
    test_fan_in("plain",   *owner,   4, 5000, false);
    test_fan_in("wrapped", *wrapped, 4, 5000, false);
    test_fan_in("plain",   *owner,   8, 1000, false);
    test_fan_in("plain",   *owner,   4, 60,   true);
    test_fan_in("wrapped", *wrapped, 4, 60,   true);
    test_one_closes_early("plain",   *owner);
    test_one_closes_early("wrapped", *wrapped);
    test_close_together(*owner);
    test_one_half_refused();
    test_reader_leaves_fan_in(*owner);
    test_await_every_producer(*owner);


    section("A type's own events beside the ring");
    test_own_events(*owner);

#ifdef ETCS_TRACK_SCOPES
    section("A guard that leaves before its twin is said");
    test_tracker(*owner);
#endif

    std::cout << "\n────────────────────────────────────\n";
    std::cout << "passed: " << s_passed << "\n";
    std::cout << "failed: " << s_failed << "\n";
    return s_failed == 0 ? 0 : 1;
}
