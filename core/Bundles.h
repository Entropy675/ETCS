#ifndef BUNDLES_H__
#define BUNDLES_H__
// Pointer bundles for mapping ontology-abiding DLL/SOs. Everything here is
// meant to be cheaply copyable.
#include <iostream>
#include <csignal>
#include <charconv>
#include <string_view>
#include <functional>
#include <optional>
#include <cstring>
#include <typeinfo>
#include <climits>
#include <unordered_map>
#include <cstdint>
#include <type_traits>
#include <stdexcept>
#include <iomanip>
#include "MemoryArena.h"
// Every path here goes through ETCS_API.h first (it includes Bundles.h;
// Entity.h and EventNode.h reach it ahead of this). Asserted rather than
// assumed, and deliberately given no fallback -- a fallback is a second
// definition that can quietly disagree with the real one.
#ifndef ETCS_MAX_MODULE_TAGS
#  error "Bundles.h needs ETCS_API.h first -- ETCS_MAX_MODULE_TAGS is undefined."
#endif
namespace ETCS
{
// TAG_BITS -- the TYPE vocabulary: one bit per contract tag a module declares.
// The same fact as ETCS_MAX_MODULE_TAGS, not a second one, and
// MAX_BOUNDARY_BUFFER_SIZE derives from it too -- so a module can never declare
// more tags than its Tags string can carry across the ABI boundary.
static constexpr size_t TAG_BITS  = ETCS_MAX_MODULE_TAGS;
static constexpr size_t TAG_WORDS = (TAG_BITS + 63) / 64;
static_assert(TAG_BITS <= 256,
    "TAG_BITS beyond 256 exceeds the uint8_t index EventNode::tag_bit_index stores");
// TagMask -- fixed-width bitset. Above the MirrorBuffer include because
// MirrorBuffer carries two and Bundles is what pulls it in.
//
// Fixed width, never per-module: GapReorderBuffer is a member of EventStream,
// whose layout is load-bearing across dlopen (see DLInEvent::reply_to).
//
// TWO BIT SPACES SHARE THIS TYPE and must never be OR'd together:
//
//   TAG scope    -- meaningful only inside the EventNode whose tag_bit_index
//                   assigned it; module N's bit 2 and module M's bit 2 are
//                   unrelated types. Assigned by ETCS_TAG_DECLARE.
//   MODULE scope -- one bit per loaded module, from GetModuleBit. The only
//                   scope the loader's own reorder buffer can reason in.
//
// So a mask crossing to the loader is re-expressed, not forwarded --
// LoaderStream::OriginScopeMask. Every name here says which scope it is in.
struct TagMask
{

    uint64_t w[TAG_WORDS]{};

