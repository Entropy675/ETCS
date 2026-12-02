#ifndef ENTITY_H__
#define ENTITY_H__
#include "ETCS_API.h"
#include "../libs.h"
#include "Bundles.h"
#include "Provenance.h"
#include "ArenaAllocator.h"
#include "MemoryArena.h"
#include "RIDList.h"
#include "Reclaim.h"
/*
 * EventNode.h - needed for AddTagEvent (addTag<T>, below), EntityUnloadEvent
 * (operator delete, below), and for the EventNode::ridMap access in
 * ~Entity()'s module-registry cleanup.
 *
 * This is safe DESPITE EventNode.h -> EventStream.h -> ETCS_API.h ->
 * CommandExecutor.h -> Command.h -> Entity.h looking circular on paper:
 * in practice, Entity.h is never reached except via core_defs.h ->
 * ETCS_API.h first (every module .h starts with that), so by the time
 * we're here, ETCS_API.h's include guard is ALREADY set. EventStream.h's
 * own #include "ETCS_API.h" is therefore a no-op, and the chain never
 * actually loops back into Entity.h.
 */
#include "EventNode.h"
#include <iostream>
#include <vector>
#include <memory>   // restoreValues posts its events
#include <mutex>   // resolvePairModuleMask's cache
#include <thread>  // the loader stream pair waits out its producer body
#include <chrono>
#include <string>
#include <algorithm>
#include <array>
#include <set>
#include <map>
#include <unordered_map>   // the region-digest table below
#include <cstring>
#include <new>
namespace ETCS
{
inline ETCS::Buffer source()
{
    return ETCS::Buffer(BASE_SOURCE_STRING);
}
inline HASH_TYPE GenerateEnvironmentSignature(const ETCS::Buffer& uniqueName);
/*
 * -----------------------------------------------------------------------
 * generateRID<Derived>() - process-wide, per-(module,tag)-type unique RID
 * generator. A free function template at namespace scope, NOT a member
 * of Entity (it used to be a protected static member template; moved out
 * so Root -- which no longer derives from Entity -- can still reach it
 * directly, the same way every real ontology leaf type already does via
 * WIRE_TYPE_IDENTITY's own macro expansion).
 *
 * Deliberately NOT marked `static`: this is a template, and non-static
 * free function templates already get the same weak/"vague" linkage a
 * member template does -- exactly one shared instantiation (and
 * therefore one shared `counter`) per (Derived) across every translation
 * unit that instantiates it within the same link unit, deduplicated by
 * the linker. Marking this `static` would give it internal linkage
 * instead, meaning every .cc file that instantiates generateRID<SameType>
 * would get its OWN private copy of `counter` -- silently fragmenting
 * RID generation for any module whose leaf types happen to be
 * referenced from more than one of its own translation units. That
 * would ALSO be a correctness regression against a hard invariant this
 * process depends on: two identical runs of the same .etcs script must
 * produce the identical RID sequence for the identical sequence of type
 * creations (deterministic seed from ETCS_MODULE_NAME + Derived::TAG,
 * deterministic incrementing counter -- no clock, no address, no
 * randomness of any kind enters this computation, ever). A fragmented,
 * per-TU counter would silently break that determinism the instant a
 * module's leaf types were referenced from two .cc files instead of one.
 *
 * Each dlopen'd module gets its own independent instantiation regardless,
 * matching how MemoryArena::getInstance()/EventNode::getInstance() are
 * already independently-scoped per module. What guarantees it on every
 * platform is -fvisibility=hidden, which makes the definition local to its
 * image: natively RTLD_LOCAL would keep the copies apart even without it,
 * but under wasm dylink hidden is the ONLY thing that does -- a
 * default-visibility definition is reached through the GOT and resolves to
 * the loader's copy, seed and counter both. This was already true of the
 * original member-template version and is unaffected by moving it out of
 * Entity.
 */
template<typename Derived>
inline uint64_t generateRID()
{
    static const uint64_t rid_seed = [](){
        char composed[256];
        ::std::snprintf(composed, sizeof(composed), "%s.%s",
            ETCS_MODULE_NAME, Derived::TAG); // module name is defined in module decl
        return XXH64(composed, ::std::strlen(composed), 0);
    }();
    static ::std::atomic<uint64_t> counter{0};
    uint64_t idx = counter.fetch_add(1, ::std::memory_order_relaxed);
    return XXH64(&idx, sizeof(idx), rid_seed);
}
/*
 * streamPairMask<P,C> - TAG-scope ordering bits for a stream pair: the two
 * types' CLOSURES, not their bare bits, since the call body runs their code and
 * touches what they reach.
 *
 * NOT memoized, deliberately. TAG_CLOSURE grows as the graph is built, so a
 * function-local static would freeze whatever the pair happened to reach the
 * first time this site ran -- a snapshot that silently narrows for the rest of
 * the process. Two atomic reads beside a makePair that allocates a page.
 *
 * TAG_MASK is assigned only by its own module's ETCS_TAG_DECLARE, so a FOREIGN
 * type reads empty here. That is the same-module test -- no module-name branch
 * needed -- and foreign falls to all(), since two modules' tag bits cannot be
 * meaningfully OR'd. Their loader-scope answer is resolvePairModuleMask below.
 */
template<typename P, typename C>
inline ETCS::TagMask streamPairMask()
{
    const ETCS::TagMask a = P::TAG_MASK;
    const ETCS::TagMask b = C::TAG_MASK;
    if (!a.any() || !b.any()) return ETCS::TagMask::all();
    return P::readTagClosure() | C::readTagClosure();
}
/*
 * resolvePairModuleMask - MODULE-scope ordering bits for a stream pair, keyed
 * by contract tag rather than type: the same tags safeBundleFor resolves with,
 * so it answers for the untyped call overload too. That overload is where
 * genuinely cross-module pairs come from -- safeBundleFor finds a bundle
 * wherever it lives, and nothing constrains the halves to one module.
 *
 * One blocking round trip per distinct tag pair, then a hash lookup forever.
 * The cache never needs invalidating: requestUnloadImpl does not erase from
 * module_bit_index, so a module keeps its bit across unload and reload.
 *
 * Per-DSO under -fvisibility=hidden, so each module pays its own first resolve.
 * Mutex-guarded because stream calls run on arbitrary pool workers; holding the
 * lock across a miss collapses concurrent first-resolves of one pair into one.
 *
 * Fails shut twice over: on an ordering thread it does not fire at all (that
 * deadlocks -- see ETCS_ASSERT_NOT_ORDERING_THREAD), and an unresolved tag
 * returns all(). Both cost throughput, neither costs ordering.
 */
inline ETCS::TagMask resolvePairModuleMask(const ETCS::Buffer& tag_a,
                                           const ETCS::Buffer& tag_b)
{
    static ::std::mutex m;
    static ::std::unordered_map<::std::string, ETCS::TagMask> cache;
    /*
 * \x1f between the halves -- not a character a tag can contain, so "ab"+"c"
 * and "a"+"bc" cannot collide on one entry.
 */
    ::std::string key = tag_a.toString() + "\x1f" + tag_b.toString();
    ::std::lock_guard<::std::mutex> g(m);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    /*
 * By value, not a reference into the map: a reference would outlive the
 * guard and make lock-free reads a question at all. 32 bytes.
 */
    if (ETCS::EventNode::on_ordering_thread) return ETCS::TagMask::all();
    ETCS::PairMaskEvent evt(tag_a, tag_b);
    evt();
    cache.emplace(::std::move(key), evt.result);
    return evt.result;
}

// Defined at the bottom of this file, once EventNode is complete. Declared
// here because addTagTrampoline calls it on a non-dependent Entity*, so the
// name has to be visible where that template is defined, not merely where
// it is instantiated.
class Entity;
inline void etcs_supertype_fanout(Entity* e);

/*
 * A MOVABLE TYPE can change parents while it lives (Entity::moveTo): a family
 * whose containment is a fact that changes -- the Causal family, where what
 * holds a thing is what it fits in -- says so with a static kEtcsMovable.
 * Its children are made with their bytes in a stable home (addTag<T>), so a
 * move is a lifetime-token move and nothing else.
 */
template<class T, class = void> struct etcs_movable : ::std::false_type {};
template<class T> struct etcs_movable<T, ::std::void_t<decltype(T::kEtcsMovable)>>
    : ::std::bool_constant<T::kEtcsMovable> {};

class Entity
{
    /*
 * No friend declarations. Everything DynamicLoader.h needs (setting
 * module identity, reading parent_ for the module-scope election)
 * goes through plain public accessors below instead - see
 * getParent()/setModuleSource(). This matters for a real reason, not
 * just style: friending EventNode::LoaderStream specifically breaks
 * compilation of every MODULE .cc file, since LoaderStream only
 * exists inside EventNode.h's #ifdef ETCS_LOADER block - module code
 * compiles WITHOUT that macro defined, so the friended name doesn't
 * exist there at all. Public accessors have no such visibility
 * mismatch; they're just ordinary members, valid in every
 * translation unit that includes this header.
 */
public:
    /*
 * Every entity's own Module - first member, deliberately, so it's
 * immediately valid the moment any Entity* is dereferenced. Starts
 * vacant (name == "", library_handle == nullptr) for the overwhelming
 * majority of entities that never host anything at all; attachModule
 * (DynamicLoader.h) is what turns a vacant one into a real anchor, a
 * proxy, or the target of a hand-off - see Module's own definition
 * (Bundles.h) for the full reasoning on why it lives there and why
 * it's a direct member now rather than something separately
 * allocated. Constructed with *this as its owner below - see
 * Module's own constructor for why hosting_entity is mandatory.
 */
    Module module_;
private:
    template<typename K, typename V>
    using ArenaMap = ::std::unordered_map<
        K, V,
        ::std::hash<K>,
        ::std::equal_to<K>,
        ArenaAllocator<::std::pair<const K, V>>
    >;
    struct TagEntry
    {
        /*
 * Non-owning pointer into the owning Module's (persistent, shared,
 * never-copied) type_catalog entry - NOT a copy. type_catalog is
 * allocated once from the module's own MemoryArena and never
 * moves or gets recreated across a module-scope hand-off, so this
 * pointer stays valid for as long as the module is loaded at all,
 * regardless of which entity currently hosts the anchor Module
 * struct itself.
 */
        ModuleBundle* bundle = nullptr;
        Entity*       child  = nullptr;
    };
    mutable ::std::mutex                  m_tagMutex;
    // The delete gate -- see tryHold() for what these two mean together and
    // why neither alone is enough.
    ::std::atomic<int>                    lifetime_holds_{ 0 };
    ::std::atomic<bool>                   retiring_{ false };
    ::std::atomic<bool>                   retired_{ false };    // etcs_retire_entity told the parent: once per entity
    /*
 * ---------------------------------------------------------------------
 * owning_arena_ - the arena this entity's OWN outer object and its
 * DestructorRecord were allocated from. NOT the same thing as
 * local_arena_ (which is this entity's own content arena, allocated
 * FROM owning_arena_), and NOT reliably the same as
 * parent_->getArena() any more.
 *
 * It always was for a freshly-addTag'd child: addTag<T> constructs it
 * via getArena().allocate<T>() on the parent, so the parent's own
 * local_arena_ held both the object and its record, and inferring the
 * one from the other was correct by construction. reparentChildrenTo
 * breaks that inference -- deliberately, and correctly. Under this
 * codebase's nesting schema a reparented child's storage genuinely
 * does NOT move: its record stays on the dying entity's local_arena_,
 * which stays alive because it was itself allocated from ITS parent's
 * arena, on up to whatever root is still in scope. Only the
 * typed_children_ bookkeeping moves. So after a reparent,
 * parent_->getArena() names the arena that now TRACKS this child,
 * while its record still sits in the arena that ALLOCATED it -- two
 * different arenas, and every dtor-chain operation wants the second
 * one.
 *
 * Stored rather than re-derived because there is no expression that
 * recovers it after the fact: the original parent may already have
 * been reclaimed, and the arena chain is not walkable downward.
 * ---------------------------------------------------------------------
 */
    MemoryArena*                        owning_arena_;
    /*
 * ---------------------------------------------------------------------
 * local_arena_ - entity-local sub-arena.
 *
 * Allocated from the appropriate PARENT arena based on how this entity
 * is being constructed - see s_pending_parent_arena_ below. A root
 * entity (no parent) draws from the module-wide MemoryArena::getInstance()
 * singleton, exactly as before. A CHILD entity (created via addTag<T>)
 * now draws from its PARENT's own local_arena_ instead - this is the
 * fix for the bug where addTag<T>-created children were previously
 * allocated from the module-wide singleton regardless of parentage,
 * meaning a parent's arena teardown could never reach (or correctly
 * cascade-clean) its own children's memory. Now a child's ENTIRE
 * footprint - its own outer object AND this local_arena_ - lives
 * inside its parent's arena, so evoking the parent's arena tree
 * reaches everything in one place.
 *
 * A MOVABLE CHILD (etcs_movable) is the one exception, by design: its outer
 * object and this arena's object live in its module's root arena -- a home
 * that outlives every parent it will have -- and only their two destructor
 * records, its lifetime token, sit in the parent's arena. The parent's
 * cascade still reaches it through them; a move hands them on, and so does a
 * parent deleted without its children (MemoryArena::moveToken: moveTo,
 * reparentChildrenTo). Everything it holds is still in here.
 *
 * It is NOT resettable on its own: this entity's maps live in it, so a reset
 * would leave the owner holding its own freed state. It ends with the owner
 * (MemoryArena::reset refuses an owned arena).
 *
 * Must be declared before tags/flags_/typed_children_ below - member
 * init order follows declaration order, and all three allocate out of
 * *local_arena_ via their ArenaAllocator construction in the ctor.
 *
 * Held as a pointer because MemoryArena's copy ctor/assignment are
 * deleted and it has no move ctor either.
 *
 * NOTE: exclusively an Entity concept. Root (below) has no local_arena_ at
 * all -- it never has typed children, tags or flags_, so there is nothing
 * for a sub-arena to back. See Root's own comment for the leak that field
 * caused while Root still inherited Entity.
 * ---------------------------------------------------------------------
 */
    MemoryArena*                        local_arena_;
    /*
 * Module dispatch table. Populated exclusively by the ETCS_LOADER-gated
 * addTag(tag, bundle, child) overload below - this is what call() reads
 * via tags[tag_type].bundle->(...). bundle is now a pointer (see
 * TagEntry above) rather than an owned copy.
 */
    ArenaMap<ETCS::Buffer, TagEntry>    tags;
    /*
 * Simple string flags - addTag(Buffer). No dispatch participation, just
 * cheap identity/classification markers. Must start with a lowercase
 * ASCII letter or addTag throws.
 */
    ArenaMap<ETCS::Buffer, bool>        flags_;
    /*
 * THE VALUE BEHIND A TAG. A flag is a presence -- the tag surface has
 * always said "this is so" -- and a tag can also carry WHAT is so: the
 * state-altering variables behind the name that names the state, kept on
 * the one surface the funnel orders, the record keeps, and the store
 * persists, rather than in a third place beside it. Two kinds of value,
 * one key space, and which one is not a choice:
 *
 *   STORED   state a verb sets (a damping, a colour, an emissivity): set
 *            through the funnel like a flag (addTag(key, value)) --
 *            ordered, marked, recorded as the action that set it, so a
 *            replay sets it again. Bytes, binary-safe (putWord/getWord for
 *            words). A family that reads one every tick keeps a working
 *            copy and refreshes it in onValue, so the value is still the
 *            only writer.
 *   BOUND    state that moves WITHOUT this script's verb -- the Causal
 *            rows behind "Causal" move on every interaction, a Ledger's
 *            lines behind "ledger" arrive from whoever appends over a link
 *            -- read on demand (bindValue). Set once at
 *            construction like an interface pointer and never written per
 *            change; a restore hands the bytes back to the same binding.
 *
 * The identity hash (identityHash) covers the flags, not the values; the
 * state hash (getHash) is both, so one number says "the same state"
 * (Persistence.h). Values stay out of the identity because a bound value
 * changes without a funnel -- in the cached merkle it would make every
 * moving body a divergence and the Causal identity (row 0 carries it)
 * circular.
 *
 * Read with the tag mutex released: a binding takes its family's own lock
 * (the Causal tree's), and refreshIdentityLocked already goes tree-lock
 * then the tag mutex, so the other order anywhere would be half of a
 * deadlock. onValue runs released for the same reason.
 */
public:
    struct ValueBinding
    {
        void* self = nullptr;
        void (*write)(void*, ::std::string&)       = nullptr;   // the value, now
        bool (*read)(void*, const ::std::string&)  = nullptr;   // the value, back; false if unreadable
        // A cheap number that changes when the value does (equality only),
        // for a reader asking whether it MOVED without reading it (a frozen
        // read reusing what it read last). Null: unknown -- always read it.
        uint64_t (*digest)(void*)                  = nullptr;
    };
private:
    ArenaMap<ETCS::Buffer, ArenaString>    values_;     // stored values, by key; bytes in local_arena_
    ArenaMap<ETCS::Buffer, ValueBinding>   bindings_;   // bound values, by key
    /*
 * One type-erased pointer per composed family, keyed by family name.
 * Populated by ETCS_MAKE_INSTANCE's own constructor (ETCS_API.h) via
 * static_cast<Name##_*>(this) -- always a legal, ordinary upcast
 * (Name##Base<Derived> : public Name##_ is non-virtual at THIS link;
 * the virtual inheritance is one level further up, between Name##_
 * and Entity, never touched here). Retrieved generically via
 * getInterfacePointer(family) and cast back to the real interface
 * type ONLY by code that already knows what that family is
 * (MirrorBuffer.h knowing Wrapper_, specifically) -- Entity itself
 * never needs to know what any of these families actually are.
 */
    ArenaMap<ETCS::Buffer, void*>       interface_pointers_;
    /*
 * THE TWO FAMILIES THE MARK WALK ASKS EVERY ANCESTOR ABOUT, kept as plain
 * pointers beside the map. markStateChange climbs to the root on every
 * state transition, and asked each level the map (a lock and a string-keyed
 * find) whether it was Observable -- which made an attach into a chain of
 * N cost N such lookups, and a chain of 20,000 take a minute to build. The
 * map is written once per family at construction (ETCS_MAKE_INSTANCE), so
 * these two are set at the same moment and never move: the walk is an
 * atomic increment and a pointer read per level, as its comment promises.
 */
    void*                               observable_wire_ = nullptr;   // the IWireObservable half, if composed
    bool                                is_orderable_    = false;
    /*
 * Typed children - addTag<T>(tag, ...). One RIDList<T*> per distinct
 * tag string, type-erased via RIDListHandle so a single map can hold
 * heterogeneous T's. Lives in local_arena_, so it's torn down with the
 * entity rather than the global arena.
 */
    ArenaMap<ETCS::Buffer, RIDListHandle> typed_children_;
    /*
 * First-attachment order of distinct tag TYPES in typed_children_ -
 * NOT one entry per instance (a second addTag<SameType>() reuses the
 * existing typed_children_ entry's RIDList, it doesn't get a new
 * slot here). Exists purely so a PackPair-capable-tag walk (MirrorBuffer
 * transport auto-detection) can scan a contiguous, arena-backed,
 * insertion-ordered sequence instead of a hash-bucket-ordered map -
 * typed_children_ itself stays untouched (still O(1) find, still the
 * hot path for hasTag()/call()/addTagTrampoline<T> lookups). Appended
 * to in exactly one place: addTagTrampoline<T>'s own first-seen-tag
 * branch, under the same m_tagMutex lock and the same loader-ordering-
 * thread single-writer guarantee that branch already relies on.
 */
    ::std::vector<ETCS::Buffer, ArenaAllocator<ETCS::Buffer>> typed_child_order_{
        ArenaAllocator<ETCS::Buffer>(local_arena_)
    };
    /*
 * ---------------------------------------------------------------------
 * THE PUBLISHED VIEWS -- what readers read, without the tag mutex.
 *
 * The maps above are the writers' truth. Writers are few and already in one
 * order (the ordering threads; a delete; a restore) and still exclude each other
 * with m_tagMutex. After each change a writer builds an immutable view of what
 * changed -- the surface (flags, values, tags) or the children -- and publishes
 * it with one pointer store; the view it replaced is retired to the Reclaimer
 * (core/Reclaim.h) and freed once no reader can still hold it. A reader opens a
 * ReadSection, loads the pointer and reads: no lock, no write to anything the
 * writer or another reader touches. Each view is one malloc block of plain data,
 * so freeing it runs no code.
 *
 * THE ORDERED VIEW is the one built by a reader: an order is a sort over the
 * children's live keys, and keys move far more often than anyone reads the
 * order (every flag on an orderable child), so it is ordered when read, never
 * when marked. A mark (a member in or out, a key moved) moves order_gen_; a
 * reader whose view is stamped with the current generation reads it without
 * the lock, and one whose view is older takes the lock, has each changed list
 * drop its departed and place its arrivals and moved members (RIDList::
 * settle_pending; a full sort only when the rest is not in order) and
 * publishes for the rest.
 *
 * WHAT STAYS UNDER THE LOCK: the sort that rebuilds the ordered view, the
 * in-flight scopes (scope_), and every writer. interface_pointers_ and
 * bindings_ need neither: they are written in the constructor, before anyone
 * else can see this entity, and never again.
 * ---------------------------------------------------------------------
 */
    struct ViewStr { uint32_t off, n; };   // bytes in the view's own text
    static int viewCmp(const char* a, size_t an, const char* b, size_t bn)
    {
        const int c = ::std::memcmp(a, b, an < bn ? an : bn);
        return c ? c : (an < bn ? -1 : (an > bn ? 1 : 0));
    }
    // One block: this header, then sorted arrays -- flags; value keys and
    // values (parallel); tag keys, relation names and entries (parallel) --
    // then the text they point into. A relation's name ("module:tag" of the
    // child it names) is copied in when the view is built: a reader of a
    // replaced view must not reach through entry.child, which may be gone.
    // `hash` is the surface hash, filled by the first reader that asks (0: not
    // yet). `live` is the text still pointed at: a value set again leaves its
    // old bytes behind until a full rebuild.
    struct SurfaceView
    {
        mutable ::std::atomic<uint64_t> hash{ 0 };
        uint32_t nflags = 0, nvalues = 0, ntags = 0, ntext = 0, live = 0;
        const ViewStr*  flags()  const { return reinterpret_cast<const ViewStr*>(this + 1); }
        const ViewStr*  vkeys()  const { return flags() + nflags; }
        const ViewStr*  vvals()  const { return vkeys() + nvalues; }
        const ViewStr*  tkeys()  const { return vvals() + nvalues; }
        const ViewStr*  trels()  const { return tkeys() + ntags; }
        const TagEntry* tentry() const { return reinterpret_cast<const TagEntry*>(trels() + ntags); }
        const char*     text()   const { return reinterpret_cast<const char*>(tentry() + ntags); }
        const char*     p(ViewStr x) const { return text() + x.off; }
        ::std::string   str(ViewStr x) const { return ::std::string(p(x), x.n); }
        static size_t   bytes(uint32_t nf, uint32_t nv, uint32_t nt, uint32_t nx)
        { return sizeof(SurfaceView) + (nf + 2 * size_t(nv) + 2 * size_t(nt)) * sizeof(ViewStr) + nt * sizeof(TagEntry) + nx; }
        // Index of `key` in a sorted array, or -1; `at` is where it would go.
        int find(const ViewStr* a, uint32_t n, const char* k, size_t kn, uint32_t* at = nullptr) const
        {
            uint32_t lo = 0, hi = n;
            while (lo < hi)
            {
                const uint32_t mid = (lo + hi) / 2;
                const int c = viewCmp(p(a[mid]), a[mid].n, k, kn);
                if (c == 0) { if (at) *at = mid; return static_cast<int>(mid); }
                if (c < 0) lo = mid + 1; else hi = mid;
            }
            if (at) *at = lo;
            return -1;
        }
    };
    static_assert(sizeof(SurfaceView) % alignof(TagEntry) == 0 && sizeof(ViewStr) % alignof(TagEntry) == 0,
                  "the tag entries follow the string arrays in one block");
    // Children in canonical attach order (tag first-attachment, then arrival),
    // each with the entity itself, and an open-addressed index by RID. `tag`
    // points at typed_children_'s key, which is never erased: it lives as long
    // as this entity does.
    struct ChildEntry { const ETCS::Buffer* tag; RID rid; Entity* child; };
    struct ChildView
    {
        uint32_t n = 0, mask = 0;
        const ChildEntry* entries() const { return reinterpret_cast<const ChildEntry*>(this + 1); }
        const uint32_t*   index()   const { return reinterpret_cast<const uint32_t*>(entries() + n); }
        static uint32_t slotOf(RID r) { uint64_t h = r * 0x9e3779b97f4a7c15ULL; return static_cast<uint32_t>(h >> 32); }
        const ChildEntry* find(RID r) const
        {
            if (!n) return nullptr;
            const uint32_t* idx = index();
            for (uint32_t i = slotOf(r) & mask; idx[i]; i = (i + 1) & mask)
                if (entries()[idx[i] - 1].rid == r) return &entries()[idx[i] - 1];
            return nullptr;
        }
    };
    // Each tag's children in that tag's own order (RIDList::collect_ordered),
    // tags in first-attachment order; `gen` is the order_gen_ it was sorted
    // at, 0 when the sort straddled a commit and must be done again.
    struct OrderedView
    {
        struct Group { const ETCS::Buffer* tag; uint32_t begin, end; };
        uint64_t gen = 0;
        uint32_t n = 0, ngroups = 0;
        const Group* groups() const { return reinterpret_cast<const Group*>(this + 1); }
        const RID*   rids()   const { return reinterpret_cast<const RID*>(groups() + ngroups); }
    };
    mutable ::std::atomic<const SurfaceView*> surface_view_{ nullptr };
    ::std::atomic<uint64_t>                   surface_version_{ 0 };   // views published (surfaceVersion)
    ::std::atomic<const ChildView*>           child_view_{ nullptr };
    mutable ::std::atomic<const OrderedView*> ordered_view_{ nullptr };
    // The keys that moved since the last rebuild, which it acts on: which
    // child, in which list. order_gen_ moves on every mark. A mark is written
    // before the generation moves and the rebuild reads the generation before
    // it takes the marks, so a mark is either in a rebuild or makes the next
    // one happen. Their own small lock, never the tag mutex: a mark must not
    // wait out a sort.
    struct OrderMarks
    {
        static constexpr uint32_t kMax = 16;   // past this, every list sorts again
        const ETCS::Buffer* tag[kMax];
        RID      rid[kMax];
        uint32_t n = 0;
        bool     overflow = false;
    };
    mutable ::std::atomic<uint64_t> order_gen_{ 1 };
    mutable ::std::mutex            order_marks_mu_;
    mutable OrderMarks              order_marks_;

    // ── the writers' half: build, publish, retire. All under m_tagMutex. ──

    static SurfaceView* allocSurface(uint32_t nf, uint32_t nv, uint32_t nt, uint32_t nx)
    {
        SurfaceView* v = new (ETCS::Reclaimer::getInstance().allocate(SurfaceView::bytes(nf, nv, nt, nx))) SurfaceView;
        v->nflags = nf; v->nvalues = nv; v->ntags = nt; v->ntext = nx;
        return v;
    }
    void publishSurface(const SurfaceView* v)
    {
        surface_version_.fetch_add(1, ::std::memory_order_release);
        ETCS::Reclaimer::getInstance().retire(const_cast<SurfaceView*>(surface_view_.exchange(v, ::std::memory_order_acq_rel)));
    }
    // The whole surface, from the maps: for a tag going on or off (rare), and
    // whenever a view's text is mostly bytes nothing points at any more.
    void publishSurfaceLocked()
    {
        auto byKey = [](const ETCS::Buffer* a, const ETCS::Buffer* b) { return viewCmp(a->buf, a->written, b->buf, b->written) < 0; };
        ::std::vector<const ETCS::Buffer*> fk, vk, tk;
        size_t chars = 0;
        for (auto const& kv : flags_)  { fk.push_back(&kv.first); chars += kv.first.written; }
        for (auto const& kv : values_) { vk.push_back(&kv.first); chars += kv.first.written + kv.second.size(); }
        ::std::vector<::std::string> rel;   // by tk's order, once sorted
        for (auto const& kv : tags)    { tk.push_back(&kv.first); chars += kv.first.written; }
        ::std::sort(fk.begin(), fk.end(), byKey);
        ::std::sort(vk.begin(), vk.end(), byKey);
        ::std::sort(tk.begin(), tk.end(), byKey);
        for (const ETCS::Buffer* k : tk)
        {
            const TagEntry& e = tags.find(*k)->second;
            rel.push_back(e.child ? e.child->getSourceModule().toString() + ":" + e.child->getSourceTag().toString() : ::std::string());
            chars += rel.back().size();
        }
        SurfaceView* v = allocSurface(static_cast<uint32_t>(fk.size()), static_cast<uint32_t>(vk.size()),
                                      static_cast<uint32_t>(tk.size()), static_cast<uint32_t>(chars));
        ViewStr*  fl = const_cast<ViewStr*>(v->flags());
        ViewStr*  ks = const_cast<ViewStr*>(v->vkeys());
        ViewStr*  vs = const_cast<ViewStr*>(v->vvals());
        ViewStr*  ts = const_cast<ViewStr*>(v->tkeys());
        ViewStr*  tr = const_cast<ViewStr*>(v->trels());
        TagEntry* te = const_cast<TagEntry*>(v->tentry());
        char*     text = const_cast<char*>(v->text());
        uint32_t  off = 0;
        auto put = [&](const char* p, size_t n) { if (n) ::std::memcpy(text + off, p, n); ViewStr r{ off, static_cast<uint32_t>(n) }; off += static_cast<uint32_t>(n); return r; };
        for (size_t i = 0; i < fk.size(); ++i) fl[i] = put(fk[i]->buf, fk[i]->written);
        for (size_t i = 0; i < vk.size(); ++i)
        {
            ks[i] = put(vk[i]->buf, vk[i]->written);
            const ArenaString& val = values_.find(*vk[i])->second;
            vs[i] = put(val.data(), val.size());
        }
        for (size_t i = 0; i < tk.size(); ++i)
        {
            ts[i] = put(tk[i]->buf, tk[i]->written);
            tr[i] = put(rel[i].data(), rel[i].size());
            te[i] = tags.find(*tk[i])->second;
        }
        v->live = off;
        publishSurface(v);
    }
    // Dead text a view may carry before a full rebuild: every write copies
    // the whole text, so slack is paid on each write, the rebuild only once.
    static constexpr uint32_t kSurfaceSlack = 256;
    /*
     * ONE FLAG OR VALUE, from the last view rather than the maps: the funnel's
     * write path (a flag on, a value set, a value restored) copies the arrays
     * with one entry put in or changed and appends the new bytes -- no walk of
     * the maps, no sort. `value` null: the flag only.
     */
    void surfaceSetLocked(const ETCS::Buffer& key, const ::std::string* value)
    {
        const SurfaceView* o = surface_view_.load(::std::memory_order_relaxed);
        if (!o) { publishSurfaceLocked(); return; }
        uint32_t fat = 0, vat = 0;
        const bool newflag = o->find(o->flags(), o->nflags, key.buf, key.written, &fat) < 0;
        const int  vi      = value ? o->find(o->vkeys(), o->nvalues, key.buf, key.written, &vat) : -1;
        const bool newval  = value && vi < 0;
        const uint32_t keyn = static_cast<uint32_t>(key.written);
        const uint32_t addn = ((newflag || newval) ? keyn : 0) + (value ? static_cast<uint32_t>(value->size()) : 0);
        // `live` counts a key once per array it is in (a full rebuild stores
        // it twice), so a removal can take back exactly what was added.
        const uint32_t live = o->live + (newflag ? keyn : 0) + (newval ? keyn : 0)
                            + (value ? static_cast<uint32_t>(value->size()) : 0) - (value && vi >= 0 ? o->vvals()[vi].n : 0);
        if (o->ntext + addn > 2 * live + kSurfaceSlack) { publishSurfaceLocked(); return; }
        const uint32_t nf = o->nflags + (newflag ? 1 : 0), nv = o->nvalues + (newval ? 1 : 0), nt = o->ntags;
        SurfaceView* v = allocSurface(nf, nv, nt, o->ntext + addn);
        v->live = live;
        char* text = const_cast<char*>(v->text());
        ::std::memcpy(text, o->text(), o->ntext);
        uint32_t off = o->ntext;
        ViewStr k{ off, keyn };
        if (newflag || newval) { ::std::memcpy(text + off, key.buf, keyn); off += keyn; }
        else k = (vi >= 0 ? o->vkeys()[vi] : o->flags()[o->find(o->flags(), o->nflags, key.buf, key.written)]);
        ViewStr val{ off, value ? static_cast<uint32_t>(value->size()) : 0u };
        if (value && !value->empty()) ::std::memcpy(text + off, value->data(), value->size());
        auto splice = [](ViewStr* dst, const ViewStr* src, uint32_t n, uint32_t at, bool insert, ViewStr x) {
            ::std::memcpy(dst, src, at * sizeof(ViewStr));
            if (insert) { dst[at] = x; ::std::memcpy(dst + at + 1, src + at, (n - at) * sizeof(ViewStr)); }
            else        ::std::memcpy(dst + at, src + at, (n - at) * sizeof(ViewStr));
        };
        splice(const_cast<ViewStr*>(v->flags()), o->flags(), o->nflags, newflag ? fat : o->nflags, newflag, k);
        if (value)
        {
            splice(const_cast<ViewStr*>(v->vkeys()), o->vkeys(), o->nvalues, newval ? vat : o->nvalues, newval, k);
            splice(const_cast<ViewStr*>(v->vvals()), o->vvals(), o->nvalues, newval ? vat : o->nvalues, newval, val);
            if (!newval) const_cast<ViewStr*>(v->vvals())[vi] = val;
        }
        else
        {
            ::std::memcpy(const_cast<ViewStr*>(v->vkeys()), o->vkeys(), o->nvalues * sizeof(ViewStr));
            ::std::memcpy(const_cast<ViewStr*>(v->vvals()), o->vvals(), o->nvalues * sizeof(ViewStr));
        }
        copyTags(v, o);
        publishSurface(v);
    }
    // The tag arrays, unchanged by a flag or value.
    static void copyTags(SurfaceView* v, const SurfaceView* o)
    {
        ::std::memcpy(const_cast<ViewStr*>(v->tkeys()), o->tkeys(), 2 * size_t(o->ntags) * sizeof(ViewStr));   // keys, relations
        ::std::memcpy(const_cast<TagEntry*>(v->tentry()), o->tentry(), o->ntags * sizeof(TagEntry));
    }
    // A flag gone, with its value.
    void surfaceRemoveLocked(const ETCS::Buffer& key)
    {
        const SurfaceView* o = surface_view_.load(::std::memory_order_relaxed);
        if (!o) { publishSurfaceLocked(); return; }
        const int fi = o->find(o->flags(), o->nflags, key.buf, key.written);
        const int vi = o->find(o->vkeys(), o->nvalues, key.buf, key.written);
        if (fi < 0 && vi < 0) return;
        const uint32_t live = o->live - (fi >= 0 ? o->flags()[fi].n : 0) - (vi >= 0 ? o->vkeys()[vi].n + o->vvals()[vi].n : 0);
        if (o->ntext > 2 * live + kSurfaceSlack) { publishSurfaceLocked(); return; }
        const uint32_t nf = o->nflags - (fi >= 0 ? 1 : 0), nv = o->nvalues - (vi >= 0 ? 1 : 0), nt = o->ntags;
        SurfaceView* v = allocSurface(nf, nv, nt, o->ntext);
        v->live = live;
        ::std::memcpy(const_cast<char*>(v->text()), o->text(), o->ntext);
        auto drop = [](ViewStr* dst, const ViewStr* src, uint32_t n, int at) {
            if (at < 0) { ::std::memcpy(dst, src, n * sizeof(ViewStr)); return; }
            ::std::memcpy(dst, src, at * sizeof(ViewStr));
            ::std::memcpy(dst + at, src + at + 1, (n - at - 1) * sizeof(ViewStr));
        };
        drop(const_cast<ViewStr*>(v->flags()), o->flags(), o->nflags, fi);
        drop(const_cast<ViewStr*>(v->vkeys()), o->vkeys(), o->nvalues, vi);
        drop(const_cast<ViewStr*>(v->vvals()), o->vvals(), o->nvalues, vi);
        copyTags(v, o);
        publishSurface(v);
    }

