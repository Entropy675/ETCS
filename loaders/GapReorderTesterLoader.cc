// GapReorderTesterLoader -- GapReorderBuffer / TagMask behaviour suite.
//
// THE TYPES UNDER TEST ARE CORE'S OWN: core/Bundles.h's TagMask and
// core/EventStream.h's GapSlot and GapReorderBuffer, included, so an edit to
// core's buffer is an edit to what this suite runs.
//
// AND THE MASKS, WHERE IT MATTERS, ARE THE ONES TYPES GIVE. Cases 1 to 9 hand
// the buffer bits by number, which is the right way to ask what the buffer
// does with a mask. Cases 10 and 11 ask the other half: what mask a real type
// hands it. Those go through the same two functions every stream and emit site
// uses (etcs_target_mask and etcs_emit_mask, core/Entity.h), on entities of
// types declared below with a bit and a closure of their own.
//
// The Rig below mirrors EventStream::ordering_loop, launch_slot, service and
// drain_completions. A result here is a claim about the real dispatch path only
// for as long as that stays true; EventStreamTesterLoader drives the real loop.
#include "../ETCS.h"
#include "../core/EventStream.h"
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <vector>
#include <string>

using namespace ETCS;

static int failures = 0;
static void check(bool ok, const char* what)
{
    if (!ok) { ++failures; std::printf("  FAIL  %s\n", what); }
    else       std::printf("  ok    %s\n", what);
}
static void checkeq(const std::vector<uint64_t>& got,
                    const std::vector<uint64_t>& want, const char* what)
{
    bool ok = got == want;
    if (!ok)
    {
        ++failures;
        std::string g, w;
        for (auto x : got)  g += std::to_string(x) + " ";
        for (auto x : want) w += std::to_string(x) + " ";
        std::printf("  FAIL  %s\n          got  [%s]\n          want [%s]\n",
                    what, g.c_str(), w.c_str());
    }
    else std::printf("  ok    %s\n", what);
}

// Rig — EventStream::ordering_loop, launch_slot and drain_completions, reduced
// to the parts the buffer sees. Every method here mirrors one in EventStream.h;
// if that file's control flow changes, this stops being evidence about it.
enum class Kind { Inline, Async, Drop };

struct Rig
{
    GapReorderBuffer      rb;
    Kind                  parked_[GAP_DEPTH]{};   // stands in for EventStream::parked_
    std::vector<uint64_t> ran;                    // handler entry, in order
    std::vector<uint64_t> emitted;                // commit (= caller release), in order

    // EventStream::launch_slot
    void launch(uint64_t seq)
    {
        rb.mark_running(seq);
        ran.push_back(seq);
        switch (parked_[seq % GAP_DEPTH])
        {
            case Kind::Inline: rb.complete(seq, nullptr); break;
            case Kind::Async:  break;                       // worker will post
            case Kind::Drop:   rb.abandon(seq);  break;
        }
    }
    // EventStream::service
    void service()
    {
        rb.service([this](GapSlot& s) { launch(s.sequence); },
                   [this](GapSlot& s) { emitted.push_back(s.sequence); });
    }
    // ordering_loop's per-event body
    void arrive(uint64_t seq, const TagMask& m, Kind k)
    {
        parked_[seq % GAP_DEPTH] = k;
        rb.acquire(seq, m);
        if (!rb.blocked(seq)) launch(seq);
        service();
    }
    // drain_completions: an async worker's WorkResult coming back
    void finish(uint64_t seq) { rb.complete(seq, nullptr); service(); }

    bool pending(uint64_t seq) const
    { return rb.slots_[seq % GAP_DEPTH].status == GapSlot::Status::Pending; }
    bool empty(uint64_t seq) const
    { return rb.slots_[seq % GAP_DEPTH].status == GapSlot::Status::Empty; }
};