    static TagMask bit(size_t index)
    {
        TagMask m;
        if (index < TAG_BITS) m.w[index >> 6] = uint64_t(1) << (index & 63);
        return m;
    }
    // "Collides with everything." For events that change memory topology rather
    // than one type's data, and for any mask that could not be resolved --
    // acquire() only sees a dependency when BOTH sides are non-empty, so an
    // empty mask slips past a live unload as easily as past anything else.
    static TagMask all()
    {
        TagMask m;
        for (size_t i = 0; i < TAG_WORDS; ++i) m.w[i] = ~uint64_t(0);
        return m;
    }
    bool test(size_t index) const
    {
        return index < TAG_BITS && ((w[index >> 6] >> (index & 63)) & 1ull);
    }
    bool any() const
    {
        for (size_t i = 0; i < TAG_WORDS; ++i) if (w[i]) return true;
        return false;
    }
    // Early-out on the first overlapping word -- acquire() calls this once per
    // live slot per event, the one hot path on this type.
    bool intersects(const TagMask& o) const
    {
        for (size_t i = 0; i < TAG_WORDS; ++i) if (w[i] & o.w[i]) return true;
        return false;
    }
    TagMask& operator|=(const TagMask& o)
    {
        for (size_t i = 0; i < TAG_WORDS; ++i) w[i] |= o.w[i];
        return *this;
    }
    friend TagMask operator|(TagMask a, const TagMask& b) { a |= b; return a; }
    explicit operator bool() const { return any(); }
};
static_assert(::std::is_trivially_copyable_v<TagMask>,
              "TagMask rides inside GapSlot across DSO boundaries");
} // namespace ETCS
#include <atomic>
#include "MirrorBuffer.h"
// A MODULE'S FILE NAME: <Name>.so beside the loader; on Android lib<Name>.so, the only names an APK unpacks
// into the app's native folder.
#if defined(__ANDROID__)
#define ETCS_DL_PREFIX "lib"
#else
#define ETCS_DL_PREFIX ""
#endif
// <cxxabi.h> at FILE scope: included inside namespace ETCS it opens ETCS::std wherever
// the standard library has not already pulled it in [libc++, the Android NDK], and every plain std:: in
// ETCS then resolves to that empty namespace. libstdc++ always has it included earlier, which hides this.
#if defined(__GNUC__) && !defined(__EMSCRIPTEN__)
#include <cxxabi.h>
#endif
namespace ETCS
{
class Entity;
class Root;      // defined at the bottom of Entity.h; LifetimeOwner needs it
                 // only as a tagged pointer member.
class TagManager;
class EventNode; // registerLoader takes EventNode&, defined in DynamicLoader.h
struct Module;   // ModuleBundle holds a Module*, LifetimeOwner::module()
                 // returns Module&, both ahead of Module's definition below.
struct WorkBundle;
struct ModuleBundle;
// cxxabi demangle is host-only: under emscripten, including <cxxabi.h>
// conflicts with libc++'s exception_ptr declaration of
// __cxa_init_primary_exception (void* vs __cxa_exception* return types).
#if defined(__GNUC__) && !defined(__EMSCRIPTEN__)
inline ::std::string demangle(const char* name) {
    int status = -1;
    char* demangled = abi::__cxa_demangle(name, NULL, NULL, &status);
    ::std::string result = (status == 0) ? demangled : name;
    free(demangled);
    return result;
}
#else
inline ::std::string demangle(const char* name) { return name; }
#endif
template<typename K, typename V>
struct FlatMap {
    struct Pair {
        K first;
        V second;
    };
    Pair* data = nullptr;
    uint32_t size = 0;
    uint32_t capacity = 0;
    static inline MemoryArena* arena = nullptr;
    static void setArena(MemoryArena* arena_ptr) { arena = arena_ptr; }
    size_t count(const K& key) const { 
        return (this->find(key) != this->end()) ? 1 : 0; 
    }
    // Inserts a default value if absent, mimicking ::std::map.
    V& operator[](const K& key) {
        Pair* it = find(key);
        if (it != end()) return it->second;
    
        if (!arena) {
            ::std::cerr << "\n[ETCS FATAL ERROR]: FlatMap Arena Violation\n"
                      << "-------------------------------------------\n"
                      << "Map Type: FlatMap<" << demangle(typeid(K).name()) 
                      << ", " << demangle(typeid(V).name()) << ">\n"
                      << "Status:   Attempted insertion but 'arena' pointer is NULL.\n"
                      << "Context:  This usually happens during global static registration.\n"
                      << "Fix:      Call FlatMap::setArena(&arena) before this access.\n"
                      << "-------------------------------------------\n" << ::std::endl;
            throw ::std::logic_error("ETCS::FlatMap - Null MemoryArena during insertion.");
        }
        insert(arena, key, V{});
        return find(key)->second; 
    }
    // Read-only path for the validator.
    const V& operator[](const K& key) const {
        const Pair* it = find(key);
        if (it == end()) {
            static const V empty_val{};
            return empty_val;
        }
        return it->second;
    }
    const Pair* find(const K& key) const {
        uint32_t low = 0, high = size;
        while (low < high) {
            uint32_t mid = low + (high - low) / 2;
            if (data[mid].first < key) low = mid + 1;
            else if (key < data[mid].first) high = mid;
            else return &data[mid];
        }
        return end();
    }
    Pair* find(const K& key) {
        return const_cast<Pair*>(static_cast<const FlatMap*>(this)->find(key));
    }
    Pair* begin() { return data; }
    Pair* end()   { return data + size; }
    const Pair* begin() const { return data; }
    const Pair* end()   const { return data + size; }
    void reserve(MemoryArena* arena_ptr, uint32_t new_capacity) {
        if (new_capacity <= capacity) return;
        arena = arena_ptr;
        Pair* new_data = (Pair*)arena->allocateRaw(new_capacity * sizeof(Pair), alignof(Pair));
        if (data && size > 0) {
            ::std::memcpy((void*)new_data, (const void*)data, size * sizeof(Pair));
        }
        data = new_data;
        capacity = new_capacity;
    }
    void insert(MemoryArena* arena_ptr, K key, V value) {
        arena = arena_ptr;
        if (size >= capacity) {
            reserve(arena, (capacity == 0) ? 8 : capacity * 2);
        }
        uint32_t i = size;
        while (i > 0 && key < data[i-1].first) {
            ::std::memmove((void*)&data[i], (const void*)&data[i-1], sizeof(Pair));
            i--;
        }
        
        new (&data[i].first) K(key);
        new (&data[i].second) V(value);
        size++;
    }
};
using Manifest = FlatMap<ETCS::Buffer, ETCS::Buffer>; // dependent headers -> hashes

// A HEADER:/ONTOLOGY: entry disagreed -- loader and module built for
// different epochs. Never an ordinary load failure (missing .so, missing
// export): attachModule (DynamicLoader.h) handles this one distinctly.
struct ManifestMismatchException : ::std::runtime_error
{
    using ::std::runtime_error::runtime_error;
};

// Compares `theirs` against `ours` and returns true iff a CORE:/HEADER:/
// ONTOLOGY: (contract) key disagrees -- a plain [DIFF] on any other key is
// informational only. Logs the rows that differ and nothing when none does:
// the loader's half says once that a module matched (validateManifest).
// Symmetric by construction: pass your own manifest as `ours` regardless of
// which side you're on. Both the loader (Module::validateManifest) and a
// module's own RegisterDynamicLoader handshake (DynamicLoader.h) call this
// independently against the other side's manifest, so a bad build can't slip
// through by only one side checking.
inline bool compareManifests(Manifest& ours, Manifest* theirs, const ::std::string& label)
{
    bool mismatch_found = false;
    for (auto const& [key_c, their_hash_c] : *theirs)
    {
        // A key only the other side has is its own, not a disagreement.
        if (!ours.count(key_c)) continue;
        const ::std::string our_hash(ours[key_c]);
        const ::std::string their_hash(their_hash_c);
        if (our_hash == their_hash) continue;
        const ::std::string key(key_c);
        /*
     * CORE COUNTS AS A CONTRACT, and leaving it out is a hole.
     *
     * ONTOLOGY and HEADER are contracts because they define DISPATCH SHAPES.
     * Treating core as informational on the reasoning that it is
     * implementation is the wrong distinction, because core is where the types
     * that CROSS THE DSO BOUNDARY live. A layout disagreement is the same
     * failure one level down and presents worse: a wrong vtable slot usually
     * crashes, a wrong function-pointer slot in a plain struct quietly does
     * something else.
     *
     * The cost is that a partial rebuild after a core change refuses to run
     * instead of running wrongly. Deliberate trade.
     */
        bool is_contract = (key.rfind("ONTOLOGY:", 0) == 0 || key.rfind("HEADER:", 0) == 0
                         || key.rfind("CORE:", 0) == 0);
        if (is_contract)
        {
            mismatch_found = true;
            ETCS_LOG("FATAL", "Interface mismatch (" << label << ") -- Key: " << key
                << "  Ours: " << our_hash << "  Theirs: " << their_hash);
        }
        else
            ETCS_LOG("ManifestCheck", "[ DIFF ] (" << label << ") -- Key: " << key
                << "  Ours: " << our_hash << "  Theirs: " << their_hash);
    }
    return mismatch_found;
}
using MakeFunc = ETCS::Entity*(*)(ETCS::Buffer&); // constructs child through referent entity*
using MakeChildFunc = ETCS::Entity*(*)(ETCS::Entity*);
using WorkFunc = void(*)(ETCS::Entity*, ETCS::Buffer&, ETCS::SignalContext);
using StreamFunc = void(*)(ETCS::Entity*, ETCS::MBuffer&, ETCS::SignalContext);
// ---------------------------------------------------------------------------
// Scope — per-entity registry of every in-flight stream call's SignalContext.
//
// ORDERED, not a hash map, and that ordering is load-bearing: entries sit in
// creation order, and a call's POSITION among the live entries sharing its
// label is the only explicit record this structure keeps of the causal
// sequence that produced them. Reading the list top to bottom tells you which
// Listen started first. That is also the addressing scheme the shell uses --
// (label, index), two separate inputs, never one compound key.
//
// Position SHIFTS when an earlier sibling exits, deliberately. The question a
// shell user can act on is "which of the ones running right now", not "which
// slot did a since-dead call occupy", so a stable-with-holes numbering would
// preserve a fact about the dead at the cost of the fact about the living.
// The volatility this introduces is the same one RID lookups already have
// everywhere else here, handled the same way: re-read the list, then act.
//
// Identity is therefore NOT position. Each entry carries a monotonic `id`,
// assigned at registration and never reused, which is what ScopeTag holds and
// unregisters by. This is not redundancy -- ScopeTag is MOVE-constructed into
// the pool lambda in DEFINE_STREAM_FUNC_PRODUCE, so its own address changes
// after it registers, and any identity derived from position would be
// invalidated by an unrelated sibling exiting. The id is internal and never
// displayed; drift in it is meaningless.
//
// The REPL-visible flag is "active_scope_<label>" with no address at all,
// shared by every live call of that label. Removing it (Entity::removeTag)
// interrupts ALL of them -- the coarse verb. Targeting one goes through
// interruptAt(label, index) instead. Two granularities, two interfaces, rather
// than one interface that could only ever express the fine one.
//
// A plain by-value member on Entity (Entity::scope_), not an addTag'd child:
// it needs none of the ontology machinery (T::TAG, the blocking AddTagEvent
// round-trip, RIDList registration, RID addressability) and exists only so
// teardown can reach every in-flight call's context.
//
// No lock of its own -- protected by Entity's m_tagMutex, same as
// flags_/tags/typed_children_. Every method assumes the caller holds it.
// ---------------------------------------------------------------------------
struct Scope
{
    // Each scope owns its OWN interrupt flag, and the context handed to the
    // developer body points local authority at that flag while inheriting the
    // caller's authority through `up`.
    //
    // The CALLER's own .interrupt would not do. For a REPL dispatch the
    // caller's context comes from WIRE_CONTEXT(), whose .interrupt is null, so
    // interruptLabel/interruptAll would silently do nothing. Were it non-null
    // it would be &g_sig_int -- interrupting one scope would raise a
    // process-wide SIGINT.
    struct Entry
    {
        // The flag, and a snapshot of the caller's context, NOT a pointer to
        // it: DEFINE_STREAM_FUNC_PRODUCE moves its ScopeTag into a pool lambda
        // that runs after the trampoline frame has returned. In a record of
        // their own because the body's context points at both and may outlast
        // this entry, whose place in the vector moves as well.
        ScopeHold     record;
        ::std::string label;   // bare, no prefix and no address -- "Listen"
        uint64_t      id = 0;  // see the struct comment: identity, not position
        void raise() const { record->flag.store(1, ::std::memory_order_release); }
    };
    // In creation order, with O(1) indexed access.
    ::std::vector<Entry> entries;
    uint64_t next_id_ = 1;
    struct Registration
    {
        SignalContext ctx;
        uint64_t      id             = 0;
        bool          first_of_label = false; // caller should addTag the flag
    };
    struct Removal
    {
        bool        found         = false;
        bool        last_of_label = false;    // caller should removeTag the flag
        ::std::string label;
    };
    // `label` is the bare action name ("Listen"), never a prefixed or
    // address-bearing string. first_of_label tells ScopeTag whether to raise
    // the shared flag -- computed here, under the caller's lock, rather than
    // by a separate check-then-act on ScopeTag's side that two concurrent
    // registrations could interleave.
    Registration registerContext(const ::std::string& label, const SignalContext& incoming)
    {
        Registration r;
        r.first_of_label = true;
        for (const auto& e : entries)
            if (e.label == label) { r.first_of_label = false; break; }
        Entry entry;
        entry.record = ScopeHold(new ScopeRecord);
        entry.label  = label;
        entry.id     = next_id_++;
        entry.record->called_with = incoming;
        r.ctx           = incoming;
        r.ctx.scope     = entry.record;
        r.ctx.interrupt = &entry.record->flag;
        r.ctx.setParent(&entry.record->called_with);
        r.ctx.closure_root = false;   // in the caller's closure, and no edge of one
        r.id = entry.id;
        entries.push_back(::std::move(entry));
        return r;
    }
    // By id, never by position -- see the struct comment. found == false is
    // not an error: interruptLabel/interruptAll may have won the race against
    // this call's natural completion, which is fine either way.
    Removal unregisterContext(uint64_t id)
    {
        Removal r;
        for (auto it = entries.begin(); it != entries.end(); ++it)
        {
            if (it->id != id) continue;
            r.found = true;
            r.label = it->label;
            entries.erase(it);   // shifts every later entry down by one --
                                 // the intended renumbering, see struct comment
            break;
        }
        if (!r.found) return r;
        r.last_of_label = true;
        for (const auto& e : entries)
            if (e.label == r.label) { r.last_of_label = false; break; }
        return r;
    }
    bool live(const ::std::string& label) const
    {
        for (const auto& e : entries) if (e.label == label) return true;
        return false;
    }
    // The COARSE verb -- every live call carrying this label. What removing
    // the shared "active_scope_<label>" flag means. Returns how many were
    // signalled, so tagModifyImpl knows whether this key was a scope at all or
    // should fall through to ordinary flag removal.
    size_t interruptLabel(const ::std::string& label)
    {
        size_t n = 0;
        for (auto& e : entries)
            if (e.label == label) { e.raise(); ++n; }
        return n;
    }
    // The FINE verb -- one specific call, addressed by its position among the
    // live entries sharing `label`, in creation order. Both verbs only ever
    // REQUEST; removal from this registry happens in ~ScopeTag, when the call
    // actually returns.
    bool interruptAt(const ::std::string& label, size_t index)
    {
        size_t seen = 0;
        for (auto& e : entries)
        {
            if (e.label != label) continue;
            if (seen++ != index)   continue;
            e.raise();
            return true;
        }
        return false;
    }
    // Signals every registered scope: a Delete, from drainEntityScopes before
    // destruction begins.
    void interruptAll()
    {
        for (auto& e : entries) e.raise();
    }
    // The same for those not told yet: who passes a stop on, rather than asking
    // for one, adds nothing to the count of a call that has heard it.
    void tellAll()
    {
        for (auto& e : entries) e.record->flag.tell();
    }
    // Read-only enumeration for the shell. index is computed here, on read,
    // exactly as interruptAt resolves it -- so what a user sees and what a
    // subsequent kill targets are produced by the same walk, and can only
    // disagree if something exited in between (which is the accepted
    // volatility, not a discrepancy in the addressing).
    struct View
    {
        ::std::string label;
        size_t      index       = 0;
        bool        interrupted = false; // already asked to stop, hasn't returned yet
    };
    void collect(::std::vector<View>& out) const
    {
        ::std::unordered_map<::std::string, size_t> counters;
        for (const auto& e : entries)
            out.push_back(View{e.label, counters[e.label]++,
                               e.record->flag.load(::std::memory_order_acquire) != 0});
    }
    bool empty() const { return entries.empty(); }
};
// ---------------------------------------------------------------------------
// ActivePairModuleMask / PairScope — MODULE-scope mask of the stream pair whose
// body is running on THIS thread; empty outside one.
//
// Set by the trampoline around the call body rather than by ScopeTag, because
// PRODUCE move-constructs its ScopeTag into a pool lambda -- the constructing
// thread is not the body's thread, and the body's thread is the one that fires
// the loader events this has to reach.
//
// Every module-side *Event::operator()() copies it into
// DLInEvent::origin_extra_mask, which OriginScopeMask ORs into the loader's
// ordering mask. So while a cross-module pair is live, an event stepping up
// from either side is ordered against BOTH modules and a RequestUnload for the
// far side cannot commute past a call still using it. Saved and restored, not
// cleared, so nesting unwinds.
inline ETCS::TagMask& ActivePairModuleMaskRef()
{
    thread_local ETCS::TagMask m{};
    return m;
}
inline const ETCS::TagMask& ActivePairModuleMask() { return ActivePairModuleMaskRef(); }
struct PairScope
{
    ETCS::TagMask saved;
    explicit PairScope(const ETCS::TagMask& m) : saved(ActivePairModuleMaskRef())
    { ActivePairModuleMaskRef() = m; ETCS_TRACK(mine = m;) }
    ~PairScope()
    {
        ETCS_TRACK(if (::std::memcmp(&ActivePairModuleMaskRef(), &mine, sizeof mine) != 0)
                       ScopeTracker::wrong("PairScope", "", "closed after another was opened in it and left open");)
        ActivePairModuleMaskRef() = saved;
    }
    ETCS_TRACK(ETCS::TagMask mine;)
    PairScope(const PairScope&)            = delete;
    PairScope& operator=(const PairScope&) = delete;
};
// ---------------------------------------------------------------------------
// CausalEdge — the ordering mask of the WORK FUNCTION running on this thread.
//
// ── WHY THIS EXISTS ────────────────────────────────────────────────────────
//
// TAG_CLOSURE (ETCS_API.h) is accumulated per TYPE and never cleared: every
// type any member of Camera3D ever reached, unioned for the life of the
// process. So `SetPosition` and `Render` emit the SAME ordering mask, and a
// position write serializes against a projection it cannot touch.
//
// That is not the price of the guarantee; it is the union being far wider
// than the dependency it stands for.
//
// ── WHAT REPLACES IT ───────────────────────────────────────────────────────
//
// The mask of one INVOCATION, discovered rather than declared.
//
// Declared was the obvious alternative and it is worse: a macro cannot see its
// own body (which is exactly why TAG_CLOSURE is accumulated at runtime in the
// first place), so declaring would move the closure from something the system
// observes to something a developer maintains, where under-declaring silently
// loses ordering.
//
// It does not have to be declared, because every acquisition already passes
// through machinery we own -- Entity::call, addTagTrampoline<T>, and the
// work-function trampolines that already push thread-local RAII scopes
// (ScopeTag and PairScope, above). This is that pattern, generalised from a
// CARRIER to an ACCUMULATOR.
//
// ── EDGES, NOT CLOSURE ─────────────────────────────────────────────────────
//
// A frame does NOT inherit what its callees touched, and this is the whole
// reason it stays small.
//
// The tempting rule is transitive: if A calls C and C writes X, then A touches
// X. It is also the disease -- a transitive union per invocation is the
// per-type union computed more often, and it reintroduces exactly the width
// this exists to remove.
//
// It is unnecessary because the reaction inside C is ITSELF an ordered event
// through this same machinery, carrying its own frame and its own mask, and it
// serializes against whatever it genuinely interacts with. A only needs the
// EDGE to C. Ordering composes along the path; it does not need to be
// flattened into the node.
//
// So push() starts EMPTY rather than inheriting, and pop() restores the parent
// without folding into it. The graph is the composition.
//
// ── WARM-UP FAILS SHUT ─────────────────────────────────────────────────────
//
// The first invocation of a work function has touched nothing yet, so it has
// no edge set to offer and falls back to the type's full closure. Settled from
// the second invocation onward. That is the same shape TAG_CLOSURE already
// has -- it starts empty and grows -- so it is not a new hazard, but it does
// mean the narrow mask is an optimisation over a correct-and-wide default
// rather than a replacement for one.
// ---------------------------------------------------------------------------
struct CausalEdgeFrame
{
    // What THIS invocation has acquired so far. Starts empty; never inherits.
    ETCS::TagMask accumulated{};
    // The settled answer from previous invocations of this same work function,
    // or empty while unsettled. Read by myTagClosure while the frame is live.
    ETCS::TagMask settled{};
    bool          has_settled = false;
    // Where to fold `accumulated` on the way out -- the per-(Type, Action)
    // statics the DEFINE_WORK_FUNC macros declare. Null for a frame with
    // nowhere to record (a nested helper that is not itself a work function).
    ::std::atomic<uint64_t>* store_w   = nullptr;
    ::std::atomic<bool>*     store_set = nullptr;
};

inline CausalEdgeFrame*& ActiveCausalEdgeRef()
{
    thread_local CausalEdgeFrame* f = nullptr;
    return f;
}
inline CausalEdgeFrame* ActiveCausalEdge() { return ActiveCausalEdgeRef(); }

// Records an acquisition against the innermost live frame. Called from
// addTagTrampoline<T> alongside the type-level noteAcquires, which stays as
// the wide fallback the warm-up path needs.
inline void NoteCausalEdge(const ETCS::TagMask& other)
{
    if (!other.any()) return;
    if (CausalEdgeFrame* f = ActiveCausalEdgeRef()) f->accumulated |= other;
}

struct CausalScope
{
    CausalEdgeFrame  frame;
    CausalEdgeFrame* saved;