    // A view of n entries with an index of `cap` slots (a power of two, at
    // least twice n), entries and index left for the caller to fill.
    static ChildView* allocChildView(uint32_t n, uint32_t cap)
    {
        char* blk = static_cast<char*>(ETCS::Reclaimer::getInstance().allocate(sizeof(ChildView) + n * sizeof(ChildEntry) + cap * sizeof(uint32_t)));
        ChildView* v = new (blk) ChildView;
        v->n = n;
        v->mask = cap - 1;
        return v;
    }
    static uint32_t capFor(uint32_t n) { uint32_t cap = 1; while (cap < n * 2) cap <<= 1; return cap; }
    static void indexOne(ChildView* v, uint32_t i)
    {
        uint32_t* idx = const_cast<uint32_t*>(v->index());
        uint32_t at = ChildView::slotOf(v->entries()[i].rid) & v->mask;
        while (idx[at]) at = (at + 1) & v->mask;
        idx[at] = i + 1;
    }
    static void indexAll(ChildView* v)
    {
        ::std::memset(const_cast<uint32_t*>(v->index()), 0, (v->mask + 1) * sizeof(uint32_t));
        for (uint32_t i = 0; i < v->n; ++i) indexOne(v, i);
    }
    void publishChildrenLocked(const ChildView* v)
    {
        ETCS::Reclaimer::getInstance().retire(const_cast<ChildView*>(child_view_.exchange(v, ::std::memory_order_acq_rel)));
        order_gen_.fetch_add(1, ::std::memory_order_acq_rel);   // a member in or out: the list noted it
    }
    /*
     * The ordered view as of now, under m_tagMutex: the published one if no mark
     * came since it was sorted (another reader got here first), else sorted
     * again and published. The generation is read BEFORE the marks are taken,
     * so a mark landing during the sort leaves the new view a generation behind
     * and the next read sorts once more.
     */
    const OrderedView* orderedViewLocked() const
    {
        const uint64_t g = order_gen_.load(::std::memory_order_acquire);
        const OrderedView* cur = ordered_view_.load(::std::memory_order_relaxed);
        if (cur && cur->gen == g) return cur;
        OrderMarks marks;
        {
            ::std::lock_guard<::std::mutex> ml(order_marks_mu_);
            marks = order_marks_;
            order_marks_.n = 0;
            order_marks_.overflow = false;
        }
        // Each list with keys moved notes those members, to be put back in
        // place as it is read below (RIDList::repair, settle_pending).
        if (marks.overflow) { for (auto& entry : typed_children_) entry.second.invoke_reorder(); }
        else
        {
            RID moved[OrderMarks::kMax];
            for (uint32_t i = 0; i < marks.n; ++i)
            {
                if (!marks.tag[i]) continue;
                uint32_t k = 0;
                for (uint32_t j = i; j < marks.n; ++j)
                    if (marks.tag[j] == marks.tag[i]) { moved[k++] = marks.rid[j]; if (j != i) marks.tag[j] = nullptr; }
                auto it = typed_children_.find(*marks.tag[i]);
                if (it != typed_children_.end()) it->second.invoke_repair(moved, k);
            }
        }
        ::std::vector<RID> rids;
        ::std::vector<OrderedView::Group> groups;
        bool settled = true;
        for (const ETCS::Buffer& t : typed_child_order_)
        {
            auto it = typed_children_.find(t);
            if (it == typed_children_.end()) continue;
            const uint32_t begin = static_cast<uint32_t>(rids.size());
            it->second.invoke_collect_rids_ordered(rids);
            settled &= it->second.invoke_ordered_current();
            if (rids.size() > begin) groups.push_back({ &it->first, begin, static_cast<uint32_t>(rids.size()) });
        }
        void* blk = ETCS::Reclaimer::getInstance().allocate(sizeof(OrderedView) + groups.size() * sizeof(OrderedView::Group)
                                                            + rids.size() * sizeof(RID));
        OrderedView* v = new (blk) OrderedView;
        v->gen = settled ? g : 0;
        v->n = static_cast<uint32_t>(rids.size());
        v->ngroups = static_cast<uint32_t>(groups.size());
        if (!groups.empty()) ::std::memcpy(const_cast<OrderedView::Group*>(v->groups()), groups.data(), groups.size() * sizeof(OrderedView::Group));
        if (!rids.empty())   ::std::memcpy(const_cast<RID*>(v->rids()), rids.data(), rids.size() * sizeof(RID));
        ETCS::Reclaimer::getInstance().retire(const_cast<OrderedView*>(ordered_view_.exchange(v, ::std::memory_order_acq_rel)));
        return v;
    }
    // The current ordered view, for a reader already inside a ReadSection: the
    // lock only when it has to be sorted again.
    const OrderedView* orderedView() const
    {
        const OrderedView* v = ordered_view_.load(::std::memory_order_acquire);
        if (v && v->gen == order_gen_.load(::std::memory_order_acquire)) return v;
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        return orderedViewLocked();
    }
    // A child arrived under `tag` (the key as typed_children_ holds it): last
    // among that tag's children, and the tag's group where typed_child_order_
    // puts it -- the order getTypedChildRefs has always reported. Arriving last
    // of all (one tag, or the last one), the old index still holds: copied, and
    // the newcomer added; anywhere else the entries after it moved, so it is
    // made again.
    void childAddedLocked(const ETCS::Buffer* tag, RID rid, Entity* child)
    {
        const ChildView*  old = child_view_.load(::std::memory_order_relaxed);
        const uint32_t    n   = old ? old->n : 0;
        const ChildEntry* e   = old ? old->entries() : nullptr;
        uint32_t at = n;
        bool grouped = false;
        for (uint32_t i = n; i-- > 0; ) if (e[i].tag == tag) { at = i + 1; grouped = true; break; }
        if (!grouped && n)
        {
            // A tag with no child now: before the first child whose tag came later.
            ::std::vector<const ETCS::Buffer*> order;
            for (const ETCS::Buffer& t : typed_child_order_)
            {
                auto it = typed_children_.find(t);
                if (it != typed_children_.end()) order.push_back(&it->first);
            }
            auto rank = [&order](const ETCS::Buffer* t) { return ::std::find(order.begin(), order.end(), t) - order.begin(); };
            const auto mine = rank(tag);
            for (uint32_t i = 0; i < n; ++i) if (rank(e[i].tag) > mine) { at = i; break; }
        }
        const uint32_t cap = (old && old->mask + 1 >= 2 * (n + 1)) ? old->mask + 1 : capFor(n + 1);
        ChildView*  v  = allocChildView(n + 1, cap);
        ChildEntry* ne = const_cast<ChildEntry*>(v->entries());
        if (at) ::std::memcpy(ne, e, at * sizeof(ChildEntry));
        ne[at] = ChildEntry{ tag, rid, child };
        if (n > at) ::std::memcpy(ne + at + 1, e + at, (n - at) * sizeof(ChildEntry));
        if (old && at == n && old->mask + 1 == cap)
        {
            ::std::memcpy(const_cast<uint32_t*>(v->index()), old->index(), cap * sizeof(uint32_t));
            indexOne(v, n);
        }
        else indexAll(v);
        publishChildrenLocked(v);
    }
    void childRemovedLocked(RID rid)
    {
        const ChildView* old = child_view_.load(::std::memory_order_relaxed);
        const ChildEntry* gone = old ? old->find(rid) : nullptr;
        if (!gone) return;
        const uint32_t n  = old->n;
        const uint32_t at = static_cast<uint32_t>(gone - old->entries());
        ChildView*  v  = allocChildView(n - 1, old->mask + 1);   // the same index size: no thrash at a boundary
        ChildEntry* ne = const_cast<ChildEntry*>(v->entries());
        if (at) ::std::memcpy(ne, old->entries(), at * sizeof(ChildEntry));
        if (n - 1 > at) ::std::memcpy(ne + at, old->entries() + at + 1, (n - 1 - at) * sizeof(ChildEntry));
        indexAll(v);
        publishChildrenLocked(v);
    }
    /*
     * A SURFACE IS BORN WHOLE. Nothing publishes while the entity is being
     * made (addTypeTag), so the first view is built from the maps by whoever
     * first needs one: the loader's bundle attach, the first write, or a read
     * of a view never built. Null is "never built", not "behind".
     */
    const SurfaceView* surfaceView() const
    {
        if (const SurfaceView* v = surface_view_.load(::std::memory_order_acquire)) return v;
        Entity* self = const_cast<Entity*>(this);
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        if (!surface_view_.load(::std::memory_order_relaxed)) self->publishSurfaceLocked();
        return surface_view_.load(::std::memory_order_acquire);
    }
    const ChildView*   childView()   const { return child_view_.load(::std::memory_order_acquire); }
    /*
 * ---------------------------------------------------------------------
 * THE NODE HASH -- this entity's state surface and everything under it, as
 * one 64-bit value, recomputed only when pulled and only if something moved.
 *
 * Three atomics and no flag. `hash_epoch_` counts state transitions on this
 * node or anything below it (every funnel that moves the surface bumps it,
 * on every ancestor -- markStateChange); `hash_valid_epoch_` is the epoch the
 * cached value was computed AT. The cache is current exactly when the two
 * agree, which is what makes a transition landing DURING a recompute safe
 * without a lock: the epoch it bumps is the one the recompute is about to
 * compare against, so the value is stored but never believed. A separate
 * stale bit had a window between "compare" and "clear" where a mark was lost.
 *
 * Mutable, because pulling a hash is an observation, not a change: a const
 * walk over the tree must be able to fill the caches it passes.
 * ---------------------------------------------------------------------
 */
    mutable ::std::atomic<uint32_t> hash_epoch_{1};
    /*
     * THE TWINS AMONG THIS ENTITY'S CHILDREN, as a parent knows them: each
     * child's index among the same-tag children with its identity hash, in
     * attach order (siblingIndex), all made in one pass and kept until this
     * entity's hash epoch moves -- which every change under it does. Asked
     * child by child it was a walk of all the siblings per child: n squared
     * per parent, paid by every member's next tick after any one of them
     * changed. Made on first use; a childless entity carries the pointer.
     */
    struct TwinIndex
    {
        ::std::mutex                         mu;
        uint32_t                             epoch = 0;   // 0: never made (hash_epoch_ starts at 1)
        ::std::unordered_map<RID, uint32_t>  index;
    };
    mutable ::std::atomic<TwinIndex*> twins_{ nullptr };
    mutable ::std::atomic<uint32_t> hash_valid_epoch_{0};
    mutable ::std::atomic<uint64_t> hash_cached_{0};
    /*
 * The full digest, kept only where the node hash IS a digest: a parentless
 * entity (see computeNodeHash). Written before hash_valid_epoch_ and read
 * under it seqlock-style (getDigest), so a reader that races a recompute
 * sees the epoch move and reads again rather than taking a torn copy.
 */
    mutable unsigned char           hash_digest_[32] = {};
    /*
 * HOW FAR DOWN THIS ENTITY IS: the number of parents above it. Written
 * where parent_ is (addTagTrampoline, reparentChildrenTo -- the two
 * writers of that link) and read nowhere the runtime branches on. It
 * exists to be WATCHED. The runtime's own walks over the tree are loops
 * -- the hash pull (computeNodeHash), the observed mark (ObservableBase),
 * the cascade delete and the arena teardown (MemoryArena::cascade,
 * memoryTeardown) -- so no depth exhausts a stack in core. What still
 * recurses is a family's or a leaf's own walk over its subtree (a Causal
 * interaction, a scene's collect), one frame per level in whichever
 * module wrote it. There is no cap: a script may build what it likes.
 * Instead the attach that crosses each of kDepthWarnAt says so, once per
 * process per threshold, naming the RID (noteDepth, from addTagImpl).
 */
    uint32_t depth_ = 0;
    /*
 * Per-entity registry of every currently-in-flight stream call's own
 * SignalContext -- see Scope's own comment (Bundles.h) for the full
 * reasoning. A plain, default-constructed member; no special init
 * needed. Protected by m_tagMutex, same as tags/flags_/typed_children_
 * -- Scope itself has no lock of its own.
 */
    Scope scope_;

    /*
 * ---------------------------------------------------------------------
 * ctx_ - this entity's own node on the PASSIVE (ownership) signal edge.
 * Carries no local authority of its own: every flag stays null, and it
 * exists purely to be a link in the chain. `provider` points at whatever
 * structurally owns this entity -- the parent entity's own ctx_ for an
 * addTag<T> child (set in addTagTrampoline<T>, rewritten by
 * reparentChildrenTo), or the spawning ModuleBundle's own ctx for a
 * root-level entity (set in ModuleBundle::operator()(), DynamicLoader.h).
 *
 * The passive edge TERMINATES at the bundle -- it does not continue up
 * to the process root on its own. It doesn't need to: the bundle's own
 * ctx already carries the module's local authority with `up` wired to
 * RootSignalContext() (Module::getTagAddress), so a walk arriving here
 * crosses onto the ACTIVE edge at that point and reaches the global
 * flags from there. SignalContext::walk doesn't distinguish the two
 * edges once traversing, so this is automatic rather than something
 * either side has to arrange.
 *
 * Public accessor below (getContext) rather than friending -- same
 * no-friend-declarations policy as getParent()/setModuleSource(), and
 * the two writers (addTagTrampoline<T>, reparentChildrenTo) are both
 * members of this class anyway.
 * ---------------------------------------------------------------------
 */
    SignalContext ctx_;

    EntityLocale locale = EntityLocale::InProcess;
    /*
 * Set at top-level spawn time (ModuleBundle::operator()()) or at
 * addTag<T> registration time (addTagImpl, DynamicLoader.h). Plain
 * strings, deliberately NOT a cached Module* - a cached pointer here
 * would go dangling the instant a module-scope election replaces the
 * current anchor Module instance with a different one (a routine
 * event, not a failure case), and this entity might not be the one
 * that dies first. Every place that actually needs the CURRENT
 * Module* re-resolves it fresh via module_registry[source_module_],
 * which is always safe: if the entry is non-null, that Module object
 * is genuinely alive right now, full stop, by construction of the
 * whole election mechanism.
 */
    ETCS::Buffer source_module_;
    ETCS::Buffer source_tag;
    // See setRemoteWire. Mutable count: a const walk may still call through.
    ::std::atomic<ETCS::IWireRemote*> remote_wire_{nullptr};
    mutable ::std::atomic<int>        remote_calls_{0};
    // Claims Environmental and is in the graph: its tag changes are recorded
    // (recordEffect). The record itself is the family's (IWireEnvironmental).
    ::std::atomic<bool>               environmental_{false};
    /*
 * Set true as the FIRST action inside ~Entity(). A no-op operator
 * delete (the child case, below) means the object's own bytes are
 * never reclaimed individually - the flag survives sitting in that
 * still-allocated memory, so a LATER explicit unload targeting this
 * same child (see EventNode::LoaderStream::entityUnloadImpl) can tell
 * "destructor already ran via an earlier ordinary delete" (unlink
 * only - forget) apart from "never touched" (call the destructor AND
 * unlink - evokeDestructor). Calling a destructor twice is undefined
 * behavior regardless of whether its own body happens to be
 * idempotent, so this distinction is load-bearing, not defensive
 * decoration.
 */
    bool destructed_ = false;
    /*
 * Captured by ~Entity() while the object is still whole, read by operator
 * delete after it is not. C++ ends the object's lifetime when the
 * destructor completes, so operator delete reading parent_/owning_arena_
 * through `e` is formally indeterminate -- GCC 14 diagnoses exactly this
 * ("is used uninitialized"), and it stopped being merely formal the moment
 * reclaimEntity began zeroing the shell and handing it to the free list:
 * those bytes can now be a DIFFERENT live entity by the time a later
 * delete reads them, so forget() would unlink someone else's record from
 * someone else's arena.
 *
 * Deliberately still IN the object rather than a side table: operator
 * delete has nothing but the address to key on, and these are read on the
 * one path (an ordinary `delete child`) where the bytes are provably still
 * this object's -- reclaimEntity and delete are mutually exclusive, since
 * reclaim implies nothing will ever call delete on it. What this buys is
 * that the read no longer travels through a member whose value the
 * compiler is entitled to treat as garbage.
 *
 * STAGED, NOT WIRED: nothing in the tree writes or reads either of these
 * today -- ~Entity() does not capture into them and operator delete still
 * reads parent_/owning_arena_ directly, so the protection described above is
 * a design that is present as a place to put it and nothing more.
 * [[maybe_unused]] rather than deleted, because the hazard is real and the
 * two slots are where the fix goes; it also stops every wasm build printing
 * them as dead fields.
 */
    [[maybe_unused]] Entity*      delete_parent_ = nullptr;
    [[maybe_unused]] MemoryArena* delete_arena_  = nullptr;
    /*
 * Set only when this entity was spawned via a parent's addTag<T>(...).
 * nullptr otherwise. On destruction, if set, this entity removes its
 * own RID from the parent's RIDList (removeTypedChild(rid) alone finds
 * the right bucket - see its own comment for why no separate tag needs
 * to be tracked here at all). Also THE single signal everything else
 * in this class and in entityUnloadImpl/operator delete branches on:
 * parent_ == nullptr is the ENTIRE distinction between "this destructor
 * has already fully run" (root, reached only via ordinary delete) and
 * "this destructor has not run yet" (child, reachable only via an
 * explicit unload target) - see operator delete below for why no
 * separate flag is needed to make that call.
 */
    Entity* parent_     = nullptr;
    RID     parent_rid_ = 0;
    /*
 * A MODULE ROOT WITH A PARENT: a child made by one module under another
 * module's entity (addTag<T>, crossesModule). To its own module it is a
 * root like any global-scope entity -- it lives in that module's root
 * arena, not its parent's, and it is election-visible: it can hold the
 * module's lifetime token, and a survivor is sought among its siblings
 * there when it dies (MemoryArena::registerDtor). Only its place in the
 * graph is its parent's. Set once, before the AddTagEvent.
 */
    bool    module_root_ = false;
    /*
 * MADE TO MOVE (etcs_movable): its bytes are in its module's root arena and
 * only its lifetime token -- its record and its arena's -- is in its parent's
 * chain, held here so a move (moveTo, reparentChildrenTo) hands it on without
 * looking for it. Set once, by addTag<T>, before the AddTagEvent; empty for
 * every other entity.
 */
    MemoryArena::Token token_;
    /*
 * Set by addTagTrampoline<T>() (via AddTagEvent, on the loader's
 * ordering thread) iff T's type-provider module registered a
 * module-level RIDList for T at load time (ETCS_TAG_DECLARE /
 * RegisterRIDRegistry) - i.e. iff T is a real ontology leaf, not some
 * ad-hoc internal type someone addTag<T>'d without ever exporting it
 * through ETCS_TAG_BLOCK_*. Lets ~Entity() remove itself from that
 * module-level registry on destruction without needing T again -
 * ~Entity() isn't templated and has no other way to reach it.
 */
    ETCS::Buffer module_registry_key_;
    RID          module_registry_rid_ = 0;
    /*
 * -----------------------------------------------------------------------
 * s_pending_parent_arena_ - the mechanism that lets Entity()'s own
 * (parameterless, unchanged-signature) constructor decide where
 * local_arena_ comes from, without requiring every concrete ontology
 * leaf type's constructor to be rewritten to accept and forward an
 * arena parameter through their own init lists (which would touch
 * code well outside this file). addTag<T> below sets this to the
 * PARENT'S arena immediately before constructing the child, and
 * restores whatever it was beforehand immediately after - a save/
 * restore pair rather than a blind reset, so nested/reentrant
 * addTag<T> calls (a child itself addTag<T>-ing a grandchild during
 * its own construction, however unlikely) still resolve correctly.
 * thread_local because construction can happen on any thread; a
 * static-only version would let concurrent constructions on different
 * threads stomp each other's pending arena.
 */
    static inline thread_local MemoryArena* s_pending_parent_arena_ = nullptr;
public:
    /*
 * setPendingParentArena - lets a DERIVED class's own constructor
 * redirect where a plain, inline-composed Entity-derived MEMBER's
 * own local_arena_ comes from, exactly the same mechanism addTag<T>
 * already uses internally for a typed CHILD (above), exposed here
 * for the structurally identical "composed member" case. See
 * SocketConnectionState's own parser_ member (NetworkProvider) for
 * the motivating case: without this, a composed Entity-derived
 * member gets an ORPHANED local_arena_ off the global singleton,
 * reachable by nothing until the outer type's own arena eventually
 * tears down in full -- and an explicit early reclaim of that
 * orphan, attempted from inside the outer type's own destructor
 * BODY, is unsafe: C++ guarantees a destructor's own body always
 * finishes before any member's own implicit destruction begins, so
 * tearing down a member's own backing arena from the body always
 * runs too early, before that member's own Entity-inherited fields
 * (tags/flags_/interface_pointers_, all living in that same arena)
 * have safely destructed themselves -- a real, reproduced SIGSEGV
 * this session traced to exactly that ordering.
 *
 * Returns the PREVIOUS value, matching addTag<T>'s own save/restore
 * discipline exactly -- callers pass this back to a second call to
 * restore it afterward, rather than blindly resetting to nullptr, so
 * nested/reentrant construction on the same thread still resolves
 * correctly.
 */
    static MemoryArena* setPendingParentArena(MemoryArena* target)
    {
        MemoryArena* previous = s_pending_parent_arena_;
        s_pending_parent_arena_ = target;
        return previous;
    }
private:
    /*
 * allocatePage - compile-time dispatched per Strategy.
 *
 * LMAX:        allocates a single-producer single-consumer ring.
 *              slot_count = 64 is a reasonable default for stream calls;
 *              adjust per call site if the stream depth is known.
 *
 * Pipe/Socket: allocates a SharedPage staging buffer. SharedPage::allocate
 *              sizes to one arena chunk (2MB on huge-page systems), which
 *              comfortably covers any single Buffer payload.
 */
    template<typename Strategy, typename Page>
    Page* allocatePage(uint64_t rid)
    {
        if constexpr (::std::is_same<Strategy, ETCS::StrategyLMAX>::value)
        {
            return ETCS::LMAXSequentialSharedPage::allocate(
                getArena(), rid, /* slot_count */ 64);
        }
        else
        {
            return ETCS::SharedPage::allocate(getArena(), rid);
        }
    }
public:

    Entity()
        : module_("", *this)
        , owning_arena_(s_pending_parent_arena_ ? s_pending_parent_arena_
                                                : &MemoryArena::getInstance())
        , local_arena_(owning_arena_->allocate<MemoryArena>(
              DEFAULT_ARENA_START_PAGE, /* performance */ false))
        , tags(ArenaAllocator<::std::pair<const ETCS::Buffer, TagEntry>>(local_arena_))
        , flags_(ArenaAllocator<::std::pair<const ETCS::Buffer, bool>>(local_arena_))
        , values_(ArenaAllocator<::std::pair<const ETCS::Buffer, ArenaString>>(local_arena_))
        , bindings_(ArenaAllocator<::std::pair<const ETCS::Buffer, ValueBinding>>(local_arena_))
        , interface_pointers_(ArenaAllocator<::std::pair<const ETCS::Buffer, void*>>(local_arena_))
        , typed_children_(ArenaAllocator<::std::pair<const ETCS::Buffer, RIDListHandle>>(local_arena_))
    { local_arena_->markOwned(); }
    /*
 * -----------------------------------------------------------------------
 * ~Entity() - pure, ordinary cleanup now. Both the child-reparenting
 * and the module-election/unload-request logic that used to live
 * here have moved to MemoryArena's own run_entity_delete callback
 * (see registerDtor<T>'s own comment, MemoryArena.h), which runs
 * BEFORE this destructor ever executes at all -- triggered via
 * MemoryArena::deleteEntity(), not via this function's own body.
 * That's the actual fix for a real, structural problem: an arena-
 * resident (non-stack) entity's destructor only ever runs when
 * something explicitly walks the arena's own dtor records and calls
 * it (evokeDestructor) -- nothing does that "naturally" the way
 * stack unwinding calls a stack-allocated Root's destructor for
 * free. Putting decision logic (search for a survivor, reparent
 * children) INSIDE this destructor meant it would only ever run
 * whenever something ELSE happened to trigger this destructor in the
 * first place -- often far too late (e.g. only at the whole arena's
 * own final teardown), and in the specific case of reparenting/
 * reclamation logic that itself touched the SAME arena's own dtor
 * chain that a bulk teardown walk might currently be mid-iteration
 * over, genuinely unsafe regardless of timing. Moving it to the
 * arena's own explicit deletion entry point means it's decided once,
 * synchronously, by the one thing that actually controls whether
 * this destructor runs at all -- never re-entered from inside a
 * teardown walk over the same structure.
 */
    virtual ~Entity()
    {
        delete twins_.exchange(nullptr);
        /*
 * Signal every currently-in-flight stream call's own
 * SignalContext FIRST, before anything else -- see Scope::
 * interruptAll's own comment (Bundles.h) for why .interrupt
 * specifically, and why this needs m_tagMutex: registerScope/
 * unregisterScope (ScopeTag's own ctor/dtor, called from whatever
 * thread is actually running a given stream trampoline -- a pool
 * worker for produce, the calling thread for consume) can run on
 * a genuinely different thread than this destructor (which only
 * ever runs on the loader's own ordering thread, via
 * evokeDestructor/reclaimEntity), so without this lock,
 * interruptAll()'s own walk of scope_.contexts would race a
 * concurrent insert/erase into the SAME underlying unordered_map
 * -- undefined behavior, not merely a stale read.
 *
 * Only closes the "loop still running against reclaimed memory"
 * window down to one loop iteration, not to zero -- a loop
 * mid-iteration at the exact moment this runs could still touch
 * `this` once more before its own next isInterrupted() check.
 * Same, already-accepted property every other volatile
 * sig_atomic_t signal in this codebase already has (a cross-
 * thread signal-handler-safety primitive, not ::std::atomic) --
 * not a new weakness this introduces.
 * Last resort only. By the time this runs the destructor has already
 * begun, so signalling here cannot prevent a concurrent scope from
 * touching a half-destroyed object -- there is nobody left to wait.
 * The real barrier is drainEntityScopes (DynamicLoader.h), which runs
 * on the CALLER's thread before any destroy is enqueued. This stays
 * for the paths that bypass that entirely (arena bulk teardown,
 * Root leaving scope), where signalling late beats not signalling.
 */
        {
            ::std::lock_guard<::std::mutex> lock(m_tagMutex);
            scope_.interruptAll();
        }
        // The views go the way every replaced one does: a reader that is
        // somehow still inside one finishes before it is freed.
        ETCS::Reclaimer::getInstance().retire(const_cast<SurfaceView*>(surface_view_.exchange(nullptr)));
        ETCS::Reclaimer::getInstance().retire(const_cast<ChildView*>(child_view_.exchange(nullptr)));
        ETCS::Reclaimer::getInstance().retire(const_cast<OrderedView*>(ordered_view_.exchange(nullptr)));
        destructed_ = true;
        /*
 * Unlink our own record HERE, while the object is still alive, rather
 * than from operator delete -- which runs after this destructor
 * completes, i.e. after the object's lifetime has formally ended. Any
 * read through the object at that point is indeterminate (GCC 14
 * diagnoses it directly), and it stopped being merely formal once
 * reclaimEntity began zeroing the shell and returning it to the free
 * list: those bytes can be a DIFFERENT live entity by then, so
 * forget() would unlink someone else's record from someone else's
 * arena.
 *
 * Same conditions the old operator delete applied -- only a CHILD's
 * record is ours to unlink (a root's belongs to whatever spawned it),
 * and forget() rather than evokeDestructor() because the destructor is
 * running right now and must never be invoked twice.
 *
 * Idempotent by construction: forget() on an already-unlinked record
 * returns false and does nothing, so the reclaim paths (which unlink
 * via unlinkRecord before ever running ~T()) are unaffected -- they
 * simply find nothing left to remove. And find it without looking: the
 * arena names the entity whose record it is destroying
 * (etcs_destructing_entity, MemoryArena.h), so this is one compare on
 * those paths rather than a walk of every sibling's record.
 */
        if (parent_ != nullptr && owning_arena_ != nullptr)
            owning_arena_->forget(this);
        /*
 * Detach from parent's typed-child tracking before this entity's
 * own state goes away. Parent's removeTypedChild is a no-op if it
 * can't find the entry, so this is safe even if cleanup already
 * happened some other way.
 */
        if (parent_)
            parent_->removeTypedChild(parent_rid_);
        /*
 * Mirror of the above, for the module-level registry addTagTrampoline
 * additionally registers into (see module_registry_key_ comment).
 * Not tied to any arena reset - the module-level RIDList is a plain
 * static with process lifetime, so without this the registry
 * accumulates a dangling entry for every addTag<T>-spawned entity
 * that's ever destroyed, for as long as the process runs.
 */
        if (module_registry_key_.written > 0)
        {
            auto& moduleRidMap = ETCS::EventNode::getInstance().ridMap;
            auto mit = moduleRidMap.find(module_registry_key_);
            if (mit != moduleRidMap.end())
                mit->second.invoke_remove(module_registry_rid_);
        }
    }
    EntityLocale getLocale() { return locale; }
    /*
 * Entity-local arena. Was a proxy straight through to the global
 * singleton; now instance-scoped, and (per the fix above) drawn from
 * whichever arena was appropriate for how this entity was constructed.
 */
    MemoryArena& getArena()              { return *local_arena_; }
    /*
 * The arena holding THIS entity's own record -- see owning_arena_'s
 * own comment. This is what every dtor-chain operation targeting this
 * entity must be called on (forget/evokeDestructor/reclaimEntity/
 * deleteEntity), never parent_->getArena().
 */
    MemoryArena& getOwningArena()        { return *owning_arena_; }

    /*
 * The actual global singleton - used for things that must outlive any
 * single entity (Entity::operator new itself, and anything explicitly
 * module/process-scoped rather than entity-scoped).
 */
    static MemoryArena& getGlobalArena() { return ETCS::MemoryArena::getInstance(); }
    static ThreadPool& getThreadPool()  { return ETCS::ThreadPool::getInstance(); }
    static Manifest& getManifest()
    {
        static Manifest instance;
        return instance;
    }
    /*
 * True once ~Entity() has run on this object. See destructed_'s own
 * comment for exactly why this distinction matters and isn't merely
 * informational.
 */
    bool isDestructed() const { return destructed_; }
    const ETCS::Buffer& getSourceModule() const { return source_module_; }
    // Election-visible for its module's lifetime token: global scope, or a
    // module root under another module's entity (module_root_).
    bool isModuleRoot() const { return parent_ == nullptr || module_root_; }
    // Would a child this binary makes under this entity cross into another
    // module? Only a module knows its own name; the loader makes no types.
    bool crossesModule() const
    {
#if defined(ETCS_LOADER)
        return false;
#else
        return source_module_.written && !(source_module_ == ETCS::Buffer(ETCS_MODULE_NAME));
#endif
    }
    const ETCS::Buffer& getSourceTag()    const { return source_tag; }
    /*
 * The single fact everything outside this class needs to branch on:
 * is this entity a root (nullptr) or a child. A plain getter - no
 * friend access needed anywhere for this.
 */
    Entity* getParent() const { return parent_; }
    /*
 * This entity's own passive-edge node -- see ctx_'s own comment. The
 * non-const overload is what ModuleBundle::operator()() (DynamicLoader.h)
 * uses to set a root-level entity's provider at spawn time; the const
 * one is for anything that only wants to READ authority through it
 * (isInterrupted() and friends are all const).
 */
    SignalContext&       getContext()       { return ctx_; }
    const SignalContext& getContext() const { return ctx_; }
    /*
 * Walks parent_ up to the entity with no parent at all. For a
 * top-level entity this is just `this`. For an addTag<T> child, this
 * reaches whatever real, election-visible root eventually owns it -
 * exactly what's needed to bootstrap a not-yet-loaded module a child
 * references (see addTagImpl's vacant branch, DynamicLoader.h): no
 * separate "root" concept needed there, since whatever ancestor this
 * reaches becomes the global instance's lifetime_owner claimant if
 * the module happens to be vacant when attachModule runs against it
 * - the same, uniform first-attach logic regardless of which kind
 * of ancestor it turns out to be. Always returns a genuine Entity* --
 * Root (standalone, below) was never part of this chain, even before
 * it stopped inheriting Entity.
 */
    Entity* getRootAncestor()
    {
        Entity* e = this;
        while (e->getParent()) e = e->getParent();
        return e;
    }
    /*
 * Sets module identity - called from ModuleBundle::operator()() at
 * top-level spawn time, and from addTagImpl at typed-child
 * registration time. A public setter rather than a friend grant for
 * the same reason getParent() is a public getter: it works
 * identically in every translation unit, module or loader, with no
 * ETCS_LOADER-conditional type to friend.
 */
    void setModuleSource(const ETCS::Buffer& tag, const ETCS::Buffer& module_name)
    {
        source_tag     = tag;
        source_module_ = module_name;
    }
    template<class F, class... Args>
    auto schedule(int priority, SignalContext ctx, F&& f, Args&&... args)
        -> ::std::future<::std::invoke_result_t<F, Args...>>
    {
        return getThreadPool().enqueue(
            priority, ctx,
            ::std::forward<F>(f),
            ::std::forward<Args>(args)...
        );
    }
    /*
 * -----------------------------------------------------------------------
 * addTag(Buffer) - simple string flags.
 *
 * No dispatch, no ownership tracking. Just a cheap identity/classification
 * marker. Must start with a lowercase ASCII letter - anything else throws,
 * by design, so these can't accidentally collide with conjugate-action
 * tag strings (which are conventionally TitleCase, e.g. "Window") or with
 * typed-child tags.
 *
 * Fires TagModifyEvent rather than mutating flags_ directly - ordered
 * LOCALLY, within this entity's own module's event stream (see
 * ModuleProxy::on_event's fork), never forwarded to the loader. Same-
 * type tag-list operations serialize against each other in causal
 * sequence; different-type operations commit independently.
 *
 * NO MASK IS PASSED. The ordering bits are acquired by the event itself,
 * on the thread it is emitted from: this type's own bit, narrowed to what
 * the work function running here has been observed to touch, falling back
 * to the whole TAG_CLOSURE until that has settled. Its own bit alone would
 * be wrong -- an op on a node that owns boards touches those boards,
 * through pointers no mask can see at the point of use.
 *
 * Acquired at the emit site rather than resolved by whichever EventNode
 * services it -- see DLInEvent::tagmodify_mask (EventNode.h) for why that
 * lookup silently returned nothing on the loader's side.
 * -----------------------------------------------------------------------
 */
    // Returns whether this call is the one that put the flag on -- the
    // transition, not just the ordering. See tagModifyImpl.
    bool addTag(const ETCS::Buffer& flag)
    {
        const char* s = flag.c_str();
        if (!s || !s[0] || s[0] < 'a' || s[0] > 'z')
            throw ::std::invalid_argument(
                ::std::string("addTag: flag must start with a lowercase letter: ")
                + (s ? s : ""));
        const bool on = ETCS::TagModifyEvent{this, flag, false, &Entity::tagModifyImpl}();
        if (on) recordEffect(this, flagKey(this, flag.toString()), true);
        return on;
    }
    /*
 * TAG-scope bits beyond this entity's own closure -- ScopeTag passes a
 * stream pair's mask so the flag orders against BOTH connected types. Same
 * module, so the OR is meaningful; see streamPairMask for why a foreign
 * type never arrives here as bits.
 */
    bool addTag(const ETCS::Buffer& flag, const ETCS::TagMask& extra)
    {
        const char* s = flag.c_str();
        if (!s || !s[0] || s[0] < 'a' || s[0] > 'z')
            throw ::std::invalid_argument(
                ::std::string("addTag: flag must start with a lowercase letter: ")
                + (s ? s : ""));
        return ETCS::TagModifyEvent{this, flag, false, &Entity::tagModifyImpl, extra}();
    }

    // ── the value surface (see values_) ─────────────────────────────────

    // The flag, with a value behind it, through the funnel: true when this
    // call put the flag on or changed what it says. Recorded as the action
    // that set it, so a replay sets it again.
    bool addTag(const ETCS::Buffer& flag, const ::std::string& value)
    {
        const char* s = flag.c_str();
        if (!s || !s[0] || s[0] < 'a' || s[0] > 'z')
            throw ::std::invalid_argument(
                ::std::string("addTag: flag must start with a lowercase letter: ")
                + (s ? s : ""));
        ETCS::TagModifyEvent ev{this, flag, false, &Entity::tagModifyImpl};
        ev.value = &value;
        const bool changed = ev();
        if (changed) { recordEffect(this, flagKey(this, flag.toString()), true); onValue(flag, &value); }
        return changed;
    }

    /*
 * A STORED VALUE CHANGED under `key` (null: it left with its flag). Called
 * on the thread that changed it, once the funnel has applied the change,
 * and by restoreValue -- never on the ordering thread, and with no mutex of
 * Entity's held, so a family may take its own locks here. The one place a
 * family that reads a value every tick refreshes its working copy: the
 * value stays the only writer, and a replay, a restore and a verb all
 * arrive the same way.
 */
    virtual void onValue(const ETCS::Buffer& key, const ::std::string* value) { (void)key; (void)value; }

    // A word in a value, little-endian, so a store reads the same on every
    // host. getWord advances `at`; false when the bytes run out.
    static void putWord(::std::string& out, int64_t v)
    {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((static_cast<uint64_t>(v) >> (8 * i)) & 0xff));
    }
    static bool getWord(const ::std::string& in, size_t& at, int64_t& v)
    {
        if (at + 8 > in.size()) return false;
        uint64_t u = 0;
        for (int i = 0; i < 8; ++i) u |= static_cast<uint64_t>(static_cast<unsigned char>(in[at + i])) << (8 * i);
        v = static_cast<int64_t>(u); at += 8;
        return true;
    }