// Real types for cases 10 and 11, each with the bit ETCS_TAG_DECLARE would give
// it from its place in a module's tag list. GClock sits in the second word.
// GStranger has no tag block, so no bit: the type the ordering has never heard of.
struct GBoard    : virtual public ETCS::Entity { WIRE_TYPE_IDENTITY(GBoard); };
struct GLobby    : virtual public ETCS::Entity { WIRE_TYPE_IDENTITY(GLobby); };
struct GClock    : virtual public ETCS::Entity { WIRE_TYPE_IDENTITY(GClock); };
struct GStranger : virtual public ETCS::Entity { WIRE_TYPE_IDENTITY(GStranger); };
static void declare_bits()
{
    GBoard::TAG_MASK = TagMask::bit(1);
    GLobby::TAG_MASK = TagMask::bit(2);
    GClock::TAG_MASK = TagMask::bit(200);
}
static bool same(const TagMask& a, const TagMask& b)
{
    for (size_t i = 0; i < ETCS::TAG_WORDS; ++i) if (a.w[i] != b.w[i]) return false;
    return true;
}

int main()
{
    const TagMask A  = TagMask::bit(1);
    const TagMask B  = TagMask::bit(2);
    const TagMask C  = TagMask::bit(200);   // second word -- exercises TAG_WORDS
    const TagMask AB = A | B;

    std::printf("\n-- 1. synchronous handlers under all(): unchanged behaviour\n");
    {
        // The migration case. Every stream that does not override mask_for gets
        // all(), so every slot blocks on every earlier one -- and because an
        // Inline handler completes before the next event is read, no slot is
        // ever actually occupied when the next one arrives. Strict FIFO, which
        // is what one ordering thread already did.
        Rig r;
        for (uint64_t s = 0; s < 5; ++s) r.arrive(s, TagMask::all(), Kind::Inline);
        checkeq(r.ran,     {0,1,2,3,4}, "five all() Inline events run in order");
        checkeq(r.emitted, {0,1,2,3,4}, "and commit in order");
    }

    std::printf("\n-- 2. Drop never occupies a slot past its handler\n");
    {
        Rig r;
        for (uint64_t s = 0; s < 3; ++s) r.arrive(s, TagMask::all(), Kind::Drop);
        checkeq(r.ran,     {0,1,2}, "all three ran");
        checkeq(r.emitted, {},      "and none committed -- Drop releases its own caller");
        check(r.empty(2), "slot is Empty, so nothing later can block on it");
    }

    std::printf("\n-- 3. ADMISSION: a blocked handler does not run\n");
    {
        // The whole restructure in one test. Under the old shape both handlers
        // ran immediately and the mask only reordered their emissions.
        Rig r;
        r.arrive(0, A, Kind::Async);
        r.arrive(1, A, Kind::Async);
        checkeq(r.ran, {0}, "the second same-type event has NOT run");
        check(r.pending(1), "it is parked Pending, holding its event");
        r.finish(0);
        checkeq(r.ran,     {0,1}, "and runs only once its blocker committed");
        checkeq(r.emitted, {0},   "1 is Async and still Running, so has not committed");
        r.finish(1);
        checkeq(r.emitted, {0,1}, "commits in order once its own work lands");
    }

    std::printf("\n-- 4. disjoint masks are admitted concurrently\n");
    {
        Rig r;
        r.arrive(0, A, Kind::Async);
        r.arrive(1, B, Kind::Async);
        r.arrive(2, C, Kind::Async);
        checkeq(r.ran, {0,1,2}, "all three run at once -- nothing intersects");
        r.finish(1); r.finish(2); r.finish(0);
        checkeq(r.emitted, {1,2,0}, "and commit as they finish, not as they arrived");
    }

    std::printf("\n-- 5. fixpoint: one commit cascades through a chain\n");
    {
        // A <- AB <- B, all Inline. Only A is admitted on arrival; the other two
        // park. When A commits, service() must launch AB, notice it completed,
        // commit it, launch B, and commit B -- all before returning. A single
        // pass would leave B sitting.
        Rig r;
        r.arrive(0, A,  Kind::Async);
        r.arrive(1, AB, Kind::Inline);
        r.arrive(2, B,  Kind::Inline);
        checkeq(r.ran, {0}, "only the head is admitted");
        check(r.pending(1) && r.pending(2), "both dependents parked");
        r.finish(0);
        checkeq(r.ran,     {0,1,2}, "one completion cascades the whole chain");
        checkeq(r.emitted, {0,1,2}, "committed in dependency order");
    }

    std::printf("\n-- 6. all() is a barrier in BOTH directions\n");
    {
        Rig r;
        r.arrive(0, A,             Kind::Async);
        r.arrive(1, TagMask::all(), Kind::Inline);
        check(r.pending(1), "all() waits on an unrelated live A");
        r.arrive(2, C,             Kind::Inline);
        check(r.pending(2), "and an unrelated C waits on the all() barrier");
        r.finish(0);
        checkeq(r.ran,     {0,1,2}, "strict order through the barrier");
        checkeq(r.emitted, {0,1,2}, "");
    }

    std::printf("\n-- 7. the empty mask is still fully permissive\n");
    {
        // Unchanged, and still the reason every default is all(): intersects()
        // needs BOTH sides non-empty, so an empty mask is admitted straight past
        // a barrier. Nothing in the new admission path closes this -- only the
        // shut defaults do.
        Rig r;
        r.arrive(0, TagMask::all(), Kind::Async);
        r.arrive(1, TagMask{},      Kind::Inline);
        checkeq(r.ran,     {0,1}, "empty mask admitted alongside an all() barrier");
        checkeq(r.emitted, {1},   "and commits ahead of it");
    }

    std::printf("\n-- 8. slot wrap-around at GAP_DEPTH\n");
    {
        Rig r;
        for (uint64_t s = 0; s < GAP_DEPTH; ++s) r.arrive(s, A, Kind::Inline);
        check(r.emitted.size() == GAP_DEPTH, "64 same-type Inline events committed");
        r.arrive(GAP_DEPTH, A, Kind::Async);
        check(r.ran.back() == GAP_DEPTH, "the wrapped slot admits -- no stale dependency");
    }

    std::printf("\n-- 9. a Drop arriving blocked still waits to run\n");
    {
        // Drop does not mean "unordered". It means "no completion to order".
        // Admission still applies, which is what lets a Drop-returning stream
        // adopt a real mask_for later without changing its handlers.
        Rig r;
        r.arrive(0, A, Kind::Async);
        r.arrive(1, A, Kind::Drop);
        checkeq(r.ran, {0}, "the Drop has not run");
        r.finish(0);
        checkeq(r.ran, {0,1}, "it runs once admitted");
        check(r.empty(1), "then abandons its slot");
    }

    std::printf("\n-- 10. the default mask is the one the target's type gives\n");
    {
        // What EventStream's default mask_for hands the buffer for an event on
        // an entity (etcs_target_mask). Nothing below writes a mask: each comes
        // from the type's bit and what the type has taken a reference to.
        WIRE_CONTEXT();
        ETCS::MemoryArena& arena = ETCS::MemoryArena::getInstance();
        declare_bits();
        GBoard*    board_a  = arena.allocate<GBoard>();
        GBoard*    board_b  = arena.allocate<GBoard>();
        GLobby*    lobby    = arena.allocate<GLobby>();
        GClock*    clock    = arena.allocate<GClock>();
        GStranger* stranger = arena.allocate<GStranger>();
        // The lobby takes a typed reference to a board: the two calls
        // addTagTrampoline makes at the one place such a reference is created.
        lobby->noteAcquires(GBoard::TAG_MASK);
        board_a->noteAcquires(lobby->myTagMask());

        {
            Rig r;
            r.arrive(0, etcs_target_mask(*board_a), Kind::Async);
            r.arrive(1, etcs_target_mask(*board_b), Kind::Inline);
            checkeq(r.ran, {0}, "two entities of one type serialize: the second waits");
            r.finish(0);
            checkeq(r.emitted, {0,1}, "and commits behind the first");
        }
        {
            Rig r;
            r.arrive(0, etcs_target_mask(*board_a), Kind::Async);
            r.arrive(1, etcs_target_mask(*clock),   Kind::Inline);
            checkeq(r.ran,     {0,1}, "a type the board never reached runs beside it");
            checkeq(r.emitted, {1},   "and commits first");
            r.finish(0);
        }
        {
            Rig r;
            r.arrive(0, etcs_target_mask(*board_a), Kind::Async);
            r.arrive(1, etcs_target_mask(*lobby),   Kind::Inline);
            checkeq(r.ran, {0}, "a type holding a reference to the board waits on it");
            r.finish(0);
            checkeq(r.ran, {0,1}, "and runs once the board's event commits");
        }
        {
            Rig r;
            r.arrive(0, etcs_target_mask(*clock),    Kind::Async);
            r.arrive(1, etcs_target_mask(*stranger), Kind::Inline);
            checkeq(r.ran, {0}, "a type with no contract identity waits on everything");
            r.finish(0);
            r.arrive(2, etcs_target_mask(*stranger), Kind::Async);
            r.arrive(3, etcs_target_mask(*clock),    Kind::Inline);
            checkeq(r.ran, {0,1,2}, "and everything waits on it");
            r.finish(2);
        }
        check(same(etcs_target_mask(*board_a), GBoard::TAG_MASK | GLobby::TAG_MASK),
              "the board's mask is exactly its bit and the lobby's: nothing wider");

        std::printf("\n-- 11. the emit-site mask narrows to what the work function touched\n");
        // etcs_emit_mask, asked on the emitting thread inside a work function's
        // causal scope (CausalScope is what DEFINE_WORK_FUNC opens).
        static ::std::atomic<uint64_t> edge_w[ETCS::TAG_WORDS]{};
        static ::std::atomic<bool>     edge_set{false};
        static ::std::atomic<uint64_t> idle_w[ETCS::TAG_WORDS]{};
        static ::std::atomic<bool>     idle_set{false};
        // A second work function, which touches nothing. Run once to settle.
        { ETCS::CausalScope touched_nothing(idle_w, &idle_set); }
        TagMask board_narrow;
        { ETCS::CausalScope again(idle_w, &idle_set); board_narrow = etcs_emit_mask(*board_a); }
        check(same(board_narrow, GBoard::TAG_MASK),
              "a function that touched nothing: the board's event carries the board's bit alone");
        check(same(etcs_emit_mask(*lobby), etcs_target_mask(*lobby)),
              "outside a work function it is the type's whole closure");
        {
            ETCS::CausalScope first(edge_w, &edge_set);
            check(same(etcs_emit_mask(*lobby), etcs_target_mask(*lobby)),
                  "a first invocation has seen nothing yet: still the whole closure");
            ETCS::NoteCausalEdge(GClock::TAG_MASK);   // this function reaches a clock
        }
        {
            ETCS::CausalScope second(edge_w, &edge_set);
            const TagMask m = etcs_emit_mask(*lobby);
            check(same(m, GLobby::TAG_MASK | GClock::TAG_MASK),
                  "settled: the lobby's own bit and the clock it touched");
            check(!m.intersects(GBoard::TAG_MASK),
                  "and not the board, which the type reaches but this function does not");
            check(same(etcs_target_mask(*lobby), GLobby::TAG_MASK | GBoard::TAG_MASK),
                  "the ordering side's answer ignores the frame on the asking thread");
            {
                // A board event ordered by its type's whole closure carries the
                // lobby's bit (the reference is recorded both ways), so the
                // lobby's event waits on it however narrow the lobby's own is.
                Rig r;
                r.arrive(0, etcs_target_mask(*board_a), Kind::Async);
                r.arrive(1, m, Kind::Inline);
                checkeq(r.ran, {0}, "against a board event ordered by its type, it still waits");
                r.finish(0);
            }
            {
                // Narrow on both sides: the board's event came from a function
                // that touched nothing, so it carries the board's bit alone.
                Rig r;
                r.arrive(0, board_narrow, Kind::Async);
                r.arrive(1, m, Kind::Inline);
                checkeq(r.ran, {0,1}, "against a board event that is narrow too, it runs beside it");
                r.finish(0);
            }
        }
        {
            ETCS::CausalScope again(idle_w, &idle_set);
            check(same(etcs_emit_mask(*lobby), GLobby::TAG_MASK),
                  "a function that touched nothing orders against its own type only");
            check(same(etcs_emit_mask(*stranger), TagMask::all()),
                  "no identity fails shut at the emit site too");
            check(same(etcs_emit_mask(*lobby, GClock::TAG_MASK),
                       GLobby::TAG_MASK | GClock::TAG_MASK),
                  "what the caller adds is in it");
        }
    }

    std::printf("\n%s  (%d failure%s)\n",
                failures ? "FAILED" : "PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}