    CausalScope(::std::atomic<uint64_t>* store_w, ::std::atomic<bool>* store_set)
        : saved(ActiveCausalEdgeRef())
    {
        frame.store_w   = store_w;
        frame.store_set = store_set;
        if (store_set && store_set->load(::std::memory_order_acquire))
        {
            for (size_t i = 0; i < ETCS::TAG_WORDS; ++i)
                frame.settled.w[i] = store_w[i].load(::std::memory_order_relaxed);
            frame.has_settled = true;
        }
        // EMPTY, not inherited -- see "EDGES, NOT CLOSURE" above.
        ActiveCausalEdgeRef() = &frame;
    }

    ~CausalScope()
    {
        // Fold this invocation's edges into the per-action record. Monotonic
        // and never cleared, for TAG_CLOSURE's own reason: a function that
        // reached something once may reach it again, and un-setting is the one
        // fail-open move available here.
        if (frame.store_w && frame.accumulated.any())
        {
            for (size_t i = 0; i < ETCS::TAG_WORDS; ++i)
                if (frame.accumulated.w[i])
                    frame.store_w[i].fetch_or(frame.accumulated.w[i],
                                              ::std::memory_order_relaxed);
            if (frame.store_set)
                frame.store_set->store(true, ::std::memory_order_release);
        }
        else if (frame.store_set && !frame.store_set->load(::std::memory_order_acquire))
        {
            // Ran and touched nothing. That IS the answer for this function and
            // it is the most valuable one -- a work function with no edges
            // orders against nothing but its own type. Marked settled so the
            // second invocation stops falling back to the type-wide closure.
            frame.store_set->store(true, ::std::memory_order_release);
        }
        // Restore WITHOUT folding into the parent: the parent's edge to this
        // callee is recorded at the acquisition site, not by inheriting here.
        ETCS_TRACK(if (ActiveCausalEdgeRef() != &frame)
                       ScopeTracker::wrong("CausalScope", "", "closed after another was opened in it and left open");)
        ActiveCausalEdgeRef() = saved;
    }