    // A family's state, readable behind a key. At construction, once, like
    // registerInterfacePointer; a second binding of a key replaces the first.
    void bindValue(const ETCS::Buffer& key, ValueBinding b)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        bindings_[key] = b;
    }

    // The value behind `key`, stored or bound: false when there is none.
    bool valueOf(const ETCS::Buffer& key, ::std::string& out) const
    {
        {
            ETCS::ReadSection rs;
            if (const SurfaceView* v = surfaceView())
            {
                const int i = v->find(v->vkeys(), v->nvalues, key.buf, key.written);
                if (i >= 0) { out.assign(v->p(v->vvals()[i]), v->vvals()[i].n); return true; }
            }
        }
        // Bindings are made in the constructor and never again: no lock to read.
        auto it = bindings_.find(key);
        if (it == bindings_.end()) return false;
        const ValueBinding b = it->second;
        if (!b.write) return false;
        out.clear();
        b.write(b.self, out);      // outside the tag mutex: the binding takes its own lock
        return true;
    }

    // Whether the bound values moved, without reading them: their digests
    // folded together. False when one has none (then only reading tells).
    // Stored values need no digest -- a change to one moves the hash epoch.
    bool valueDigest(uint64_t& out) const
    {
        // Bindings are few (one per family that has one): copied to the
        // stack, read with the tag mutex released.
        ValueBinding bound[8];
        size_t n = 0;
        if (bindings_.size() > 8) return false;   // constructor-written: read without a lock
        for (auto const& [key, b] : bindings_) bound[n++] = b;
        uint64_t h = 0x9e3779b97f4a7c15ULL;
        for (size_t i = 0; i < n; ++i)
        {
            if (!bound[i].digest) return false;
            h = (h ^ bound[i].digest(bound[i].self)) * 0x100000001b3ULL;
        }
        out = h;
        return true;
    }

    // The whole value surface, by key: what a capture keeps and a hash reads.
    void values(::std::vector<::std::pair<::std::string, ::std::string>>& out) const
    {
        ::std::vector<::std::pair<::std::string, ValueBinding>> bound;
        {
            ETCS::ReadSection rs;
            const SurfaceView* v = surfaceView();
            const uint32_t nv = v ? v->nvalues : 0;
            for (uint32_t i = 0; i < nv; ++i) out.emplace_back(v->str(v->vkeys()[i]), v->str(v->vvals()[i]));
            for (auto const& [key, b] : bindings_)
                if (!v || v->find(v->vkeys(), nv, key.buf, key.written) < 0) bound.emplace_back(key.toString(), b);
        }
        for (auto& [key, b] : bound)
        {
            ::std::string v;
            if (b.write) b.write(b.self, v);
            out.emplace_back(::std::move(key), ::std::move(v));
        }
        ::std::sort(out.begin(), out.end());
    }

private:
    // The one writer of values_. Never operator[]: it would build the string
    // with no arena (ArenaString). True when the value changed.
    bool setValueLocked(const ETCS::Buffer& key, const ::std::string& v)
    {
        auto [it, fresh] = values_.try_emplace(key, v.data(), v.size(), ArenaAllocator<char>(local_arena_));
        if (fresh) return true;
        if (::std::string_view(it->second.data(), it->second.size()) == ::std::string_view(v)) return false;
        it->second.assign(v.data(), v.size());
        return true;
    }
public:

    // A record's value, back: a stored value through the funnel, a bound one
    // handed to its binding. No record -- this is a value the capture kept as
    // WHAT, coming back as what. False when the key has no place here, or the
    // binding refused it.
    bool restoreValue(const ETCS::Buffer& key, const ::std::string& v)
    {
        return restoreValues({ { key.toString(), v } }) == 1;
    }
    // Several at once, as one burst: a stored value through the funnel
    // (restoreImpl), all posted before any is waited on; a bound one to its
    // binding. How many landed.
    size_t restoreValues(const ::std::vector<::std::pair<::std::string, ::std::string>>& kv)
    {
        size_t landed = 0;
        ::std::vector<::std::pair<::std::unique_ptr<ETCS::TagModifyEvent>, size_t>> posted;
        for (size_t i = 0; i < kv.size(); ++i)
        {
            const ETCS::Buffer key(kv[i].first.c_str());
            ValueBinding b;
            bool bound = false;
            {
                ::std::lock_guard<::std::mutex> lock(m_tagMutex);
                auto it = bindings_.find(key);
                if (it != bindings_.end()) { b = it->second; bound = true; }
                else if (flags_.find(key) == flags_.end()) continue;
            }
            if (bound) { if (b.read && b.read(b.self, kv[i].second)) ++landed; continue; }
            auto ev = ::std::make_unique<ETCS::TagModifyEvent>(this, key, false, &Entity::restoreImpl);
            ev->value = &kv[i].second;
            if (ev->post()) posted.emplace_back(::std::move(ev), i);
        }
        for (auto& [ev, i] : posted)
        {
            if (!ev->wait()) continue;
            onValue(ETCS::Buffer(kv[i].first.c_str()), &kv[i].second);   // stored: the family's copy follows
            ++landed;
        }
        return landed;
    }
    /*
     * What a stream owes this entity once its burst is drained
     * (tagModifyImpl): the view, from the maps -- `only` the key that moved,
     * null for several -- and then the one mark.
     */
    void publishOwed(const ETCS::Buffer* only)
    {
        {
            ::std::lock_guard<::std::mutex> lock(m_tagMutex);
            if (!only) publishSurfaceLocked();
            else if (flags_.find(*only) == flags_.end()) surfaceRemoveLocked(*only);
            else
            {
                auto v = values_.find(*only);
                if (v == values_.end()) surfaceSetLocked(*only, nullptr);
                else { const ::std::string val(v->second.data(), v->second.size()); surfaceSetLocked(*only, &val); }
            }
        }
        markStateChange(this, getRID());
    }

    // This node's values as one number; getHash composes them over the subtree.
    uint64_t valueHash() const;
    /*
 * -----------------------------------------------------------------------
 * addTag<T>(args...) - typed child, module-side. Returns T*, not RID.
 *
 * Takes no tag parameter: T alone yields the contract name, via
 * T::CONTRACT_TAG (ETCS_API.h). CONTRACT_TAG and not T::TAG -- TAG is the
 * concrete class name, which a Contract_*.h typedef leaves unchanged.
 *
 * addTag<T> constructs the child ITSELF, out of getArena(), which is what
 * puts a child's whole footprint inside its parent's arena tree -- see
 * local_arena_ and s_pending_parent_arena_ for why that matters and how
 * the child's own sub-arena is routed to the same place.
 *
 * Returning T* rather than RID preserves full type information all the
 * way back to the call site - the caller already knows T (they wrote
 * it as the template argument), and the pointer is guaranteed valid for
 * the entity's own lifetime (arena-allocated, never individually freed
 * except via the explicit unload machinery), so there's no reason to
 * hand back a type-erased RID when a fully-typed pointer is strictly
 * more useful and no less safe.
 *
 * Construction itself happens on the CALLING thread - unchanged from
 * before. Only the REGISTRATION (typed_children_ insertion, module-
 * level RIDList registration) is serialized through the loader's
 * single ordering thread via AddTagEvent, preserving the existing
 * global concurrent creation ORDER guarantee for that bookkeeping.
 *
 * Blocks the calling thread until the loader's ordering thread has
 * actually performed the registration - same blocking contract every
 * other *Event::operator()() in this codebase already has.
 *
 * Entity-only. Root never has typed children -- it has no arena to
 * draw them from and no dispatch surface to register them into.
 * -----------------------------------------------------------------------
 */
    template<typename T, typename... Args>
    T* addTag(Args&&... args)
    {
        static_assert(::std::is_base_of<Entity, T>::value,
                      "addTag<T>: T must derive from Entity");
        // A child of another module's entity is a root of its OWN module:
        // its whole footprint goes in that module's root arena (the one
        // MemoryArena::getInstance() names in the binary compiling this),
        // which lives exactly as long as the module does -- not in the
        // parent's, which the module owning the parent tears down.
        // A movable child (etcs_movable) is made there too, for another reason:
        // a stable home for its bytes, while its lifetime token -- its record
        // and its arena's -- goes in this entity's chain, so this entity's
        // cascade still takes it and a move can hand the token on.
        const bool   boundary = crossesModule();
        const bool   movable  = !boundary && etcs_movable<T>::value;
        MemoryArena& home     = (boundary || movable) ? MemoryArena::getInstance() : getArena();
        MemoryArena* saved = s_pending_parent_arena_;
        s_pending_parent_arena_ = &home;
        T* child = home.allocate<T>(::std::forward<Args>(args)...);
        s_pending_parent_arena_ = saved;
        child->module_root_ = boundary;
        if (movable && getArena().adoptToken(child->token_, child, child->local_arena_, home))
            child->owning_arena_ = &getArena();
        child->getArena().setScopeTag(T::CONTRACT_TAG);   /*
 * CONTRACT_TAG -- not getSourceTag(), still empty here (setModuleSource
 * runs later, inside addTagImpl, as part of this same blocking call),
 * and not T::TAG, the concrete class name a typedef never renames.
 * addTagImpl resolves this one key through type_owner_index and the
 * module catalog, both contract-keyed, then writes it to
 * setModuleSource -- so a wrong key costs the dispatch table, the
 * ridMap entry and the source tag together.
 */
        AddTagEvent evt(this, child, ETCS::Buffer(T::CONTRACT_TAG), &Entity::addTagTrampoline<T>);
        evt();
        return child;
    }

    /*
 * -----------------------------------------------------------------------
 * addTypeTag(Buffer) - bare, origin-less, upper-case is-a marker in
 * `tags` (the SAME map addTag(ModuleBundle&, Entity*) populates with
 * real dispatch entries) - inserted with NO bundle and NO child,
 * purely so hasTag(Buffer("Wrapper"))-style family-membership checks
 * (see MirrorBuffer.h's own wrap-chain resolution, DynamicLoader.h)
 * can tell "this concrete leaf type also IS-A Wrapper_/Parser_/etc"
 * apart from an ordinary dispatch tag, without needing a real
 * ModuleBundle to exist at all. Entity::call()'s own null-bundle
 * guard already handles a bare marker safely if something ever DOES
 * try to dispatch through it directly (logs and returns, no crash).
 *
 * Called exclusively by ETCS_MAKE_INSTANCE's own generated
 * constructor (ETCS_API.h), with #Name always a compile-time
 * TitleCase literal - never runtime/attacker-controlled input - but
 * validated the same way regardless (opposite-case mirror of
 * addTag(Buffer)'s own check), to catch a genuine macro-misuse
 * mistake loudly rather than silently miscategorizing something.
 *
 * Direct insertion, NOT routed through TagModifyEvent the way
 * addTag(Buffer) is: this only ever runs during THIS object's own
 * construction (ETCS_MAKE_INSTANCE's ctor runs after Entity's own
 * base construction has already fully completed, same as every
 * other supertype-family ctor), before any other thread could
 * possibly hold a reference to it yet - TagModifyEvent's whole
 * reason to exist (serializing concurrent, post-construction tag
 * mutations) has nothing to serialize against at this specific point.
 * -----------------------------------------------------------------------
 */
    void addTypeTag(const ETCS::Buffer& type_tag)
    {
        const char* s = type_tag.c_str();
        if (!s || !s[0] || s[0] < 'A' || s[0] > 'Z')
            throw ::std::invalid_argument(
                ::std::string("addTypeTag: type tag must start with an uppercase letter: ")
                + (s ? s : ""));
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        tags.emplace(type_tag, TagEntry{});   // unpublished: born whole (surfaceView)
    }

    /*
 * -----------------------------------------------------------------------
 * removeTypedChild(rid) - RID alone, deliberately. RIDs are already
 * globally unique (seeded by module+tag+atomic counter at generation
 * time), so there's exactly one bucket that can ever contain a given
 * RID - no need for the caller to separately track and pass which tag
 * it was registered under. This is also why parent_tag_ no longer
 * exists as a stored member: it had no other use once this stopped
 * needing it.
 * -----------------------------------------------------------------------
 */
    // The child's half of removeTypedChild, so a caller holding only the child
    // does not need to know how it is registered. Idempotent. Does NOT null
    // parent_ -- the upward link is still wanted; what ends is being reachable
    // downward, which is the direction a walker traverses.
    void detachFromParent()
    {
        if (parent_) parent_->removeTypedChild(parent_rid_);
    }

    void removeTypedChild(RID rid)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        for (auto& [tag, handle] : typed_children_)
        {
            if (handle.invoke_contains(rid))
            {
                handle.invoke_remove(rid);
                childRemovedLocked(rid);
                return;
            }
        }
    }


    /*
 * getTypedChildren(out) - read-only enumeration of this entity's own
 * addTag<T> children as (tag, RID) pairs, in addTag call order
 * (typed_child_order_). Same walk shape reparentChildrenTo already
 * uses; added so a caller (the navigator's own parent/child walk)
 * can inspect what's actually live without touching typed_children_
 * directly.
 */
    void getTypedChildren(::std::vector<::std::pair<ETCS::Buffer, RID>>& out) const
    {
        ETCS::ReadSection rs;
        if (const ChildView* v = childView())
            for (uint32_t i = 0; i < v->n; ++i) out.emplace_back(*v->entries()[i].tag, v->entries()[i].rid);
    }
    /*
 * getTypedChildRefs(out) - the same enumeration, without copying a tag per
 * child: each entry points at the tag as typed_children_ keeps it. A key
 * there is never erased and an unordered_map's elements do not move when
 * it grows, so the pointer is good for as long as this entity lives -- a
 * walk that holds this entity holds its tags. A child that is gone by the
 * time it is resolved (getTypedChild answers null) is simply skipped.
 * Every walk that visits whole subtrees uses this one; getTypedChildren
 * copies a 256-byte Buffer per child.
 */
    using ChildRef = ::std::pair<const ETCS::Buffer*, RID>;
    void getTypedChildRefs(::std::vector<ChildRef>& out) const
    {
        ETCS::ReadSection rs;
        if (const ChildView* v = childView())
            for (uint32_t i = 0; i < v->n; ++i) out.emplace_back(v->entries()[i].tag, v->entries()[i].rid);
    }
    /*
 * getTypedChild(tag, rid) - resolves a single live child by exactly
 * the (tag, RID) pair getTypedChildren() above reports it under.
 * nullptr if the tag was never attached, or the RID is no longer live.
 */
    /*
 * getOrderedTypedChildren(out) - the same enumeration, with each tag's own
 * list reporting in ITS order (RIDList::collect_ordered, which sorts by the
 * pointee's operator< when the concrete type declares one).
 *
 * WITHIN a tag, this is a real order. ACROSS tags it is not, and cannot be
 * from here: children of different concrete types live in different lists,
 * and two unrelated leaf types have no comparison between them -- that is
 * what makes operator< on the leaf a safe thing to require in the first
 * place. Tags come out in first-attachment order, as they always have.
 *
 * A caller that needs one order over a MIXED set has to supply the relation
 * that spans them, which means a scalar every member can answer rather than
 * a pairwise operator (Drawable_::Order() is exactly that). This function
 * gives that caller its input already sorted within each group, so the
 * cross-group step is a stable merge over an almost-sorted sequence instead
 * of a full sort over an arbitrary one.
 */
    void getOrderedTypedChildren(::std::vector<::std::pair<ETCS::Buffer, RID>>& out) const
    {
        ETCS::ReadSection rs;
        const OrderedView* v = orderedView();
        for (uint32_t g = 0; g < v->ngroups; ++g)
        {
            const OrderedView::Group& grp = v->groups()[g];
            for (uint32_t i = grp.begin; i < grp.end; ++i) out.emplace_back(*grp.tag, v->rids()[i]);
        }
    }
    // The same order without a tag copied per child (see getTypedChildRefs):
    // the tag is the parent's own key, alive as long as the parent is.
    void getOrderedTypedChildRefs(::std::vector<ChildRef>& out) const
    {
        ETCS::ReadSection rs;
        const OrderedView* v = orderedView();
        out.reserve(out.size() + v->n);
        for (uint32_t g = 0; g < v->ngroups; ++g)
        {
            const OrderedView::Group& grp = v->groups()[g];
            for (uint32_t i = grp.begin; i < grp.end; ++i) out.emplace_back(grp.tag, v->rids()[i]);
        }
    }
    /*
 * reorderTypedChild(rid) - mark the ordered view of whichever of this
 * entity's typed-children lists holds `rid` as stale.
 *
 * The receiving end of Orderable_::Reorder(): a child whose ordering key
 * moved tells its PARENT, because the list is the parent's, not the
 * child's. Searches rather than taking a tag, so a caller that knows only
 * its own RID -- which is every caller, since an entity does not carry the
 * key its parent filed it under -- needs nothing it does not have.
 *
 * Silent when no list holds it: a root-level entity, or one already
 * removed. Neither is an error; nothing is holding it in an order.
 *
 * NOT THE TAG MUTEX. It is called on every state change of an orderable
 * child, from that child's ordering thread, and used to wait out whatever sort
 * a reader of the parent was in the middle of. Now it notes which child moved
 * in which list (through the child view) and moves the generation; the next
 * ordered read puts that child back in place.
 */
    void reorderTypedChild(RID rid)
    {
        ETCS::ReadSection rs;
        const ChildView*  cv = childView();
        const ChildEntry* e  = cv ? cv->find(rid) : nullptr;
        if (!e) return;
        {
            ::std::lock_guard<::std::mutex> ml(order_marks_mu_);
            if (order_marks_.n < OrderMarks::kMax) { order_marks_.tag[order_marks_.n] = e->tag; order_marks_.rid[order_marks_.n++] = rid; }
            else order_marks_.overflow = true;
        }
        order_gen_.fetch_add(1, ::std::memory_order_acq_rel);
    }
    /*
 * collectSiblingOrder(rid, out) - the ordered contents of whichever of this
 * entity's typed-children lists holds `rid`.
 *
 * The read half of the seam reorderTypedChild is the write half of, and found
 * the same way: by searching for the RID rather than by taking a tag, because
 * a caller knows its own RID and not the key its parent filed it under. That
 * symmetry is the point -- Orderable_::Reorder() says "my key moved" and
 * Layer_::Neighbourhood asks "who is near me", and both reach the same one
 * list through the same lookup.
 *
 * ONE LIST, NOT THE MERGED SET. Neighbourhood is a question in a metric, and
 * a metric belongs to one concrete type: two unrelated leaf types have no
 * comparison between them, which is exactly why the relation lives on the
 * pointee (core/RIDList.h). A caller that wants one order over a mixed set
 * wants the scalar question instead -- Drawable_::Order() -- and that is a
 * different call with a different answer.
 *
 * The ORDER is whatever the list sorts by, read through the same dispatch
 * getOrderedTypedChildren uses. For a scalar key that is collect_ordered's
 * stable sort; for a list indexed some other way it is that index's answer,
 * and nothing here changes.
 *
 * False when no list holds it -- root-level, or already removed. Neither is an
 * error; nothing is holding it in an order.
 */
    bool collectSiblingOrder(RID rid, ::std::vector<RID>& out) const
    {
        ETCS::ReadSection rs;
        const ChildView*  cv = childView();
        const ChildEntry* e  = cv ? cv->find(rid) : nullptr;
        if (!e) return false;
        const OrderedView* v = orderedView();
        for (uint32_t g = 0; g < v->ngroups; ++g)
            if (v->groups()[g].tag == e->tag)
            {
                out.insert(out.end(), v->rids() + v->groups()[g].begin, v->rids() + v->groups()[g].end);
                break;
            }
        return true;
    }
    Entity* getTypedChild(const ETCS::Buffer& tag, RID rid) const
    {
        ETCS::ReadSection rs;
        const ChildView* v = childView();
        const ChildEntry* e = v ? v->find(rid) : nullptr;
        return (e && *e->tag == tag) ? e->child : nullptr;
    }
    /*
 * Takes the BARE label ("Listen"), not a prefixed key -- the shared
 * "active_scope_<label>" flag string is ScopeTag's own business now, and
 * the registry has no reason to store the prefix on every entry.
 */
    Scope::Registration registerScope(const ::std::string& label, const SignalContext& ctx)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        return scope_.registerContext(label, ctx);
    }
    /*
 * (label, index) -- one specific in-flight call. The fine-grained
 * counterpart to removing the shared flag, which interrupts every call
 * carrying that label. See Scope's own comment for why index is a
 * position rather than an identity.
 */
    bool interruptScopeAt(const ::std::string& label, size_t index)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        return scope_.interruptAt(label, index);
    }

    /*
 * The coarse form -- every live call carrying `label`. Identical in effect
 * to removing the shared "active_scope_<label>" flag, exposed directly so
 * `kill Listen` doesn't have to go through the tag system to say something
 * the tag system only expresses incidentally. Returns how many were
 * signalled, so a caller can distinguish "asked several to stop" from
 * "there was nothing by that name".
 */
    size_t interruptAllOfLabel(const ::std::string& label)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        return scope_.interruptLabel(label);
    }

    /*
 * Snapshot for display. Same walk interruptScopeAt uses to resolve an
 * index, so what a caller sees and what it can subsequently target are
 * produced identically.
 */
    void collectScopes(::std::vector<Scope::View>& out) const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        scope_.collect(out);
    }
    /*
 * Signals every in-flight scope on this entity. Public because
 * drainEntityScopes (DynamicLoader.h) calls it from the CALLER's thread
 * before a destroy is ever enqueued -- see that function's own comment.
 */
    void interruptAllScopes()
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        scope_.interruptAll();
    }
    Scope::Removal unregisterScope(uint64_t scope_id)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        return scope_.unregisterContext(scope_id);
    }
    bool anyScopeActive() const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        return !scope_.empty();
    }
    /*
 * -----------------------------------------------------------------------
 * reparentChildrenTo(newParent) - called by MemoryArena's own
 * run_entity_delete callback (registerDtor<T>, MemoryArena.h), for
 * the non-global-scope case, BEFORE this entity itself is evoked.
 * Re-parents every one of this entity's own addTag'd children up a
 * generation (skip THIS entity, land on newParent directly) rather
 * than orphaning them -- this entity's own local arena is never torn
 * down in that case, so the children remain exactly as reachable as
 * they were, just one hop closer to whatever root eventually owns
 * them. newParent is deliberately whatever the CALLER decides (this
 * entity's own getParent()) rather than assumed here, since the
 * global-scope case (no parent at all) never calls this at all --
 * its own children are evoked, not reparented, unconditionally.
 * -----------------------------------------------------------------------
 */
    void reparentChildrenTo(Entity* newParent)
    {
        /*
 * newParent == this would self-deadlock on the second lock below
 * (::std::mutex is not recursive) and is meaningless anyway. nullptr
 * never reaches here from the real caller -- run_entity_delete's
 * non-global branch is gated on getParent() != nullptr -- but this
 * is public, so it's checked rather than assumed.
 */
        if (!newParent || newParent == this) return;
        ::std::vector<Entity*> moved;
        /*
 * BOTH locks, held together for the whole migration: the child moves between
 * two maps, and holding both is what keeps it from ever being observable in
 * NEITHER parent's list by a concurrent getTypedChild on another thread.
 *
 * TWO SITES hold two entity locks -- this and moveImpl -- and both take them
 * with scoped_lock (std::lock), which never waits on one while holding the
 * other, so the two need no order to agree on. Every other accessor takes
 * exactly one lock and never calls outward.
 */
        {   // both locks end before the marks below, which take them again
        ::std::scoped_lock both(m_tagMutex, newParent->m_tagMutex);
        // In THIS entity's first-seen tag order, not the map's: a tag new to
        // newParent is appended to its typed_child_order_ as it is met here,
        // and that order is state (computeNodeHash composes children by it),
        // so it has to be the program's order and not a hash map's walk.
        for (const ETCS::Buffer& tag : typed_child_order_)
        {
            auto handle_it = typed_children_.find(tag);
            if (handle_it == typed_children_.end()) continue;
            RIDListHandle& handle = handle_it->second;
            /*
 * Snapshot first. invoke_remove below erases from the very map
 * a live iterator would be walking, so the RIDs have to be
 * collected before any mutation begins.
 */
            ::std::vector<ETCS::RID> child_rids;
            handle.invoke_collect_rids(child_rids);
            if (child_rids.empty()) continue;
            if (!handle.make_in)
            {
                ETCS_LOG("Entity", "reparentChildrenTo: tag '" << tag
                         << "' has no make_in factory -- cannot migrate its "
                         << child_rids.size() << " child(ren) to newParent; "
                         << "they will be orphaned in this entity's arena.");
                continue;
            }
            ListSlot dest;
            for (ETCS::RID rid : child_rids)
            {
                Entity* child = handle.invoke_get(rid);
                if (child && child->parent_ == this && relistLocked(child, rid, handle, tag, newParent, dest))
                    moved.push_back(child);
            }
        }
        }
        /*
 * A MIGRATION IS A SUBTREE CHANGE ON THE RECEIVING SIDE, and not through any
 * funnel: the children arrive in newParent's lists without an AddTagEvent, so
 * nothing else bumps its hash epoch or tells its observers. The dying side
 * needs nothing -- its retire path marks its own parent. Outside the locks,
 * because markStateChange walks parents and takes their mutexes.
 */
        if (!moved.empty())
        {
            markStateChange(newParent, getRID());
            // Everything under the moved children is one level nearer the root
            // now -- theirs, not newParent's whole subtree. Outside the locks:
            // the walk takes each entity's own.
            for (Entity* c : moved) renumberDepth(c);
        }
    }

    /*
     * moveTo(to) - THIS ENTITY CHANGES PARENTS, keeping its RID, its subtree
     * and its rows. Only a movable entity (etcs_movable, made by addTag<T>
     * with its bytes in a stable home), and never into its own subtree.
     *
     * THE FUNNEL'S OWN EVENT: a TagModify on this entity carrying the move,
     * with both parents' bits added, so the move orders against every tag
     * operation on any of the three; moveImpl runs it on the ordering thread.
     *
     * ITS OWN ACTION. Recorded as `<to>.Contain(@<this>)` against a frame of
     * its own, whatever is running around it: a move made inside a step must
     * not be credited to the line that ran the step (replaying `Run` would run
     * the physics again). The key is placeKey, so a replay keeps the last move
     * only, and the spawn that made this entity keeps its own key (childKey).
     */
    bool moveTo(Entity* to)
    {
        Entity* from = getParent();
        if (!to || !from || to == from || !token_ || to->isDestructed()) return false;
        if (!(to->getSourceModule() == getSourceModule())) return false;   // one module's tokens and bytes
        TagModifyEvent evt{ this, ETCS::Buffer("p:"), false, nullptr, to->myTagMask() | from->myTagMask() };
        evt.move_to   = to;
        evt.move_impl = &Entity::moveImpl;
        if (!evt()) return false;
        const ETCS::TagMask edge = myTagMask() | to->myTagMask();
        if (edge.any()) ETCS::NoteCausalEdge(edge);
        ETCS::ActionFrame f;
        f.id               = ETCS::next_action_frame_id();
        f.line.receiver    = to->getRID();
        f.line.verb        = "Contain";
        f.line.payload     = "@m";
        f.line.refs.emplace_back("m", getRID());
        recordEffectIn(this, placeKey(getRID()), true, &f);
        return true;
    }
    bool isMovable() const { return static_cast<bool>(token_); }

private:
    /*
     * The move, on the ordering thread: the token first, then the lists. Both
     * entity locks are held across both (scoped_lock: no order to agree on with
     * reparentChildrenTo), so a parent that begins to retire during it is seen
     * before anything moves -- and once the token is in `to`'s chain, `from`'s
     * cascade can no longer take the child.
     */
    static bool moveImpl(Entity* child, Entity* to)
    {
        Entity* from = child->parent_;
        if (!from || from == to || !child->token_) return false;
        for (Entity* a = to; a; a = a->parent_) if (a == child) return false;   // into its own subtree
        const RID rid = child->getRID();
        {
            ::std::scoped_lock both(from->m_tagMutex, to->m_tagMutex);
            if (from->isDestructed() || to->isDestructed() || from->isRetiring() || to->isRetiring()
                || child->parent_ != from)
                return false;
            for (const ETCS::Buffer& tag : from->typed_child_order_)
            {
                auto it = from->typed_children_.find(tag);
                if (it == from->typed_children_.end() || it->second.invoke_get(rid) != child) continue;
                ListSlot dest;
                if (!it->second.make_in || !relistLocked(child, rid, it->second, it->first, to, dest)) return false;
                break;
            }
            if (child->parent_ != to) return false;
        }
        const ETCS::TagMask cm = child->myTagMask();
        if (cm.any()) { to->noteAcquires(cm); child->noteAcquires(to->myTagMask()); }
        // Both sides' subtrees changed; outside the locks, as markStateChange climbs.
        markStateChange(from, rid);
        markStateChange(child, rid);
        renumberDepth(child);
        return true;
    }

    /*
     * ONE CHILD FROM ONE PARENT'S LIST TO ANOTHER'S, both entity locks held
     * (reparentChildrenTo, moveImpl). `dest` caches `to`'s list for `tag`
     * across calls -- a pointer, not an iterator: an emplace can rehash, and
     * only pointers into a node map survive it. A list new to `to` is minted
     * lazily, on the first child that actually moves, in `to`'s own arena --
     * never copied, the old one is the old parent's arena's -- and the tag
     * joins `to`'s first-seen order (that order is state). A movable child's
     * lifetime token goes first, so the old parent's cascade cannot take it
     * once it is listed elsewhere; when the token cannot move, nothing does.
     *
     * parent_rid_ is untouched: it is the child's own RID, the same in any
     * parent's list. The passive edge (ctx_ provider) follows the ownership
     * edge always -- left stale it would point into a shell about to be
     * reclaimed and handed to the next same-type allocation.
     */
    struct ListSlot { RIDListHandle* list = nullptr; const ETCS::Buffer* key = nullptr; };
    static bool relistLocked(Entity* child, RID rid, RIDListHandle& src, const ETCS::Buffer& tag,
                             Entity* to, ListSlot& dest)
    {
        Entity* from = child->parent_;
        if (child->token_)
        {
            if (!to->local_arena_->moveToken(child->token_, *child->owning_arena_)) return false;
            child->owning_arena_ = to->local_arena_;
        }
        if (!dest.list)
        {
            auto dit = to->typed_children_.find(tag);
            if (dit == to->typed_children_.end())
            {
                RIDListHandle fresh = src.invoke_make_in(*to->local_arena_, tag.c_str());
                dit = to->typed_children_.emplace(tag, fresh).first;
                to->typed_child_order_.push_back(tag);
            }
            dest = ListSlot{ &dit->second, &dit->first };
        }
        dest.list->invoke_insert(rid, child);   // insert before remove: an exception leaves it where it was
        src.invoke_remove(rid);
        to->childAddedLocked(dest.key, rid, child);
        if (from) from->childRemovedLocked(rid);
        child->parent_ = to;
        child->depth_  = to->depth_ + 1;   // its own subtree: renumberDepth, below the locks
        child->ctx_.setProvider(&to->ctx_);
        return true;
    }

public:
    /*
     * depth_ for everything under `top`, from top's own. A loop over an
     * explicit frontier rather than a recursion, for the reason depth_
     * exists at all. Only reparenting needs it: an attach sets one entity
     * from its parent, and a subtree never moves otherwise.
     */
    static void renumberDepth(Entity* top)
    {
        ::std::vector<Entity*> frontier{ top };
        ::std::vector<ChildRef> kids;
        while (!frontier.empty())
        {
            Entity* n = frontier.back();
            frontier.pop_back();
            kids.clear();
            n->getTypedChildRefs(kids);
            for (const auto& [tag, rid] : kids)
            {
                Entity* c = n->getTypedChild(*tag, rid);
                if (!c || c->parent_ != n) continue;
                c->depth_ = n->depth_ + 1;
                frontier.push_back(c);
            }
        }
    }

    /*
     * THE GRADUATED WARNING. An attach that lands exactly on a threshold
     * says so, once per process per threshold: the first line is a note, the
     * later ones say what is at stake, and none of them refuses anything --
     * the tree is whatever a script built, and a limit here would be a
     * policy the runtime has no standing to hold. What the numbers mean:
     * core walks the tree in loops, but a family's own recursive walk costs
     * a few hundred bytes of stack per level, so 16,384 levels is a few
     * megabytes -- the size of a default thread stack -- and 262,144 is
     * past any. Called after the attach, outside the parent's lock
     * (addTagImpl): a log line is not something to hold a tag mutex across.
     */
    static constexpr uint32_t kDepthWarnAt[4] = { 64, 1024, 16384, 262144 };
    static void noteDepth(const Entity* child)
    {
        static ::std::atomic<uint32_t> announced{ 0 };   // how many thresholds have been
        const uint32_t d = child->depth_;
        for (uint32_t i = announced.load(::std::memory_order_acquire); i < 4; ++i)
        {
            if (d < kDepthWarnAt[i]) return;
            uint32_t expect = i;
            if (!announced.compare_exchange_strong(expect, i + 1, ::std::memory_order_acq_rel)) return;
            static const char* const what[4] = {
                "a deep tree; nothing to do yet",
                "core walks it in loops, but a family's recursive walk over this branch (an interaction, a collect) is a recursion this deep",
                "a family's recursive walk over a branch this deep may exhaust a default thread stack",
                "a family's recursive walk over a branch this deep will exhaust any thread stack",
            };
            ETCS_LOG("Entity", "RID:" << child->getRID() << " attached at depth " << d
                     << " (threshold " << kDepthWarnAt[i] << "): " << what[i] << ".");
        }
    }
#ifdef ETCS_LOADER
    /*
 * -----------------------------------------------------------------------
 * addTag(bundle, child) - loader-exclusive, module dispatch. Populates
 * this entity's OWN dispatch table entry, keyed by source_tag - NOT a
 * separately-passed tag parameter. Every real call site (
 * ModuleBundle::operator()(), attachModule, addTagImpl) already
 * calls setModuleSource() with this exact same tag value immediately
 * before calling this, so requiring it again here was pure redundancy:
 * the entity itself already knows its own contract tag by the time
 * this runs.
 *
 * bundle is taken BY REFERENCE and its ADDRESS stored - the reference
 * must be to the entry living inside the owning Module's (persistent,
 * shared) type_catalog. Passing a stack-local or any other copy here
 * is a bug by construction: TagEntry::bundle is a non-owning pointer
 * now, not an owned value.
 * -----------------------------------------------------------------------
 */
    void addTag(ModuleBundle& bundle, ETCS::Entity* child = nullptr)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
    /*
 * Overwriting assignment, NOT emplace -- addTypeTag (below) can
 * already have inserted a BARE marker (TagEntry{}, null bundle)
 * under this exact same key, for any concrete type whose own
 * supertype family name happens to coincide with its own contract
 * tag string (e.g. WindowProvider's GLFWWindow: ETCS_SUPERTYPE_BASE
 * (Window)'s own generated ctor calls addTypeTag(Buffer("Window"))
 * during construction, BEFORE this ever runs; Contract_WindowProvider
 * .h's own "typedef GLFWWindow Window;" means source_tag here is
 * ALSO "Window"). emplace() silently no-ops on a duplicate key,
 * meaning the bare marker -- inserted first, during construction --
 * would permanently win, leaving tags[tag].bundle null forever: a
 * real, reproduced SIGSEGV this session traced to exactly that (a
 * stream dispatch call reading a null bundle pointer with no
 * guard). The real, dispatch-capable bundle must always take
 * precedence over a marker that only ever existed to make
 * hasTag(Buffer("Wrapper"))-style family checks possible before a
 * real bundle existed at all.
 */
    tags[source_tag] = TagEntry{ &bundle, child };
    publishSurfaceLocked();
    }