    CausalScope(const CausalScope&)            = delete;
    CausalScope& operator=(const CausalScope&) = delete;
};

// CausalEdgeMask — the ordering mask for an event emitted right here, ACQUIRED
// at the emit site rather than threaded down to it.
//
// `own` is the emitting type's identity bit, which is in the answer
// unconditionally: two operations on one entity must serialize whatever either
// of them reaches. `fallback` is the wide-but-correct mask to use while no
// causal frame has settled -- outside a work function entirely, or on a
// function's FIRST invocation, which has not yet observed what it touches.
// Wide and correct until narrow and correct exists; never narrow and wrong.
//
// Read ambiently, on the precedent already at eight module-side event sites in
// DynamicLoader.h:
//
//     evt.origin_extra_mask = ETCS::ActivePairModuleMask();
//
// The pair mask is not a parameter of anything -- an event that fires from
// inside a stream body picks it up from the thread it is on. The causal edge is
// the same kind of fact about the same thread, so it rides the same way. That
// keeps the emit sites (Entity::addTag/removeTag) saying only what they mean
// and gives any future event kind the mask for the cost of one line.
inline ETCS::TagMask CausalEdgeMask(const ETCS::TagMask& own,
                                    const ETCS::TagMask& fallback)
{
    const CausalEdgeFrame* f = ActiveCausalEdgeRef();
    if (f && f->has_settled) return own | f->settled;
    return fallback;
}
// ScopeTag — RAII guard around one stream call's body, auto-injected by
// DEFINE_STREAM_FUNC_PRODUCE/_CONSUME. Construction flips the REPL-visible
// "active_scope_<label>" flag AND registers this call's context into
// the owning entity's Scope; destruction reverses both.
//
// Move-constructible, not move-assignable. That is what lets PRODUCE's
// trampoline construct (and register) one on the CALLING thread before
// enqueue, then transfer it into the pool lambda -- closing the window where
// a body is enqueued but not yet registered. The move nulls the source's `e`
// so the husk's destructor is a no-op rather than a double-unregister.
// ---------------------------------------------------------------------------
struct ScopeTag
{
    static constexpr const char* kPrefix = "active_scope_";
    /*
 * Identity, not a pointer, because of when ~ScopeTag runs. A ScopeTag lives for
 * a stream call's whole body -- a frame clock lasts as long as its window -- so
 * the destructor runs in the trampoline's epilogue, and for an edge that ended
 * BECAUSE its entity retired, that entity is what just went away. Dereferencing
 * `e` there (unregisterScope, then removeTag) is two crash sites: the second
 * shows up as tagModifyImpl on the ordering thread, servicing an event whose
 * target is gone.
 *
 * `e` remains for construction and as the moved-from sentinel only.
 */
    // The body is in its module's code for as long as it has a scope. First, so it
    // goes last.
    ModuleCall    call;
    ETCS::Entity* e;
    // ETCS_RID_SIZE rather than ETCS::RID: RIDList.h, where the alias lives,
    // is included after this header. Same type, spelled with what is in scope.
    ETCS_RID_SIZE rid = 0;
    ETCS::Buffer  conjugate_key;
    ETCS::Buffer  tag;
    // The derived context for this call (see Scope::registerContext). Held by
    // value and copied on move: it is only pointers, and the flag it points at
    // lives in the entity's Scope, never in this guard.
    ETCS::SignalContext scope_ctx;
    // Registry identity, assigned by Scope::registerContext and COPIED on
    // move. This is why identity can't be `this`: PRODUCE's trampoline
    // move-constructs this guard into a pool lambda after it has already
    // registered, so its address changes while the registry entry does not.
    // Nor can it be position -- an unrelated sibling exiting renumbers every
    // later entry, and this guard's destructor would then unregister someone
    // else's call. Never displayed anywhere; the shell addresses scopes by
    // (label, index) instead.
    uint64_t scope_id = 0;
    // TAG-scope bits beyond this entity's own closure. The pair's tag mask for
    // a stream call; empty for every other ScopeTag, hence the default. OR'd
    // with myTagClosure() by Entity::addTag/removeTag's mask overloads, and
    // held so the destructor's removeTag matches the constructor's addTag. Tag
    // scope is correct here: TagModifyEvent never leaves its module.
    ETCS::TagMask extra_mask;
    ETCS_TRACK(uint64_t opened_in = 0;)   // the call it was opened in
    ScopeTag(ETCS::Entity* entity, const char* label, const ETCS::SignalContext& ctx,
             const ETCS::TagMask& extra = ETCS::TagMask{});
    ~ScopeTag();
    ScopeTag(const ScopeTag&)            = delete;
    ScopeTag& operator=(const ScopeTag&) = delete;
    ScopeTag(ScopeTag&& other) noexcept
        : call(::std::move(other.call)), e(other.e), rid(other.rid), conjugate_key(other.conjugate_key),
          tag(other.tag), scope_ctx(other.scope_ctx),
          scope_id(other.scope_id), extra_mask(other.extra_mask)
    {
        ETCS_TRACK(opened_in = other.opened_in;)
        other.e = nullptr;
    }
    const ETCS::SignalContext& ctx() const { return scope_ctx; }
    static bool anyActive(ETCS::Entity* entity);
};
/*
 * A CALL OF A WORK FUNCTION, BODY AND TRAMPOLINE. A body can return while what
 * it set off is still in somebody else's hands: it took in an input, and a store
 * is still writing it. What the body answered is not true yet, so whoever has
 * such a thing in hand holds the call (HoldCall), and the trampoline, which is
 * the outer closure, returns when the last hold is gone.
 *
 * A CALL NOBODY HOLDS OPENS NO SCOPE, and costs what it costs without this. A
 * Delete is a work function too, and one that stood on the entity it deletes
 * would wait for itself.
 *
 * A HELD ONE OPENS ITS SCOPE AFTER ITS BODY, on the entity the call is on, for
 * as long as it waits. So a Delete of that entity ends the wait, and stays until
 * it has ended. A body that deleted its own entity waits without one.
 *
 * A HOLD ENDS IN ONE OF TWO WAYS: what the call waits for is done, and the hold
 * is dropped; or it will not be done, and it is dropped by GiveUp. The one who
 * drops it crosses. There is no clock in this and no polling.
 *
 * THE CALL IS KNOWN BY ITS THREAD, to every module, through the loader's node
 * (EventNode::running_call). So an entity of another module that is gone into
 * directly finds the call too, whoever's it is: the innermost one that runs.
 *
 * WHAT IT DOES NOT SEE. What a stream's body takes in, or a task the call left
 * behind, holds nothing. And a call that nothing holds is not waited for by a
 * Delete.
 */
struct CallScope
{
    CallScope(ETCS::Entity* on, const char* label, const ETCS::SignalContext* called_with);
    // A stream's body, which is not the work function it may be run from.
    CallScope() : CallScope(nullptr, "", nullptr) {}
    ~CallScope() { running = outer; }
    CallScope(const CallScope&)            = delete;
    CallScope& operator=(const CallScope&) = delete;

    // After the body: returns once nothing holds the call. When something it
    // waited for will not be done, or it was told to stop first, `data` says
    // that and not what the body answered.
    void Settle(ETCS::Buffer& data) { if (held && !settled()) data.writeString(held->otherwise.buf); }

    static CallScope*& OnThisThread();

    ETCS::Entity*              e;      // null: nobody can hold it
    const char*                name;
    const ETCS::SignalContext* ctx;
    CallScope*&                running;   // this thread's slot, and what was in it
    CallScope*                 outer;

    struct Held
    {
        // Its count is how many hold the call, this one included; its flag is
        // raised when one of them gave up.
        ScopeHold     hold;
        // A copy: whoever said it may be of a module that goes first.
        ETCS::Buffer  otherwise;
        ETCS_RID_SIZE rid = 0;
        ETCS::Buffer  conjugate_key;
    };
    ::std::optional<Held> held;
private:
    bool settled();
};
// Hold the call that runs on this thread. Empty when none does, and on an
// ordering thread, which the scope would wait for. `otherwise` is what the call
// answers when this will not be done.
ScopeHold HoldCall(const char* otherwise);
inline void GiveUp(ScopeHold& call) { call->flag.tell(); call = ScopeHold(); }

using HashFunc = HASH_TYPE(*)();
using ModuleFunc = Manifest* (*) (ETCS::BBuffer&);
using ThreadpoolCleanFunc = void(*)();
struct WorkBundle
{
    ETCS::Buffer module_tag = "";
    ETCS::Buffer work_tag = "";
    const void* workFunc = nullptr;  // type-erased; WorkFunc/StreamFunc differ
    const HASH_TYPE hash = 0;
    const bool isStream = false;
    // What the action states about itself (ActionTakes, ETCS_API.h).
    const bool     produces = false;   // of a stream: the producing end
    ETCS::Buffer   takes = "";         // the fields as declared, "Buffer", or the frame's name
    const uint32_t frameBytes = 0;     // the frame's size, 0 when it is not stated
    
    WorkBundle(ETCS::Buffer m = "", ETCS::Buffer w = "", const void* f = nullptr, HASH_TYPE h = 0, bool stream = false,
               bool produce = false, ETCS::Buffer t = "", uint32_t frame = 0)
        : module_tag(::std::move(m)), work_tag(::std::move(w)), workFunc(f), hash(h), isStream(stream),
          produces(produce), takes(::std::move(t)), frameBytes(frame) {}
    