#endif /*
 * ETCS_LOADER
 * -----------------------------------------------------------------------
 * removeTag(Buffer) - removes an entry from EITHER tags or flags_,
 * whichever actually has it. If the tag points to an entity relation
 * (TagEntry::child is set), that child gets REALLY deleted - via the
 * EXISTING EntityUnloadEvent child-target path, which already handles
 * removing it from ITS parent's typed_children_ bookkeeping and
 * running its full dtor chain on its own local_arena_. Refuses to
 * remove a tag that's foundational to this entity's own type identity
 * (myTag() or its contract/source tag) - those aren't ordinary
 * dispatch entries, they're what makes this entity the type it is.
 *
 * Fires TagModifyEvent, same as addTag(flag) - ordered LOCALLY within
 * this entity's own module (see ModuleProxy::on_event's fork), never
 * forwarded to the loader for the tag-list adjustment itself. The
 * child's own deletion (when applicable) DOES still reach the loader,
 * through EntityUnloadEvent's own separate path - only the DECISION
 * to remove the tag stays local here, matching the global-scope
 * alternative for deleting a leaf being an EXPLICIT EntityUnloadEvent
 * targeting a child directly, not a bare `delete` on its pointer.
 *
 * The event acquires its own ordering bits -- see addTag(Buffer) above.
 * -----------------------------------------------------------------------
 */
    bool removeTag(const ETCS::Buffer& tag)
    {
        // A relation going takes its child with it (above): that is this
        // entity's change, recorded here, where the action's frame still is.
        RID leaving = 0;
        {
            ::std::lock_guard<::std::mutex> lock(m_tagMutex);
            auto it = tags.find(tag);
            if (it != tags.end() && it->second.child) leaving = it->second.child->getRID();
        }
        const bool off = ETCS::TagModifyEvent{this, tag, true, &Entity::tagModifyImpl}();
        const char c = tag.c_str()[0];
        if (off && c >= 'a' && c <= 'z') { recordEffect(this, flagKey(this, tag.toString()), false); onValue(tag, nullptr); }
        if (off && leaving) recordEffect(this, childKey(leaving), false, true);
        return off;
    }
    /*
 * See addTag's own overload. ScopeTag's destructor must pass the same extra
 * bits its constructor did, or the pair's removal orders differently from
 * its insertion.
 */
    bool removeTag(const ETCS::Buffer& tag, const ETCS::TagMask& extra)
    {
        return ETCS::TagModifyEvent{this, tag, true, &Entity::tagModifyImpl, extra}();
    }
    /*
 * -----------------------------------------------------------------------
 * hasTag - routes on the first character of `tag` rather than exposing a
 * separate hasFlag. Lowercase-leading strings are addTag(Buffer) flags
 * (flags_); anything else is a module dispatch tag (tags). This mirrors
 * the same split addTag itself already enforces, so a given string can
 * only ever live in one of the two maps and there's no ambiguity about
 * which one hasTag should check.
 * -----------------------------------------------------------------------
 */
    bool hasTag(const ETCS::Buffer& tag) const
    {
        const char* s = tag.c_str();
        const bool is_flag = s && s[0] >= 'a' && s[0] <= 'z';
        ETCS::ReadSection rs;
        const SurfaceView* v = surfaceView();
        if (!v) return false;
        return is_flag ? v->find(v->flags(), v->nflags, tag.buf, tag.written) >= 0
                       : v->find(v->tkeys(), v->ntags,  tag.buf, tag.written) >= 0;
    }
    /*
 * safeBundleFor - the SAME null-bundle guard the plain, non-stream
 * call() overload already has inline (its own "!!! tags[...].bundle
 * is NULL" check), factored out here so every OTHER call() overload
 * that dispatches through tags[tag].bundle shares one implementation
 * instead of each repeating (or, as it turned out, NOT repeating)
 * the identical check by hand.
 *
 * Returns nullptr, having already logged why, if tag_type isn't in
 * tags at all, or IS present but its own .bundle is null -- the
 * second case is exactly what a bare addTypeTag(Buffer) marker
 * looks like before a real ModuleBundle is ever attached under the
 * same key (see that method's own comment) -- and what a real,
 * reproduced SIGSEGV this session traced to: both untyped stream
 * call() overloads below (and the templated one) were calling
 * (*tags[tag_type].bundle)(...) directly, with NO check at all,
 * unlike this plain overload. Dispatching through a null bundle
 * pointer crashes INSIDE ModuleBundle::operator()() itself, where
 * `this` is already null/garbage by the time anything in there
 * could check for it -- the guard has to live at the CALL site,
 * before ever dereferencing it, exactly where this is used.
 */

    ModuleBundle* safeBundleFor(const ETCS::Buffer& tag_type, const char* role)
    {
        auto it = tags.find(tag_type);
        if (it == tags.end())
        {
            ETCS_LOG("Entity::call", "!!! tags.find(" << tag_type << ") missed for "
                     << role << " -- cannot dispatch.");
            return nullptr;
        }
        if (!it->second.bundle)
        {
            ETCS_LOG("Entity::call", "!!! tags[" << tag_type << "].bundle is NULL for "
                     << role << " -- refusing to dispatch (would have crashed).");
            return nullptr;
        }
        return it->second.bundle;
    }
    void getTags(::std::vector<ETCS::Buffer>& result) const
    {
        ETCS::ReadSection rs;
        if (const SurfaceView* v = surfaceView())
            for (uint32_t i = 0; i < v->ntags; ++i) result.emplace_back(v->str(v->tkeys()[i]));
    }
    void getFlags(::std::vector<ETCS::Buffer>& result) const
    {
        ETCS::ReadSection rs;
        if (const SurfaceView* v = surfaceView())
            for (uint32_t i = 0; i < v->nflags; ++i) result.emplace_back(v->str(v->flags()[i]));
    }
    /*
 * ═══ THE RUNTIME HASH ════════════════════════════════════════════════════
 *
 * Two values, two costs, one tree.
 *
 * SURFACE HASH -- this node alone: its tag surface, which is the whole of
 * what a state transition can move (markStateChange). Bare is-a markers,
 * dispatch tags, origin-affixed relations and flags, each length-prefixed
 * and typed, in SORTED order -- nothing in the runtime reads the order of
 * these two maps, so their order is not state. Type-local variables are NOT
 * in it, on purpose: a position going from 10 to 40 is not a transition until
 * the physics trait says "falling", and then the flag is.
 *
 * NODE HASH -- the surface, then the typed children in the order dispatch
 * and wrap chains read them (typed_child_order_: first-attachment order of
 * each tag; within one tag, by the children's own hashes). Each child
 * contributes its tag and its own node hash, so the value is a merkle root
 * over the subtree and a change anywhere below moves it.
 *
 * NO RIDS, anywhere in it. A RID is where and when an entity was made; the
 * same state made again in another order (a replay, a reflection in another
 * runtime) has other RIDs, and a hash that read them would be one more RID --
 * two equal states would disagree and a rebuild could never check itself
 * (ontology/Environmental.h). A relation is its key and its child's type; a
 * dispatch tag carries the compile-time hash of the code behind it.
 *
 * XXH3 BELOW A GLOBAL SCOPE BOUNDARY, SHA-256 AT ONE. A node's hash is in
 * flux on every transition under it -- every flag, every stream call's scope
 * tag -- and is recomputed lazily on pull. What that surface needs is speed
 * and equality, not resistance to a forged collision: a forgery has to keep
 * colliding at every later step of a state that keeps moving, and every
 * consequence it has lands in another hashed leaf. So every node UNDER a
 * parent hashes with XXH3. A PARENTLESS entity is a global-scope boundary --
 * the top of a branch a script named, the thing a module's registry holds
 * directly -- and its node hash is SHA-256 over the same input (getDigest;
 * getHash answers its first 64 bits). Above that, etcs_module_root_hash puts
 * SHA-256 over a module's parentless entities and etcs_global_root_hash over
 * every module's, so the chain reaches one root from any node, and is
 * cryptographic from the first boundary up. The strong hash is paid once per
 * branch per pull, never per transition.
 *
 * Domain-separated: a surface hashes under 0x00, a node under 0x01, a module
 * under 0x03, the global root under 0x04, so no input can be read as
 * another level's.
 * ═════════════════════════════════════════════════════════════════════════
 */
    uint64_t surfaceHash() const;

    /*
 * The lazy pull. Current cache: one load and a compare. Otherwise recompute
 * the subtree -- children are pulled the same way, so a still subtree costs
 * its cached value and only the path that moved is walked. The epoch read
 * BEFORE the recompute is the one the cache is stamped with, which is what
 * makes a transition landing mid-recompute stay visible (see hash_epoch_).
 *
 * Observers pull this the way they pull any cached state: an Observable edge
 * says something below moved, and the pull says what the subtree is now.
 *
 * SO THE WORK CLUSTERS WHERE THE CHANGES ARE. A transition costs one
 * increment per ancestor and no hashing; hashing is paid by whoever pulls,
 * and only down the paths that moved since they last did. A leaf under an
 * input loop recomputes as often as something looks at it; a branch that
 * changes slowly and is read rarely costs nothing between reads. Nothing is
 * recomputed on a schedule.
 */
    uint64_t identityHash() const;

    /*
 * THE STATE HASH: what it is AND what is so -- the identity half above,
 * and the value surface of every node under this one (values_), as one
 * number. The identity half is the cached merkle, funnel-covered, audited;
 * the value half is read live off the surfaces (a bound value moves without
 * a funnel, so it is never cached and never audited -- there is no cache to
 * disagree). One number to compare for "the same state": a resume, a
 * reflection, a signature. The identity half alone is what a RECORD is
 * keyed by (a box that moved is the same box) and what the Causal rows
 * carry as their identity, so it keeps its own name.
 *
 * The level rule holds for this pair as for the identity's: a parentless
 * entity's state hash is the first word of its state digest (SHA-256), a
 * child's is XXH3 over the same input.
 */
    uint64_t getHash() const;
    void     getDigest(unsigned char out[32]) const;
    // The value surfaces under this node, in the walk's order, as one
    // number. Live: O(subtree) per call, no cache.
    uint64_t subtreeValueHash() const;
    /*
 * THE SAME RULE, OVER VALUES ALREADY READ -- what a frozen read composes its
 * state hash with (etcs_freeze, ontology/Environmental.h), so the number it
 * keeps describes exactly the values it kept, whatever moved after. One rule:
 * the live forms above are these over a live read.
 *
 *   valueHashOf         one node's sorted (key, value) list (values())
 *   subtreeValueHashOf  those, one per node in the walk's order
 *   stateHashWith       this node's state hash given its subtree's values;
 *                       the identity half is read live, so a caller holds it
 *                       still (the hash epoch) for the pair to be one state
 */
    static uint64_t valueHashOf(const ::std::vector<::std::pair<::std::string, ::std::string>>& kv);
    static uint64_t subtreeValueHashOf(const ::std::vector<uint64_t>& per_node);
    uint64_t stateHashWith(uint64_t subtree_values) const;
    void     stateDigestWith(uint64_t subtree_values, unsigned char out[32]) const;

    /*
 * WHERE THIS ENTITY STANDS AMONG ITS TWINS: the index, in attach order,
 * among the parent's children of the same tag whose identity hash equals
 * this one's. Zero for the first, for a parentless entity, and for an
 * entity with no twin. With the identity hash it is the identity TUPLE --
 * what it is, then which of the indistinguishable ones -- the same two
 * keys a persistence record is looked up by (type and hash, then emergent
 * creation order), and what the Causal rows carry in row 0. A scene
 * rebuilt in another order gives its twins other indices: creation order
 * is the last key, by design, never a stored RID.
 */
    uint32_t siblingIndex() const;

    // Whether a pull of the identity half would answer from the cache. What
    // an audit compares against: a current cache that disagrees with a
    // recompute is a change that never went through a funnel.
    bool hashCurrent() const
    {
        return hash_valid_epoch_.load(::std::memory_order_acquire)
            == hash_epoch_.load(::std::memory_order_acquire);
    }
    uint64_t hashCached() const { return hash_cached_.load(::std::memory_order_acquire); }

    // Say this node's subtree moved, without saying why. What the funnels do
    // through markStateChange; exposed for a walk that finds a divergence and
    // has to make the tree above it recompute.
    void markHashStale() const { hash_epoch_.fetch_add(1, ::std::memory_order_acq_rel); }

    // The identity half's 32-byte form. For a parentless entity this is its
    // identity hash in full (SHA-256); for a child it is SHA-256 over the
    // same input its XXH3 identity hash was taken from -- what an audit of a
    // subtree reports as its root. Same laziness as identityHash.
    void identityDigest(unsigned char out[32]) const;
    bool isGlobalScope() const { return parent_ == nullptr; }

    // Parents above this entity: 0 at the top of a branch. See depth_.
    uint32_t depth() const { return depth_; }

    // The recompute every pull shares. `audit` non-null forces every level to
    // recompute rather than trust its cache, and reports each node whose
    // current cache disagrees with what its state hashes to now. `digest`
    // non-null receives the SHA-256 of this node's input; for a parentless
    // entity the returned value is its first 64 bits.
    struct HashAudit;
    uint64_t computeNodeHash(HashAudit* audit, unsigned char* digest) const;

    // The epoch a recompute reads before it starts, and the stamp it leaves
    // after. Public rather than friended (this class friends nothing), and
    // only meaningful as the pair: a stamp with an epoch read AFTER the
    // recompute would believe a value the recompute did not see. The digest
    // lands first, so a reader that sees the epoch sees the digest.
    uint32_t hashEpoch() const { return hash_epoch_.load(::std::memory_order_acquire); }
    // How many views this entity's surface has published: 0 until it is born
    // (surfaceView), one more per publish. A reader can tell by it whether the
    // surface moved since it last looked.
    uint64_t surfaceVersion() const { return surface_version_.load(::std::memory_order_acquire); }
    void     stampHash(uint64_t h, uint32_t epoch, const unsigned char* digest = nullptr) const
    {
        if (digest) ::std::memcpy(hash_digest_, digest, 32);
        hash_cached_.store(h, ::std::memory_order_release);
        hash_valid_epoch_.store(epoch, ::std::memory_order_release);
    }

    void registerInterfacePointer(const ETCS::Buffer& family, void* ptr)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        interface_pointers_[family] = ptr;
        if (family == ETCS::Buffer("Observable")) observable_wire_ = ptr;
        if (family == ETCS::Buffer("Orderable"))  is_orderable_    = ptr != nullptr;
    }
    // Written in the constructor and never again (registerInterfacePointer):
    // read without a lock.
    void* getInterfacePointer(const ETCS::Buffer& family) const
    {
        auto it = interface_pointers_.find(family);
        return it != interface_pointers_.end() ? it->second : nullptr;
    }
    // getInterfacePointer("Observable"), without the lock or the lookup: what
    // the mark walks ask of every ancestor (see observable_wire_).
    void* observableWire() const { return observable_wire_; }
    /*
 * The families this entity actually fulfills. Read off
 * interface_pointers_ rather than the tags map on purpose: this map is
 * written by exactly one thing, ETCS_MAKE_INSTANCE's ctor, once per
 * supertype base -- so it is precisely the set of ontology families the
 * type composed, with none of the state tags ("active") or concrete tag
 * names that share the tags map. etcs_supertype_fanout below is its one
 * caller.
 */
    /*
 * ================= THE DELETE GATE =================================
 *
 * THE DELETE EVENT IS THE AUTHORITY ON THIS ENTITY'S LIFETIME, and these
 * are what let it be one. Before them a resolve handed back a bare pointer
 * with no interval attached: re-resolving every frame made a composed
 * reference safe against a delete that had ALREADY happened, and could not
 * make it safe against one happening now, because there was no span over
 * which the answer stayed true. Surface::RecomposeBound resolved its compose
 * root, and destroyImpl freed the tree while the walk was still in it.
 *
 * Three states, and the ordering thread is what moves between them:
 *
 *   live      -- holds are granted
 *   retiring  -- beginRetire(), from destroyImpl before it touches a list.
 *                No NEW hold is granted, so no new walk can start. Callers
 *                read this as "already gone", which is what it is.
 *   quiesced  -- the holds outstanding when retiring began have all been
 *                dropped, and only now may the memory go.
 *
 * The pairing with the RIDList removal is what makes it total: removal stops
 * new RESOLUTIONS, retiring stops new HOLDS, quiescing waits out the ones
 * already granted. Between them there is no moment at which a walk can begin
 * on an entity about to be freed, and none at which the free overtakes a walk
 * in progress.
 *
 * WHICH WALKS MAY HOLD is decidable because every one of them comes through
 * ETCS::resolve_held below -- one path, and ours. The rule on a held region
 * is that it must not emit an ordered event, since the Delete it would queue
 * behind may be the one waiting on the hold. Checked rather than documented:
 * see ETCS_ASSERT_NO_LIFETIME_HOLD.
 */
    bool tryHold()
    {
        if (retiring_.load(::std::memory_order_seq_cst)) return false;
        lifetime_holds_.fetch_add(1, ::std::memory_order_seq_cst);
        // Re-read AFTER the raise: beginRetire may have landed in between, and
        // it reads the count after its own store. Two seq_cst pairs, so
        // "I got a hold" and "I saw nobody holding" cannot both be true.
        if (retiring_.load(::std::memory_order_seq_cst))
        {
            lifetime_holds_.fetch_sub(1, ::std::memory_order_seq_cst);
            return false;
        }
        return true;
    }
    void releaseHold() { lifetime_holds_.fetch_sub(1, ::std::memory_order_seq_cst); }

    // Callable from anywhere: has the gate closed on this entity? A false is
    // only a snapshot -- take a hold if you are about to USE it.
    bool isRetiring() const { return retiring_.load(::std::memory_order_seq_cst); }
    void beginRetire()      { retiring_.store(true, ::std::memory_order_seq_cst); }
    // True for the one retire that gets to tell the parent (etcs_retire_entity).
    bool markRetired()      { return !retired_.exchange(true, ::std::memory_order_acq_rel); }

    // True once nothing is inside. The deadline is so that a walk which breaks
    // the no-event rule degrades to the old behaviour with a line naming it,
    // rather than parking the ordering thread forever.
    bool awaitQuiesced(int budget_ms)
    {
        for (int waited = 0; waited < budget_ms; ++waited)
        {
            if (lifetime_holds_.load(::std::memory_order_seq_cst) == 0) return true;
            ::std::this_thread::sleep_for(::std::chrono::milliseconds(1));
        }
        return lifetime_holds_.load(::std::memory_order_seq_cst) == 0;
    }
    int lifetimeHolds() const { return lifetime_holds_.load(::std::memory_order_seq_cst); }

    void getInterfaceFamilies(::std::vector<ETCS::Buffer>& result) const
    {
        for (auto const& [family, _] : interface_pointers_) result.push_back(family);
    }
    void getAllActions(::std::vector<ETCS::Buffer>& all_actions)
    {
        for (auto const& [tag_name, entry] : tags)
        {
            if (!entry.bundle) continue;   // a bare type-tag marker: no actions yet
            for (auto const& [action_name, work_bundle] : entry.bundle->actions)
            {
                ETCS::Buffer conjugate;
                conjugate.write(tag_name.c_str());
                conjugate.write(".");
                conjugate.write(action_name.c_str());
                all_actions.push_back(conjugate);
            }
        }
    }
    void call(const ETCS::Buffer& conjugateAction, ETCS::Buffer& data, SignalContext ctx = {})
    {
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
        ETCS_LOG("Entity::call", "ENTER conjugateAction=" << conjugateAction.toString()
                 << " data.written=" << data.written << " this=" << (void*)this);
#endif
        auto [tag_type, action] = parseConjugateActionKey(conjugateAction);
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
        ETCS_LOG("Entity::call", "parsed tag_type=" << tag_type << " action=" << action);
#endif
        // A surface of a remote: its own verbs are the far node's, run there
        // and answered in `data` like any work function (setRemoteWire).
        if (remoteWire() && tag_type == getSourceTag())
        {
            RemoteCallGuard guard(*this);
            if (ETCS::IWireRemote* far = remoteWire())
            {
                far->RemoteWork(action, data, ctx);
                return;
            }
        }
        if (!hasTag(tag_type))
        {
            ETCS_LOG("Entity::call", "Could not find tag " << tag_type << " within tag list, failed action: " << action);
            return;
        }
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
        ETCS_LOG("Entity::call", "hasTag(" << tag_type << ") = true");
#endif
        auto self_it = tags.find(tag_type);
        if (self_it == tags.end())
        {
            ETCS_LOG("Entity::call", "!!! tags.find(" << tag_type
                     << ") missed despite hasTag() reporting true -- inconsistent tags map.");
            return;
        }
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
        ETCS_LOG("Entity::call", "tags.find(" << tag_type << ") succeeded, bundle="
                 << (void*)self_it->second.bundle);
#endif
        if (!self_it->second.bundle)
        {
            ETCS_LOG("Entity::call", "!!! tags[" << tag_type << "].bundle is NULL -- would have crashed here.");
            return;
        }
        bool is_stream = self_it->second.bundle->isActionStream(action);
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
        ETCS_LOG("Entity::call", tag_type << "." << action << " isActionStream=" << is_stream);
#endif
        if (is_stream)
        {
            ETCS_LOG("Entity::call", "Attempted to call stream tag " << tag_type << " within default call buffer, failed action: "
                     << action <<  " - Malformed function call? This should not be called like this, call via MirrorBuffer "
                     << "(or direct mapping between composite work functions).");
            return;
        }
        if (data.written >= MAX_TAG_BUFFER_SIZE)
        {
            ETCS_LOG("Entity::call", "!!! WARNING !!! Tag buffer overflow, action: " << conjugateAction << " received too much data: " << data);
        }
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
        ETCS_LOG("Entity::call", "Received ctx with tag: " << ctx.tag << " and parent: " << ctx.parent
                 << " isNull=" << ctx.isNull());
#endif
        SignalContext forward = ctx;
        if (forward.isNull())
        {
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
            ETCS_LOG("Entity::call", "null SignalContext on " << myTag()
                     << " (source tag " << getSourceTag().toString() << "), proxying via module parent...");
            ETCS_LOG("Entity::call", "about to call mySelf() (looks up tags[" << getSourceTag().toString() << "])...");
#endif
            const ModuleBundle& self_bundle = mySelf();
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
            ETCS_LOG("Entity::call", "mySelf() returned, bundle tag=" << self_bundle.tag);
#endif
            forward = self_bundle.ctx;
            forward.parent = self_bundle.tag;
            forward.tag = getSourceTag();
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
            ETCS_LOG("Entity::call", "forward built: parent=" << forward.parent << " tag=" << forward.tag);
#endif
        }
        else
        {
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
            ETCS_LOG("Entity::call", "non-null SignalContext on " << myTag()
                     << " (source tag " << getSourceTag().toString() << "), classic proxying...");
            ETCS_LOG("Entity::call", "about to call mySelf() (looks up tags[" << getSourceTag().toString() << "])...");
#endif
            const ModuleBundle& self_bundle = mySelf();
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
            ETCS_LOG("Entity::call", "mySelf() returned, bundle tag=" << self_bundle.tag);
#endif
            forward.setParent(&self_bundle.ctx);
            forward.parent = self_bundle.tag;
            forward.tag = getSourceTag();
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
            ETCS_LOG("Entity::call", "forward built: parent=" << forward.parent << " tag=" << forward.tag);
#endif
        }
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
        ETCS_LOG("Entity::call", "Entity call forwarded parent:tag.action - " << forward.parent << ":" << forward.tag << "." << action);
        ETCS_LOG("Entity::call", "about to invoke (*bundle)(this=" << (void*)this
                 << ", action=" << action << ", data.written=" << data.written << ", forward)...");
#endif
        // Identity from here, where it is unambiguous: `this` is the object whose
        // member function is executing. Everything below carries the RID and
        // re-resolves once, at the dispatch boundary.
        (*self_it->second.bundle)(getRID(), myConjugateKey(), action, data, forward);
#ifdef ETCS_LOG_FUNCTION_EVOCATION_PATH
        ETCS_LOG("Entity::call", "EXIT -- (*bundle)(...) returned normally for " << tag_type << "." << action);
#endif
    }
    /*
 * these type of calls cannot return to the data value, that return value is lost in this stack frame
 * acceptable as const char second param indicates return value is not needed.
 */
    // Forwards only. Its own pre-checks used to run ahead of the Buffer&
    // overload's: tags[tag_type] (operator[] -- inserts on a miss, a write on
    // a read path) dereferenced ->bundle unguarded (null for a bare type-tag
    // marker), and both ran before the remote-surface branch. The overload
    // below already makes every one of those checks, in the right order.
    void call(const char* conjugateAction, const char* data = "", SignalContext ctx = {})
    {
        // Buffer's ctor leaves an oversize string EMPTY; dispatching that would
        // run the action with no arguments instead of the ones given.
        if (data && ::std::strlen(data) >= MAX_TAG_BUFFER_SIZE)
        {
            ETCS_LOG("Entity::call", conjugateAction << ": data is " << ::std::strlen(data)
                     << " bytes, a work buffer holds " << (MAX_TAG_BUFFER_SIZE - 1) << " -- refused.");
            return;
        }
        ETCS::Buffer dataBuff(data);
        call(ETCS::Buffer(conjugateAction), dataBuff, ctx);
    }
 
    void call(const char* conjugateAction, ETCS::Buffer& data, SignalContext ctx = {})
    {
        call(ETCS::Buffer(conjugateAction), data, ctx);
    }
    // 2. Action is a Buffer, but Data is a string (aka data return value is dropped in this stack frame)
    void call(const ETCS::Buffer& conjugateAction, const char* data, SignalContext ctx = {})
    {
        if (data && ::std::strlen(data) >= MAX_TAG_BUFFER_SIZE)   // as above
        {
            ETCS_LOG("Entity::call", conjugateAction << ": data is " << ::std::strlen(data)
                     << " bytes, a work buffer holds " << (MAX_TAG_BUFFER_SIZE - 1) << " -- refused.");
            return;
        }
        ETCS::Buffer dataBuff(data);
        call(conjugateAction, dataBuff, ctx);
    }
 
 
    /*
 * -----------------------------------------------------------------------
 * ONE HALF OF A STREAM PAIR, the other half running in another runtime.
 *
 * `chain_owner` is whose Wrapper children wrap the pair (MirrorBuffer::
 * wrap_owner_rid_): this entity by default, the surface when this half is
 * the near end of a pair whose far end is remote -- the far node's authority
 * layer, mirrored there, is what the frames must pass on both sides.
 *
 * The produce/consume contract does not change across a network: the caller
 * names both halves, the consumer's frame is the pair's lifetime, and the
 * producer's write end closes when its body returns (ETCS_API.h). What
 * changes is that one half is somebody else's to run. These run the one that
 * is ours, on a connected socket whose far end is running the other --
 * StrategySocket, with the socket as both fds (makePair). The fd is taken
 * over and closed when the half ends, which is also how the far half learns
 * this one is gone.
 *
 * produceOnto returns when the produce BODY has returned, not when its
 * trampoline has, for the reason the untyped call below waits
 * (SharedPage::producers_live) -- and with no deadline: the body ends when
 * its reader goes away, which on a socket is a write failing, or on a
 * signal it can see.
 * -----------------------------------------------------------------------
 */
    bool produceOnto(const ETCS::Buffer& conjugateAction, const ETCS::Buffer& config,
                     int fd, SignalContext ctx = {}, Entity* chain_owner = nullptr)
    {
        if (fd < 0) return false;
        ::std::pair<ETCS::Buffer, ETCS::Buffer> key;
        try { key = parseConjugateActionKey(conjugateAction); }
        catch (...) { ::close(fd); throw; }   // the fd is ours from here on
        const ETCS::Buffer& tag_type = key.first;
        const ETCS::Buffer& action   = key.second;
        ModuleBundle* b = hasTag(tag_type) ? safeBundleFor(tag_type, "producer") : nullptr;
        if (!b || !b->isActionStream(action))
        {
            ETCS_LOG("[CALL]", "produceOnto: RID:" << getRID() << " has no stream "
                     << tag_type << "." << action << " -- closing the far half's socket.");
            ::close(fd);
            return false;
        }
        ETCS::SharedPage* page = allocatePage<ETCS::StrategySocket, ETCS::SharedPage>(getRID());
        ETCS::MirrorBuffer producer(config, ctx);
        ETCS::MirrorBuffer consumer(config, ctx);
        ETCS::MirrorBuffer::makePair<ETCS::StrategySocket, ETCS::SharedPage>(
            producer, consumer, page, static_cast<uint64_t>(fd), static_cast<uint64_t>(fd),
            chain_owner ? chain_owner : this);
        // This thread is the body's: the caller gave it one (a link's edge),
        // and a pool worker is not to be held for the life of a far edge.
        producer.produceHere(true);
        ETCS::MBuffer transport;
        producer.packProducer(transport);
        {
            ETCS::ProducerLiveGuard dispatch(producer.producerEnter());
            try { (*b)(getRID(), myConjugateKey(), action, transport, ctx); }
            catch (const ::std::exception& e)
            { ETCS_LOG("[CALL]", "produceOnto: producer failed: " << e.what()); }
        }
        while (producer.producerBusy())
            ::std::this_thread::sleep_for(::std::chrono::milliseconds(2));
        ETCS::MirrorBuffer::teardownPair<ETCS::StrategySocket, ETCS::SharedPage>(
            producer, consumer, page);
        return true;
    }
    bool consumeFrom(const ETCS::Buffer& conjugateActionRcv, const ETCS::Buffer& config,
                     int fd, SignalContext ctx = {}, Entity* chain_owner = nullptr)
    {
        if (fd < 0) return false;
        ::std::pair<ETCS::Buffer, ETCS::Buffer> key;
        try { key = parseConjugateActionKey(conjugateActionRcv); }
        catch (...) { ::close(fd); throw; }   // as produceOnto
        const ETCS::Buffer& tag_type = key.first;
        const ETCS::Buffer& action   = key.second;
        ModuleBundle* b = hasTag(tag_type) ? safeBundleFor(tag_type, "consumer") : nullptr;
        if (!b || !b->isActionStream(action))
        {
            ETCS_LOG("[CALL]", "consumeFrom: RID:" << getRID() << " has no stream "
                     << tag_type << "." << action << " -- closing the far half's socket.");
            ::close(fd);
            return false;
        }
        ETCS::SharedPage* page = allocatePage<ETCS::StrategySocket, ETCS::SharedPage>(getRID());
        ETCS::MirrorBuffer producer(config, ctx);
        ETCS::MirrorBuffer consumer(config, ctx);
        ETCS::MirrorBuffer::makePair<ETCS::StrategySocket, ETCS::SharedPage>(
            producer, consumer, page, static_cast<uint64_t>(fd), static_cast<uint64_t>(fd),
            chain_owner ? chain_owner : this);
        ETCS::MBuffer transport;
        consumer.packConsumer(transport);
        try { (*b)(getRID(), myConjugateKey(), action, transport, ctx); }
        catch (const ::std::exception& e)
        { ETCS_LOG("[CALL]", "consumeFrom: consumer failed: " << e.what()); }
        ETCS::MirrorBuffer::teardownPair<ETCS::StrategySocket, ETCS::SharedPage>(
            producer, consumer, page);
        return true;
    }
    /*
 * A SURFACE OF A REMOTE: this entity is a local instance of a type whose real
 * node lives in another runtime, and its Remote child (ontology/Remote.h) is
 * the wire to it. Set and cleared only by that child. While set, every verb
 * addressed to this entity's own tag, and either half of a stream pair naming
 * it, runs on the far node instead (call(), callAcrossRuntimes).
 *
 * The child's teardown clears the wire and then waits out the calls already
 * through it -- remote_calls_ counts them -- so a verb in flight never lands
 * on a child that is gone.
 */
    void setRemoteWire(ETCS::IWireRemote* w)
    {
        remote_wire_.store(w, ::std::memory_order_release);
        if (!w)
            while (remote_calls_.load(::std::memory_order_acquire) > 0)
                ::std::this_thread::sleep_for(::std::chrono::milliseconds(1));
    }
    ETCS::IWireRemote* remoteWire() const { return remote_wire_.load(::std::memory_order_acquire); }

    /*
 * PROVENANCE. Turned on once, when an entity that claims Environmental joins
 * the graph (etcs_supertype_fanout) -- after its constructor, so what it does
 * while being made is its making, not its record. From then on every tag that
 * goes on or off it, or any plain entity beneath it up to the next
 * Environmental one, is recorded against the action it happened in
 * (core/Provenance.h), in the family's own record (IWireEnvironmental).
 */
    void markEnvironmental() { environmental_.store(true, ::std::memory_order_release); }
    bool isEnvironmental() const { return environmental_.load(::std::memory_order_acquire); }
    ETCS::IWireEnvironmental* environmentalWire()
    {
        return isEnvironmental()
            ? static_cast<ETCS::IWireEnvironmental*>(getInterfacePointer(ETCS::Buffer("Environmental")))
            : nullptr;
    }
    /*
 * `in_frame_only`: a child made or removed outside any action is its maker's
 * business -- a constructor's, a connection's -- not the scene's, and the
 * executor records the children its own lines make (CommandExecutor.h). A
 * flag changed outside one is recorded, as what cannot be replayed.
 */
    static void recordEffect(Entity* touched, const ::std::string& key, bool created,
                             bool in_frame_only = false)
    {
        ETCS::ActionFrame* f = ETCS::current_action_frame();
        if (!f && in_frame_only) return;
        recordEffectIn(touched, key, created, f);
    }
    // The same, against a frame the caller made: an effect that is its own
    // action whatever is running around it (moveTo). Null: outside any. A
    // lazy frame is settled only once something is recorded against it.
    static void recordEffectIn(Entity* touched, const ::std::string& key, bool created, ETCS::ActionFrame* f)
    {
        Entity* env = touched;
        while (env && !env->isEnvironmental()) env = env->getParent();
        if (!env) return;
        if (f) f->settle();
        if (ETCS::IWireEnvironmental* w = env->environmentalWire()) w->RecordEffect(f, key, created);
    }
    // The flags that are state -- not the in-flight scopes (surfaceHash).
    void stateFlags(::std::vector<::std::string>& out) const
    {
        const ::std::string scope = ETCS::ScopeTag::kPrefix;
        ETCS::ReadSection rs;
        const SurfaceView* v = surfaceView();
        for (uint32_t i = 0; v && i < v->nflags; ++i)
        {
            const ViewStr f = v->flags()[i];
            if (f.n < scope.size() || ::std::memcmp(v->p(f), scope.data(), scope.size()) != 0)
                out.emplace_back(v->p(f), f.n);
        }
    }
    static ::std::string flagKey(const Entity* e, const ::std::string& flag)
    { return "f:" + ::std::to_string(e->getRID()) + ":" + flag; }
    static ::std::string childKey(RID child) { return "c:" + ::std::to_string(child); }
    // Where a child sits, once it has moved (moveTo): the last move keeps it.
    static ::std::string placeKey(RID child) { return "p:" + ::std::to_string(child); }
    struct RemoteCallGuard
    {
        const Entity& e;
        explicit RemoteCallGuard(const Entity& x) : e(x) { e.remote_calls_.fetch_add(1, ::std::memory_order_acq_rel); }
        ~RemoteCallGuard() { e.remote_calls_.fetch_sub(1, ::std::memory_order_acq_rel); }
    };
    /*
 * A stream pair with a remote end: the far half is asked for by name, the
 * near half runs here. True when it was such a pair (handled, whatever the
 * outcome); false leaves the in-process call to proceed. Both ends remote is
 * refused -- that pair is between two other runtimes, and this one would be
 * a relay for bytes it cannot read.
 */
    bool callAcrossRuntimes(ETCS::Entity* producer_entity,
                            const ETCS::Buffer& conjugateAction,
                            const ETCS::Buffer& conjugateActionRcv,
                            const ETCS::Buffer& config, SignalContext ctx)
    {
        if (!producer_entity->remoteWire() && !remoteWire()) return false;
        RemoteCallGuard g_p(*producer_entity), g_c(*this);
        ETCS::IWireRemote* far_producer = producer_entity->remoteWire();
        ETCS::IWireRemote* far_consumer = remoteWire();
        if (!far_producer && !far_consumer) return false;
        if (far_producer && far_consumer)
        {
            ETCS_LOG("[CALL]", "stream refused: both ends are remote (RID:"
                     << producer_entity->getRID() << " -> RID:" << getRID() << ").");
            return true;
        }
        // The far half is asked for BY THE SURFACE's wire, which knows the
        // code it names (the surface is the far node's type, so it has the
        // action's hash) and the authority layer it must pass (its Wrapper
        // children); the far side refuses unless both are its own. The near
        // half then runs here, wrapped by that same layer.
        Entity* surface = far_producer ? producer_entity : this;
        const ETCS::Buffer& key = far_producer ? conjugateAction : conjugateActionRcv;
        const ETCS::Buffer verb = parseConjugateActionKey(key).second;
        // A STREAM OUTLIVES A LINK THAT HEALS. The near half ends when its
        // socket does, which is the same whether the far side ended the pair
        // or the link under it was lost. The wire knows which (RemoteResume):
        // a lost link that came back is the pair opened again on it -- a fresh
        // MirrorBuffer, the near half run again from its start -- so the line
        // that said the pair goes on saying it, as long as the link heals.
        ETCS::IWireRemote* wire = far_producer ? far_producer : far_consumer;
        for (bool again = false;; again = true)
        {
            const int fd = wire->RemoteStream(verb, config, far_producer != nullptr, ctx);
            if (fd < 0)
            {
                ETCS_LOG("[CALL]", "remote " << (far_producer ? "producer " : "consumer ")
                         << verb << (again ? " did not open again on the healed link." : " did not open."));
                return true;
            }
            if (again) ETCS_LOG("[CALL]", "remote " << verb << " opened again on the healed link.");
            if (far_producer) consumeFrom(conjugateActionRcv, config, fd, ctx, surface);
            else              producer_entity->produceOnto(conjugateAction, config, fd, ctx, surface);
            if (ctx.isInterrupted() || ctx.isTerminated() || !wire->RemoteResume(ctx)) return true;
            wire = surface->remoteWire();
            if (!wire) return true;
        }
    }
    // The source-region hash of "Tag.Action" as this entity's bundle has it --
    // what a link compares before running a verb or a stream half for the far
    // side (NetworkProvider/Edge.h). 0 when unknown, which never agrees.
    HASH_TYPE actionHash(const ETCS::Buffer& conjugateAction) const
    {
        auto [tag_type, action] = parseConjugateActionKey(conjugateAction);
        auto it = tags.find(tag_type);
        if (it == tags.end() || !it->second.bundle) return 0;
        auto a = it->second.bundle->actions.find(action);
        return a == it->second.bundle->actions.end() ? 0 : a->second.hash;
    }
    // The tag's own hash, composed over all its actions: equal on two sides
    // means every verb of the type is the same code on both.
    HASH_TYPE tagHash(const ETCS::Buffer& tag_type) const
    {
        auto it = tags.find(tag_type);
        return (it == tags.end() || !it->second.bundle) ? 0 : it->second.bundle->hash;
    }
#ifdef ETCS_LOADER
    /*
 * -----------------------------------------------------------------------
 * Untyped stream call - ETCS_LOADER only.
 *
 * The loader's exclusive interface. It is the root of the causal graph -
 * it owns the global sequence, assigns highest-priority events, and
 * dictates runtime causal time. It does not have tag type information at
 * its call sites (the shell executor works in runtime string space), so
 * it always uses StrategyPipe with a SharedPage staging buffer.
 *
 * Modules compiled without ETCS_LOADER cannot reach this overload -
 * the preprocessor removes it entirely, making this a build-time
 * enforcement rather than a runtime check.
 * -----------------------------------------------------------------------
 */
    void call(const ETCS::Buffer& conjugateAction,
              const ETCS::Buffer& conjugateActionRcv,
              const ETCS::Buffer& config,
              SignalContext        ctx = {})
    {
        call(this, conjugateAction, conjugateActionRcv, config, ctx);
    }
    /*
 * Producer action on producer_entity, consumer action on this. Loader
 * always uses Pipe -- it crosses the DSO boundary with no tag type
 * information to justify a ring.
 */
    void call(ETCS::Entity*        producer_entity,
              const ETCS::Buffer&  conjugateAction,
              const ETCS::Buffer&  conjugateActionRcv,
              const ETCS::Buffer&  config,
              SignalContext        ctx = {})
    {
        if (!producer_entity) return;
        if (callAcrossRuntimes(producer_entity, conjugateAction, conjugateActionRcv, config, ctx))
            return;
        auto [tag_type_r, action_r] = parseConjugateActionKey(conjugateActionRcv);
        if (!hasTag(tag_type_r))
        {
            ETCS_LOG("[CALL]", "Stream call failed -- consumer RID:" << getRID()
                     << " has " << tag_type_r << ": false");
            return;
        }
        const ETCS::Buffer consumer_tag = tag_type_r, consumer_action = action_r;
        streamPair(producer_entity, conjugateAction, consumer_tag, config, ctx,
            [&](ETCS::MirrorBuffer&, ETCS::MBuffer& transportConsumer)
        {
            if (ModuleBundle* b = safeBundleFor(consumer_tag, "consumer"))
                (*b)(getRID(), myConjugateKey(), consumer_action, transportConsumer, ctx);
        });
    }

    /*
     * A STREAM WHOSE CONSUMER IS NOT AN ACTION: the reader is handed the
     * consumer half directly and reads it (readRaw) until EOF, on this
     * thread. What the executor uses to make a script a stream's consumer
     * (`<producer> -> run <fragment>`, one run per row). Everything about the
     * producer's life -- dispatch, the close of the read side, the bounded
     * wait, teardown -- is streamPair's, shared with the call above.
     */
    void callReading(ETCS::Entity*        producer_entity,
                     const ETCS::Buffer&  conjugateAction,
                     const ETCS::Buffer&  config,
                     SignalContext        ctx,
                     const ::std::function<void(ETCS::MirrorBuffer&)>& reader)
    {
        if (!producer_entity) return;
        auto [tag_type_b, action_b] = parseConjugateActionKey(conjugateAction);
        const ETCS::Buffer own_tag = tag_type_b;   // pair masks need a tag; the producer's names this edge
        streamPair(producer_entity, conjugateAction, own_tag, config, ctx,
            [&](ETCS::MirrorBuffer& consumer, ETCS::MBuffer&) { reader(consumer); });
    }

private:
    /*
     * THE PAIR, ONCE: the page, the two halves, the producer dispatched on its
     * own pool, the consumer side run here by `consume`, then the read side
     * closed, the producer waited for (bounded) and the pair torn down. Both
     * public stream calls above go through this, so the producer-lifetime
     * rules below exist in one place.
     */
    template <typename Consume>
    void streamPair(ETCS::Entity*        producer_entity,
                    const ETCS::Buffer&  conjugateAction,
                    const ETCS::Buffer&  tag_type_r,
                    const ETCS::Buffer&  config,
                    SignalContext        ctx,
                    Consume&&            consume)
    {
        auto [tag_type_b, action_b] = parseConjugateActionKey(conjugateAction);
        const ETCS::Buffer tag_type = tag_type_b;
        const ETCS::Buffer action   = action_b;
        if (!producer_entity->hasTag(tag_type))
        {
            ETCS_LOG("[CALL]", "Stream call failed -- producer RID:"
                     << producer_entity->getRID() << " has " << tag_type << ": false");
            return;
        }
        ETCS::SharedPage* page = ETCS::SharedPage::allocate(getArena(), getRID());
        ETCS::MirrorBuffer producer(config, ctx);
        ETCS::MirrorBuffer consumer(config, ctx);
        ETCS::MirrorBuffer::makePair<ETCS::StrategyPipe, ETCS::SharedPage>(
            producer, consumer, page,
            producer_entity->getRID(), getRID(), producer_entity);
        /*
 * No compile-time types, so no tag mask -- TagModifyEvent's fail-shut
 * substitution gives these scopes all(). The MODULE mask is still
 * resolvable, and this overload is where it matters: safeBundleFor
 * below finds each bundle wherever it lives, so the two halves may well
 * be in different modules.
 */
        const ETCS::TagMask pair_mod =
            ETCS::resolvePairModuleMask(tag_type, tag_type_r);
        producer.setPairMasks(ETCS::TagMask{}, pair_mod);
        consumer.setPairMasks(ETCS::TagMask{}, pair_mod);
        ETCS::MBuffer transportConsumer;
        ETCS::MBuffer transportProducer;
        consumer.packConsumer(transportConsumer);
        producer.packProducer(transportProducer);
        /*
 * The count is raised HERE, before the enqueue, and not only inside the
 * produce trampoline -- because the window this closes starts before the
 * trampoline exists. This lambda captures producer_entity raw and may not
 * be picked up by a worker for a while; the consumer can finish, the pair
 * can tear down, the script can Delete that entity, and only then does a
 * worker start this and call safeBundleFor on freed tags. Reproduced
 * exactly that way, in ETCS::Entity::safeBundleFor, off closure_probe.
 *
 * Two nested raises, one drop each: this one covers DISPATCH (enqueue ->
 * trampoline returns), the trampoline's own covers the BODY. The body's
 * is raised before this one is released, so the count never dips to zero
 * in between and the pair's frame sees one continuous "busy" from enqueue
 * to the last line of the produce body.
 */
        ETCS::SharedPage* dispatch_token = producer.producerEnter();
        producer_entity->getThreadPool().enqueue(
            ETCS::Priority::High, ctx,
            [producer_entity, tag_type, action, transportProducer, ctx, dispatch_token]() mutable
        {
            ETCS::ProducerLiveGuard _dispatch_live(dispatch_token);
            try
            {
                if (ModuleBundle* b = producer_entity->safeBundleFor(tag_type, "producer"))
                    (*b)(producer_entity->getRID(), producer_entity->myConjugateKey(),
                         action, transportProducer, ctx);
            }
            catch (const ::std::exception& e)
            {
                ETCS_LOG("[CALL]", "Producer failed: " << e.what());
            }
        });
        /*
 * "This call returned" used to mean only "the CONSUMER half finished".
 * The produce body kept running on a pool worker afterwards, still
 * holding `self`, and nothing anywhere could tell. For a script edge that
 * is a live crash: the closure drain (run_script) joins the detached
 * script the moment the consumer returns, the next line Deletes the
 * entity, and the produce body is still calling into it -- reproduced as
 * a SIGSEGV inside ProduceFrames on scripts/closure_probe.etcs.
 *
 * NOT the enqueue's future, which is the trap this first fell into: the
 * task enqueued below runs the module's produce TRAMPOLINE, and that
 * trampoline enqueues the actual body onto the MODULE's own pool and
 * returns. Its future is ready almost immediately and says nothing about
 * the body. The flag on the shared page is what the body itself raises
 * and clears (SharedPage::producers_live).
 *
 * Order is load-bearing. The wait comes AFTER the consumer returns (which
 * is what stops draining the pipe, so a blocked producer can make
 * progress) and BEFORE teardownPair (which frees the very page the
 * producer writes through). A producer blocked in writeRaw is woken by
 * the signal, not by the teardown -- every MirrorBuffer wait tests
 * ctx.isInterrupted()/isTerminated() -- and the closure raise that ends a
 * script edge is exactly that signal.
 *
 * Bounded, and a timeout degrades to the OLD behavior rather than to a
 * hang: tear down anyway and say so, naming the action. A produce body
 * that ignores its interrupt is a bug in that body, and this is where it
 * becomes visible instead of becoming a segfault three lines later in
 * someone's script.
 */
        auto wait_for_producer = [&]()
        {
            /*
 * SAY THE READER IS GONE BEFORE WAITING FOR THE WRITER.
 *
 * A consumer can end for reasons the transport knows nothing about --
 * Surface::ConsumeFrames returns when its surface retires, and no
 * interrupt is raised anywhere. The producer is then blocked in
 * flushStaged waiting for pipe space that only a reader frees, with
 * nothing to observe: it waited out the whole deadline below and got
 * torn down mid-write, which is where the tombstoned-page write came
 * from.
 *
 * closeRead makes the reader's departure a fact on the transport, so
 * the next write fails EPIPE and the body leaves through its own
 * error path. The deadline stays for bodies that ignore an interrupt
 * they CAN see; it stops being the ordinary case.
 */
            consumer.closeRead();

            using namespace ::std::chrono;
            const auto deadline = steady_clock::now() + seconds(2);
            while (producer.producerBusy())
            {
                if (steady_clock::now() > deadline)
                {
                    ETCS_LOG("[CALL]", "producer " << tag_type << "." << action
                             << " is still running 2s after its consumer returned -- tearing "
                                "the pair down with the body live. It is not observing its "
                                "interrupt.");
                    break;
                }
                ::std::this_thread::sleep_for(milliseconds(1));
            }
        };
        try
        {
            consume(consumer, transportConsumer);
        }
        catch (const ::std::exception& e)
        {
            ETCS_LOG("[CALL]", "Consumer failed: " << e.what());
            wait_for_producer();
            ETCS::MirrorBuffer::teardownPair<ETCS::StrategyPipe, ETCS::SharedPage>(
                producer, consumer, page);
            throw;
        }
        wait_for_producer();
        ETCS::MirrorBuffer::teardownPair<ETCS::StrategyPipe, ETCS::SharedPage>(
            producer, consumer, page);
    }
public:

#endif /*
 * ETCS_LOADER
 * -----------------------------------------------------------------------
 * Typed stream call - available to all translation units.
 *
 * ProducerTag and ConsumerTag are the CRTP leaf tag types. Transport is
 * resolved at compile time via StrategyFor<ProducerTag, ConsumerTag>:
 *
 *   Same tag, not Remote   --> StrategyLMAX
 *     Ring carries Buffer* into this call frame's stack. No payload copy.
 *     Lifetime is guaranteed by this function blocking on consumer
 *     completion - the frame does not unwind until the consumer returns.
 *     makePair takes the LMAXSequentialSharedPage* allocated below.
 *
 *   CalleeTag : Remote     --> StrategySocket
 *     SharedPage staging buffer + connected socket fds.
 *     makePair takes the SharedPage* allocated below.
 *
 *   Otherwise              --> StrategyPipe
 *     SharedPage staging buffer + anonymous pipe fd pair.
 *     makePair takes the SharedPage* allocated below.
 *
 * getRID() is used for both writer and reader so the entity's runtime
 * identity transfers across the transport boundary on both sides.
 *
 * Usage (inside a module, no ETCS_LOADER required):
 *   entity->call<LocalDatabaseTag, LocalDatabaseTag>(
 *       "LocalDatabase.QueryProduce",
 *       "LocalDatabase.RowConsume",
 *       configBuf, ctx);
 * -----------------------------------------------------------------------
 */
    template<typename ProducerTag, typename ConsumerTag>
    void call(const ETCS::Buffer& conjugateAction,
              const ETCS::Buffer& conjugateActionRcv,
              const ETCS::Buffer& config,
              SignalContext        ctx = {})
    {
        call<ProducerTag, ConsumerTag>(this, conjugateAction, conjugateActionRcv, config, ctx);
    }
    /*
 * Producer action on producer_entity, consumer action on this. Each tag is
 * checked on the entity that holds it, rather than both on one.
 *
 * The consumer owns the frame (DEFINE_STREAM_FUNC_CONSUME runs inline,
 * PRODUCE enqueues), so the page comes from this arena and teardownPair
 * runs here, after the consumer returns.
 */
    template<typename ProducerTag, typename ConsumerTag>
    void call(ETCS::Entity*        producer_entity,
              const ETCS::Buffer&  conjugateAction,
              const ETCS::Buffer&  conjugateActionRcv,
              const ETCS::Buffer&  config,
              SignalContext        ctx = {})
    {
        using Strategy = typename ETCS::StrategyFor<ProducerTag, ConsumerTag>::type;
        using Page     = typename ETCS::PageFor<Strategy>::type;
        if (!producer_entity) return;
        // A Remote end is a socket to another runtime, not an fd pair to be
        // made here -- StrategySocket's pair comes from the far side.
        if (callAcrossRuntimes(producer_entity, conjugateAction, conjugateActionRcv, config, ctx))
            return;
        auto [tag_type, action]     = parseConjugateActionKey(conjugateAction);
        auto [tag_type_r, action_r] = parseConjugateActionKey(conjugateActionRcv);
        if (!producer_entity->hasTag(tag_type) || !hasTag(tag_type_r))
        {
            ETCS_LOG("[CALL] Stream call failed -- producer RID:"
                     << producer_entity->getRID() << " has " << tag_type << ": "
                     << producer_entity->hasTag(tag_type)
                     << ", consumer RID:" << getRID() << " has " << tag_type_r << ": "
                     << hasTag(tag_type_r));
            return;
        }
        Page* page = allocatePage<Strategy, Page>(getRID());
        ETCS::MirrorBuffer producer(config, ctx);
        ETCS::MirrorBuffer consumer(config, ctx);
        ETCS::MirrorBuffer::makePair<Strategy, Page>(
            producer, consumer, page,
            producer_entity->getRID(), getRID(), producer_entity);
        /*
 * Both halves right after makePair: the only site where ProducerTag and
 * ConsumerTag are both known, and makePair's three specializations
 * would each need two more template parameters to carry one value.
 *
 * Tag scope from the types, module scope from the tag strings -- the
 * strings safeBundleFor resolves with, so the module answer describes
 * the bundles actually connected, not where the TYPES were declared.
 */
        const ETCS::TagMask pair_tag = ETCS::streamPairMask<ProducerTag, ConsumerTag>();
        const ETCS::TagMask pair_mod = ETCS::resolvePairModuleMask(tag_type, tag_type_r);
        producer.setPairMasks(pair_tag, pair_mod);
        consumer.setPairMasks(pair_tag, pair_mod);
        ETCS::MBuffer transportProducer;
        ETCS::MBuffer transportConsumer;
        consumer.packConsumer(transportConsumer);
        producer.packProducer(transportProducer);
        try
        {
            if (ModuleBundle* b = producer_entity->safeBundleFor(tag_type, "producer"))
                (*b)(producer_entity->getRID(), producer_entity->myConjugateKey(),
                         action, transportProducer, ctx);
        }
        catch (const ::std::exception& e)
        {
            ETCS_LOG("[CALL] Producer failed: " << e.what());
        }
        try
        {
            if (ModuleBundle* b = safeBundleFor(tag_type_r, "consumer"))
                (*b)(getRID(), myConjugateKey(), action_r, transportConsumer, ctx);
        }
        catch (const ::std::exception& e)
        {
            ETCS_LOG("[CALL] Consumer failed: " << e.what());
            ETCS::MirrorBuffer::teardownPair<Strategy, Page>(producer, consumer, page);
            throw;
        }
        ETCS::MirrorBuffer::teardownPair<Strategy, Page>(producer, consumer, page);
    }
 
    static ::std::pair<ETCS::Buffer, ETCS::Buffer> parseConjugateActionKey(const ETCS::Buffer& key)
    {
        const char* raw = key.c_str();
        // Bounded by written: the action length below is computed from it, so
        // a dot past it would underflow. "Tag." (empty action) is malformed too
        // -- the old end check compared against one past the dot's position.
        const char* dot = static_cast<const char*>(::std::memchr(raw, '.', key.written));
        if (!dot || dot == raw || dot + 1 == raw + key.written)
            throw ::std::runtime_error(::std::string("Invalid component key format. Expected 'tag_type.action'. Received: ") + raw);
        ETCS::Buffer tag_type, action;
        size_t tag_len = static_cast<size_t>(dot - raw);
        ::std::memcpy(tag_type.buf, raw, tag_len);
        tag_type.buf[tag_len] = '\0';
        tag_type.written = tag_len;
        const char* action_start = dot + 1;
        size_t action_len = key.written - tag_len - 1;
        ::std::memcpy(action.buf, action_start, action_len);
        action.buf[action_len] = '\0';
        action.written = action_len;
        return {tag_type, action};
    }
 
    /*
 * Entity objects themselves must come out of the global arena, not
 * local_arena_ - local_arena_ doesn't exist yet at the point operator
 * new runs (it's allocated inside the Entity ctor body's init list,
 * which hasn't executed). Chicken-and-egg, resolved by always routing
 * Entity allocation itself through the global singleton.
 *
 * NOTE: this operator new/delete pair is effectively vestigial for
 * the ACTUAL entity-creation paths in this codebase (_make_##Name via
 * ETCS_TAG_DECLARE, and now addTag<T>, both go through
 * MemoryArena::allocate<T>() directly, never an ordinary new-expression
 * on a concrete leaf type) - they exist for standard-conformance and
 * the unlikely case of direct construction. operator delete's real
 * logic below is what actually matters, and applies REGARDLESS of
 * which allocation path was used, since it triggers on ordinary
 * `delete` of ANY Entity-derived pointer.
 */
    void* operator new(size_t size)
    {
        return getGlobalArena().allocateRaw(static_cast<long long>(size));
    }
    void* operator new(size_t size, void* ptr)
    {
        (void)size;
        return ptr;
    }
    void operator delete(void* ptr, void* place)    { (void)ptr; (void)place; }
    /*
 * -----------------------------------------------------------------------
 * operator delete - child case only now. Root-case module-transfer-or-
 * vacate logic moved into ~Entity()'s own body (see its comment for why:
 * operator delete runs strictly AFTER the complete object, including
 * module_, has already been destroyed - too late to read module_'s
 * fields at all). What's left here is exactly the child-target
 * bookkeeping this always needed regardless: the destructor has already
 * run (unconditionally, by C++ semantics, by the time operator delete
 * is ever reached) - so a CHILD's own outer record on parent_'s arena
 * must be unlinked now via forget() (NOT evokeDestructor - the
 * destructor must never run twice), or the parent's eventual full arena
 * sweep would call it again: undefined behavior, not merely
 * theoretical (GLFWWindow::~GLFWWindow(), for one, is not idempotent).
 *
 * Deliberately does NOT touch local_arena_ here - that is the "coyote
 * time" feature: this entity's OWN grandchildren (anything it
 * addTag<T>'d) remain fully live and addressable, parented to THIS
 * entity's local_arena_, which itself remains reachable through
 * parent_'s arena until something explicitly reaches in (a targeted
 * EntityUnloadEvent on this entity or one of its ancestors, or the
 * eventual cascade when parent_'s own root ancestor is unloaded). A
 * no-op here would leave a double-destruction bug; reaching into
 * local_arena_ here would forfeit that deliberately-preserved window.
 *
 * Root is no longer an Entity at all, so this operator delete is
 * never invoked for one -- there is nothing left to special-case for
 * that.
 * -----------------------------------------------------------------------
 */
    void operator delete(void* ptr)
    {
        (void)ptr;
    }
 
    ID_SIZE_TYPE getID() const                      { return 67; }
 
    virtual bool myTagInto(ETCS::Buffer& buffer)
    {
        const char* tag_str = myTag();
        size_t tag_len = ::std::strlen(tag_str);
        size_t required_space = tag_len + 1;
 
        if (buffer.written + required_space > buffer.bufsize)
        {
            ETCS_LOG("Warning: Failed to copy tag. Need " << required_space
                << " bytes, but only " << buffer.bufsize - buffer.written << " available.");
            return false;
        }
 
        ::std::memcpy(buffer.buf + buffer.written, tag_str, tag_len);
        buffer.buf[buffer.written + tag_len] = '\0';
        buffer.written += tag_len;
        return true;
    }
 
    virtual const char* myTag()     = 0;
    virtual void* getTrueType()     = 0;
    virtual uint64_t getRID() const = 0;
 
    /*
 * NOT pure, unlike its three siblings above. A type carrying
 * WIRE_TYPE_IDENTITY overrides this with its own static TAG_MASK
 * (ETCS_API.h), but an Entity-derived type WITHOUT that macro still
 * has to compile, and an empty mask -- "independent of everything" --
 * is the correct answer for something that has no contract identity
 * for the reorder buffer to order against in the first place.
 *
 * Declared LAST among the virtuals deliberately: it APPENDS a vtable
 * slot rather than shifting any existing one, so a binary built
 * against the older header mis-dispatches nothing -- it simply never
 * calls this. (That does NOT make a mixed build safe: EventStream's
 * own layout changed in the same epoch, which is a separate and
 * fatal skew. Everything still has to be rebuilt together.)
 *
 * Returns by reference into a function-local static so there is
 * exactly one empty mask in the program rather than one per call.
 */
    virtual const ETCS::TagMask& myTagMask() const
    {
        static const ETCS::TagMask none{};
        return none;
    }
    /*
 * myTagClosure - this type's own bit PLUS every type in its module it holds
 * a reference to (WIRE_TYPE_IDENTITY's TAG_CLOSURE). The WIDE FALLBACK a
 * TagModifyEvent orders against until its work function's causal edge has
 * settled, so what ModuleProxy's buffer admits against on a first pass.
 *
 * Empty here, like myTagMask: a type with no tag block has nothing to close
 * over, and TagModifyEvent substitutes all() -- keeping the fail-shut
 * decision in the one place that already makes it.
 *
 * noteAcquires records an acquisition, and is called only from
 * addTagTrampoline<T>, the single site where either direction of a typed
 * parent/child reference is created. A no-op here for the same reason.
 *
 * Both appended after myTagMask -- see its comment on vtable slot order.
 */
    virtual ETCS::TagMask myTagClosure() const
    {
        return ETCS::TagMask{};
    }
    virtual void noteAcquires(const ETCS::TagMask&) {}
    /*
 * Both of the above are the WIDE fallback, and stay that way. The narrow
 * answer -- what the work function on this thread actually touches -- is
 * not an entity property at all and is not asked for here: the event
 * acquires it ambiently at emit, from ETCS::CausalEdgeMask (Bundles.h),
 * the same way it acquires the stream pair's module mask.
 */

    // "Module:Tag" -- the key this entity is registered under, and the other
    // half of every (key, rid) resolution.
    ETCS::Buffer myConjugateKey() const
    {
        return ETCS::Buffer((getSourceModule().toString() + ":"
                             + getSourceTag().toString()).c_str());
    }

    ETCS::Buffer myTagBuffer()
    {
        return ETCS::Buffer(myTag());
    }
 
    /*
 * mySelf() looks up by getSourceTag() -- the CONTRACT tag (e.g.
 * "LocalDatabase") tags is actually keyed by (see addTag(ModuleBundle&,
 * Entity*)'s own comment: "tags.emplace(source_tag, ...)"), NOT
 * myTagBuffer()/myTag() (the CONCRETE type's own identity, e.g.
 * "SqliteLocalDatabase"). Those two are only the same string for a
 * type that implements its own eponymous contract; for any type
 * implementing a DIFFERENT contract than its own name, myTagBuffer()
 * is simply the wrong key -- operator[] on it silently default-
 * constructs a fresh, empty TagEntry (bundle == nullptr) that this
 * then dereferences, rather than finding the real one. .find() here,
 * with an explicit throw on a miss, fails loudly instead -- ArenaMap's
 * own definition isn't visible in any file this codebase currently
 * has on hand, and .find() (unlike .at(), which has no precedent
 * anywhere in this file) is already confirmed working elsewhere in
 * this same class.
 */
    const ModuleBundle& mySelf()
    {
        auto it = tags.find(getSourceTag());
        if (it == tags.end())
            throw ::std::runtime_error("mySelf(): no tags entry for source tag '"
                + getSourceTag().toString() + "' on entity of type " + myTag());
        if (!it->second.bundle)
            throw ::std::runtime_error("mySelf(): source tag '" + getSourceTag().toString()
                + "' has no bundle yet on entity of type " + myTag());
        return *(it->second.bundle);
    }
 
private:
    /*
 * -----------------------------------------------------------------------
 * tagModifyImpl - the actual work of addTag(flag)/removeTag(tag),
 * performed here rather than inline in either so it can be captured
 * as a plain function pointer (TagModifyEvent::Impl) with no knowledge
 * of Entity's private members needed on the caller side (ModuleProxy::
 * on_event, LoaderStream::on_event) - same reasoning addTagTrampoline<T>
 * already uses for crossing that same boundary.
 *
 * is_remove == false: adds to flags_ (informational tags only -
 * addTag(flag) never touches tags at all).
 *
 * is_remove == true: checks scope_ FIRST -- see the block below for
 * why that has to run before anything else. Otherwise refuses
 * outright if key matches this entity's own type identity (myTag()
 * or its contract/source tag) - those are foundational, not ordinary
 * dispatch entries. Otherwise checks tags first (module dispatch
 * entries, TitleCase by convention); if found and its TagEntry::child
 * is set (an entity relation, not a bare dispatch entry), that child
 * gets REALLY deleted via the existing EntityUnloadEvent child-target
 * path - fired OUTSIDE the mutex lock, since EntityUnloadEvent's own
 * blocking spin must never happen while holding m_tagMutex. If key
 * isn't in tags at all, falls through to flags_ instead (an
 * informational tag being removed).
 * -----------------------------------------------------------------------
 */
    /*
 * THE FUNNEL, so the "did it move" bit has exactly one place to be acted on
 * rather than one per return of the body below.
 *
 * A TAG GOING ON OR OFF IS A STATE TRANSITION: tags ARE the state surface, so
 * anything observing this entity is now out of date. What downstream asks is
 * not "was a tag operation ordered" but "did the surface move" -- a lazily
 * recomputing hash needs exactly that bit, and so does a caller claiming it
 * was the one that made the transition.
 *
 * The false answers are load-bearing. Every path that leaves flags_/tags as
 * it found them returns false: an add of a flag already present, a remove of
 * one absent, a refusal to remove a foundational name, and a scope interrupt
 * -- which REQUESTS that a call stop and removes nothing itself.
 *
 * Marked through IWireObservable (core/InterfaceWire.h), not through the
 * ontology family -- core declares the wire and does not know what claimed it.
 * Nearest claimant at or above target, which then bubbles; the walk is
 * ontology/Observable.h's etcs_mark_observed, spelled out here because core
 * cannot include ontology.
 *
 * Outside every lock: the body has returned, and MarkObserved takes its own
 * mutex and walks parents.
 */
    /*
 * THE ONE PLACE A STATE CHANGE BECOMES A DIRTY EDGE.
 *
 * Observable is declared in core, ahead of any family that claims it, so that
 * the runtime's OWN state transitions register as dirty edges without a type
 * having to opt into anything. Claiming Observable is therefore enough to
 * inherit observation of the whole state surface -- and the state surface is
 * the tags: the origin-affixed ones (a typed child appearing or leaving) and
 * the flags. Bare is-a markers are not part of it, because they are not
 * runtime-mutable in either direction (addTypeTag runs only from a
 * constructor; tagModifyBody refuses to remove one).
 *
 * Every funnel that moves that surface calls THIS, and there are four:
 *
 *   tagModifyImpl           a flag or a tag going on or off
 *   addTagImpl              a typed child entering        (DynamicLoader.h)
 *   etcs_retire_entity      an entity leaving the tree    (below)
 *   LifecycleBase::Release  a type releasing what it held (ontology/)
 *
 * `from` is where the search for a claimant starts, NOT necessarily what
 * changed: an entity that is leaving passes its parent, because the nearest
 * claimant at or above ITSELF is about to stop existing. `origin` is always
 * what changed, and MarkObserved excludes only the edge whose observer IS the
 * origin -- which is how a node's own write stays out of its own self-edge.
 *
 * Every Observable ancestor, one hop each (ontology/ObservableBase.h,
 * MarkObservedHop): the same statement MarkObserved would make by climbing
 * from the nearest claimant, made from this climb instead.
 *
 * isDestructed stops the walk rather than skipping the link -- past a
 * half-destroyed ancestor there is nothing trustworthy left to climb. Only
 * reachable under arena teardown, which is the one context tag modification
 * never sees.
 *
 * Callers hold no lock here.
 */
    /*
 * AND THE ONE PLACE A STATE CHANGE BECOMES A STALE HASH. The two walks differ
 * in where they stop: the Observable mark stops at the nearest claimant,
 * which bubbles on its own; the hash has no claimant to bubble from -- every
 * ancestor's node hash covers this node, so every ancestor's epoch moves. An
 * atomic increment per level, and the levels are the depth of a tree that is
 * rarely more than a handful deep.
 */
public:
    static void markStateChange(Entity* from, RID origin)
    {
        /*
 * AN ORDERABLE'S KEY IS ITS TAG STATE. A leaf's operator< may read any of its
 * tags or flags (a hidden drawable loses every comparison), so a change to
 * `from`'s own tag state can move it among its siblings -- the case RIDList
 * cannot see, since membership stayed put. Marks the parent's list stale and
 * never sorts: a burst of changes costs one rebuild, at the next ordered read.
 * `from` only -- an ancestor's subtree moved, not its key.
 */
        if (from && !from->isDestructed() && from->is_orderable_)
            if (Entity* p = from->getParent(); p && !p->isDestructed())
                p->reorderTypedChild(from->getRID());

        // ONE CLIMB. The Observable statement hops through every Observable
        // ancestor (ObservableBase::MarkObservedHop: its own edges, and
        // whether the statement travels on -- a batch in progress holds it),
        // which is the same path this walk takes for the epochs; made here,
        // level by level, rather than handed to the nearest claimant to
        // climb again. Over a deep tree each climb is a cache miss per
        // level, and this was two of them.
        bool travels = true;
        for (Entity* n = from; n; n = n->getParent())
        {
            if (n->isDestructed()) return;
            n->hash_epoch_.fetch_add(1, ::std::memory_order_acq_rel);
            if (travels && n->observable_wire_)
                travels = static_cast<ETCS::IWireObservable*>(n->observable_wire_)->MarkObservedHop(origin);
        }
    }
private:

    /*
     * THE MAPS ONLY. The stream that applies this owes the surface: once its
     * burst is drained it publishes one view per entity it touched and marks
     * it once (publishOwed), and only then wakes the writers. A write is never
     * returned before it can be read; a burst is never published by halves.
     */
    static bool tagModifyImpl(Entity* target, const ETCS::Buffer& key, bool is_remove, const ::std::string* value)
    {
        return target && tagModifyBody(target, key, is_remove, value);
    }
    // A record's value back (restoreValue): onto a flag the replay put back,
    // or nowhere. True when it landed. No record: what comes back is WHAT,
    // not an action.
    static bool restoreImpl(Entity* target, const ETCS::Buffer& key, bool, const ::std::string* value)
    {
        if (!target || !value) return false;
        ::std::lock_guard<::std::mutex> lock(target->m_tagMutex);
        if (target->flags_.find(key) == target->flags_.end()) return false;
        target->setValueLocked(key, *value);
        return true;
    }

    static bool tagModifyBody(Entity* target, const ETCS::Buffer& key, bool is_remove, const ::std::string* value)
    {
        if (!is_remove)
        {
            ::std::lock_guard<::std::mutex> lock(target->m_tagMutex);
            const bool flag_on = target->flags_.emplace(key, true).second;
            bool value_set = false;
            if (value)
            {
                value_set = target->setValueLocked(key, *value);
            }
            return flag_on || value_set;
        }
 
        /*
 * Scope check FIRST, highest priority -- before even the
 * foundational-name check below (a scope key can never collide
 * with myTag()/getSourceTag() anyway, but this ordering makes
 * the precedence explicit rather than incidental). A hit means
 * `key` names one specific, currently-in-flight stream call's
 * own "active_scope_<label>_<guard-address>" flag -- see
 * ScopeTag's own comment (Bundles.h) for why that's the exact
 * string both scope_'s own registry and this flag are keyed by.
 * Interrupts THAT ONE call's own SignalContext and returns
 * immediately -- deliberately does NOT touch flags_ or scope_
 * itself here; the actual removal from BOTH happens only in
 * ScopeTag's own destructor, whenever the interrupted work
 * function actually notices and returns. This is the literal
 * shape of "removing it from the list via it tearing itself
 * down": this call only ever REQUESTS; the scope is what
 * actually leaves.
 */
        {
            const ::std::string key_full = key.toString();
            const ::std::string prefix   = ETCS::ScopeTag::kPrefix;
            if (key_full.size() > prefix.size()
                && key_full.compare(0, prefix.size(), prefix) == 0)
            {
                const ::std::string label = key_full.substr(prefix.size());
                ::std::lock_guard<::std::mutex> lock(target->m_tagMutex);
                /*
 * COARSE by design: this flag is shared by every live call
 * carrying `label`, so removing it asks all of them to stop.
 * Targeting one goes through Entity::interruptScopeAt(label,
 * index) instead -- a separate interface, because it takes a
 * second input the tag namespace has no way to carry.
 */
                if (target->scope_.interruptLabel(label) > 0)
                    return false;
                /*
 * Zero live scopes: fall through. This is the ordinary path
 * when ~ScopeTag removes the flag after unregistering the LAST
 * entry -- there is genuinely nothing left to signal, and the
 * flag itself should now be erased from flags_ below.
 */
            }
        }
 
        ::std::string key_str = key.toString();
        if (key_str == target->myTag() || key_str == target->getSourceTag().toString())
        {
            ETCS_LOG("Entity", "removeTag: '" << key_str
                     << "' is foundational to this entity's type -- refusing to remove.");
            return false;
        }
 
        Entity* child_to_delete = nullptr;
        bool    changed          = false;
        {
            ::std::lock_guard<::std::mutex> lock(target->m_tagMutex);
            auto it = target->tags.find(key);
            /*
 * A BARE IS-A MARKER IS NOT REMOVABLE, and this is the other half of
 * addTag(Buffer)'s lowercase-only rule. That rule already makes such a marker
 * impossible to CREATE at runtime -- addTypeTag runs only from
 * ETCS_MAKE_INSTANCE's generated constructor -- but removal reached it,
 * because this lookup finds `tags` before falling through to flags_ and the
 * foundational-name check above only covers myTag()/getSourceTag().
 *
 * Removing one does not remove the family: the interface pointer is fixed at
 * construction and the type is still downcastable to it. All it does is
 * desynchronise hasTag from what the entity actually IS, so a
 * hasTag("Wrapper")-style membership check (MirrorBuffer's wrap-chain
 * resolution, verify_tag, a `requires` bracket) starts answering no about a
 * type that fulfils it. Measured: removeTag returned true, hasTag went false,
 * getInterfacePointer stayed non-null.
 *
 * Identified structurally rather than by case -- null bundle AND null child is
 * exactly what addTypeTag inserts, and exactly what a dispatch entry or an
 * entity relation is not.
 */
            if (it != target->tags.end()
                && it->second.bundle == nullptr && it->second.child == nullptr)
            {
                ETCS_LOG("Entity", "removeTag: '" << key_str
                         << "' is a family marker, not a relation -- refusing to "
                            "remove. The type still fulfils it.");
                return false;
            }
            if (it != target->tags.end())
            {
                child_to_delete = it->second.child;
                target->tags.erase(it);
                changed = true;
                target->publishSurfaceLocked();
            }
            else
            {
                changed = (target->flags_.erase(key) > 0);
                target->values_.erase(key);
            }
        }
 
        if (child_to_delete)
            ETCS::EntityUnloadEvent{child_to_delete}();
        return changed;
    }
 
    /*
 * -----------------------------------------------------------------------
 * addTagTrampoline<T>() - the actual work of addTag<T>()'s REGISTRATION
 * half, performed here rather than inline in addTag<T> so it can be
 * captured as a plain function pointer (AddTagEvent::Trampoline) with T
 * fully erased from the event's own type, and invoked later on the
 * loader's ordering thread - see AddTagEvent in EventNode.h and
 * addTagImpl in DynamicLoader.h. UNCHANGED by the arena-allocation fix
 * above - child is already fully constructed (now correctly, from
 * parent's arena) by the time this runs; this function only ever
 * handles bookkeeping, never construction.
 *
 * Deliberately never casts `child` to T* anywhere. Many ontology leaf
 * types inherit Entity VIRTUALLY (Ephemeral_, ConnectionState_,
 * HtmlPage_, etc.), which makes base-to-derived conversions either
 * illegal (static_cast) or a genuine runtime operation (dynamic_cast) -
 * and neither is actually necessary, since every operation below can
 * be expressed either through Entity's own virtual interface
 * (getRID()), direct access to Entity's own private members (parent_
 * etc - legal since this IS a member of Entity), or through
 * RIDListHandle's type-erased invoke_insert(), which takes Entity* and
 * was captured back when T WAS known (inside RIDList<T>::handle(),
 * RIDList.h). T is needed in this function only to instantiate a
 * fresh RIDList<T*> the first time a given tag is seen - once that
 * handle exists (fresh or already-present), nothing below touches T
 * again.
 *
 * Because every addTag<T> call across the whole process is now
 * serialized through the loader's single ordering thread, this body
 * runs with an implicit mutual-exclusion guarantee against every OTHER
 * addTag<T> call, on any type, from any module - it does not need its
 * own locking for the module-level RIDList insertion below. m_tagMutex
 * is still taken for typed_children_, since THAT map is also touched
 * by hasTag()/call()/etc. from arbitrary threads outside this event
 * path.
 * -----------------------------------------------------------------------
 */