    /*
 * By RID, not by pointer, which follows from what this struct is: bookkeeping
 * for a TYPE's work function, outliving every instance it dispatches for. The
 * one instance-shaped thing in a call is the identity, and a RID is the stable
 * form -- a number into a live registry rather than an address into memory an
 * arena may have wiped.
 *
 * The resolution IS the liveness check. Either it resolves and the pointer is
 * good for this frame, or it does not and there is nowhere to dispatch. One
 * operation, one answer, one early exit.
 *
 * Concretely: the trampoline's first act is handler->getTrueType(), and a wiped
 * entity is non-null with a ZEROED VTABLE -- so its null guard passes and the
 * call faults on `call *0x20(%rax)` with rax=0. The registry stores what
 * getTrueType() returned at insert time, so resolving here removes the need for
 * that call rather than guarding it.
 */
    bool operator()(ETCS_RID_SIZE rid, const ETCS::Buffer& conjugate_key,
                    ETCS::Buffer& data, ETCS::SignalContext ctx = {});
    bool operator()(ETCS_RID_SIZE rid, const ETCS::Buffer& conjugate_key,
                    ETCS::MBuffer& data, ETCS::SignalContext ctx = {});
};
// Defined ahead of Module: Module's inline methods construct ModuleBundle by
// value, so it must be complete there. ModuleBundle needs only Module*.
struct ModuleBundle
{
    ETCS::Buffer tag = "";      // e.g. "SomeLocation" dll provides "SomeCitizen"
    Module* owner = nullptr;
    const HASH_TYPE hash = 0;
    const MakeFunc makeFunc = nullptr;
    /*
     * <Tag>_MakeChild, resolved WITH the rest of the catalog rather than at the
     * spawn that needs it. A receiver-scoped spawn (`main.spawn(Mod::Type x)`)
     * is the only thing that reaches for this symbol, and resolving it there
     * makes it the program's only dlsym after load -- which the browser cannot
     * afford: emscripten's dlsym blocks the calling thread until every other
     * live pthread has replayed the new table entry, and a thread that waits by
     * spinning rather than sleeping never replays it (see make_typed_child).
     * Resolved here it costs nothing at spawn time on either substrate.
     */
    const MakeChildFunc makeChildFunc = nullptr;
    const Manifest* actions_hashes = nullptr;
    ETCS::FlatMap<ETCS::Buffer, WorkBundle> actions;
    SignalContext ctx;
    ETCS::Buffer tagbuff;
        
    bool isActionStream(const ETCS::Buffer& action) const
    {
        auto it = actions.find(action);
        return it != actions.end() && it->second.isStream;
    }
    StreamFunc getStream(ETCS::Buffer action)
    {
        if (isActionStream(action)) return reinterpret_cast<StreamFunc>(const_cast<void*>(actions[action].workFunc));
        else return nullptr;
    }
    