template<typename T>
    static RID addTagTrampoline(Entity* parent, Entity* child, const ETCS::Buffer& tag)
    {
        ::std::lock_guard<::std::mutex> lock(parent->m_tagMutex);
 
        auto it = parent->typed_children_.find(tag);
        if (it == parent->typed_children_.end())
        {
            auto* list = parent->local_arena_->allocate<RIDList<T*>>(*parent->local_arena_);
            it = parent->typed_children_.emplace(tag, list->handle(tag.c_str())).first;
            /*
 * First time THIS tag type has ever been seen on this entity -
 * record it in insertion order. Deliberately NOT inside the
 * block below (which runs on every attach, not just the first
 * per type) - see typed_child_order_'s own comment for why
 * this is a type-level, not instance-level, record.
 */
            parent->typed_child_order_.push_back(tag);
        }
 
        RID rid = child->getRID(); // virtual call - no cast needed
        it->second.invoke_insert(rid, child);
        parent->childAddedLocked(&it->first, rid, child);
 
        /*
 * Also register into T's own module-level RIDList - the same one
 * _make_T() populates for entities spawned via the loader factory
 * path (`spawn Module::T`), already exposed through
 * EventNode::ridMap[T::CONTRACT_TAG] regardless of whether any instance
 * exists yet (ETCS_TAG_DECLARE registers the handle unconditionally
 * at module load time). Without this, an addTag<T>-spawned child is
 * fully tracked by its parent but invisible to `list Module::T` - a
 * different kind of RID than one spawned top-level, which is
 * exactly the inconsistency this closes.
 */
        {
            /*
 * Contract name: RegisterRIDRegistry publishes this list under the
 * tag block's name, so a concrete-name lookup misses silently and
 * the child never appears in `list Module::Type`.
 */
            ETCS::Buffer module_key(T::CONTRACT_TAG);
            auto& moduleRidMap = ETCS::EventNode::getInstance().ridMap;
            auto mit = moduleRidMap.find(module_key);
            if (mit != moduleRidMap.end())
            {
                mit->second.invoke_insert(rid, child);
                child->module_registry_key_ = module_key;
                child->module_registry_rid_ = rid;
            }
        }

        // Same fan-in a top-level spawn gets from _make_<T> (ETCS_API.h):
        // an addTag<T>-created child fulfills exactly the same families and
        // has to be as findable through them.
        etcs_supertype_fanout(child);
 
        child->parent_     = parent;
        child->parent_rid_ = rid;
        child->depth_      = parent->depth_ + 1;    // noted after the lock: addTagImpl
        /*
 * Passive edge, set at the same moment and in the same place as
 * parent_ itself -- these two are the same fact recorded twice, for
 * two different consumers (typed-child bookkeeping and signal
 * propagation), and anything that changes one must change the other.
 * reparentChildrenTo is the only other place either is ever written,
 * and it writes both together for exactly this reason.
 */
        child->ctx_.setProvider(&parent->ctx_);
 
        /*
 * -- Tag closure, both directions ----------------------------------
 * The one place either reference is created, so the one place both
 * dependencies can be recorded. Parent now reaches T; child reaches the
 * parent through getParent(), which is untyped and so could never have
 * been caught at its own use site -- ChessGame::reportOutcomeLocked
 * calling back into its node is exactly that.
 *
 * Symmetry also buys transitivity: everything under one parent carries
 * the parent's bit, so a child reaching a sibling through it still
 * intersects, with no transitive edges recorded.
 *
 * T::TAG_MASK guards BOTH ORs on its own. It is assigned only by this
 * module's ETCS_TAG_DECLARE, so non-empty proves the module declares T;
 * addTag<T> is called on `this`, so that is the parent's module; and
 * the child IS a T. One module, one bit space. A contract typedef
 * resolving elsewhere reads empty and is skipped -- correct, since that
 * pair is a loader-scope fact carried by GetModuleBit.
 *
 * On the loader's ordering thread (addTagImpl calls this), the only
 * writer.
 */
        const ETCS::TagMask child_bit = T::TAG_MASK;
        if (child_bit.any())
        {
            parent->noteAcquires(child_bit);
            child->noteAcquires(parent->myTagMask());
            /*
     * THE EDGE, recorded against the work function running on this
     * thread rather than against the types.
     *
     * Same acquisition, second consumer. noteAcquires above widens the
     * TYPE's closure for the life of the process; this widens only the
     * frame of the invocation that actually made the acquisition, which
     * is what the ordering mask should have been all along
     * (Bundles.h::CausalEdgeFrame).
     *
     * BOTH directions, because a reference is an edge either way: the
     * parent now reaches the child's type, and the child is reachable
     * from the parent's. Neither is the callee's closure being
     * inherited -- that is the thing this deliberately does not do.
     */
            ETCS::NoteCausalEdge(child_bit | parent->myTagMask());
        }
        return rid;
    }
};
 
/*
 * ScopeTag method bodies - declared in Bundles.h, defined here now that
 * Entity is complete. Same out-of-line split Module's own
 * validateManifest/etc. and LifetimeOwner's own getRID/etc. already use.
 *
 * ctx is threaded through now (was a 2-arg (entity, label) ctor) -- see
 * Scope's own comment (Bundles.h) for why the whole point of this type is
 * to make each in-flight call's own SignalContext reachable from
 * ~Entity()'s own interrupt sweep, which needs an actual ctx to register,
 * not just a flag string.
 */
inline ETCS::ScopeTag::ScopeTag(ETCS::Entity* entity, const char* label,
                                 const ETCS::SignalContext& ctx,
                                 const ETCS::TagMask& extra)
    : e(entity), extra_mask(extra)
{
    /*
 * Recorded HERE, where the entity is unambiguously alive -- the caller is
 * entering the call. Everything the destructor needs is captured now so that
 * it never has to trust the pointer later. See ScopeTag's own comment.
 */
    if (entity)
    {
        rid = entity->getRID();
        conjugate_key = entity->myConjugateKey();
    }
    /*
 * "active_scope_Listen" -- no guard address anymore. The address made
 * every instance's flag unique, which meant the flag could only ever
 * express the fine-grained target, and expressed it as an unreadable
 * string no shell user could type. The label alone is now a genuine flag
 * (a boolean fact: is a Listen running), shared by every concurrent
 * instance, and the per-instance targeting moved to a real interface that
 * can carry an index.
 */
    tag = ETCS::Buffer((::std::string(kPrefix) + label).c_str());
    /*
 * Register BEFORE addTag, same reversal as before: registerScope is a
 * plain locked insert on THIS thread; addTag fires a blocking
 * TagModifyEvent through an ordering thread. Doing the cheap local one
 * first closes the window where anyActive() reports false for a scope
 * already committed to running -- exactly the window a destroy drain
 * would slip through.
 */
    Scope::Registration reg = e->registerScope(label, ctx);
    scope_ctx = reg.ctx;
    scope_id  = reg.id;
    /*
 * Only the first concurrent call of this label raises the shared flag.
 * A second Listen starting would otherwise re-add a flag already present
 * (emplace no-ops), and -- worse -- the first one to FINISH would remove
 * it while the other is still running, so the flag would stop meaning
 * what it says. first_of_label is computed inside registerScope's own
 * lock rather than by a separate check here, so two concurrent
 * registrations can't both decide they were first.
 *
 * Safe against tagModifyImpl's own scope fork: that fork only fires on
 * REMOVAL, and this addTag is an insert.
 */
    if (reg.first_of_label) e->addTag(tag, extra_mask);
}
 
/*
 * e can be nullptr here -- see the move ctor's own comment (Bundles.h):
 * a moved-FROM ScopeTag (the one left behind in DEFINE_STREAM_FUNC_
 * PRODUCE's own trampoline after transferring into the pool-enqueued
 * lambda) has e set to nullptr specifically so its own, about-to-run
 * destructor becomes a harmless no-op instead of a double-unregister/
 * double-removeTag against a guard that was never really "this one" to
 * begin with.
 */
/*
 * Resolve an entity by conjugate key and RID, through the LOADER only.
 *
 * The loader's map is the authoritative one: each EventNode::getInstance() is a
 * per-SO static holding only what that module created, while the loader absorbs
 * every module's lists and watches them join and leave. Checking the local map
 * first would answer correctly for a module's own entities and wrongly for
 * anything composed.
 *
 * Null means gone -- a real answer, not an error.
 */
ETCS::EventNode* etcs_loader_event_node();   // defined in DynamicLoader.h

/*
 * THE BARE NAME IS THE KEY, and a "Module:Tag" spelling is accepted and
 * reduced rather than looked up.
 *
 * Callers hand over both shapes and always will: a conjugate_key is built as
 * getSourceModule() + ":" + getSourceTag() because THAT string is what routes
 * a DestroyEvent, so the same string arrives here wanting a list. The module
 * half carries no information a list lookup can use -- which list a name names
 * is settled by which image you are asking, not by a substring -- so it is
 * stripped once, here, and nothing downstream sees a prefix. That is the whole
 * of what "the origin prefix adds no info" means, and it is true of the KEY;
 * see EventNode::ridMirror for the part of the distinction that is real and
 * where it moved to.
 */
inline ETCS::Buffer etcs_bare_family_key(const ETCS::Buffer& key)
{
    const ::std::string s = key.toString();
    const auto pos = s.rfind(':');
    if (pos == ::std::string::npos || pos + 1 >= s.size()) return key;
    ETCS::Buffer bare;
    bare.writeString(s.c_str() + static_cast<::std::ptrdiff_t>(pos + 1));
    return bare;
}

/*
 * The list in the asked-of image, if that image publishes this name.
 *
 * OWN MAP ONLY -- the mirror is deliberately not consulted here, because this
 * overload answers with ONE handle and the mirror's answer is a set. A caller
 * that has a RID wants etcs_ridmap_row below, which can pick; a caller that
 * only wants to know whether a name is published at all (a catalog listing, a
 * live count) wants exactly this.
 */
inline ETCS::RIDListHandle* etcs_ridmap_handle(ETCS::EventNode* owner,
                                                const ETCS::Buffer& key)
{
    if (!owner || key.written == 0) return nullptr;
    const ETCS::Buffer bare = etcs_bare_family_key(key);
    auto it = owner->ridMap.find(bare);
    return (it != owner->ridMap.end()) ? &it->second : nullptr;
}
inline ETCS::RIDListHandle* etcs_ridmap_handle(ETCS::EventNode* owner,
                                                const ::std::string& key)
{
    return etcs_ridmap_handle(owner, ETCS::Buffer(key.c_str()));
}

/*
 * THE LIST A NAME NAMES, WITH NO RID TO DISAMBIGUATE -- for the questions that
 * are about the list rather than about an entity in it: is this type published,
 * how many are live, search it by order.
 *
 * Takes "Module:Tag" or a bare tag. A per-TYPE name has one publisher, so its
 * mirror bucket has one row and there is nothing to choose; a FAMILY name has
 * several, and with no RID and no module named there is no answer, so it says
 * so by returning null rather than picking the first. That refusal is the same
 * one resolve_in_family makes on a genuine ambiguity, and for the same reason:
 * a wrong answer here looks exactly like a right one.
 */
inline ETCS::RIDListHandle* etcs_ridmap_named(ETCS::EventNode* owner,
                                              const ETCS::Buffer& key)
{
    if (!owner || key.written == 0) return nullptr;
    const ::std::string s = key.toString();
    const auto colon = s.rfind(':');
    const ::std::string wanted = (colon == ::std::string::npos)
                                 ? ::std::string() : s.substr(0, colon);
    const ETCS::Buffer bare = etcs_bare_family_key(key);

    /*
 * A NAMED MODULE IS ANSWERED BY THAT MODULE OR NOT AT ALL. The caller said
 * which; substituting a different provider's list would be answering a
 * question nobody asked.
 */
    if (!wanted.empty())
    {
        if (wanted == (owner->scope ? owner->scope : ""))
        {
            auto it = owner->ridMap.find(bare);
            return (it != owner->ridMap.end()) ? &it->second : nullptr;
        }
        auto mirror = owner->ridMirror.find(bare);
        if (mirror != owner->ridMirror.end())
        {
            for (auto& row : mirror->second)
                if (row.module.toString() == wanted) return &row.handle;
            // The name IS mirrored, just not by that module. A different
            // provider's list is not an answer to a question that named one.
            return nullptr;
        }
        /*
 * NO MIRROR BUCKET AT ALL MEANS THERE IS ONLY ONE IMAGE, so this image is that
 * module -- and the own map is the answer whatever the qualifier says.
 *
 * THIS IS THE COLLAPSED BUILD, and getting it wrong is what a single address
 * space does to an assumption built on several. A mirror row is how a SEPARATE
 * image announces a list; under emscripten (and the kernel path later) the
 * module's EventNode IS the loader's, registerLoader detects the identity and
 * skips the absorb, so every module's list sits in ridMap and ridMirror is
 * empty. Asking for "WindowProvider:Window" then looked for a mirror row tagged
 * WindowProvider, found no mirror whatsoever, and refused -- with the list
 * sitting in the very map it had just declined to read. Every QUALIFIED lookup
 * in the browser failed that way, which is a whole class of them: a shell
 * re-resolving the entity it is standing on, a global name being checked for
 * liveness, a bound entity being reached by conjugate key.
 *
 * In a multi-image build this fires only when nothing mirrored the name, where
 * the own map is the sole candidate anyway -- so the rule is not a special case
 * for one platform, it is the general statement the mirror was always making.
 */
        auto it = owner->ridMap.find(bare);
        return (it != owner->ridMap.end()) ? &it->second : nullptr;
    }

    /*
 * THE MIRROR FIRST, AND THE OWN MAP ONLY AS A FALLBACK -- the opposite of what
 * reads naturally, and the order matters.
 *
 * In a LOADER build the loader's own ridMap has a row for every family in
 * ontology.h, because ETCS_SUPERTYPE_BASE publishes one wherever the header is
 * included -- and every one of them is EMPTY, since nothing is ever constructed
 * in the loader's own image. Preferring the own map therefore shadowed the
 * mirror with an empty list: a live-count for a family read 0 with entities in
 * it, and this helper reported a multi-provider family as unambiguous. Caught by
 * FamilyMirrorTesterLoader asserting the refusal below.
 *
 * So: one publisher is an answer, several is the ambiguity this refuses rather
 * than guesses, and none means nobody but possibly this image has the name.
 */
    auto mirror = owner->ridMirror.find(bare);
    if (mirror != owner->ridMirror.end())
    {
        auto& rows = mirror->second;
        if (rows.size() == 1) return &rows.front().handle;
        if (rows.size() > 1)  return nullptr;
    }
    auto it = owner->ridMap.find(bare);
    return (it != owner->ridMap.end()) ? &it->second : nullptr;
}

/*
 * THE LIST THAT ACTUALLY HOLDS THAT RID -- own map first, then every image
 * that published the name.
 *
 * The RID is what makes a single answer possible where the name alone cannot
 * give one. Nine providers publish "Deletable"; exactly one of their lists
 * contains a given RID, so asking with the RID in hand is asking a question
 * that HAS one answer, and the mirror walk is how it is found. Without the
 * RID the honest answer is the set, which is collect_in_family's job.
 *
 * `which` reports the publishing module when the answer came out of the
 * mirror, and is left untouched when it came out of the caller's own map --
 * the ambiguity report and the unload log both want to name a provider, and
 * reconstructing one by parsing a key string is what this replaces.
 */
inline ETCS::RIDListHandle* etcs_ridmap_row(ETCS::EventNode* owner,
                                            const ETCS::Buffer& key, RID rid,
                                            ETCS::Buffer* which = nullptr)
{
    if (!owner || key.written == 0 || rid == 0) return nullptr;
    const ETCS::Buffer bare = etcs_bare_family_key(key);

    auto it = owner->ridMap.find(bare);
    if (it != owner->ridMap.end() && it->second.invoke_contains(rid))
        return &it->second;

    auto mirror = owner->ridMirror.find(bare);
    if (mirror == owner->ridMirror.end()) return nullptr;
    for (auto& row : mirror->second)
        if (row.handle.invoke_contains(rid))
        {
            if (which) *which = row.module;
            return &row.handle;
        }
    return nullptr;
}

/*
 * AN ENTITY FROM A BARE RID, WITH NO TYPE AND NO FAMILY -- own lists and every
 * image that published into the mirror.
 *
 * A RID is unique only within a trait set, so with no trait named the same
 * number can be held in two sectors. The walk collects every distinct entity
 * and answers with the one its stated relation puts first: by the sector that
 * holds it, then the list it is in -- never the maps' iteration order. USE ONLY
 * WHEN THE TYPE IS GENUINELY UNKNOWN: it touches every row, where naming the
 * type touches one.
 *
 * IT EXISTS HERE SO THAT IT EXISTS ONCE. This walk was hand-written in four
 * modules (ConnectionManager, HttpServer, TarpitNode, ForumNode), each reading
 * ETCS::getLoader().ridMap directly, because ridMap is a public member and the
 * loop is three lines. When the absorbed lists moved from ridMap into ridMirror,
 * all four silently stopped finding anything -- a subscriber that registered
 * fine and then "no longer resolved" at dispatch, self-healed out of its own
 * list, and a server that accepted connections and dropped every one. Four
 * copies of a walk is four places a storage change has to be noticed, and it
 * was noticed in none of them. So the walk is an accessor now, and a module
 * that wants a bare RID asks rather than iterates.
 */
// Every distinct entity the RID names, in any list, in the relation's order.
inline size_t etcs_collect_rid_anywhere(ETCS::EventNode* owner, RID rid, ::std::vector<Entity*>& out)
{
    if (!owner || rid == 0) return 0;
    struct Hit { Entity* e; const char* origin; const char* list; };
    ::std::vector<Hit> hits;
    const char* own = owner->scope ? owner->scope : "(loader)";
    for (auto& entry : owner->ridMap)
        if (Entity* e = entry.second.invoke_get(rid)) hits.push_back({ e, own, entry.first.buf });
    for (auto& bucket : owner->ridMirror)
        for (auto& row : bucket.second)
            if (Entity* e = row.handle.invoke_get(rid)) hits.push_back({ e, row.module.buf, bucket.first.buf });
    ::std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        const int o = ::std::strcmp(a.origin, b.origin);
        return o != 0 ? o < 0 : ::std::strcmp(a.list, b.list) < 0;
    });
    size_t added = 0;
    for (auto& h : hits)
        if (::std::find(out.end() - added, out.end(), h.e) == out.end()) { out.push_back(h.e); ++added; }
    return added;
}

inline Entity* etcs_resolve_rid_anywhere(ETCS::EventNode* owner, RID rid)
{
    ::std::vector<Entity*> all;
    return etcs_collect_rid_anywhere(owner, rid, all) ? all.front() : nullptr;
}

inline Entity* etcs_resolve_by_key(const ETCS::Buffer& conjugate_key, RID rid)
{
    if (rid == 0 || conjugate_key.written == 0) return nullptr;
    ETCS::EventNode* owner = etcs_loader_event_node();
    if (!owner) return nullptr;
    ETCS::RIDListHandle* h = etcs_ridmap_row(owner, conjugate_key, rid);
    if (!h) return nullptr;
    return h->invoke_get(rid);
}

inline ETCS::ScopeTag::~ScopeTag()
{
    if (!e) return;                      // moved-from: not ours to unwind
    /*
 * ASK FOR THE POINTER AGAIN. `e` is only the moved-from sentinel by now; the
 * entity it named may have been reclaimed while this scope's body ran, which
 * is the ordinary case for a frame edge that ended because its surface
 * retired. Null here means there is nothing left to unregister and no tag
 * left to remove.
 */
    ETCS::Entity* live = etcs_resolve_by_key(conjugate_key, rid);
    if (!live) return;
    Scope::Removal rem = live->unregisterScope(scope_id);
    /*
 * Unregister first, THEN removeTag -- load-bearing ordering. removeTag
 * fires a TagModifyEvent whose handler calls interruptLabel(label) for
 * this exact flag; having already removed this entry means that call
 * finds zero live scopes, returns 0, and correctly falls through to
 * erasing the flag from flags_ rather than treating the removal as an
 * interrupt request and returning early with the flag still set.
 */
    if (rem.found && rem.last_of_label) live->removeTag(tag, extra_mask);
}
 
/*
 * Routed through Entity::anyScopeActive() now -- scope_ is the actual,
 * authoritative registry (what ~Entity()'s own interrupt sweep walks);
 * the "active_scope_*" flags are a REPL-visible mirror of it, not the
 * other way around, so this no longer needs to walk flags_ itself to
 * infer presence.
 */
inline bool ETCS::ScopeTag::anyActive(ETCS::Entity* entity)
{
    return entity->anyScopeActive();
}
 
// --- GenerateEnvironmentSignature ---
inline HASH_TYPE GenerateEnvironmentSignature(const ETCS::Buffer& uniqueName)
{
    picohash_ctx_t ctx;
    picohash_init_sha256(&ctx);
 
    picohash_update(&ctx, uniqueName.buf, uniqueName.written);
 
    auto& manifest = ETCS::Entity::getManifest();
    for (auto const& [key, val] : manifest) {
        picohash_update(&ctx, key, ::std::strlen(key));
        picohash_update(&ctx, val, ::std::strlen(val));
    }
 
    unsigned char digest[PICOHASH_SHA256_DIGEST_LENGTH];
    picohash_final(&ctx, digest);
 
    HASH_TYPE result;
    ::std::memcpy(&result, digest, sizeof(HASH_TYPE));
    return result;
}

/*
 * ═══ REGION HASHES ═══════════════════════════════════════════════════════
 *
 * WHAT A NAME'S OWN BYTES CAME TO. GenerateEnvironmentSignature above answers
 * a different question and answers it well: "which build is this", a name
 * salted with the whole manifest, so every export of one build moves together
 * and none of them says anything about itself. That is an epoch stamp. It is
 * not what `Tag_Action_GetHash` should mean, because the loader asks that
 * question PER ACTION (Module::discoverActions) and stores the answer per
 * action -- and every answer it stored differed only in the name it was given.
 *
 * So the leaves are now the SOURCE REGION each name corresponds to: the span
 * of source from `DEFINE_WORK_FUNC(Tag, Action)` through the closing brace of
 * the body under it, SHA-256'd at build time by `ace hash regions` and
 * registered here by the generated module_hashes.h. A tag composes over its
 * actions, a module over its tags, in declaration order -- so a changed body
 * moves exactly one leaf, its tag and its module, and nothing else.
 *
 * WHY SOURCE AND NOT MACHINE CODE. The obvious reading of "hash the function"
 * is the bytes it compiled to, and that reading cannot cross this project's
 * own substrates: a wasm function pointer is a table index, there is no code
 * address to hash from and no symbol size to hash to. Source bytes are the
 * one thing a native .so and a .wasm built from the same commit agree on, and
 * a hash chain whose leaves disagree per platform is a chain that can only
 * ever compare a build against itself.
 *
 * WHAT IT DOES NOT CLAIM. Raw bytes, comments and whitespace included -- the
 * same bargain the file hashes above already make, and for the same reason:
 * a normaliser is a second parser to disagree with the compiler. A reformat
 * therefore reads as a change. It is a content hash of the region, not a
 * semantic hash of the behaviour, and nothing here pretends otherwise.
 */
inline ::std::unordered_map<::std::string, ::std::string>& etcs_region_digests()
{
    static ::std::unordered_map<::std::string, ::std::string> table;
    return table;
}

// Called from the generated module_hashes.h, once per work/stream function
// found in this module's sources. Full hex digest, not the truncation: the
// ABI hands out 64 bits (HASH_TYPE) but a DAG built over these wants the
// whole thing, and throwing it away here would be unrecoverable later.
inline bool etcs_register_region_digest(const char* key, const char* digest_hex)
{
    etcs_region_digests()[key] = digest_hex;
    return true;
}

inline const ::std::string& etcs_region_digest(const char* key)
{
    static const ::std::string none;
    auto it = etcs_region_digests().find(key);
    return (it == etcs_region_digests().end()) ? none : it->second;
}

/*
 * ZERO MEANS "NO REGION WAS RECORDED FOR THIS NAME", and it is deliberately
 * not a fallback to the old name hash. A name hash returned where a content
 * hash was expected is indistinguishable from a content hash at every caller
 * -- the DAG would accept it, compare it, and be wrong about what it proved.
 * A hole says it is a hole. It happens when the module was built without
 * `ace hash regions` (no ace on PATH at build time), or when an action is
 * declared in a tag block with no DEFINE_WORK_FUNC under that exact name.
 */
inline HASH_TYPE etcs_region_hash(const char* key)
{
    const ::std::string& hex = etcs_region_digest(key);
    if (hex.size() < 16)
    {
        ETCS_LOG("RegionHash", "no source region recorded for '" << key
                 << "' -- its hash is 0. Built without `ace hash regions`, or the "
                    "tag block names an action no DEFINE_WORK_FUNC defines.");
        return 0;
    }
    HASH_TYPE v = 0;
    for (int i = 0; i < 16; ++i)
    {
        const char c = hex[static_cast<size_t>(i)];
        const HASH_TYPE nib = (c >= '0' && c <= '9') ? HASH_TYPE(c - '0')
                            : (c >= 'a' && c <= 'f') ? HASH_TYPE(c - 'a' + 10)
                            : (c >= 'A' && c <= 'F') ? HASH_TYPE(c - 'A' + 10)
                            : HASH_TYPE(0);
        v = (v << 4) | nib;
    }
    return v;
}

/*
 * An interior node: its own name, then each child's name and digest, in the
 * order the declaration gives them. Order is part of the hash because the
 * declaration order IS the contract -- a tag block that lists the same
 * actions in another order is a different surface, and discoverActions walks
 * it in that order.
 *
 * 0x1F between fields (ASCII unit separator, which cannot occur in a C++
 * identifier or a hex digest) so that no two different child lists can
 * flatten to the same byte string.
 */
class RegionNode
{
public:
    explicit RegionNode(const char* name)
    {
        picohash_init_sha256(&m_ctx);
        field(name);
    }

    void child(const char* name, const ::std::string& digest)
    {
        field(name);
        // A missing child is still a child: it contributes its name and a
        // mark, so a node with a hole is not the same as a node without it.
        field(digest.empty() ? "-" : digest.c_str());
    }

    void child(const char* name, HASH_TYPE h)
    {
        field(name);
        char hex[17];
        for (int i = 15; i >= 0; --i) { hex[i] = "0123456789abcdef"[h & 0xF]; h >>= 4; }
        hex[16] = '\0';
        field(hex);
    }

    HASH_TYPE finish()
    {
        unsigned char digest[PICOHASH_SHA256_DIGEST_LENGTH];
        picohash_final(&m_ctx, digest);
        HASH_TYPE result;
        ::std::memcpy(&result, digest, sizeof(HASH_TYPE));
        return result;
    }

private:
    void field(const char* s)
    {
        picohash_update(&m_ctx, s, ::std::strlen(s));
        picohash_update(&m_ctx, "\x1f", 1);
    }
    picohash_ctx_t m_ctx;
};

/*
 * THE TAGS A MODULE IS MADE OF, BY THEIR GETTERS AND NOT THEIR VALUES.
 *
 * A module's hash composes over its tags', and ETCS_MODULE_EXPORT_MAIN is
 * written before any tag block in the same .cc -- it cannot call symbols that
 * do not exist yet, so it looks them up. What is registered is the FUNCTION,
 * not the number, for two reasons that are really one: each tag's hash is a
 * function-local static computed on first call, so registering a value would
 * mean computing it during static initialisation, and the leaf digests it
 * composes over are registered by module_hashes.h as INLINE variables --
 * whose dynamic initialisation is explicitly unordered against everything
 * else ([basic.start.dynamic]). A value captured at static-init could
 * therefore be composed over an empty table. A getter cannot: whenever it is
 * finally called, the load is long over and every table is full.
 */
inline ::std::unordered_map<::std::string, HASH_TYPE(*)()>& etcs_tag_node_getters()
{
    static ::std::unordered_map<::std::string, HASH_TYPE(*)()> table;
    return table;
}

inline bool etcs_register_tag_node(const char* tag, HASH_TYPE(*getter)())
{
    etcs_tag_node_getters()[tag] = getter;
    return true;
}

inline HASH_TYPE etcs_tag_node_hash(const ::std::string& tag)
{
    auto it = etcs_tag_node_getters().find(tag);
    return (it == etcs_tag_node_getters().end() || !it->second) ? HASH_TYPE(0) : it->second();
}
 
/*
 * -----------------------------------------------------------------------
 * Root - the bootstrap host. Solves the chicken-and-egg problem in
 * attachModule's own bootstrap path (DynamicLoader.h): the global Module
 * instance needs SOME entity or Root to run attachModule against before
 * any real entity of the requested tag exists yet - so the very FIRST
 * module ever loaded at a given scope has nothing to attach through yet.
 * Root breaks that cycle: it's a bare, freely-constructible type,
 * requiring no module at all, existing purely to give attachModule
 * something valid to run against until a real entity comes along and
 * claims lifetime_owner for itself.
 *
 * Standalone -- does NOT derive from Entity. A Root's entire purpose is
 * to host a Module until it either hands the lifetime token off to
 * something real, or goes out of scope still holding it (in which case
 * ~Module()'s own Root-relinquish branch, DynamicLoader.h, searches
 * root_registry for a sibling Root before vacating -- see
 * changeModuleImpl's own comment there). None of that has anything to
 * do with Entity's own machinery: typed children (addTag<T>), tags/
 * flags_ (module dispatch), the entity-local sub-arena, or the
 * election/reparenting dance MemoryArena's own registerDtor<T> runs for
 * arena-resident entities. A Root never has typed children, is never
 * dispatched through any tag, and is never arena-resident (it lives
 * wherever its own caller constructed it -- typically the stack, per
 * the navigator's own nav_root and CommandExecutor.h's detached_root/
 * run_root/local_root, but nothing about Root itself requires that).
 *
 * Root previously inherited Entity purely so it could satisfy
 * attachModule's own `Entity&` parameter type -- a real cost for no
 * real benefit: every Root paid for an entity-local sub-arena
 * (local_arena_, allocated unconditionally off the GLOBAL arena in
 * Entity's own constructor) it never used, and because ~Entity()'s own
 * body never reclaimed that arena early and Root was never
 * arena-resident for anything else to reclaim it via either, every Root
 * ever constructed leaked exactly one 4KB MemoryArena until actual
 * process exit. Now that attachModule (and everything else that used to
 * require an Entity& specifically) takes LifetimeOwner instead --
 * tagged to hold either an Entity* or a Root* -- Root has no reason to
 * masquerade as an Entity at all, and simply doesn't have local_arena_
 * (or tags/flags_/typed_children_) to leak in the first place.
 *
 * ROOT IS THE ENTRY POINT FOR THE ONTOLOGY; SHELL IS THE ENTRY POINT
 * FOR LIFETIMES AND SIGNALS. A Root is where a module gets attached and
 * where typed entities come from -- it answers "what exists". It holds
 * no signal authority of its own and starts no control thread, so it
 * cannot answer "what is running, and how do I stop it": that is a
 * Shell, which is a Thread (ontology/Thread.h) and therefore the one
 * kind of entity that can produce another control thread. A Root spawns
 * a Shell; everything the Shell runs, and every job it detaches, hangs
 * off the Shell rather than off the Root, which is what makes a
 * session's history a subtree instead of a list.
 *
 * Tag is deliberately lowercase ("root") - the ONE exception to the
 * TitleCase convention every other entity tag follows in this codebase.
 * That's intentional, structural marking: "root" can never collide with a
 * real dispatch tag (which are always TitleCase by convention). It is
 * also what generateRID<Root>() uses as its own Derived::TAG, seeding
 * Root's own RID sequence the identical, deterministic way every other
 * leaf type's RID sequence is seeded -- no clock, no address, no
 * randomness anywhere in that computation, same as before.
 * -----------------------------------------------------------------------
 */
class Root
{
public:
    static constexpr const char* TAG = "root";
 
    /*
 * First member, deliberately, for the same reason it's Entity's own
 * first member: immediately valid the moment any Root& is in scope.
 */
    Module module_;
 
    /*
 * Required, not defaulted -- every Root construction site must
 * supply the SignalContext actually governing its own lifetime
 * (main()'s own ctx via WIRE_CONTEXT(), a REPL loop's own sig
 * parameter, a detached executor's own local_sig, a MirrorBuffer's
 * own bound_ctx_, etc.). By value, like every other SignalContext
 * parameter in this codebase (Entity::call, bindContext, every
 * WorkFunc/StreamFunc) -- it's a small, cheap-to-copy bundle of
 * pointers into shared atomics, and the copy still resolves to the
 * exact same underlying flags as the original. See ~Root()'s own
 * comment for why this is load-bearing rather than just
 * documentation: a real, reproduced SIGSEGV traced to ~Root() having
 * no way to know a signal-driven shutdown was already in progress,
 * and attempting its own normal, graceful module vacate/unload dance
 * anyway -- racing dlclose() against a process that was already
 * tearing itself down around it.
 */
    SignalContext ctx_;
 
    explicit Root(SignalContext ctx) : module_("", *this), ctx_(ctx) {}
 
    ~Root() {
        /*
 * WHAT THIS TESTS, and what it used to test. The condition was
 * `ctx_.isInterrupted() || ctx_.isTerminated()` -- a signal on this
 * Root's chain, used as a proxy for "the process is tearing itself
 * down". That proxy held only while the ONLY thing that raised a
 * signal was the process stopping. It no longer does: a closure
 * ending raises the same authority (SignalContext::raiseClosure)
 * with the runtime very much alive, and a detached script's Root --
 * whose ctx_ IS that closure's chain -- then took this branch and
 * returned WITHOUT unregistering, leaving root_registry holding a
 * pointer into a thread stack that the closure drain had already
 * joined and unmapped. findRootCandidate handed that pointer to
 * requestUnloadImpl 100ms later and it wrote through it:
 *
 *     survivor->module_.parent = target;      DynamicLoader.h:1859
 *
 * -- a reproduced SIGSEGV, 3 runs in 3, from scripts/render_script.etcs.
 *
 * So test the thing the comment always MEANT. The dance is unsafe
 * exactly when the machinery it needs is gone: ChangeModuleEvent is
 * synchronous on the loader's ordering thread, and EventNode::alive()
 * is false precisely once that thread has been joined in ~EventNode.
 * Alive means the event completes; dead means there is nothing left
 * to complete it and the OS reclaims the mapping anyway. A raised
 * signal, by itself, says nothing about either.
 *
 * The race the old condition was really guarding -- ~Root's vacate
 * firing a RequestUnloadEvent whose recheck thread then dlclose'd
 * under still-running workers -- is closed at its own level now, by
 * PendingUnloadRegistry's join barrier (DynamicLoader.h). Guarding it
 * a second time here, with a condition that also drops registry
 * bookkeeping, cost more than it bought.
 *
 * ctx_ is still carried and still load-bearing -- every entity this
 * Root hosts reaches it as signal authority -- it is just no longer
 * what decides this branch.
 */
        if (!ETCS::EventNode::alive())
        {
            /*
 * RETURNING EARLY IS NOT ENOUGH. module_ is a MEMBER, destroyed in
 * reverse declaration order regardless of what this body does, and
 * ~Module() has its OWN independent path to the identical cascade
 * (its "Root going out of scope" branch, DynamicLoader.h, gated only
 * on `parent && hosting_entity.kind == Root`). A reproduced second
 * instance of the same SIGSEGV came from exactly that: the check
 * above silenced ~Root()'s attempt and ~Module()'s fired anyway.
 *
 * Nulling parent makes that branch's condition false, so ~Module()
 * skips it without Module needing any SignalContext awareness.
 * hosting_entity is left alone -- nothing reads it once parent is
 * null.
 */
            module_.parent = nullptr;
            return;
        }
 
        /*
 * A node must formally resign its topology role before it ceases to exist.
 * Relying on ~Module() to do this was an ownership inversion (Module is
 * destroyed AFTER this body runs, and Root's state is already conceptually gone).
 * We fire this unconditionally for any attached Root so root_registry
 * never accumulates dangling pointers, regardless of owner status.
 */
        if (module_.hosting_entity.kind == LifetimeOwner::Kind::Root) {
            ETCS::ChangeModuleEvent{"", this}();
        }
    }
 
    RID getRID() const { return m_rid; }
 
    /*
 * -----------------------------------------------------------------------
 * changeModule(targetModule) - swaps this Root's own module_ to a
 * DIFFERENT module by name, blocking until the loader's ordering
 * thread has fully processed the switch. If this Root happened to be
 * holding the lifetime token for whatever module it's currently
 * attached to, giving that up first searches for another live Root
 * already attached to the SAME module (see EventNode::LoaderStream's
 * own root_registry) before falling back to an ordinary vacate +
 * RequestUnloadEvent - exactly the hand-off an ordinary dying
 * arena-resident entity already gets via MemoryArena's own
 * findNextCandidateScope, extended here to cover Root, which never
 * appears in any arena's dtor chain and so could never be found by
 * that search at all.
 *
 * This Root only becomes the NEW module's own lifetime_owner if
 * attachModule's normal claim logic finds it vacant at the moment of
 * attach (first entity/Root ever to touch it, or first to reattach
 * after a previous owner vacated) - no special-casing here beyond
 * what attachModule already does for any other first attach.
 *
 * Safe to call with the module this Root is already attached to -
 * a deliberate no-op, matching attachModule's own convention.
 *
 * Defined out-of-line in DynamicLoader.h (needs ChangeModuleEvent and
 * getLoader() fully visible, same reason every other Event-firing
 * method on Entity/Root lives there rather than here).
 * -----------------------------------------------------------------------
 */
    void changeModule(const ::std::string& targetModule);
 
private:
    const uint64_t m_rid = ETCS::generateRID<Root>();
};
 
/*
 * -- LifetimeOwner method bodies ------------------------------------------------
 * Declared in Bundles.h (Root only needed to be forward-declared there
 * for a tagged pointer member); defined here, now that both Entity and
 * Root are fully visible. Same out-of-line pattern Module's own
 * validateManifest/registerLoader/getTagAddress/~Module already use.
 */
 
inline uint64_t ETCS::LifetimeOwner::getRID() const
{
    switch (kind)
    {
        case Kind::Entity: return as_entity->getRID();
        case Kind::Root:   return as_root->getRID();
        default:           return 0;
    }
}
 
inline ETCS::Module& ETCS::LifetimeOwner::module() const
{
    switch (kind)
    {
        case Kind::Entity: return as_entity->module_;
        case Kind::Root:   return as_root->module_;
        default:
            throw ::std::runtime_error(
                "LifetimeOwner::module(): kind is None -- nothing to dereference.");
    }
}
 
inline ETCS::Entity& ETCS::LifetimeOwner::asEntity() const
{
    if (kind != Kind::Entity)
        throw ::std::runtime_error("LifetimeOwner::asEntity(): does not hold an Entity.");
    return *as_entity;
}
 
inline ETCS::Root& ETCS::LifetimeOwner::asRoot() const
{
    if (kind != Kind::Root)
        throw ::std::runtime_error("LifetimeOwner::asRoot(): does not hold a Root.");
    return *as_root;
}
 
 
/*
 * spawn<T> family - the primary way to create a top-level (root, parent_
 * == nullptr) entity, replacing raw create-type events sent straight to
 * the loader. All three typed overloads share one shape: construct T
 * FIRST, on the calling thread, via whichever strategy was asked for -
 * then hand the already-built pointer to a LoadEvent (its `prebuilt`
 * field), which does ONLY the module-attachment orchestration
 * (attachModule: registry check, proxy, bootstrap, or Root-hosted
 * transfer). This mirrors addTagTrampoline<T>'s own reasoning exactly: a
 * bare function pointer can't capture arbitrary constructor arguments the
 * way a lambda could, so construction has to happen before the event
 * fires, not inside its handler.
 *   spawn<T>(args...)          - allocates from the GLOBAL (module-wide)
 *                                 singleton arena. The default - matches
 *                                 how root entities have always been
 *                                 allocated (Entity()'s own ctor already
 *                                 does this whenever s_pending_parent_arena_
 *                                 is null).
 *
 *   spawn<T>(arena, args...)  - uses arena's OWN typed allocate<T>()
 *                                 method, so the destructor IS properly
 *                                 registered in that arena's own dtor
 *                                 chain.
 *
 *
 * ETCS_MODULE_NAME and T::CONTRACT_TAG supply the module:tag key -- contract,
 * since loadImpl looks the tag half up in a contract-keyed catalog.
 * CONTRACT_TAG is static-init rather than constexpr, which costs nothing here:
 * the key is a runtime concat either way.
 * -----------------------------------------------------------------------
 */
template<typename T, typename... Args>
T* spawn(Args&&... args)
{
    static_assert(::std::is_base_of<Entity, T>::value, "spawn<T>: T must derive from Entity");
    T* entity = ETCS::MemoryArena::getInstance().allocate<T>(::std::forward<Args>(args)...);
    ETCS::LoadEvent evt((::std::string(ETCS_MODULE_NAME) + ":" + T::CONTRACT_TAG).c_str());
    evt.prebuilt = entity;
    ETCS::Entity* result = evt();
    return result ? static_cast<T*>(result) : nullptr;
}
 
template<typename T, typename... Args>
T* spawn(ETCS::MemoryArena& arena, Args&&... args)
{
    static_assert(::std::is_base_of<Entity, T>::value, "spawn<T>(arena): T must derive from Entity");
    /*
 * NOTE: entity->owning_arena_ will read as the GLOBAL singleton, not
 * `arena` -- Entity's ctor resolves it from s_pending_parent_arena_,
 * which this path deliberately leaves null (so the new entity's own
 * local_arena_ keeps coming off the global singleton, as it always
 * has). Harmless today: every spawn yields parent_ == nullptr, and
 * both readers of owning_arena_ (Entity::operator delete,
 * entityUnloadImpl/destroyImpl) take their module_arena branch for a
 * parentless entity and never consult it. If a future change ever
 * makes owning_arena_ load-bearing for a root-level entity, THIS is
 * the call site that has to be reconciled first.
 */
 
    T* entity = arena.allocate<T>(::std::forward<Args>(args)...);
    ETCS::LoadEvent evt((::std::string(ETCS_MODULE_NAME) + ":" + T::CONTRACT_TAG).c_str());
    evt.prebuilt = entity;
    ETCS::Entity* result = evt();
    return result ? static_cast<T*>(result) : nullptr;
}
 
 
inline ETCS::DestroyEvent::DestroyEvent(const char* key, ETCS::Entity* t, bool children)
        : Event(key), rid(t->getRID()), delete_children(children), target(t) {};
inline ETCS::DestroyEvent::DestroyEvent(const ETCS::Buffer& key, ETCS::Entity* t, bool children)
        : Event(key), rid(t->getRID()), delete_children(children), target(t) {};
#ifdef ETCS_LOADER
/*
 * The runtime-string counterpart - loader-only, for .etcs scripts working
 * in runtime string space with no compile-time T available at all.
 *
 * root_for_bootstrap is the one genuine case that needs an entity/Root
 * passed in explicitly rather than found by walking a parent chain:
 * there's no entity of ANY kind in existence yet at this call site
 * (that's the entire point - resolving the module has to happen before
 * Make() can even be called), so there's nothing to walk. The caller
 * (spawn_entity, CommandExecutor.h) already has one in scope via
 * ExecutionContext's own root_entity - either inherited from a parent
 * script or freshly stack-allocated for this one, per the "root
 * auto-instantiates on first use in whatever scope needs it" rule.
 * LifetimeOwner, not a bare Entity& -- see DLInEvent::bootstrap_root's
 * own comment (EventNode.h) for why this needs to hold either kind; in
 * current practice it is always a Root, since every caller of this
 * function threads it straight from ExecutionContext::root_entity.
 */
inline Entity* spawn(const ::std::string& module_name, const ::std::string& tag,
                      LifetimeOwner root_for_bootstrap)
{
    LoadEvent evt((module_name + ":" + tag).c_str());
    evt.root = root_for_bootstrap;
    return evt();
}
#endif

/*
 * -- etcs_supertype_fanout ------------------------------------------------
 * Inserts a fully-constructed entity into the aggregate RIDList of every
 * ontology family it fulfills. ETCS_SUPERTYPE_BASE (ETCS_API.h) publishes
 * one such list per family under the bare family name; this is what puts
 * anything IN them.
 *
 * Both this file's and DynamicLoader.h's comments have described this
 * function as existing for a while, and destroyImpl already carries the
 * matching fan-OUT -- but nothing ever fanned in, so every family aggregate
 * was permanently empty and that removal loop was dead. Found by trying to
 * use one: a spawned ImageSurface carries the Pixels type tag and its
 * interface pointer, and was absent from the "Pixels" list.
 *
 * Called post-construction only (_make_/_make_child_/addTagTrampoline).
 * It cannot run from ETCS_MAKE_INSTANCE's own ctor, which is where the
 * families are declared: at that point the object is still being built,
 * bases after this one have not registered their interface pointers yet,
 * and getRID() would be dispatching through a half-formed vtable.
 *
 * WHAT IS STORED is the interface pointer -- the Family_* subobject
 * address ETCS_MAKE_INSTANCE registered -- because a family aggregate is
 * RIDList<Family_*> and RIDList is genuinely typed at its own local
 * provider (RIDList.h). It goes in through insert_iface rather than the
 * plain insert slot: that one recovers T with getTrueType(), which is the
 * most-derived address and therefore the WRONG pointer for a base
 * subobject. Both slots convert inside handle(), the last place T is
 * known; the handle stays string-keyed and erased on purpose, and what
 * makes a key trustworthy across that boundary is module verification, not
 * anything recoverable from the pointer itself.
 */
// Declared in RIDList.h, where Entity is necessarily incomplete -- see its
// comment there. Defined here, where the class is complete: it is the one
// member call RIDList's handle lambdas need and cannot make themselves.
inline void* etcs_true_type(Entity* e) { return e ? e->getTrueType() : nullptr; }

/*
 * Declared in MemoryArena.h, where Entity is necessarily incomplete -- same
 * split, same reason as etcs_true_type above. Defined here, where the class is
 * complete.
 *
 * THE CAST IS THE WIRE CONTRACT. What getInterfacePointer returns for
 * "Lifecycle" is the Lifecycle_ subobject address, and Lifecycle_ declares
 * ETCS::IWireLifecycle as its first non-virtual base -- so the two pointers are
 * bit-identical and this is exact rather than hopeful. core/InterfaceWire.h
 * states that requirement once for every wire; ontology/Lifecycle.h restates it
 * at the base order it constrains.
 *
 * A type that does not claim the family returns null here and is skipped, which
 * is how this stays a call core can make unconditionally.
 */
/*
 * etcs_supertype_fanin — the inverse of etcs_supertype_fanout, written directly
 * beneath it so the pair cannot drift again.
 *
 * It drifted once. Fanout inserts under the names getInterfaceFamilies()
 * returns, read out of interface_pointers_. The only removal that existed
 * (destroyImpl) walked getTags() instead -- a different map -- and built
 * qualified "Module:Tag" keys from it, so the two never named the same key. A
 * traced run of composited_scenes showed 78 insertions into the unqualified
 * family lists and zero removals, with all 78 later resolves returning hits for
 * entities already destructed. Those lists are what resolve_in_family checks
 * FIRST, before asking the loader, which is why resolving by RID was never a
 * liveness check.
 *
 * ONE REMOVAL IS ENOUGH, and that is a consequence of what the mirror holds.
 * A mirror row wraps the RIDList in the PUBLISHING MODULE's image -- the very
 * list `mine` below names -- so removing from this module's own list is already
 * removing from what every other image sees through it. The second removal this
 * used to make through the loader was the same list a second time: a no-op in a
 * multi-image build, and literally the identical object under emscripten. The
 * per-TYPE entry goes too -- same kind of registration, made by
 * ETCS_MAKE_INSTANCE rather than by fanout.
 */
inline void etcs_supertype_fanin(Entity* e)
{
    if (!e) return;
    ::std::vector<ETCS::Buffer> families;
    e->getInterfaceFamilies(families);

    const RID          rid     = e->getRID();
    const ETCS::Buffer own_tag = e->getSourceTag();

    // Everything this entity was published under, in the module's own spelling.
    ::std::vector<ETCS::Buffer> names = families;
    if (own_tag.written) names.push_back(own_tag);

    auto& mine = ETCS::EventNode::getInstance().ridMap;

    for (const ETCS::Buffer& name : names)
    {
        auto local = mine.find(name);
        if (local != mine.end()) local->second.invoke_remove(rid);
    }
}

inline bool etcs_retire_entity(Entity* e)
{
    if (!e) return false;
    // Gate first: no new hold is granted, so no walk that has not started ever
    // will. destroyImpl did this around an explicit Delete and the arena's
    // reclaim -- the other way every entity dies -- did not.
    e->beginRetire();
    // Then halt, before anything it is using is taken away. Cooperative, so this
    // does not wait: the body stops at its next opportunity.
    if (void* raw = e->getInterfacePointer(ETCS::Buffer("Threaded")))
        static_cast<ETCS::IWireThread*>(raw)->Halt();
    // Then wait for what was already inside. After the halt, deliberately: a
    // body that has been asked to stop drains in one iteration.
    if (!e->awaitQuiesced(2000))
        ETCS_LOG("retireEntity", "RID:" << e->getRID() << " still held after 2000ms -- "
                 "reclaiming anyway. A walk is holding it across an emit.");
    // Release while the parent link is still live -- "unbind from what holds
    // you" is on its own list of jobs.
    bool released = false;
    if (void* raw = e->getInterfacePointer(ETCS::Buffer("Lifecycle")))
        released = static_cast<ETCS::IWireLifecycle*>(raw)->Release();
    /*
 * Children made by ANOTHER module are roots of that module's arena
 * (addTag<T>), so this entity's own arena teardown never reaches them. They
 * go here, through their own arena, while this entity is still whole and
 * still their parent -- which also hands their module's lifetime token on,
 * or gives it up, the way any root leaving does. A reparent (the
 * non-cascade delete) moves them before this runs, and there are none left.
 */
    {
        ::std::vector<Entity::ChildRef> kids;
        e->getTypedChildRefs(kids);
        for (auto& [tag, rid] : kids)
        {
            Entity* c = e->getTypedChild(*tag, rid);
            if (!c || !c->isModuleRoot()) continue;
            etcs_retire_entity(c);
            c->getOwningArena().deleteEntity(c, true);
        }
    }
    /*
 * Then leave the parent's child list, for every entity. This used to happen in
 * ~Entity(), which meant a child was still answerable through getTypedChild
 * while its own destructor ran: a concurrent frame edge resolved it, called
 * through it, and read a vtable coming apart. reclaimEntity is the moment that
 * works -- before unlinkRecord, before ~T(), and ours to order.
 *
 * ~Entity() still makes the same call; removeTypedChild is a no-op once the RID
 * is gone, so neither path has to know about the other.
 */
    e->detachFromParent();
    /*
 * A CHILD LEAVING IS A SUBTREE CHANGE, and nothing was saying so.
 *
 * tagModifyImpl already marks for a tag going on or off, on the argument that
 * tags are the state surface and a transition on it makes every observer out
 * of date. A node being removed from the tree is the same claim with a larger
 * delta: what its parent would compose is no longer what it composed last
 * time. Nothing else covered it -- reparentChildrenTo, detachFromParent and
 * removeTypedChild are all pure bookkeeping, and none of the drawable leaf
 * types drop their own "active" tag on the way out -- so a compositor's
 * TakeObserved answered false and it re-blitted a raster still containing the
 * deleted node until something unrelated (a moving scene, an FPS label) woke
 * it for its own reasons.
 *
 * FROM THE PARENT, not from e: e is what changed, but e is also what is going
 * away, so the nearest claimant at or above the PARENT is who needs telling.
 * Origin stays e's RID -- MarkObserved excludes only the edge whose observer
 * is the origin, and that edge belongs to e, which is leaving anyway. A
 * self-observing parent is keyed on its OWN rid, so it hears this.
 *
 * AFTER detachFromParent, deliberately: an observer woken here and walking
 * immediately must not still find e among the children.
 *
 * Guarded on isDestructed because this path also runs under arena teardown,
 * where an ancestor may already have run ~Entity() -- the one context tag
 * modification never reaches.
 */
    // ONCE PER ENTITY, AND NOT UNDER A CASCADE. Every way an entity dies
    // reaches here more than once (the cascade's driver, then reclaimEntity,
    // each in its own image -- and the rest of this function is meant to run
    // in each, since a family list lives in the image that published it),
    // but the walk up the tree is one statement, and over a deep chain it was
    // most of a delete. Under a cascade the subtree's root told the tree
    // above (MemoryArena::deleteEntity), and every ancestor this would reach
    // up to it is dying with it.
    if (etcs_cascade_depth == 0 && e->markRetired())
        Entity::markStateChange(e->getParent(), e->getRID());
    // And leave every registry it was published into, keyed the way it was
    // admitted. This is what turns "the RID resolved" into "it is alive".
    etcs_supertype_fanin(e);
    return released;
}

inline void etcs_supertype_fanout(Entity* e)
{
    if (!e) return;
    ::std::vector<ETCS::Buffer> families;
    e->getInterfaceFamilies(families);
    if (families.empty()) return;
    // Built and joining the graph: the moment its record starts.
    if (e->getInterfacePointer(ETCS::Buffer("Environmental"))) e->markEnvironmental();

    auto& ridMap = ETCS::EventNode::getInstance().ridMap;
    const RID rid = e->getRID();
    for (const ETCS::Buffer& family : families)
    {
        auto it = ridMap.find(family);
        if (it == ridMap.end()) continue;   // a family this module does not publish
        // insert_iface, not insert: this list's T is a base subobject
        // (Pixels_*, Surface_*), so the pointer it must store is the
        // adjusted one ETCS_MAKE_INSTANCE registered -- getTrueType(),
        // which the plain insert slot uses, would be the wrong address.
        it->second.invoke_insert_iface(rid, e->getInterfacePointer(family));
    }
}

/*
 * A RID plus a family name in, a usable Base* out -- the uniform call
 * surface over a CRTP family. The list lookup finds the entity whoever
 * built it, and the interface pointer is the correctly-adjusted subobject
 * address that ETCS_MAKE_INSTANCE registered, so the caller can invoke the
 * family's contract without knowing the concrete type, which module made
 * it, or whether that type exposes the same operations as ETCS work
 * functions -- every implementor satisfies the C++ contract whether or not
 * it publishes one.
 *
 * Returns nullptr if the family is not published here, the RID is not in
 * it, or the entity somehow lacks the interface pointer.
 */
// Defined in DynamicLoader.h, which includes this header -- declared here and
// resolved at template instantiation, which happens in the module's own
// translation unit after every core header is in.
ETCS::EventNode* etcs_loader_event_node();

// Defined below; resolve_held is stated in terms of it.
template <typename Base> inline Base* resolve_in_family(const char* family, RID rid);

/*
 * HOW MANY LIFETIME HOLDS THIS THREAD IS INSIDE.
 *
 * Not for correctness -- the counts on the entities are that -- but so the one
 * rule a held region carries can be CHECKED. A hold makes the loader's
 * ordering thread wait; emitting an ordered event from inside one makes this
 * thread wait on the loader. Both at once is the deadlock, and it is the only
 * way to build one out of this mechanism.
 */
inline thread_local int lifetime_hold_depth = 0;

#define ETCS_ASSERT_NO_LIFETIME_HOLD(who)                                     \
    assert(ETCS::lifetime_hold_depth == 0 &&                                  \
           who ": emitted from inside a lifetime hold. The ordering thread "  \
           "this waits on may be inside the Delete that is waiting on the "   \
           "hold. Read what you need through the hold, drop it, then emit.")

/*
 * A HOLD ON ONE ENTITY'S LIFETIME. Either it exists, and the entity cannot be
 * freed while it does, or it does not, and the entity is already gone -- which
 * is the "check if already deleted" the caller wanted and the "hold until the
 * state is determined" in the same object, because they are the same question
 * asked at the same instant.
 *
 * Move-only. Copying one would be a second hold nothing raised.
 */
class LifetimeHold
{
public:
    LifetimeHold() = default;
    explicit LifetimeHold(Entity* e)
    {
        if (e && e->tryHold()) { held_ = e; ++lifetime_hold_depth; }
    }
    ~LifetimeHold() { release(); }

    LifetimeHold(LifetimeHold&& o) noexcept : held_(o.held_) { o.held_ = nullptr; }
    LifetimeHold& operator=(LifetimeHold&& o) noexcept
    {
        if (this != &o) { release(); held_ = o.held_; o.held_ = nullptr; }
        return *this;
    }
    LifetimeHold(const LifetimeHold&)            = delete;
    LifetimeHold& operator=(const LifetimeHold&) = delete;

    explicit operator bool() const { return held_ != nullptr; }

    // Drop it early, which is what a walk does before it emits anything.
    void release()
    {
        if (!held_) return;
        held_->releaseHold();
        held_ = nullptr;
        --lifetime_hold_depth;
    }

private:
    Entity* held_ = nullptr;
};

/*
 * A resolved interface pointer WITH the interval over which it stays valid.
 *
 * Falsy means the same thing a null resolve always meant -- not published, not
 * in the list, or gone -- with one case added that could not previously be
 * expressed: being deleted right now. Truthy means the entity cannot be freed
 * until this object dies, so the pointer is good for the whole of the scope
 * that holds it rather than for the instant it was handed over.
 */
template <typename Base>
class Held
{
public:
    Held() = default;
    Held(Base* p, LifetimeHold&& h) : ptr_(p), hold_(::std::move(h)) {}

    explicit operator bool() const { return ptr_ != nullptr; }
    Base* operator->() const { return ptr_; }
    Base& operator*()  const { return *ptr_; }
    Base* get()        const { return ptr_; }

    // For the moments a walk has to emit: finish with the pointer, drop the
    // hold, then fire. See ETCS_ASSERT_NO_LIFETIME_HOLD.
    void release() { hold_.release(); ptr_ = nullptr; }

private:
    Base*        ptr_ = nullptr;
    LifetimeHold hold_;
};

/*
 * ═══ RUNTIME HASH -- definitions ═════════════════════════════════════════
 *
 * Below LifetimeHold, because the walk holds each child while it recurses:
 * getTypedChild answers a pointer, and a Delete racing the walk could reclaim
 * it between the answer and the read. A child that refuses the hold is
 * retiring; it is skipped, and the retire funnel has already bumped this
 * node's epoch, so the value computed without it is not believed past the
 * next pull.
 *
 * NOTHING IN THE WALK EMITS AN ORDERED EVENT (ETCS_ASSERT_NO_LIFETIME_HOLD).
 * A divergence is marked through markStateChange, which sets dirty edges and
 * epochs -- atomics, not events.
 */
struct Entity::HashAudit
{
    size_t   nodes      = 0;   // entities visited
    size_t   diverged   = 0;   // current caches that did not match their state
    size_t   skipped    = 0;   // children retiring during the walk, not hashed
    uint64_t top_hash   = 0;   // the top's own identity hash, as the walk computed it
    unsigned char root[32] = {};   // the top's identity digest (identityDigest), as the walk computed it
};

namespace etcs_hash_detail
{
    // One length-prefixed, kind-tagged field. Length first, so "ab"+"c" and
    // "a"+"bc" are different inputs -- concatenating bare strings was the
    // first version's collision, and it needed no attacker to find.
    inline void put(::std::string& out, unsigned char kind, const char* bytes, size_t n)
    {
        out.push_back(static_cast<char>(kind));
        const uint32_t len = static_cast<uint32_t>(n);
        out.append(reinterpret_cast<const char*>(&len), sizeof(len));
        out.append(bytes, n);
    }
    inline void put_u64(::std::string& out, uint64_t v)
    {
        out.append(reinterpret_cast<const char*>(&v), sizeof(v));
    }
    // getTypedChildren answers grouped by tag, in first-attachment order --
    // that order is state (a wrap chain applies in it) and is kept. Within a
    // group, ascending RID: a WALK order only, for the identity walk, which
    // composes each tag's children as a multiset (finish sorts them by hash),
    // so no RID reaches its number. A walk whose order is part of what it
    // produces walks in order_canonical instead.
    inline void order_children(::std::vector<Entity::ChildRef>& kids)
    {
        // A group is one tag: the same key, so the same pointer.
        auto lo = kids.begin();
        while (lo != kids.end())
        {
            auto hi = lo + 1;
            while (hi != kids.end() && hi->first == lo->first) ++hi;
            ::std::sort(lo, hi, [](const Entity::ChildRef& a, const Entity::ChildRef& b) { return a.second < b.second; });
            lo = hi;
        }
    }
    /*
     * THE CANONICAL ORDER of a node's children -- the one CausalHash walks
     * (P54): tag groups in first-attachment order; within a tag, by identity
     * hash, so a distinguishable child stands by what it is; between twins,
     * the order they were attached (getTypedChildren's arrival order, kept by
     * a stable sort) -- creation order as the last key, and only there. No
     * RID decides anything, so the same state made at other RIDs walks the
     * same. Every walk whose order is part of its output walks in it: the
     * values in the state hash (subtreeValueHash), a frozen read
     * (etcs_freeze), a store's record order (Persistence).
     */
    inline void order_canonical(const Entity* parent, ::std::vector<Entity::ChildRef>& kids)
    {
        // Sorted as indices; a group is one tag (one key, one pointer, kept
        // together in first-attachment order by getTypedChildRefs).
        const size_t n = kids.size();
        if (n < 2) return;
        ::std::vector<uint32_t> group(n), idx(n);
        ::std::vector<uint64_t> id(n);
        uint32_t g = 0;
        for (size_t i = 0; i < n; ++i)
        {
            if (i && kids[i].first != kids[i - 1].first) ++g;
            group[i] = g;
            idx[i] = static_cast<uint32_t>(i);
            Entity* c = parent->getTypedChild(*kids[i].first, kids[i].second);
            LifetimeHold hold(c);
            id[i] = hold ? c->identityHash() : 0;
        }
        ::std::stable_sort(idx.begin(), idx.end(), [&](uint32_t a, uint32_t b) {
            return group[a] != group[b] ? group[a] < group[b] : id[a] < id[b]; });
        ::std::vector<Entity::ChildRef> out;
        out.reserve(n);
        for (uint32_t i : idx) out.push_back(kids[i]);
        kids.swap(out);
    }
}

inline uint64_t Entity::valueHashOf(const ::std::vector<::std::pair<::std::string, ::std::string>>& kv)
{
    ::std::string in;
    for (auto& [k, v] : kv)
    {
        etcs_hash_detail::put(in, 'V', k.data(), k.size());
        etcs_hash_detail::put(in, 'v', v.data(), v.size());
    }
    return XXH3_64bits(in.data(), in.size());
}

inline uint64_t Entity::valueHash() const
{
    ::std::vector<::std::pair<::std::string, ::std::string>> kv;
    values(kv);
    return valueHashOf(kv);
}

inline uint64_t Entity::subtreeValueHashOf(const ::std::vector<uint64_t>& per_node)
{
    ::std::string in;
    for (uint64_t h : per_node) etcs_hash_detail::put_u64(in, h);
    return XXH3_64bits(in.data(), in.size());
}

inline uint64_t Entity::surfaceHash() const
{
    /*
     * NO RIDS. A RID is where and when an entity was made -- the order types
     * happened to be created in -- and a scene rebuilt in another order is the
     * same scene with other RIDs. Hashed, it would make this one more RID: two
     * equal states would disagree, and a restore could never check itself
     * (ontology/Environmental.h). So a relation is its key and the type it
     * points at, and a dispatch tag carries the compile-time hash of the code
     * behind it (ModuleBundle::hash, over its actions' source regions) -- the
     * most specific type's own identity, which a rebuilt entity has too.
     *
     * NOT THE IN-FLIGHT SCOPES. A call in progress flags its receiver
     * (ScopeTag::kPrefix); that is the motion of the runtime, not its state,
     * and a hash taken mid-call must equal one taken after.
     */
    // From the published surface, and kept on it: the surface moves only by
    // publishing a new view, so a view's hash is computed once, by the first
    // reader that asks (two racing readers store the same number).
    ETCS::ReadSection rs;
    const SurfaceView* v = surfaceView();
    if (!v) return XXH3_64bits("\x00", 1);
    if (const uint64_t h = v->hash.load(::std::memory_order_relaxed)) return h;
    ::std::vector<::std::string> markers, dispatch, relations, flags;
    for (uint32_t i = 0; i < v->ntags; ++i)
    {
        const ::std::string key = v->str(v->tkeys()[i]);
        const TagEntry& entry = v->tentry()[i];
        if (entry.child)        relations.push_back(key + "=" + v->str(v->trels()[i]));
        else if (entry.bundle)  { ::std::string d = key;
                                  etcs_hash_detail::put_u64(d, entry.bundle->hash);
                                  dispatch.push_back(::std::move(d)); }
        else                    markers.push_back(key);
    }
    const ::std::string scope = ETCS::ScopeTag::kPrefix;
    for (uint32_t i = 0; i < v->nflags; ++i)
    {
        ::std::string f = v->str(v->flags()[i]);
        if (f.compare(0, scope.size(), scope) == 0) continue;
        flags.push_back(::std::move(f));
    }
    ::std::sort(markers.begin(),   markers.end());
    ::std::sort(dispatch.begin(),  dispatch.end());
    ::std::sort(relations.begin(), relations.end());
    ::std::sort(flags.begin(),     flags.end());

    ::std::string in;
    in.push_back('\x00');                               // a surface, not a node
    for (auto const& m : markers)   etcs_hash_detail::put(in, 'M', m.data(), m.size());
    for (auto const& d : dispatch)  etcs_hash_detail::put(in, 'D', d.data(), d.size());
    for (auto const& r : relations) etcs_hash_detail::put(in, 'R', r.data(), r.size());
    for (auto const& f : flags)     etcs_hash_detail::put(in, 'F', f.data(), f.size());
    const uint64_t h = XXH3_64bits(in.data(), in.size());
    v->hash.store(h, ::std::memory_order_relaxed);
    return h;
}

/*
 * ONE FRAME PER LEVEL, ON THE HEAP, NOT THE STACK. The recompute is a
 * post-order walk -- a node's input is its surface and its children's
 * hashes -- and written as a call per child it was a C++ frame per level
 * of the tree, with the strings and vectors below in each. A tree is as
 * deep as somebody made it (depth_ and its warnings, addTagTrampoline), so
 * the levels live in this vector and the walk is a loop; the stack cost of
 * a pull is one frame whatever the depth. The order of reads and stamps is
 * the recursive one's exactly: a child's epoch is read BEFORE its subtree
 * is hashed and stamped after, and a child whose cache is current is taken
 * from the cache without descending (the lazy pull, getHash).
 */
struct EntityHashFrame
{
    const Entity*  node = nullptr;
    const ETCS::Buffer* tag = nullptr;  // under which the parent composes it (its key in the parent)
    RID            rid  = 0;
    uint32_t       epoch = 0;           // read before, stamped after
    bool           was_current = false; // audit: what the cache claimed
    uint64_t       was = 0;
    LifetimeHold   hold;                // the parent's hold on this child, for the whole subtree
    ::std::vector<Entity::ChildRef>                         kids;
    size_t                                                  next = 0;
    ::std::vector<::std::pair<const ETCS::Buffer*, uint64_t>> composed;   // (tag, hash): a group is one tag
};

inline uint64_t Entity::computeNodeHash(HashAudit* audit, unsigned char* digest) const
{
    // Finish one level: compose the children's hashes into the node's input
    // and take the hash the level rule says (below), filling `d` with the
    // SHA-256 when asked.
    auto finish = [](EntityHashFrame& f, unsigned char* d) -> uint64_t
    {
        ::std::string in;
        in.push_back('\x01');                               // a node
        etcs_hash_detail::put_u64(in, f.node->surfaceHash());
        for (auto lo = f.composed.begin(); lo != f.composed.end(); )
        {
            auto hi = lo + 1;
            while (hi != f.composed.end() && hi->first == lo->first) ++hi;
            ::std::sort(lo, hi);
            lo = hi;
        }
        for (auto const& [tag, h] : f.composed)
        {
            etcs_hash_detail::put(in, 'C', tag->buf, tag->written);   // the tag's bytes, as toString() gives them
            etcs_hash_detail::put_u64(in, h);
        }
        /*
         * THE LEVEL RULE. A child answers XXH3 and its parent composes over
         * that. A parentless entity has no parent to compose over it -- what
         * composes over it is a module's root, which is a global-scope
         * boundary -- so its node hash is the SHA-256 of the same input, and
         * the 64-bit view is that digest's first word. One input, two
         * functions, chosen by where the node stands; nothing above it has
         * to ask which.
         */
        const bool global = f.node->isGlobalScope();
        if (d || global)
        {
            unsigned char dd[32];
            picohash_ctx_t ctx;
            picohash_init_sha256(&ctx);
            picohash_update(&ctx, in.data(), in.size());
            picohash_final(&ctx, dd);
            if (d) ::std::memcpy(d, dd, 32);
            if (global)
            {
                uint64_t first = 0;
                ::std::memcpy(&first, dd, sizeof(first));
                return first;
            }
        }
        return XXH3_64bits(in.data(), in.size());
    };

    // Children by tag in first-attachment order -- that order is state (a
    // wrap chain applies in it) -- and within a tag a MULTISET of hashes:
    // ordered by hash, never by RID, so the same children made at other
    // RIDs hash the same (surfaceHash).
    auto open = [](EntityHashFrame& f)
    {
        f.node->getTypedChildRefs(f.kids);
        etcs_hash_detail::order_children(f.kids);
    };

    ::std::vector<EntityHashFrame> frames;
    frames.reserve(16);
    frames.emplace_back();
    frames.back().node = this;
    open(frames.back());
    if (audit) ++audit->nodes;

    for (;;)
    {
        EntityHashFrame& f = frames.back();
        if (f.next < f.kids.size())
        {
            const auto [tag, rid] = f.kids[f.next++];
            Entity* child = f.node->getTypedChild(*tag, rid);
            LifetimeHold hold(child);
            if (!hold) { if (audit) ++audit->skipped; continue; }

            // The lazy pull: a current cache is the child's answer, and its
            // subtree is not walked.
            if (!audit && child->hashCurrent())
            {
                f.composed.emplace_back(tag, child->hashCached());
                continue;
            }
            // Down a level. `f` may move when the vector grows; nothing
            // below reads it again before the next iteration re-takes back().
            EntityHashFrame c;
            c.node        = child;
            c.tag         = tag;
            c.rid         = rid;
            c.epoch       = child->hashEpoch();
            c.was_current = audit ? child->hashCurrent() : false;
            c.was         = audit ? child->hashCached()  : 0;
            c.hold        = ::std::move(hold);
            open(c);
            frames.push_back(::std::move(c));
            if (audit) ++audit->nodes;
            continue;
        }

        // Every child composed: this level's hash.
        if (frames.size() == 1) return finish(f, digest);

        unsigned char cd[32];
        const uint64_t h = finish(f, audit ? cd : nullptr);
        if (audit && f.was_current && f.was != h)
        {
            /*
             * The cache said current and the state says otherwise: something
             * moved this subtree without passing a funnel. Reported, and
             * marked so every observer above hears it through the ordinary
             * wire -- an audit finding a hole is itself a transition.
             *
             * EVERY CACHE ON THE PATH ABOVE THE HOLE REPORTS TOO, because each
             * was computed from the lie below it. So one unrecorded write
             * reads as a chain of divergences from the top down to one node,
             * and the DEEPEST of them is where it happened; the rest are its
             * consequences. The chain is the trace.
             *
             * The mark bumps this node's epoch after `epoch` was read, so the
             * stamp below leaves a diverged node stale: its next pull
             * recomputes once more, cheaply, from the state just verified.
             */
            ++audit->diverged;
            ETCS_LOG("Hash", "DIVERGENCE at RID:" << f.rid << " (" << *f.tag
                     << "): cached 0x" << ::std::hex << f.was << " but the state hashes to 0x"
                     << h << ::std::dec << " -- a change that never went through a funnel.");
            markStateChange(const_cast<Entity*>(f.node), f.rid);
        }
        // What the child's own getHash would have stamped: the epoch read
        // before its subtree was hashed. A child is never global, so its
        // digest is kept only by an audit.
        f.node->stampHash(h, f.epoch, audit ? cd : nullptr);
        const ETCS::Buffer* const tagp = f.tag;
        frames.pop_back();
        frames.back().composed.emplace_back(tagp, h);
    }
}

inline uint64_t Entity::identityHash() const
{
    const uint32_t epoch = hash_epoch_.load(::std::memory_order_acquire);
    if (hash_valid_epoch_.load(::std::memory_order_acquire) == epoch)
        return hash_cached_.load(::std::memory_order_acquire);
    // The digest is computed alongside only where it is the node's own hash;
    // a child's digest is an audit's question, answered on demand.
    unsigned char d[32];
    const bool global = isGlobalScope();
    const uint64_t h = computeNodeHash(nullptr, global ? d : nullptr);
    stampHash(h, epoch, global ? d : nullptr);
    return h;
}

inline void Entity::identityDigest(unsigned char out[32]) const
{
    if (isGlobalScope())
    {
        for (;;)
        {
            const uint32_t epoch = hash_epoch_.load(::std::memory_order_acquire);
            if (hash_valid_epoch_.load(::std::memory_order_acquire) != epoch)
            { (void)identityHash(); continue; }     // fills the digest, then re-read
            ::std::memcpy(out, hash_digest_, 32);
            // Same epoch after the copy: the copy was of one stamp, not two.
            if (hash_valid_epoch_.load(::std::memory_order_acquire) == epoch
             && hash_epoch_.load(::std::memory_order_acquire) == epoch) return;
        }
    }
    // A child: not cached, because nothing composes over a child's digest --
    // it is asked for by an audit of a subtree and answered from the input.
    (void)computeNodeHash(nullptr, out);
}

inline uint64_t Entity::subtreeValueHash() const
{
    // The canonical walk (order_canonical): which value comes first is part
    // of the number, so no RID may decide it. One frame per level on this
    // vector, each child held for the visit as the identity walk holds it.
    struct Frame { const Entity* node = nullptr; ::std::vector<ChildRef> kids; size_t next = 0; LifetimeHold hold; };
    ::std::vector<Frame> stack;
    ::std::vector<uint64_t> per_node;
    auto open = [&per_node](const Entity* n, LifetimeHold&& hold) {
        Frame f; f.node = n; f.hold = ::std::move(hold);
        per_node.push_back(n->valueHash());
        n->getTypedChildRefs(f.kids);
        etcs_hash_detail::order_canonical(n, f.kids);
        return f;
    };
    stack.push_back(open(this, LifetimeHold()));
    while (!stack.empty())
    {
        Frame& f = stack.back();
        if (f.next < f.kids.size())
        {
            const auto [tag, rid] = f.kids[f.next++];
            Entity* child = f.node->getTypedChild(*tag, rid);
            LifetimeHold hold(child);
            if (!hold) continue;
            stack.push_back(open(child, ::std::move(hold)));
            continue;
        }
        stack.pop_back();
    }
    return subtreeValueHashOf(per_node);
}

inline void Entity::stateDigestWith(uint64_t subtree_values, unsigned char out[32]) const
{
    // The identity half's digest, then the values: one input, SHA-256.
    unsigned char id[32];
    identityDigest(id);
    ::std::string in;
    in.push_back('\x02');                               // a state: identity and values
    in.append(reinterpret_cast<const char*>(id), 32);
    etcs_hash_detail::put_u64(in, subtree_values);
    picohash_ctx_t ctx;
    picohash_init_sha256(&ctx);
    picohash_update(&ctx, in.data(), in.size());
    picohash_final(&ctx, out);
}

inline uint64_t Entity::stateHashWith(uint64_t subtree_values) const
{
    if (isGlobalScope())
    {
        unsigned char d[32];
        stateDigestWith(subtree_values, d);
        uint64_t first = 0;
        ::std::memcpy(&first, d, sizeof(first));
        return first;
    }
    ::std::string in;
    in.push_back('\x02');
    etcs_hash_detail::put_u64(in, identityHash());
    etcs_hash_detail::put_u64(in, subtree_values);
    return XXH3_64bits(in.data(), in.size());
}

inline void Entity::getDigest(unsigned char out[32]) const { stateDigestWith(subtreeValueHash(), out); }
inline uint64_t Entity::getHash() const { return stateHashWith(subtreeValueHash()); }

inline uint32_t Entity::siblingIndex() const
{
    const Entity* p = getParent();
    if (!p || p->isDestructed()) return 0;
    TwinIndex* t = p->twins_.load(::std::memory_order_acquire);
    if (!t)
    {
        TwinIndex* fresh = new TwinIndex();
        if (p->twins_.compare_exchange_strong(t, fresh, ::std::memory_order_acq_rel)) t = fresh;
        else delete fresh;   // another made it first; `t` is theirs
    }
    ::std::lock_guard<::std::mutex> lock(t->mu);
    const uint32_t epoch = p->hashEpoch();
    if (t->epoch != epoch)
    {
        // Tag groups in first-attachment order, attach order within
        // (getTypedChildren): count each (tag, identity) as it comes.
        ::std::vector<ChildRef> kids;
        p->getTypedChildRefs(kids);
        ::std::map<::std::pair<const ETCS::Buffer*, uint64_t>, uint32_t> seen;   // a tag is its key's address
        t->index.clear();
        for (auto const& [tag, rid] : kids)
        {
            Entity* c = p->getTypedChild(*tag, rid);
            LifetimeHold hold(c);
            if (!hold) continue;
            t->index[rid] = seen[{ tag, c->identityHash() }]++;
        }
        t->epoch = epoch;   // read before the walk: a change during it makes the next ask walk again
    }
    auto it = t->index.find(parent_rid_);
    return it == t->index.end() ? 0 : it->second;
}