    ETCS::Entity* operator()();
    // Carries the identity through rather than the pointer, for WorkBundle's
    // reason above -- this hop only routes to the right action and has no
    // business dereferencing anything on the way.
    bool operator()(ETCS_RID_SIZE rid, const ETCS::Buffer& conjugate_key,
                    const ETCS::Buffer& work, ETCS::Buffer& data, ETCS::SignalContext ctx = {});
    bool operator()(ETCS_RID_SIZE rid, const ETCS::Buffer& conjugate_key,
                    const ETCS::Buffer& work, ETCS::MBuffer& data, ETCS::SignalContext ctx = {});
};
// ── LifetimeOwner ─────────────────────────────────────────────────────────────
// A tagged reference to whichever kind of thing is serving as a Module's
// lifetime owner: a genuine Entity, or a bare Root. Also used wherever a caller
// hands either kind to the same Module-attachment machinery -- attachModule's
// `entity`, DLInEvent::bootstrap_root/resolve_target, LoadEvent::root,
// ResolveEvent::target, ExecutionContext::root_entity. All the same role:
// something that IS or MAY BECOME a Module's lifetime owner the moment
// attachModule finds that module vacant.
//
// Not an interface -- no virtual call anywhere, matching the zero-cost-dispatch
// stance. Just the kind-tag idiom DLInEvent::Kind already uses, so Module and
// attachModule don't each assume every owner is an Entity. A bare Root is
// not one.
//
// getRID()/module()/asEntity()/asRoot() are DEFINED in Entity.h after Root's
// class body -- the same out-of-line split Module's own methods use.
struct LifetimeOwner
{
    enum class Kind : uint8_t { None, Entity, Root };
    Kind kind = Kind::None;
    union
    {
        ETCS::Entity* as_entity;
        ETCS::Root*   as_root;
    };
    LifetimeOwner()                : as_entity(nullptr) {}
    LifetimeOwner(::std::nullptr_t)  : as_entity(nullptr) {}
    // Both check for null explicitly rather than unconditionally setting kind.
    // operator bool() and every `if (survivor)`/`if (entity)` branch rely
    // ENTIRELY on kind, never on the pointer -- so Kind::Entity with a null
    // as_entity would report "present" while holding nothing, and the first
    // .module()/.getRID()/.asEntity() dereferences null. That is exactly what
    // happens when findNextCandidateScope/findRootCandidate genuinely find
    // no survivor (the common case) and return nullptr into
    // promoteOrVacate(LifetimeOwner).
    LifetimeOwner(ETCS::Entity* e) : kind(e ? Kind::Entity : Kind::None), as_entity(e) {}
    LifetimeOwner(ETCS::Root* r)   : kind(r ? Kind::Root   : Kind::None), as_root(r) {}
    explicit operator bool() const { return kind != Kind::None; }
    // uint64_t, not ETCS::RID -- RID isn't visible this early in the include
    // chain. Entity::getRID() declares uint64_t for the same reason.
    uint64_t getRID() const;
    Module&  module()  const;
    // Throw on kind mismatch rather than returning a garbage reference: every
    // call site has a structural guarantee about which kind it holds
    // (spawn_tag non-empty implies Entity; is_lifetime_owner with a null
    // library_handle implies Root), so a mismatch means that guarantee broke.
    ETCS::Entity& asEntity() const;
    ETCS::Root&   asRoot()   const;
};
// ── Module ────────────────────────────────────────────────────────────────────
// Lives here, not DynamicLoader.h, because Entity needs Module COMPLETE at the
// point class Entity is declared -- Module is Entity's first member, not a
// separately-allocated pointer.
//
// registerLoader/getTagAddress/validateManifest/~Module are declared here and
// DEFINED in DynamicLoader.h: they need EventNode, SignalContext, and
// Entity::getManifest(), none of which exist yet in this include chain.
struct Module
{
    ::std::string      name           = "";
private:
    /*
 * PRIVATE so it cannot be closed from outside. Every dlclose/FreeLibrary
 * for a module goes through unmapLibrary() below -- that is the invariant,
 * and this access specifier is what enforces it rather than a convention
 * each call site has to remember.
 */
    library_handle_t library_handle = nullptr;
    // The sealed copy it is mapped from (core/Trust.h), closed with it. -1: none.
    int              library_fd     = -1;
public:
    bool hasLibrary() const { return library_handle != nullptr; }
    // The one way a freshly dlopen'd handle becomes this Module's. Asserts
    // nothing is already mapped: overwriting would leak the old mapping AND
    // strand whatever threads it started.
    void adoptLibrary(library_handle_t h, int fd = -1)
    {
        if (library_handle && library_handle != h)
            ETCS_LOG("DynamicLoader:Module",
                "adoptLibrary on '" << name << "' with a handle already mapped -- "
                "the previous mapping is being dropped without unmapLibrary().");
        library_handle = h;
        library_fd     = fd;
    }
    /*
 * THE teardown path for a mapped module, and the only place a library
 * handle is ever closed. Every step exists because skipping it breaks
 * something real, and the order is load-bearing:
 *   1. raise this module's own flags, so work it spawned observes the stop
 *      while its code is still mapped
 *   2. purge the loader's ridMirror rows published BY THIS MODULE -- their
 *      RIDLists live in this module's image, so a later bare-RID scan walks
 *      unmapped memory. By module, never by name: the name is shared across
 *      providers, and dropping by it takes other modules' live lists with it.
 *      Before the close, not after: the rows must not stay reachable once
 *      the code behind them is gone
 *   3. _Cleanup -- stops the module's ordering thread and drains its pool.
 *      Skip it and dlclose runs the DSO's static dtors, where ~EventStream
 *      joins a thread nobody told to stop: a hang, not a crash
 *   4. close, and null the handle so a second close is impossible
 * Defined in DynamicLoader.h (needs EventNode complete). `node` may be null
 * only when no EventNode exists to purge from.
 */
    void unmapLibrary(EventNode* node);
    ::std::string      filename       = "";
    ::std::vector<ETCS::Buffer> tags;
    bool validBinary = false;
    // Its place in the order modules were attached (LoaderStream::attached).
    // unload_modules lets go of them last to first.
    uint64_t attached_at = 0;
    // Every tag this module exports -> its fully-discovered ModuleBundle.
    //
    // A POINTER, allocated exactly once per module from module_arena and never
    // recreated or copied -- a hand-off copies this pointer, not the map. That
    // is what keeps every live entity's TagEntry::bundle valid across
    // hand-offs: those point INTO this map's entries, and its address never
    // changes while the module is loaded.
    ::std::unordered_map<::std::string, ModuleBundle>* type_catalog = nullptr;
    // This module's per-DSO MemoryArena::getInstance(), resolved once via the
    // Name##_GetArena export and cached here.
    MemoryArena* module_arena = nullptr;
    // The entity or Root whose own module_ member this Module's content
    // currently lives in. Transient in content (changes on every hand-off) but
    // a permanent part of every Module's shape. Read in ~Module()'s
    // Root-relinquish branch.
    LifetimeOwner hosting_entity;
    // Forwarding-proxy parent, always set the moment attachModule touches this
    // token, pointing at the one permanent loader-owned global Module for this
    // name. Every accessor defers to it unconditionally; no per-entity Module
    // holds real state (library_handle, module_arena, type_catalog).
    // Only the global instance has parent == nullptr.
    Module* parent = nullptr;
    // GLOBAL-INSTANCE-ONLY: which entity's or Root's module_ token is the
    // elected lifetime owner. Kind::None means never claimed, or between
    // owners (the window between the previous owner's ~Module() and either a
    // new spawn claiming it or RequestUnloadEvent finding it still empty).
    LifetimeOwner lifetime_owner;
    // GLOBAL-INSTANCE-ONLY: how many calls are in this module's code
    // (ModuleCall), and whether an unload found somebody there and left it to
    // the last one out to ask again.
    ::std::atomic<int>  calls_inside{0};
    ::std::atomic<bool> unload_waits{false};
    // PER-TOKEN-ONLY: true iff THIS token is what lifetime_owner points at on
    // the global instance. Checked in ~Module() to decide whether this
    // token's destruction triggers an election at all -- a token that was only
    // ever a proxy has nothing to do.
    bool is_lifetime_owner = false;
    // GLOBAL-INSTANCE-ONLY: its chain met this loader's below ACE's root -- this
    // loader's own build, or its builder's (core/Trust.h). Its entities are of
    // the local frame: no transport bridges them (MirrorBuffer::localFrame).
    bool local_only = false;
    SignalFlag interrupt{0}; // SIGINT
    SignalFlag terminate{0}; // SIGTERM
    SignalFlag hangup   {0}; // SIGHUP
    SignalFlag pause    {0}; // SIGTSTP
    SignalFlag resume   {0}; // SIGCONT
    SignalFlag user1    {0}; // SIGUSR1
    SignalFlag user2    {0}; // SIGUSR2
    Module(const Module&)             = delete;
    Module& operator=(const Module&)  = delete;
    Module(Module&&)                  = delete;
    Module& operator=(Module&&)       = delete;
    // The only constructor for an Entity-hosted token. Every entity's module_
    // is constructed this way in Entity's own ctor initializer list, giving
    // every entity a valid (if vacant) token from the moment it exists.
    Module(const ::std::string& modName, Entity& owner)
        : name(modName)
        , library_handle(nullptr)
        , filename(getBinDir() + ETCS_DL_PREFIX + name + DL_EXTENSION)
        , hosting_entity(&owner)
    {}
    // Root-hosted counterpart. Root does not derive from Entity, so ordinary
    // overload resolution on *this picks between the two.
    Module(const ::std::string& modName, Root& owner)
        : name(modName)
        , library_handle(nullptr)
        , filename(getBinDir() + ETCS_DL_PREFIX + name + DL_EXTENSION)
        , hosting_entity(&owner)
    {}
    // For the ONE permanent global instance per module name (loader-arena
    // allocated). It never lives inside any entity's or Root's module_ member,
    // so hosting_entity stays Kind::None.
    explicit Module(const ::std::string& modName)
        : name(modName)
        , library_handle(nullptr)
        , filename(getBinDir() + ETCS_DL_PREFIX + name + DL_EXTENSION)
        , hosting_entity(nullptr)
    {}
    // Defined in DynamicLoader.h. Body is just unmapLibrary(), reached only
    // by the global instance at process shutdown, and the Root-relinquish
    // branch. Election and vacate logic lives in MemoryArena's
    // run_entity_delete callback, which runs before ~Entity() ever does.
    ~Module();
    // Called by MemoryArena's run_entity_delete for a global-scope entity, and
    // by changeModuleImpl for a Root giving up its module. No-op if this token
    // was never the elected owner. Otherwise: promote survivor, or vacate and
    // fire a non-blocking RequestUnloadEvent. The search itself lives in
    // MemoryArena.h (Entity) or LoaderStream (Root).
    //
    // Body in DynamicLoader.h (needs RequestUnloadEvent).
    void promoteOrVacate(LifetimeOwner survivor);
    // Gives an already-constructed, still-vacant module_ its real identity.
    // Used once, by attachModule's bootstrap case.
    void setIdentity(const ::std::string& modName)
    {
        name     = modName;
        filename = getBinDir() + ETCS_DL_PREFIX + name + DL_EXTENSION;
    }
    const ::std::vector<ETCS::Buffer>& getTags()
    {
        if (parent) return parent->getTags();   // forwarding proxy
        if (tags.size() == 0)
        {
            if (discoverTags(tags) == nullptr)
                ETCS_LOG("DynamicLoader:Module", "Invalid locale...");
        }
        return tags;
    }
    // Use this rather than touching type_catalog directly on any Module that
    // might be a proxy. Anchor-only paths (catalogTypes, loadImpl) touch the
    // member directly since they only run on real anchors.
    ::std::unordered_map<::std::string, ModuleBundle>& catalog()
    {
        return parent ? parent->catalog() : *type_catalog;
    }
    const ::std::string& getFilename() const
    {
        return filename;
    }
    void* getTagFunction(const ::std::string& tag)
    {
#ifdef ETCS_LOADER
        if (!library_handle) return nullptr;
#ifdef _WIN32
        return reinterpret_cast<void*>(GetProcAddress(library_handle, tag.c_str()));
#else
        return dlsym(library_handle, tag.c_str());
#endif
#else
        (void) tag;
        return nullptr;
#endif
    }
    void cleanupModule()
    {
#ifdef ETCS_LOADER
        if (void* cleanupHandle = getTagFunction(name + "_Cleanup"))
            reinterpret_cast<ThreadpoolCleanFunc>(cleanupHandle)();
#endif
    }
    // Lazily allocates type_catalog once from module_arena (which must already
    // be set), then fills in any uncatalogued tags. Safe to call repeatedly --
    // existing entries are never rebuilt or moved.
    void catalogTypes()
    {
#ifdef ETCS_LOADER
        if (!type_catalog)
        {
            if (!module_arena)
            {
                ETCS_LOG("DynamicLoader:Module",
                    "catalogTypes: module_arena not set for '" << name
                    << "' -- cannot allocate persistent type_catalog.");
                return;
            }
            type_catalog = module_arena->allocate<::std::unordered_map<::std::string, ModuleBundle>>();
        }
        for (const auto& tag : getTags())
        {
            ::std::string tag_str = tag.toString();
            if (type_catalog->find(tag_str) == type_catalog->end())
                type_catalog->emplace(tag_str, getTagAddress(tag_str));
        }
#endif
    }
    Manifest* discoverTags(::std::vector<ETCS::Buffer>& vec)
    {
#ifdef ETCS_LOADER
        void* moduleFuncAddr = getTagFunction(name);
        if (!moduleFuncAddr)
            throw ::std::runtime_error(
                "Failed to find module discovery function '" + name + "' in " + getFilename());
        ModuleFunc moduleFunc = reinterpret_cast<ModuleFunc>(moduleFuncAddr);
        ETCS::BBuffer buff;
        Manifest* hashes = moduleFunc(buff);
        if (!hashes)
            throw ::std::runtime_error("Discover tags on " + name + " failed to provide a valid Manifest.");
        if (validateManifest(hashes))
            throw ManifestMismatchException("manifest mismatch loading " + name);
        ::std::stringstream ss(buff.toString());
        ::std::string tag_string;
        ETCS_LOG("DynamicLoader:Module", "Discovering tags provided by " << name);
        while (ss >> tag_string)
        {
            ETCS::Buffer tag_token(tag_string);
            vec.push_back(tag_token);
            ETCS_LOG("DynamicLoader:Module", " - tag: " << tag_token);
        }
        return hashes;
#endif
        (void)vec;
        return nullptr;
    }
    // Manifest tokens are UNQUALIFIED; the exported SYMBOLS are
    // Type-qualified (ETCS_MODULE_EXPORT_WORK explains why). The
    // qualification is reconstructed here, where `tag` is already in scope.
    Manifest* discoverActions(::std::string tag, ETCS::FlatMap<ETCS::Buffer, WorkBundle>& actions)
    {
#ifdef ETCS_LOADER
        using WorkFuncResolver   = WorkFunc (*)();
        using StreamFuncResolver = StreamFunc (*)();
        ::std::string workFuncSymbol = tag + "_List";
        void* workAddr = getTagFunction(workFuncSymbol);
        if (!workAddr)
            throw ::std::runtime_error("Failed to find '" + workFuncSymbol + "' in " + name);
        ModuleFunc moduleFunc = reinterpret_cast<ModuleFunc>(workAddr);
        ETCS::BBuffer buff;
        Manifest* actionsHashes = moduleFunc(buff);
        if (!actionsHashes)
            throw ::std::runtime_error(
                "Discover actions on " + name + "." + tag + " failed to provide a valid Manifest.");
        ::std::stringstream ss(buff.toString());
        ::std::string workToken, end, takes;
        uint32_t frameBytes = 0;
        // A line each: the token, then what the action states (ETCS_WRITE_WORK_TOKEN).
        while (ss >> workToken >> end >> frameBytes >> ::std::ws && ::std::getline(ss, takes))
        {
            ::std::string baseName;
            bool isStream;
            if (workToken.size() > 5 &&
                workToken.compare(workToken.size() - 5, 5, "_Work") == 0)
            {
                isStream = false;
                baseName = workToken.substr(0, workToken.size() - 5);
            }
            else if (workToken.size() > 7 &&
                     workToken.compare(workToken.size() - 7, 7, "_Stream") == 0)
            {
                isStream = true;
                baseName = workToken.substr(0, workToken.size() - 7);
            }
            else
            {
                ETCS_LOG("DynamicLoader:Module",
                    "Malformed action token (expected '<Action>_Work' or '_Stream'): " << workToken);
                continue;
            }
            ::std::string foundAction      = tag + "_" + baseName + (isStream ? "_Stream" : "_Work");
            ::std::string foundActionsHash = tag + "_" + baseName + "_GetHash";
            void* foundWorkAddr = getTagFunction(foundAction);
            void* foundHashAddr = getTagFunction(foundActionsHash);
            if (!foundWorkAddr) {
                ETCS_LOG("DynamicLoader:Module",
                    "Could not find work function for token in discovery: " << foundAction);
                continue;
            }
            if (!foundHashAddr) {
                ETCS_LOG("DynamicLoader:Module",
                    "Could not find hash of work function for token in discovery: " << foundActionsHash);
                continue;
            }
            using HashFunc = HASH_TYPE(*)();
            const void* actualWork = isStream
                ? reinterpret_cast<const void*>(reinterpret_cast<StreamFuncResolver>(foundWorkAddr)())
                : reinterpret_cast<const void*>(reinterpret_cast<WorkFuncResolver>(foundWorkAddr)());
            HASH_TYPE actualWorkHash = reinterpret_cast<HashFunc>(foundHashAddr)();
            // In the module's arena, as the catalog that holds this table: both go with it.
            actions.insert(module_arena, ETCS::Buffer(baseName),
                {ETCS::Buffer(tag), ETCS::Buffer(baseName), actualWork, actualWorkHash, isStream,
                 end == "produce", ETCS::Buffer(takes), frameBytes});
        }
        return actionsHashes;
#endif
        (void) tag; (void) actions;
        return nullptr;
    }
    // Defined in DynamicLoader.h -- needs Entity::getManifest().
    bool validateManifest(Manifest* dllManifest);
    // Defined in DynamicLoader.h -- needs EventNode complete and
    // RootSignalContext().
    bool registerLoader(EventNode& st);
    // Defined in DynamicLoader.h -- same reasons as registerLoader.
    ETCS::ModuleBundle getTagAddress(const ::std::string& tag);
private:
    static const ::std::string& getBinDir() {
        static const ::std::string dir = []() -> ::std::string {
#if defined(__EMSCRIPTEN__)
            // Browser: no /proc/self/exe. Side modules are same-origin
            // relative paths resolved by Module.locateFile / emscripten dlopen.
            return "./";
#elif defined(_WIN32) || defined(_WIN64)
            char path[MAX_PATH];
            DWORD len = GetModuleFileNameA(NULL, path, MAX_PATH);
            if (len == 0) return ".\\";
            char* lastSep = strrchr(path, '\\');
            if (!lastSep) lastSep = strrchr(path, '/');
            if (lastSep) *(lastSep + 1) = '\0';
            else return ".\\";
            return ::std::string(path);
#else
            char path[PATH_MAX];
            ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
            if (len == -1) return "./";
            path[len] = '\0';
            char* lastSlash = strrchr(path, '/');
            if (lastSlash) *(lastSlash + 1) = '\0';
            else return "./";
            return ::std::string(path);
#endif
        }();
        return dir;
    }
};
}
#endif