/*
 * THE AUDIT. Recomputes every node under `top` from its state, ignoring every
 * cache on the way down, and reports the caches that were wrong. `root` is
 * the top's digest as the walk computed it: for a parentless top that IS its
 * node hash in full; for a child it is the SHA-256 over the same input its
 * XXH3 was taken from, so a subtree can be audited and quoted on its own.
 *
 * `top` is whatever the caller names: a Shell, a Thread, one node. The whole
 * active tree costs the whole active tree; that is what an audit is. Leaves
 * every cache under `top` current, so the incremental pulls that follow
 * start from a verified state.
 */
inline Entity::HashAudit etcs_root_hash(Entity* top)
{
    Entity::HashAudit a;
    if (!top) return a;
    LifetimeHold hold(top);
    if (!hold) return a;

    // The top's own epoch, read before, stamped after -- the same discipline
    // getHash keeps, at the one level computeNodeHash does not stamp itself.
    const uint32_t epoch       = top->hashEpoch();
    const bool     was_current = top->hashCurrent();
    const uint64_t was         = top->hashCached();
    a.top_hash = top->computeNodeHash(&a, a.root);
    if (was_current && was != a.top_hash)
    {
        ++a.diverged;
        ETCS_LOG("Hash", "DIVERGENCE at the top, RID:" << top->getRID()
                 << ": cached 0x" << ::std::hex << was << " but the state hashes to 0x"
                 << a.top_hash << ::std::dec << ".");
        Entity::markStateChange(top, top->getRID());
    }
    top->stampHash(a.top_hash, epoch, top->isGlobalScope() ? a.root : nullptr);
    return a;
}

/*
 * ═══ THE ROOT ABOVE EVERY BRANCH ═════════════════════════════════════════
 *
 * A parentless entity is the top of what a script named, and nothing in the
 * tree composes over it. What does is the REGISTRY: every entity a module
 * makes is in that module's lists (ridMap; mirrored into the loader's
 * ridMirror by module), so "the module's state" is the set of parentless
 * entities its lists hold, and "the process's state" is that over every
 * module. Both are SHA-256, because both are global-scope boundaries: the
 * chain from any leaf is XXH3 up to its branch top, and cryptographic from
 * there to the one root.
 *
 * ORDER IS THE IDENTITY, not the walk. The lists are hash maps, so the
 * entities are taken in ascending RID -- deterministic across runs, since
 * RIDs are -- and a module's digest is the same whichever image computed it,
 * loader or module, because both see the same lists. Modules compose in
 * name order for the same reason.
 *
 * `rows` are every list that might hold one of the module's entities. Family
 * aggregates and concrete-tag lists overlap (one entity, several rows), which
 * is why RIDs are collected into a set first: an entity counts once however
 * many names it answers to. Each is held for the length of its pull.
 */
/*
 * ═══ REPLAY CAPTURE ══════════════════════════════════════════════════════
 *
 * The ETCS lines that rebuild an Environmental entity (ontology/
 * Environmental.h) as it is now, from the actions recorded against it
 * (core/Provenance.h) -- the same script whether it is replayed here, from
 * this runtime's own store, or on the far side of a MirrorBuffer to build a
 * reflection.
 *
 * WHAT IS KEPT. For every key still there, the LAST action that put it on (a
 * value set again replaces the set before; etcs_replay_compose); then every
 * later action that took off something a kept action put on -- or replaying
 * the first would bring it back. In the order they ran.
 * Nothing else: an action whose every effect was later undone is history the
 * surface no longer shows, and the record drops it here too (KeepActions).
 *
 * NAMES, NOT RIDS. The entity is `name` (the caller binds it); a child made
 * by a script line is named here, from its type and the order it was made in,
 * when the line that makes it is written; @names in a payload become those
 * names. A RID is never written. What cannot be named -- an action on
 * something outside what is being rebuilt, a child made in C++ that a later
 * line addresses, a change made outside any action -- is a warning, and the
 * caller's hash check after replay is what says whether it mattered.
 *
 * REGION. The entity, and the plain entities under it, down to (not into) the
 * next Environmental ones -- those carry their own record, captured after
 * their parent's, once the line that makes them has named them.
 */
struct ReplayCapture
{
    ::std::string                                 script;
    ::std::vector<::std::pair<::std::string, Entity*>> environmental;   // in rebuild order
    ::std::vector<::std::pair<size_t, size_t>>    spans;   // each one's own lines in `script`
    ::std::vector<::std::string>                  warnings;
};

namespace etcs_replay_detail
{
    inline ::std::string ident(const ::std::string& s)
    {
        ::std::string o;
        for (char c : s) o += (::std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
        return o;
    }
    // Rewrites @old-name tokens whose RID is known into @new-name.
    inline ::std::string rename_refs(const ::std::string& payload,
                                     const ::std::vector<::std::pair<::std::string, RID>>& refs,
                                     const ::std::map<RID, ::std::string>& names, bool& unresolved)
    {
        ::std::string out;
        for (size_t i = 0; i < payload.size(); )
        {
            if (payload[i] != '@') { out += payload[i++]; continue; }
            size_t end = i + 1;
            while (end < payload.size()
                   && (::std::isalnum(static_cast<unsigned char>(payload[end])) || payload[end] == '_')) ++end;
            const ::std::string tok = payload.substr(i + 1, end - i - 1);
            ::std::string repl = payload.substr(i, end - i);
            for (auto const& [n, rid] : refs)
                if (n == tok)
                {
                    auto it = names.find(rid);
                    if (it != names.end()) repl = "@" + it->second; else unresolved = true;
                    break;
                }
            out += repl;
            i = end;
        }
        return out;
    }
}

/*
 * IN TWO HALVES, so a frozen read holds the graph only for the reading:
 * etcs_replay_gather takes what the capture needs off the live graph (the
 * region's live keys and parents, each record, the Environmental entities
 * below), and etcs_replay_compose writes the script from that alone, with
 * nothing held -- then trims each record to what it kept (KeepActions, up to
 * the record the gather saw, so a line recorded since is untouched).
 */
struct ReplayGather
{
    Entity*                     e = nullptr;     // identity only (ReplayCapture::environmental)
    RID                         rid = 0;
    ::std::string               tag;             // its source tag, for a warning
    IWireEnvironmental*         wire = nullptr;
    ::std::set<::std::string>   live;
    ::std::map<RID, RID>        parent_of;       // a child in the region -> its parent
    ::std::vector<ActionRecord> log;
    uint64_t                    upto = 0;
    ::std::vector<ReplayGather> below;           // the Environmental ones under it
};

inline void etcs_replay_gather(Entity* e, ReplayGather& g)
{
    g.e = e;
    g.wire = e ? e->environmentalWire() : nullptr;
    if (!g.wire) return;
    g.rid = e->getRID();
    g.tag = e->getSourceTag().toString();
    // The region and what is live in it.
    ::std::vector<Entity*> region{ e };
    for (size_t i = 0; i < region.size(); ++i)
    {
        Entity* x = region[i];
        ::std::vector<::std::string> fl;
        x->stateFlags(fl);
        for (auto& f : fl) g.live.insert(Entity::flagKey(x, f));
        ::std::vector<Entity::ChildRef> kids;
        x->getTypedChildRefs(kids);
        for (auto& [tag, rid] : kids)
        {
            Entity* c = x->getTypedChild(*tag, rid);
            if (!c) continue;
            g.live.insert(Entity::childKey(rid));
            g.parent_of[rid] = x->getRID();
            if (c->isEnvironmental()) { g.below.emplace_back(); etcs_replay_gather(c, g.below.back()); }
            else                      region.push_back(c);
        }
    }
    g.log  = g.wire->ActionLog();
    g.upto = g.log.empty() ? 0 : g.log.back().seq;
}

inline void etcs_replay_compose(ReplayGather& g, const ::std::string& name,
                                ::std::map<RID, ::std::string>& names, ReplayCapture& out,
                                uint64_t born = 0)
{
    if (!g.wire) return;
    names[g.rid] = name;
    out.environmental.emplace_back(name, g.e);
    const size_t at = out.environmental.size() - 1, begin = out.script.size();
    out.spans.emplace_back(begin, begin);

    // What to keep: see the banner.
    // `born`: the action that made this entity. Whatever else it did to it is
    // its making -- the parent's line does it again -- not its own record.
    ::std::vector<ActionRecord>& log = g.log;
    if (born) log.erase(::std::remove_if(log.begin(), log.end(),
                                         [born](const ActionRecord& r) { return r.frame == born; }),
                        log.end());
    ::std::map<RID, uint64_t> made_in;   // a child -> the action that made it
    for (auto& r : log)
        for (auto& k : r.created)
            if (k.compare(0, 2, "c:") == 0) made_in[::std::strtoull(k.c_str() + 2, nullptr, 10)] = r.frame;
    /*
     * THE LAST SETTER WINS. A key still live is kept by the LAST action that
     * put it on: a value set again replaces the one before (the funnel records
     * each set), and a flag put on, taken off and put on again is the last put.
     * Every earlier one is superseded -- kept only for another key it alone
     * still holds.
     */
    // Live: on the surface now. A place key (a move: Entity::placeKey) is
    // live while its child is in the region, wherever it sits -- asked of
    // parent_of here rather than added to `live` for every child at gather.
    auto live = [&g](const ::std::string& k) {
        if (k.compare(0, 2, "p:") == 0) return g.parent_of.count(::std::strtoull(k.c_str() + 2, nullptr, 10)) != 0;
        return g.live.count(k) != 0;
    };
    ::std::map<::std::string, size_t> last;
    for (size_t i = 0; i < log.size(); ++i)
        for (auto& k : log[i].created) if (live(k)) last[k] = i;
    ::std::vector<bool> keep(log.size(), false);
    for (auto& [k, i] : last) keep[i] = true;
    // Then every later action that took off something a kept action put on --
    // or replaying the first would bring it back. A removal only ever answers
    // an EARLIER put, so one forward pass is the fixed point.
    ::std::set<::std::string> put_by_kept;
    for (size_t j = 0; j < log.size(); ++j)
    {
        if (!keep[j])
            for (auto& rk : log[j].removed)
                if (put_by_kept.count(rk)) { keep[j] = true; break; }
        if (keep[j]) for (auto& k : log[j].created) put_by_kept.insert(k);
    }

    ::std::map<::std::string, int> made;   // per type, for the names children get
    ::std::vector<uint64_t> kept;
    for (size_t i = 0; i < log.size(); ++i)
    {
        if (!keep[i]) continue;
        const ActionRecord& r = log[i];
        kept.push_back(r.seq);
        if (!r.frame)
        {
            out.warnings.push_back(name + ": a change made outside any action cannot be replayed");
            continue;
        }
        auto recv = names.find(r.line.receiver);
        if (recv == names.end())
        {
            out.warnings.push_back(name + ": '" + r.line.verb + "' ran on something this record does not rebuild");
            continue;
        }
        if (r.line.verb == "spawn")
        {
            // One line makes one child: the one under the receiver. Anything
            // else the line created, the child's own making makes again.
            RID child = 0;
            for (auto& k : r.created)
            {
                if (k.compare(0, 2, "c:") != 0) continue;
                const RID c = ::std::strtoull(k.c_str() + 2, nullptr, 10);
                auto p = g.parent_of.find(c);
                if (!child || (p != g.parent_of.end() && p->second == r.line.receiver)) child = c;
            }
            if (!child) continue;
            const ::std::string tag = r.line.payload.substr(r.line.payload.rfind(':') + 1);
            const ::std::string cname = name + "_" + etcs_replay_detail::ident(tag) + ::std::to_string(++made[tag]);
            names[child] = cname;
            out.script += recv->second + ".spawn(" + r.line.payload + " " + cname + ")\n";
            continue;
        }
        if (r.line.payload.find('\n') != ::std::string::npos)
        {
            out.warnings.push_back(name + ": '" + r.line.verb + "' took a payload no line can hold");
            continue;
        }
        bool unresolved = false;
        const ::std::string payload =
            etcs_replay_detail::rename_refs(r.line.payload, r.line.refs, names, unresolved);
        if (unresolved)
            out.warnings.push_back(name + ": '" + r.line.verb + "' names something this record does not rebuild");
        ::std::string line = recv->second + "." + r.line.verb + "(" + payload + ")";
        if (r.line.stream_to)
        {
            auto to = names.find(r.line.stream_to);
            if (to == names.end())
            {
                out.warnings.push_back(name + ": a stream into something this record does not rebuild");
                continue;
            }
            line += " -> " + to->second + "." + r.line.stream_verb + "()";
        }
        out.script += line + "\n";
    }
    g.wire->KeepActions(kept, g.upto);
    out.spans[at].second = out.script.size();

    for (ReplayGather& c : g.below)
    {
        auto it = names.find(c.rid);
        if (it == names.end())
        {
            out.warnings.push_back(name + ": a " + c.tag
                                   + " under it was not made by a script line and cannot be named");
            continue;
        }
        auto m = made_in.find(c.rid);
        etcs_replay_compose(c, it->second, names, out, m == made_in.end() ? 0 : m->second);
    }
}

inline void etcs_replay_capture(Entity* e, const ::std::string& name,
                                ::std::map<RID, ::std::string>& names, ReplayCapture& out,
                                uint64_t born = 0)
{
    ReplayGather g;
    etcs_replay_gather(e, g);
    etcs_replay_compose(g, name, names, out, born);
}

inline void etcs_module_root_hash(const ::std::vector<const RIDListHandle*>& rows,
                                  unsigned char out[32], size_t* entities = nullptr)
{
    ::std::set<RID> rids;
    ::std::vector<RID> found;
    for (const RIDListHandle* row : rows)
    {
        found.clear();
        row->invoke_collect_rids(found);
        rids.insert(found.begin(), found.end());
    }

    // The roots' digests as a multiset, sorted -- not keyed by RID, for the
    // reason surfaceHash gives.
    ::std::vector<::std::array<unsigned char, 32>> digests;
    for (RID rid : rids)
    {
        Entity* e = nullptr;
        for (const RIDListHandle* row : rows)
            if ((e = row->invoke_get(rid))) break;
        if (!e || !e->isGlobalScope()) continue;      // children are under their branch
        LifetimeHold hold(e);
        if (!hold) continue;                           // retiring: gone from the next pull
        ::std::array<unsigned char, 32> d;
        e->getDigest(d.data());
        digests.push_back(d);
    }
    ::std::sort(digests.begin(), digests.end());
    picohash_ctx_t ctx;
    picohash_init_sha256(&ctx);
    const unsigned char kind = 0x03;
    picohash_update(&ctx, &kind, 1);
    for (auto const& d : digests) picohash_update(&ctx, d.data(), 32);
    const size_t n = digests.size();
    picohash_final(&ctx, out);
    if (entities) *entities = n;
}

/*
 * The one root. From a MODULE this is its own image's lists, published under
 * ETCS_MODULE_NAME. From the LOADER it is every module's rows and NOT its
 * own: the loader is the true outside of the system -- the thing that
 * observes the chain, carries the signature and will carry the debugger --
 * and the observer is not part of the observed. Natively a module's rows are
 * the mirror rows it published; in a collapsed image (the browser) every
 * module's rows sit in the loader's own map, so they are grouped by the type
 * owner index instead, and a row no module owns (the loader's own family
 * aggregates) is left out. Both images therefore digest the same modules
 * over the same lists, which is what lets a root be compared across an
 * address.
 */
inline void etcs_global_root_hash(ETCS::EventNode* owner, unsigned char out[32],
                                  size_t* modules = nullptr, size_t* entities = nullptr)
{
    ::std::map<ETCS::Buffer, ::std::vector<const RIDListHandle*>> by_module;
    if (owner)
    {
#ifdef ETCS_LOADER
        for (auto& bucket : owner->ridMirror)
            for (auto& row : bucket.second)
                by_module[row.module].push_back(&row.handle);
        if (owner->ridMirror.empty())
        {
            for (auto& entry : owner->ridMap)
            {
                const ::std::string* who = owner->stream.typeOwner(entry.first.toString());
                if (!who) continue;                            // nobody's: the outside
                by_module[ETCS::Buffer(who->c_str())].push_back(&entry.second);
            }
        }
#else
        auto& own = by_module[ETCS::Buffer(ETCS_MODULE_NAME)];
        for (auto& entry : owner->ridMap) own.push_back(&entry.second);
#endif
    }

    picohash_ctx_t ctx;
    picohash_init_sha256(&ctx);
    const unsigned char kind = 0x04;
    picohash_update(&ctx, &kind, 1);
    size_t total = 0;
    for (auto const& [name, rows] : by_module)
    {
        size_t n = 0;
        unsigned char d[32];
        etcs_module_root_hash(rows, d, &n);
        if (n == 0) continue;                          // a module holding nothing says nothing
        const uint32_t len = static_cast<uint32_t>(name.written);
        picohash_update(&ctx, &len, sizeof(len));
        picohash_update(&ctx, name.buf, name.written);
        picohash_update(&ctx, d, 32);
        total += n;
        if (modules) ++*modules;
    }
    picohash_final(&ctx, out);
    if (entities) *entities = total;
}

/*
 * resolve_in_family, plus the interval. THE FORM TO USE whenever the pointer
 * outlives the line that got it -- a tree walk, a blit, anything that calls
 * through it more than once.
 *
 * The bare resolve below stays, and is still right where the pointer is
 * consumed immediately and entirely within the caller's own frame. This one is
 * for the rest, and the difference is not a style preference: without the hold
 * the answer is true at the instant it is given and about nothing after that.
 */
template <typename Base>
inline Held<Base> resolve_held(const char* family, RID rid)
{
    Base* p = resolve_in_family<Base>(family, rid);
    if (!p) return {};
    // The interface pointer is a base subobject; the gate lives on the entity,
    // so the hold goes through the family's own Entity upcast rather than the
    // adjusted pointer. static_cast, not dynamic_cast: every family base is
    // `virtual public Entity`, and derived-to-virtual-base is an ordinary
    // upcast -- it is the reverse direction that needs RTTI.
    LifetimeHold h(static_cast<Entity*>(p));
    if (!h) return {};
    return Held<Base>(p, ::std::move(h));
}

template <typename Base>
inline Base* resolve_in_family(const char* family, RID rid)
{
    if (rid == 0) return nullptr;

    /*
 * TWO PLACES TO LOOK, AND THE SECOND ONE IS THE POINT.
 *
 * EventNode::getInstance() is a function-local static, so there is ONE PER
 * SHARED OBJECT and a module's own ridMap holds only the entities that module
 * created. That local map answers the INHERITANCE-shaped question: a type
 * reaching a family its own module publishes and populates.
 *
 * Anything else is COMPOSITION, and composition is loader-mediated by design.
 * The loader absorbs every module's lists under an origin-affixed key --
 * "RenderProvider:Surface", not "Surface" (DynamicLoader.h's absorb loop) --
 * and that prefix is not an artefact to route around, it is the OWNERSHIP
 * EDGE written down. A composed entity belongs to the provider that made it,
 * the loader is what holds that relation, and so the loader is the only thing
 * that can hand the pointer over. Asking it is the mechanism, not a fallback.
 *
 * WHAT WAS ACTUALLY BROKEN was that this function never asked. It looked in
 * the caller's own node and stopped, so it implemented only the first of the
 * two questions and silently answered null to the second -- and null here is
 * indistinguishable from "no such entity", so every caller's `if (!x) return;`
 * turned a composed call into a no-op with nothing logged. A PaintProvider
 * brush painting onto a RenderProvider surface looked exactly like a working
 * program that drew nothing.
 *
 * A QUALIFIED "Provider:Type" IS THE EXACT FORM and the one to prefer. A
 * provider exports at most one list of a given type name -- two would be a
 * name conflict inside that provider -- so the pair is a unique key and this is
 * a LOOKUP, not a search: the provider names the list, the list is asked once,
 * and nothing is scanned. The ownership edge is followed rather than
 * rediscovered.
 *
 * A BARE FAMILY IS A QUESTION WITH MORE THAN ONE POSSIBLE ANSWER, and the size
 * of that possibility is the reason this is not a first-match scan.
 *
 * RIDs are unique per PROVIDER-TYPE, not per process: the generating sequence
 * runs per provider per type, and a RID plus a type has a cycle far too long to
 * collide -- but the same RID value can perfectly well name different entities
 * under different types. A family is a SET of types, so scanning every
 * "*:Family" list and taking the first hit can return an entity that merely
 * shares a number with the one meant. That is the same class of failure this
 * function was fixed for: a wrong answer that looks exactly like a right one.
 *
 * So a bare family collects EVERY match and insists on exactly one. One is the
 * ordinary case and resolves. Zero is "no such entity". More than one is a real
 * ambiguity in the question asked, and it is reported and refused rather than
 * guessed -- the caller has to say which provider it meant, which it can,
 * because whatever handed it the RID knew.
 *
 * The bare form stays because it is what a family is FOR: which provider
 * satisfies a requirement is precisely what a family exists not to specify,
 * the same reason scripts `requires` a family rather than a concrete type.
 * Qualification is how a caller that does know says so.
 */
    const ETCS::Buffer key(family);
    const ::std::string  name(family);
    // A "Provider:Family" spelling is a caller SAYING WHICH PROVIDER, which is
    // still a meaningful thing to say -- it is the disambiguation the report
    // below asks for. It is not a different key: etcs_bare_family_key reduces
    // it, and the provider half is matched against the mirror row instead.
    const auto        colon = name.rfind(':');
    const bool        qualified = (colon != ::std::string::npos);
    const ::std::string wanted_module = qualified ? name.substr(0, colon) : ::std::string();

    if (!qualified)
    {
        // Straight out of the list: a family aggregate stores the Base*
        // itself (RIDList.h), so there is no interface-pointer round trip and
        // no adjustment happening here -- this is the pointer that was stored.
        auto& mine = ETCS::EventNode::getInstance().ridMap;
        auto it = mine.find(key);
        if (it != mine.end())
            if (void* p = it->second.invoke_get_iface(rid))
                return static_cast<Base*>(p);
    }

    ETCS::EventNode* owner = etcs_loader_event_node();
    if (!owner) return nullptr;      // no loader: nothing has been composed

    /*
 * THE MIRROR BUCKET IS THE SEARCH SPACE, not the whole map.
 *
 * This used to scan every key in the loader's map and accept any that ENDED in
 * ":Family" -- a linear walk over every published name plus a string compare,
 * to reconstruct a grouping the key spelling had scattered. The grouping is now
 * the structure (EventNode::ridMirror), so the candidates for a family are
 * exactly one bucket lookup, and the provider each came from is a field rather
 * than a substring.
 *
 * The ambiguity rule is unchanged and it is the reason this is not a
 * first-match: RIDs are unique per provider-type, not per process, so the same
 * value can name different entities under two providers. One match resolves,
 * zero is "no such entity", more than one is a real ambiguity in the question
 * and is refused rather than guessed.
 */
    const ETCS::Buffer bare = etcs_bare_family_key(key);

    // This image's own list is a candidate too, and for a qualified ask only
    // when the caller named THIS image.
    void*         found = nullptr;
    ::std::string found_owner;
    int           matches = 0;

    auto mirror = owner->ridMirror.find(bare);

    /*
 * The asked-of image's own list is a candidate when the caller named THIS
 * image, named nothing, or named a module in a build where no separate image
 * mirrored this name at all -- the collapsed case, where one map holds every
 * module's lists (see etcs_ridmap_named for the full reasoning).
 */
    const bool own_is_candidate =
        !qualified
        || wanted_module == (owner->scope ? owner->scope : "")
        || mirror == owner->ridMirror.end();

    if (owner != &ETCS::EventNode::getInstance() && own_is_candidate)
    {
        auto it = owner->ridMap.find(bare);
        if (it != owner->ridMap.end())
            if (void* p = it->second.invoke_get_iface(rid))
            { found = p; found_owner = owner->scope ? owner->scope : "(loader)"; ++matches; }
    }

    if (mirror != owner->ridMirror.end())
        for (auto& row : mirror->second)
        {
            const ::std::string mod = row.module.toString();
            if (qualified && mod != wanted_module) continue;
            void* p = row.handle.invoke_get_iface(rid);
            if (!p) continue;
            if (++matches == 1) { found = p; found_owner = mod; }
            else
            {
                ETCS_LOG("resolve_in_family", "RID:" << rid << " is ambiguous for family '"
                         << name << "' -- it names an entity under BOTH " << found_owner
                         << " and " << mod << ". RIDs are unique per provider-type, not per "
                         "process. This overload states no relation, so it answers with none: "
                         "pass the relation that says which comes first, e.g. "
                         "resolve_in_family<T>(\"" << name << "\", rid, ETCS::ByOrigin{}), "
                         "name the provider (\"" << mod << ":" << bare << "\"), or "
                         "collect_in_family for them all.");
                return nullptr;
            }
        }
    return static_cast<Base*>(found);
}

/*
 * THE SAME QUESTION, ANSWERED WITH EVERYTHING IT MATCHES.
 *
 * resolve_in_family above is the convenience for the overwhelmingly common case
 * where a caller wants one entity and there is one to have. This is the
 * primitive underneath it, and the honest shape: a family spans providers, RIDs
 * are unique only per provider-type, so "the Surface with RID n" can have more
 * than one answer and a function that returns a single pointer has nowhere to
 * put the others.
 *
 * Refusing was the wrong call. The matches ARE the information a caller needs
 * to choose between them, and throwing them away to return null leaves the
 * caller knowing only that something went wrong. Returning the set puts the
 * decision where it belongs.
 *
 * Appends rather than clearing, so a caller can accumulate across several
 * families into one list. Returns how many THIS call added.
 */
/*
 * WHAT "FIRST" MEANS. A RID is unique only within a trait set, so one family ask
 * can name an entity in each sector that holds the number; the sector is what
 * tells them apart, and it rides each match as its origin (the provider whose
 * list held it). Taking one is choosing by a comparison relation the caller
 * states -- never scan order, which is an accident of what loaded when.
 */
template <typename Base>
struct RIDMatch
{
    Base*       entity;
    const char* origin;   // the provider whose list held it; the caller's frame only
};

// The relation to state when nothing finer is meant: by sector. The same set
// of loaded providers gives the same answer on every runtime.
struct ByOrigin
{
    template <typename Base>
    bool operator()(const RIDMatch<Base>& a, const RIDMatch<Base>& b) const
    { return ::std::strcmp(a.origin, b.origin) < 0; }
};

template <typename Base>
inline size_t collect_matches_in_family(const char* family, RID rid, ::std::vector<RIDMatch<Base>>& out)
{
    if (rid == 0) return 0;
    const ::std::string name(family);
    const ETCS::Buffer key(family);
    const auto        colon = name.rfind(':');
    const bool        qualified = (colon != ::std::string::npos);
    const ::std::string wanted_module = qualified ? name.substr(0, colon) : ::std::string();
    const ETCS::Buffer bare = etcs_bare_family_key(key);
    size_t added = 0;

    ETCS::EventNode* mine_node = &ETCS::EventNode::getInstance();
    ETCS::EventNode* owner     = etcs_loader_event_node();

    /*
 * EACH LIST AT MOST ONCE, and that is the bug the mirror also fixes here.
 *
 * In a multi-image build the caller's own map and the loader's are different
 * objects, so reading both was two different lists. Under a single-address-space
 * build (emscripten) they are THE SAME MAP, and the old bare path read it twice
 * -- once directly, once as the `exact` case of the suffix scan -- so every
 * member came back duplicated. The identity check below is what makes one shape
 * correct in both builds instead of one being a spelling that only works in one.
 */
    if (!qualified)
    {
        auto it = mine_node->ridMap.find(bare);
        if (it != mine_node->ridMap.end())
            if (void* p = it->second.invoke_get_iface(rid))
            { out.push_back({ static_cast<Base*>(p), mine_node->scope ? mine_node->scope : "(loader)" }); ++added; }
    }

    if (!owner) return added;

    auto mirror = owner->ridMirror.find(bare);
    // Same candidacy rule as resolve_in_family: a named module also matches the
    // own map when nothing mirrored the name, which is the collapsed build.
    if (owner != mine_node
        && (!qualified || wanted_module == (owner->scope ? owner->scope : "")
            || mirror == owner->ridMirror.end()))
    {
        auto it = owner->ridMap.find(bare);
        if (it != owner->ridMap.end())
            if (void* p = it->second.invoke_get_iface(rid))
            { out.push_back({ static_cast<Base*>(p), owner->scope ? owner->scope : "(loader)" }); ++added; }
    }

    if (mirror == owner->ridMirror.end()) return added;
    for (auto& row : mirror->second)
    {
        if (qualified && row.module.toString() != wanted_module) continue;
        if (void* p = row.handle.invoke_get_iface(rid))
        { out.push_back({ static_cast<Base*>(p), row.module.buf }); ++added; }
    }
    return added;
}

template <typename Base>
inline size_t collect_in_family(const char* family, RID rid, ::std::vector<Base*>& out)
{
    ::std::vector<RIDMatch<Base>> m;
    const size_t added = collect_matches_in_family<Base>(family, rid, m);
    for (auto& x : m) out.push_back(x.entity);
    return added;
}

// The one a stated relation puts first; null when the RID names nothing here.
// `first(a, b)` is true when a stands before b (ByOrigin, or the caller's own).
template <typename Base, typename Relation>
inline Base* resolve_in_family(const char* family, RID rid, Relation first)
{
    ::std::vector<RIDMatch<Base>> m;
    if (!collect_matches_in_family<Base>(family, rid, m)) return nullptr;
    return ::std::min_element(m.begin(), m.end(), first)->entity;
}

template <typename Base, typename Relation>
inline Held<Base> resolve_held(const char* family, RID rid, Relation first)
{
    Base* p = resolve_in_family<Base>(family, rid, first);
    if (!p) return {};
    LifetimeHold h(static_cast<Entity*>(p));
    if (!h) return {};
    return Held<Base>(p, ::std::move(h));
}

/*
 * THE WHOLE FAMILY, WITH NOTHING NAMED -- "everyone who claims this".
 *
 * The two above are keyed on a RID: the caller knows which entity it wants and
 * the family is how it reaches it. This is the other direction, and it is what
 * a DRIVER needs. Something that steps every Animated, flushes every Database,
 * or polls every Device does not have a list to iterate and must not be given
 * one: a registry the driver maintains by hand is a second statement of "who
 * claims this family", kept in agreement with the first by remembering to.
 * Claiming the family IS the registration, so the walk reads the claim.
 *
 * SNAPSHOT THE RIDS, THEN RESOLVE THEM, and that ordering is the whole safety
 * argument. Holding iterators into a live list across a visit that can spawn or
 * retire entities is the ordinary way to crash; holding RIDs cannot, because a
 * RID that died in between resolves to null and is skipped. The cost is a
 * second lookup per member, which is a hash probe against a visit that is doing
 * real work.
 *
 * ONE LIST AT MOST ONCE, BY IDENTITY. A module's own list is reachable twice --
 * directly as this image's ridMap row, and again as the loader's mirror row for
 * this module -- and under a collapsed build (emscripten) the caller's node and
 * the loader's are THE SAME object, so the own-map read and the loader's are
 * also the same list. Deduplicating on the list's address covers every one of
 * those without the shape of the build appearing in the code; deduplicating on
 * the module NAME would not, since the first pair shares one.
 *
 * Appends and returns how many this call added, like collect_in_family, so a
 * caller can accumulate several families into one visit list. A qualified
 * "Provider:Family" narrows to one module's members.
 */
template <typename Base>
inline size_t collect_family(const char* family, ::std::vector<Base*>& out)
{
    const ::std::string name(family);
    const auto          colon = name.rfind(':');
    const bool          qualified = (colon != ::std::string::npos);
    const ::std::string wanted_module = qualified ? name.substr(0, colon) : ::std::string();
    const ETCS::Buffer  bare = etcs_bare_family_key(ETCS::Buffer(family));

    ETCS::EventNode* mine_node = &ETCS::EventNode::getInstance();
    ETCS::EventNode* owner     = etcs_loader_event_node();

    size_t added = 0;
    // Small and linear on purpose: the count here is the number of IMAGES
    // publishing one family, not the number of members.
    ::std::vector<const void*> seen;
    ::std::vector<RID>         rids;

    auto take = [&](const ETCS::RIDListHandle& h)
    {
        for (const void* s : seen) if (s == h.self) return;
        seen.push_back(h.self);
        rids.clear();
        h.invoke_collect_rids(rids);
        for (RID rid : rids)
            if (void* p = h.invoke_get_iface(rid))
            { out.push_back(static_cast<Base*>(p)); ++added; }
    };

    if (!qualified)
    {
        auto it = mine_node->ridMap.find(bare);
        if (it != mine_node->ridMap.end()) take(it->second);
    }

    if (!owner) return added;

    auto mirror = owner->ridMirror.find(bare);
    // Same candidacy rule as resolve_in_family: a named module also matches the
    // own map when nothing mirrored the name, which is the collapsed build.
    if (!qualified || wanted_module == (owner->scope ? owner->scope : "")
        || mirror == owner->ridMirror.end())
    {
        auto it = owner->ridMap.find(bare);
        if (it != owner->ridMap.end()) take(it->second);
    }

    if (mirror == owner->ridMirror.end()) return added;
    for (auto& row : mirror->second)
    {
        if (qualified && row.module.toString() != wanted_module) continue;
        take(row.handle);
    }
    return added;
}

/*
 * SEARCH BY THE ORDER KEY -- the other half of the pair, and deliberately not
 * the same function.
 *
 * resolve/collect are keyed on IDENTITY. A RID means the same thing in every
 * provider's list, so they fan out across the ownership edge and their
 * plurality comes from spanning providers.
 *
 * This is keyed on the ORDER, which is a property of one concrete type: the
 * comparison is the pointee's own operator<, so a search is only meaningful
 * inside a list whose pointee IS that type. That is why this takes a QUALIFIED
 * "Provider:Type" and does not fan out -- comparing a Camera3D exemplar against
 * a Scene3D's relation is not a narrower search, it is a different question
 * with no answer. Naming the list is also naming the exemplar's type, which is
 * what makes the type-erased cast underneath sound.
 *
 * ITS PLURALITY HAS A DIFFERENT CAUSE, and that is worth keeping separate too.
 * Orderable derives == from <, so equal means EQUIVALENT -- neither precedes
 * the other -- and many distinct entities can share a standing
 * (ontology/Orderable.h). So this returns a range because the relation says it
 * must, not because providers might collide.
 *
 * O(log n): it bisects the vector the Orderable relation already keeps sorted.
 * That is the whole reason searchability belongs to Orderable and cannot be
 * offered generally -- a type that declares no order gives the list nothing to
 * bisect on, and the handle's slot is simply absent (RIDList.h), which this
 * reports rather than papering over.
 */
/*
 * SEARCH BY AN EXEMPLAR NAMED BY RID -- "everything that stands where this one
 * stands". The form that does not require the caller to have the type.
 *
 * The list resolves the exemplar itself, so the concrete leaf appears nowhere
 * outside the module that owns it while the QUESTION stays askable by anyone
 * holding a RID. The relation belongs to the type; asking about it does not.
 */
inline size_t search_in_family(const char* qualified, RID exemplar, ::std::vector<RID>& out)
{
    const ::std::string name(qualified);
    if (name.find(':') == ::std::string::npos)
    {
        ETCS_LOG("search_in_family", "'" << name << "' is a bare family name, and an order "
                 "search needs one concrete type: the comparison belongs to the pointee, so "
                 "it only means something inside one provider's list.");
        return 0;
    }

    ETCS::EventNode* owner = etcs_loader_event_node();
    if (!owner) return 0;
    ETCS::RIDListHandle* h = etcs_ridmap_named(owner, ETCS::Buffer(qualified));
    if (!h) return 0;

    if (!h->invoke_searchable())
    {
        ETCS_LOG("search_in_family", name << " declares no order, so there is nothing to "
                 "search on. A type becomes searchable by claiming Orderable and defining "
                 "operator< -- that relation IS the search key.");
        return 0;
    }

    const size_t before = out.size();
    h->invoke_search_ordered_by(exemplar, out);
    return out.size() - before;
}

template <typename Leaf>
inline size_t search_in_family(const char* qualified, const Leaf& exemplar,
                               ::std::vector<RID>& out)
{
    const ::std::string name(qualified);
    if (name.find(':') == ::std::string::npos)
    {
        ETCS_LOG("search_in_family", "'" << name << "' is a bare family name, and an order "
                 "search needs one concrete type: the comparison belongs to the pointee, so "
                 "it only means something inside one provider's list. Name it, e.g. "
                 "\"RenderProvider:" << name << "\".");
        return 0;
    }

    ETCS::EventNode* owner = etcs_loader_event_node();
    if (!owner) return 0;
    ETCS::RIDListHandle* h = etcs_ridmap_named(owner, ETCS::Buffer(qualified));
    if (!h) return 0;

    if (!h->invoke_searchable())
    {
        ETCS_LOG("search_in_family", name << " declares no order, so there is nothing to "
                 "search on. A type becomes searchable by claiming Orderable and defining "
                 "operator< -- that relation IS the search key.");
        return 0;
    }

    const size_t before = out.size();
    h->invoke_search_ordered(static_cast<const void*>(&exemplar), out);
    return out.size() - before;
}

} // namespace ETCS

#endif
