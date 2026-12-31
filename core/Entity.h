#ifndef ENTITY_H__
#define ENTITY_H__
#include "ETCS_API.h"
#include "../libs.h"
#include "Bundles.h"
#include "ArenaAllocator.h"
#include "MemoryArena.h"
#include "RIDList.h"
/*
 * EventNode.h - needed for AddTagEvent (addTag<T>, below), EntityUnloadEvent
 * (tagModifyBody, below), and for the EventNode::ridMap access in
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
#include <optional>
#include <mutex>   // resolvePairModuleMask's cache
#include <condition_variable>   // awaitQuiesced: woken by the last releaseHold
#include <shared_mutex>   // the remote wire: calls through it vs. clearing it
#include <thread>  // the loader stream pair waits out its producer body
#include <chrono>
#include <string>
#include <unordered_map>   // the region-digest table below
namespace ETCS
{
inline ETCS::Buffer source()
{
    return ETCS::Buffer(BASE_SOURCE_STRING);
}
inline HASH_TYPE GenerateEnvironmentSignature(const ETCS::Buffer& uniqueName);
// The RID of instance `count` of a type, counted from the zero of some frame:
// the runtime's (generateRID, below) or a tree's own (Entity::getLocalRID).
inline uint64_t ridSeed(const char* module, const char* tag)
{
    char composed[256];
    ::std::snprintf(composed, sizeof(composed), "%s.%s", module, tag);
    return XXH64(composed, ::std::strlen(composed), 0);
}
inline uint64_t ridAt(uint64_t seed, uint64_t count) { return XXH64(&count, sizeof(count), seed); }
/*
 * -----------------------------------------------------------------------
 * generateRID<Derived>() - process-wide, per-(module,tag)-type unique RID
 * generator. A free function template at namespace scope, NOT a member
 * of Entity, so Root -- which does not derive from Entity -- can reach it
 * directly, the same way every real ontology leaf type already does via
 * WIRE_TYPE_IDENTITY's own macro expansion.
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
 * the loader's copy, seed and counter both.
 */
template<typename Derived>
inline uint64_t generateRID()
{
    static const uint64_t rid_seed = ridSeed(ETCS_MODULE_NAME, Derived::TAG); // module name is defined in module decl
    static ::std::atomic<uint64_t> counter{0};
    return ridAt(rid_seed, counter.fetch_add(1, ::std::memory_order_relaxed));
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
// Why two actions may not be wired, or empty. Defined in DynamicLoader.h.
inline ::std::string etcs_pair_refusal(const ETCS::ModuleBundle* from, const ETCS::Buffer& produce,
                                       const ETCS::ModuleBundle* to,   const ETCS::Buffer& consume);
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
class LifetimeHold;
inline void etcs_supertype_fanout(Entity* e);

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
 * it's a direct member rather than something separately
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
    // The pair for the two waits a teardown makes on this entity: its last
    // lifetime hold (awaitQuiesced) and its last live scope
    // (awaitScopesDrained). On the entity, not a function-local static: with
    // -fvisibility=hidden each module .so would get its own static, and a
    // hold released in a module would wake a gate the loader isn't on.
    ::std::mutex                          gate_mu_;
    ::std::condition_variable             gate_cv_;
    int                                   edges_ = 0;   // stream calls on this entity (EdgeFrame)
    // A Delete has been asked for (closeForDelete). Written under the gate and
    // the tag mutex, so either is enough to read it.
    bool                                  leaving_ = false;
    /*
 * ---------------------------------------------------------------------
 * owning_arena_ - the arena this entity's OWN outer object and its
 * DestructorRecord were allocated from. NOT the same thing as
 * local_arena_ (which is this entity's own content arena, allocated
 * FROM owning_arena_), and NOT reliably the same as
 * parent_->getArena().
 *
 * It is for a freshly-addTag'd child: addTag<T> constructs it
 * via getArena().allocate<T>() on the parent, so the parent's own
 * local_arena_ holds both the object and its record, and inferring the
 * one from the other is correct by construction. reparentChildrenTo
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
 * singleton. A CHILD entity (created via addTag<T>) draws from its
 * PARENT's own local_arena_ instead - with children allocated from
 * the module-wide singleton regardless of parentage, a parent's
 * arena teardown could never reach (or correctly cascade-clean) its
 * own children's memory. A child's ENTIRE footprint - its own outer
 * object AND this local_arena_ - lives inside its parent's arena, so
 * evoking the parent's arena tree reaches everything in one place.
 *
 * It is NOT resettable on its own: tags, flags_, interface_pointers_ and
 * typed_children_ all allocate from it, so a reset would free this
 * entity's own maps under it. The constructor marks it owned and
 * MemoryArena::reset refuses an owned arena; it ends with the entity.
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
 * would cost a Root that inherited Entity.
 * ---------------------------------------------------------------------
 */
    MemoryArena*                        local_arena_;
    /*
 * Module dispatch table. Populated exclusively by the ETCS_LOADER-gated
 * addTag(bundle, child) overload below - this is what call() reads
 * via tags[tag_type].bundle->(...). bundle is a pointer (see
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
 * Typed children - addTag<T>(args...). One RIDList<T*> per distinct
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
    RID          local_rid_ = 0;   // see getLocalRID
    // See setRemoteWire. A call through the wire holds remote_mu_ shared;
    // clearing the wire takes it exclusive, so it returns only once every
    // call already through has finished. Mutable: a const read may call through.
    ::std::atomic<ETCS::IWireRemote*> remote_wire_{nullptr};
    mutable ::std::shared_mutex       remote_mu_;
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
    // A root of its own module's arena though it has a parent: made by
    // addTag<T> under another module's entity (crossesModule). Election-
    // visible for that module's lifetime token, as a global-scope entity is.
    bool    module_root_ = false;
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
 * (parameterless) constructor decide where local_arena_ comes from,
 * without requiring every concrete ontology leaf type's constructor
 * to accept and forward an arena parameter through their own init
 * lists. addTag<T> below sets this to the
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
 * have safely destructed themselves, and they then destruct on
 * freed memory.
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
 * The ring a stream call opens, from the arena of the entity it is called on:
 * the consumer, whose return ends the call. The call stands on that entity until
 * then, and gives the ring back (MirrorBuffer::teardownPair). One reader, any
 * number of writers.
 */
    static constexpr long long STREAM_SLOTS = 64;
    ETCS::LMAXSequentialSharedPage* openRing()
    {
        return ETCS::LMAXSequentialSharedPage::allocate(getArena(), getRID(), STREAM_SLOTS);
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
        , interface_pointers_(ArenaAllocator<::std::pair<const ETCS::Buffer, void*>>(local_arena_))
        , typed_children_(ArenaAllocator<::std::pair<const ETCS::Buffer, RIDListHandle>>(local_arena_))
    { local_arena_->markOwned(); }
    /*
 * -----------------------------------------------------------------------
 * ~Entity() - pure, ordinary cleanup. The child-reparenting and the
 * module-election/unload-request logic live in MemoryArena's own
 * run_entity_delete callback (see registerDtor<T>'s own comment,
 * MemoryArena.h), which runs BEFORE this destructor ever executes at
 * all -- triggered via MemoryArena::deleteEntity(), not via this
 * function's own body. The reason is structural: an arena-
 * resident (non-stack) entity's destructor only ever runs when
 * something explicitly walks the arena's own dtor records and calls
 * it (evokeDestructor) -- nothing does that "naturally" the way
 * stack unwinding calls a stack-allocated Root's destructor for
 * free. Decision logic (search for a survivor, reparent children)
 * INSIDE this destructor would only ever run whenever something ELSE
 * happened to trigger this destructor in the first place -- often
 * far too late (e.g. only at the whole arena's own final teardown),
 * and in the specific case of reparenting/reclamation logic that
 * itself touches the SAME arena's own dtor chain that a bulk
 * teardown walk might currently be mid-iteration over, genuinely
 * unsafe regardless of timing. At the arena's own explicit deletion
 * entry point it's decided once, synchronously, by the one thing
 * that actually controls whether this destructor runs at all --
 * never re-entered from inside a teardown walk over the same
 * structure.
 */
    virtual ~Entity()
    {
        /*
 * Signal every currently-in-flight stream call's own
 * SignalContext FIRST, before anything else -- see Scope::
 * tellAll's own comment (Bundles.h) for why .interrupt
 * specifically, and why this needs m_tagMutex: registerScope/
 * unregisterScope (ScopeTag's own ctor/dtor, called from whatever
 * thread is actually running a given stream trampoline -- a pool
 * worker for produce, the calling thread for consume) can run on
 * a genuinely different thread than this destructor (which only
 * ever runs on the loader's own ordering thread, via
 * evokeDestructor/reclaimEntity), so without this lock,
 * tellAll()'s own walk of scope_.entries would race a
 * concurrent insert/erase into the SAME underlying unordered_map
 * -- undefined behavior, not merely a stale read.
 *
 * Only closes the "loop still running against reclaimed memory"
 * window down to one loop iteration, not to zero -- a loop
 * mid-iteration at the exact moment this runs could still touch
 * `this` once more before its own next isInterrupted() check.
 * Same, already-accepted property every other volatile
 * sig_atomic_t signal in this codebase already has (a cross-
 * thread signal-handler-safety primitive, not ::std::atomic).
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
            scope_.tellAll();
            /*
 * A CHILD THAT OUTLIVES ITS PARENT LETS GO OF IT HERE. A cascade has
 * already destroyed this entity's children, and a reparent has already
 * moved the ones it could, so whatever is still listed outlives this
 * entity: a child of another module under a delete that detaches the
 * children or a whole arena's teardown, or one reparentChildrenTo could not
 * migrate (no make_in). Both kept parent_ and their provider pointing
 * into this shell, which reclaimEntity is about to zero and hand to the
 * next allocation of this type -- and their own ~Entity would call
 * parent_->removeTypedChild on it. parent_ is the one strong pointer in
 * the tree (a RID is weak and re-resolves); this is where it is cut.
 * See SignalContext::provider: every path that reclaims an entity must
 * repoint its children's providers first.
 */
            for (auto& [tag, handle] : typed_children_)
            {
                ::std::vector<ETCS::RID> rids;
                handle.invoke_collect_rids(rids);
                for (ETCS::RID r : rids)
                    if (Entity* child = handle.invoke_get(r); child && child->parent_ == this)
                    {
                        child->parent_     = nullptr;
                        child->parent_rid_ = 0;
                        child->ctx_.setProvider(nullptr);
                    }
            }
        }
        destructed_ = true;
        /*
 * Unlink our own record HERE, while the object is still alive, rather
 * than from operator delete -- which runs after this destructor
 * completes, i.e. after the object's lifetime has formally ended. Any
 * read through the object at that point is indeterminate (GCC 14
 * diagnoses it directly), and that is not merely formal:
 * reclaimEntity zeroes the shell and returns it to the free
 * list, so those bytes can be a DIFFERENT live entity by then, and
 * forget() would unlink someone else's record from someone else's
 * arena.
 *
 * Only a CHILD's record is ours to unlink (a root's belongs to
 * whatever spawned it), and forget() rather than evokeDestructor()
 * because the destructor is running right now and must never be
 * invoked twice.
 *
 * Idempotent by construction: forget() on an already-unlinked record
 * returns false and does nothing, so the reclaim paths (which unlink
 * via unlinkRecord before ever running ~T()) are unaffected -- they
 * simply find nothing left to remove.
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
 * Entity-local arena: instance-scoped, drawn from whichever arena was
 * appropriate for how this entity was constructed.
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
    const ETCS::Buffer& getSourceModule() const { return source_module_; }
    const ETCS::Buffer& getSourceTag()    const { return source_tag; }
    /*
 * A SURFACE OF A REMOTE: this entity is a local instance of a type whose real
 * node lives in another runtime, and its Remote child is the wire to it. Set
 * and cleared only by that child. While set, every verb addressed to this
 * entity's own tag runs on the far node instead (call()).
 *
 * Clearing blocks on remote_mu_ until the calls already through the wire have
 * returned, so a verb in flight never lands on a child that is gone. No wait
 * loop: the last call out releases the lock the clear is waiting on.
 */
    void setRemoteWire(ETCS::IWireRemote* w)
    {
        ::std::unique_lock<::std::shared_mutex> lock(remote_mu_);
        remote_wire_.store(w, ::std::memory_order_release);
    }
    ETCS::IWireRemote* remoteWire() const { return remote_wire_.load(::std::memory_order_acquire); }
    // The source-region hash of "Tag.Action" as this entity's bundle has it --
    // what a link compares before running a verb for the far side. 0 when
    // unknown, which never agrees.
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
 * Root (standalone, below) is not part of this chain.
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
 * lookup silently returns nothing on the loader's side.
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
        return ETCS::TagModifyEvent{this, flag, false, &Entity::tagModifyImpl}();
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
 * Construction itself happens on the CALLING thread. Only the
 * REGISTRATION (typed_children_ insertion, module-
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
        const bool   boundary = crossesModule();
        MemoryArena& home     = boundary ? MemoryArena::getInstance() : getArena();
        MemoryArena* saved = s_pending_parent_arena_;
        s_pending_parent_arena_ = &home;
        T* child = home.allocate<T>(::std::forward<Args>(args)...);
        s_pending_parent_arena_ = saved;
        child->module_root_ = boundary;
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
 * can tell "this concrete leaf type also IS-A Wrapper_/Gate_/etc"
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
        tags.emplace(type_tag, TagEntry{});
    }

    /*
 * -----------------------------------------------------------------------
 * removeTypedChild(rid) - RID alone, deliberately. RIDs are already
 * globally unique (seeded by module+tag+atomic counter at generation
 * time), so there's exactly one bucket that can ever contain a given
 * RID - no need for the caller to separately track and pass which tag
 * it was registered under. This is also why a child stores no
 * parent tag.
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
        for (auto it = typed_children_.begin(); it != typed_children_.end(); ++it)
        {
            if (it->second.invoke_contains(rid))
            {
                it->second.invoke_remove(rid);
                dropListIfEmpty(it);
                return;
            }
        }
    }
private:
    /*
 * A list of children is code of the children's module (RIDListHandle), and that
 * module may unload once its last entity is gone. So the list goes with the
 * last child in it, while the module is here. The type keeps its place in
 * typed_child_order_: one that comes back stands where it stood. Under
 * m_tagMutex.
 */
    void dropListIfEmpty(ArenaMap<ETCS::Buffer, RIDListHandle>::iterator it)
    {
        if (it->second.invoke_count() != 0) return;
        void* list = it->second.self;
        typed_children_.erase(it);
        local_arena_->reclaimObject(list, sizeof(RIDList<Entity*>), alignof(RIDList<Entity*>));
    }
    void orderChildType(const ETCS::Buffer& tag)
    {
        if (::std::find(typed_child_order_.begin(), typed_child_order_.end(), tag) == typed_child_order_.end())
            typed_child_order_.push_back(tag);
    }
public:


    /*
 * getTypedChildren(out) - read-only enumeration of this entity's own
 * addTag<T> children as (tag, RID) pairs, in addTag call order
 * (typed_child_order_). Same walk shape reparentChildrenTo already
 * uses; exists so a caller (the navigator's own parent/child walk)
 * can inspect what's actually live without touching typed_children_
 * directly.
 */
    void getTypedChildren(::std::vector<::std::pair<ETCS::Buffer, RID>>& out) const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        for (const auto& tag : typed_child_order_)
        {
            auto it = typed_children_.find(tag);
            if (it == typed_children_.end()) continue;
            ::std::vector<RID> rids;
            it->second.invoke_collect_rids(rids);
            for (RID r : rids) out.emplace_back(tag, r);
        }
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
 * place. Tags come out in first-attachment order.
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
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        for (const auto& tag : typed_child_order_)
        {
            auto it = typed_children_.find(tag);
            if (it == typed_children_.end()) continue;
            ::std::vector<RID> rids;
            it->second.invoke_collect_rids_ordered(rids);
            for (RID r : rids) out.emplace_back(tag, r);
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
 */
    void reorderTypedChild(RID rid)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        for (auto& entry : typed_children_)
            if (entry.second.invoke_contains(rid)) { entry.second.invoke_reorder(); return; }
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
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        for (const auto& entry : typed_children_)
            if (entry.second.invoke_contains(rid))
            {
                entry.second.invoke_collect_rids_ordered(out);
                return true;
            }
        return false;
    }
    Entity* getTypedChild(const ETCS::Buffer& tag, RID rid) const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        auto it = typed_children_.find(tag);
        if (it == typed_children_.end()) return nullptr;
        return it->second.invoke_get(rid);
    }
    // The same child, held: found and held under this list's lock, so there is
    // no moment at which it is found and may already be gone. Falsy for one
    // that is absent or going. LifetimeHold::get is the pointer.
    LifetimeHold holdTypedChild(const ETCS::Buffer& tag, RID rid) const;
    /*
 * Takes the BARE label ("Listen"), not a prefixed key -- the shared
 * "active_scope_<label>" flag string is ScopeTag's own business, and
 * the registry has no reason to store the prefix on every entry.
 */
    Scope::Registration registerScope(const ::std::string& label, const SignalContext& ctx)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        Scope::Registration reg = scope_.registerContext(label, ctx);
        // A body that starts on an entity on its way out is born told to stop.
        // The Delete and the retire say so first and then interrupt under this
        // same lock, so a registration lands before that interrupt and is
        // reached by it, or after it and sees it here: no body runs untold.
        if (leaving_ || retiring_.load(::std::memory_order_seq_cst)) scope_.tellAll();
        return reg;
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
 * THE DOOR CLOSES, THEN THE ROOM EMPTIES. A Delete says here that this entity
 * is leaving and signals every scope on it. From then on no stream call gets on
 * (EdgeFrame), and a body that one already on it still starts is told at once
 * (registerScope), so what awaitScopesDrained waits for only gets less. Public
 * because drainEntityScopes (DynamicLoader.h) calls it from the CALLER's thread
 * before a destroy is ever enqueued -- see that function's own comment.
 */
    void closeForDelete()
    {
        ::std::lock_guard<::std::mutex> gate(gate_mu_);
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        leaving_ = true;
        scope_.interruptAll();
    }
    void tellAllScopes()
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        scope_.tellAll();
    }
    Scope::Removal unregisterScope(uint64_t scope_id)
    {
        // The gate is held across the removal so the waiter cannot see the
        // set empty, return and free this entity while we still touch it:
        // the waiter only reads the set under the gate, and the unlock is our
        // last touch. Order is gate, then tag mutex, same as the waiter.
        ::std::lock_guard<::std::mutex> gate(gate_mu_);
        Scope::Removal r;
        {
            ::std::lock_guard<::std::mutex> lock(m_tagMutex);
            r = scope_.unregisterContext(scope_id);
            if (r.found && scope_.empty()) gate_cv_.notify_all();
        }
        return r;
    }
    /*
     * A stream call on one of its two entities: a Delete of it waits for this to
     * go. False when the entity is leaving already, and then the call does not
     * start.
     *
     * THE CONSUMER'S STANDS TO THE TEARDOWN. The page is in its arena and the
     * call's frame reads it after the consume body has left. THE PRODUCER'S
     * STANDS UNTIL ITS BODY IS STARTED, and the body's own scope is on it by
     * then. No longer, because a consume body may Delete the producer it reads,
     * and that Delete would wait for the call it is made in.
     */
    class EdgeFrame
    {
    public:
        explicit EdgeFrame(Entity* on);
        ~EdgeFrame() { leave(); }
        EdgeFrame(EdgeFrame&& o) noexcept : rid_(o.rid_), key_(o.key_), on_(o.on_) { o.on_ = false; }
        EdgeFrame(const EdgeFrame&)            = delete;
        EdgeFrame& operator=(const EdgeFrame&) = delete;
        explicit operator bool() const { return on_; }
        void leave();
    private:
        const RID          rid_;
        const ETCS::Buffer key_;
        bool               on_ = false;
    };
    bool anyScopeActive() const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        return !scope_.empty();
    }
    // Returns once no edge and no call is on this entity, to the end of its
    // body: ~ScopeTag takes the call off the registry and then has the ordering
    // thread take its flag down, on this entity still, and the thread it runs on
    // waits for that. Woken by the one that leaves last; no deadline, same as
    // awaitQuiesced. Not for the ordering thread, which the flag needs.
    void awaitScopesDrained()
    {
        ::std::unique_lock<::std::mutex> lk(gate_mu_);
        gate_cv_.wait(lk, [this] { return edges_ == 0 && !anyScopeLeaving(); });
    }
    bool anyScopeLeaving() const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        if (!scope_.empty()) return true;
        for (const auto& [key, _] : flags_)
            if (key.toString().rfind(ETCS::ScopeTag::kPrefix, 0) == 0) return true;
        return false;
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
        /*
 * BOTH locks, held together for the whole migration: the child
 * genuinely moves between two maps, so a single lock can't cover it.
 *
 * Nested acquisition is safe here because this is the ONLY site in
 * this class that ever holds two entity locks at once -- a lock
 * cycle requires two sites that disagree about ordering, and there
 * is no second site to disagree with. addTagTrampoline<T> holds only
 * the PARENT's lock and reaches into the child by direct field
 * access; ~Entity() closes its own lock scope before calling
 * parent_->removeTypedChild(); tagModifyImpl fires EntityUnloadEvent
 * outside the lock; every scope_/tags/flags_ accessor takes exactly
 * one lock and never calls outward. Holding both (rather than a
 * plan-then-apply split across two disjoint critical sections) is
 * also what keeps a child from ever being observable in NEITHER
 * parent's list by a concurrent getTypedChildren()/getTypedChild()
 * on some other thread.
 */
        /*
 * Walked in typed_child_order_, not the hash map's order: that order is
 * state (computeNodeHash composes children by it), so a migration must
 * append to newParent in program order, the same on every runtime.
 */
        bool moved = false;
        {
        ::std::lock_guard<::std::mutex> self_lock(m_tagMutex);
        ::std::lock_guard<::std::mutex> dest_lock(newParent->m_tagMutex);
        for (const auto& tag : typed_child_order_)
        {
            auto sit = typed_children_.find(tag);
            if (sit == typed_children_.end()) continue;
            RIDListHandle& handle = sit->second;
            /*
 * Snapshot first. invoke_remove below erases from the very map
 * a live iterator would be walking, so the RIDs have to be
 * collected before any mutation begins.
 */
            ::std::vector<ETCS::RID> child_rids;
            handle.invoke_collect_rids(child_rids);
            if (child_rids.empty()) continue;
            /*
 * Pointer into newParent's own map, not an iterator: emplace()
 * below can rehash, which invalidates iterators but NOT
 * references or pointers to elements (::std::unordered_map is
 * node-based, and ArenaMap only changes where those nodes are
 * allocated from, not that guarantee).
 */
            RIDListHandle* dest = nullptr;
            auto dit = newParent->typed_children_.find(tag);
            if (dit != newParent->typed_children_.end())
                dest = &dit->second;
            for (ETCS::RID rid : child_rids)
            {
                Entity* child = handle.invoke_get(rid);
                if (!child || child->parent_ != this) continue;
                if (!dest)
                {
                    /*
 * Lazily minted on the first child that actually
 * migrates under this tag -- deliberately inside the
 * inner loop, not above it, so a tag whose entries all
 * fail the parent_ == this check doesn't leave an empty
 * list (and a spurious typed_child_order_ entry) behind
 * on newParent.
 *
 * Cannot copy `handle` across: the RIDList<T*> object it
 * points at was allocated from THIS entity's own
 * local_arena_ (addTagTrampoline<T>, below), and while
 * that arena does survive as coyote time, it is not
 * newParent's to depend on -- newParent can outlive this
 * entity's arena by an arbitrary margin. invoke_make_in
 * mints a fresh, correctly-typed list in newParent's own
 * arena instead, from the factory captured back when T
 * was still known (RIDList.h).
 */
                    if (!handle.make_in)
                    {
                        ETCS_LOG("Entity", "reparentChildrenTo: tag '" << tag
                                 << "' has no make_in factory -- cannot migrate its "
                                 << child_rids.size() << " child(ren) to newParent; "
                                 << "they will be orphaned in this entity's arena.");
                        break;
                    }
                    RIDListHandle fresh =
                        handle.invoke_make_in(*newParent->local_arena_, tag.c_str());
                    dest = &newParent->typed_children_.emplace(tag, fresh).first->second;
                    /*
 * Mirrors addTagTrampoline<T>'s own first-seen-tag
 * branch exactly -- typed_child_order_ is a type-level
 * record appended only when a tag is genuinely new to
 * that entity, and we only reach here when find() missed.
 */
                    newParent->orderChildType(tag);
                }
                /*
 * Insert BEFORE remove: with both locks held nothing can
 * observe either state, but ordering it this way means an
 * exception from invoke_insert leaves the child still owned
 * by its original list rather than by nothing.
 */
                dest->invoke_insert(rid, child);
                handle.invoke_remove(rid);
                child->parent_ = newParent;
                /*
 * parent_rid_ deliberately untouched -- addTagTrampoline<T>
 * sets it to child->getRID(), which is the same value in any
 * parent's list, so ~Entity()'s own
 * parent_->removeTypedChild(parent_rid_) resolves correctly
 * against newParent without any rewrite here.
 */

                /*
 * Passive edge follows the ownership edge, always. THIS is
 * the load-bearing half: child->parent_ going stale is a
 * lookup miss, but ctx_.provider going stale is a pointer
 * into the dying entity's outer shell, which reclaimEntity
 * is about to zero and hand to the next same-type
 * allocation -- see SignalContext::provider's own comment.
 */
                child->ctx_.setProvider(&newParent->ctx_);
                moved = true;
            }
            // This entity's arena can outlive it, and that module.
            dropListIfEmpty(sit);
        }
        }
        /*
 * Migrated children arrive without an AddTagEvent, so nothing else bumps
 * newParent's state or tells its observers. Outside both locks:
 * markStateChange takes its own as it climbs.
 */
        if (moved) markStateChange(newParent, newParent->getRID());
    }
#ifdef ETCS_LOADER
    /*
 * -----------------------------------------------------------------------
 * addTag(bundle, child) - loader-exclusive, module dispatch. Populates
 * this entity's OWN dispatch table entry, keyed by source_tag - NOT a
 * separately-passed tag parameter. Every real call site (
 * ModuleBundle::operator()(), attachModule, addTagImpl) already
 * calls setModuleSource() with this exact same tag value immediately
 * before calling this, so requiring it again here would be pure redundancy:
 * the entity itself already knows its own contract tag by the time
 * this runs.
 *
 * bundle is taken BY REFERENCE and its ADDRESS stored - the reference
 * must be to the entry living inside the owning Module's (persistent,
 * shared) type_catalog. Passing a stack-local or any other copy here
 * is a bug by construction: TagEntry::bundle is a non-owning pointer,
 * not an owned value.
 * -----------------------------------------------------------------------
 */
    void addTag(ModuleBundle& bundle, ETCS::Entity* child = nullptr)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
    /*
 * Overwriting assignment, NOT emplace -- addTypeTag (above) can
 * already have inserted a BARE marker (TagEntry{}, null bundle)
 * under this exact same key, for any concrete type whose own
 * supertype family name happens to coincide with its own contract
 * tag string (e.g. WindowProvider's GLFWWindow: ETCS_SUPERTYPE_BASE
 * (Window)'s own generated ctor calls addTypeTag(Buffer("Window"))
 * during construction, BEFORE this ever runs; Contract_WindowProvider
 * .h's own "typedef GLFWWindow Window;" means source_tag here is
 * ALSO "Window"). emplace() silently no-ops on a duplicate key,
 * meaning the bare marker -- inserted first, during construction --
 * would permanently win, leaving tags[tag].bundle null forever, so
 * nothing could be dispatched through that key. The real,
 * dispatch-capable bundle must always take
 * precedence over a marker that only ever existed to make
 * hasTag(Buffer("Wrapper"))-style family checks possible before a
 * real bundle existed at all.
 */
    tags[source_tag] = TagEntry{ &bundle, child };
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
        return ETCS::TagModifyEvent{this, tag, true, &Entity::tagModifyImpl}();
    }
    // The scope flag, taken down by the call it stood for (scopeLeftImpl).
    // ScopeTag's destructor passes the same extra bits its constructor did,
    // or the pair's removal orders differently from its insertion.
    bool retractScopeFlag(const ETCS::Buffer& tag, const ETCS::TagMask& extra)
    {
        return ETCS::TagModifyEvent{this, tag, true, &Entity::scopeLeftImpl, extra}();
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
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        const char* s = tag.c_str();
        bool is_flag = s && s[0] >= 'a' && s[0] <= 'z';
        return is_flag ? (flags_.find(tag) != flags_.end())
                        : (tags.find(tag) != tags.end());
    }
    /*
 * safeBundleFor - the SAME null-bundle guard the plain, non-stream
 * call() overload already has inline (its own "!!! tags[...].bundle
 * is NULL" check), factored out here so every OTHER call() overload
 * that dispatches through tags[tag].bundle shares one implementation
 * instead of each repeating the identical check by hand.
 *
 * Returns nullptr, having already logged why, if tag_type isn't in
 * tags at all, or IS present but its own .bundle is null -- the
 * second case is exactly what a bare addTypeTag(Buffer) marker
 * looks like before a real ModuleBundle is ever attached under the
 * same key (see that method's own comment). Dispatching through a null bundle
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
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        for (auto const& [key, _] : tags) result.push_back(key);
    }
    void getFlags(::std::vector<ETCS::Buffer>& result) const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        for (auto const& [key, _] : flags_) result.push_back(key);
    }
    void registerInterfacePointer(const ETCS::Buffer& family, void* ptr)
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        interface_pointers_[family] = ptr;
    }
    void* getInterfacePointer(const ETCS::Buffer& family) const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
        auto it = interface_pointers_.find(family);
        return it != interface_pointers_.end() ? it->second : nullptr;
    }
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
 * are what let it be one. Without them a resolve hands back a bare pointer
 * with no interval attached: re-resolving every frame makes a composed
 * reference safe against a delete that has ALREADY happened, and cannot
 * make it safe against one happening now, because there is no span over
 * which the answer stays true.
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
            releaseHold();
            return false;
        }
        return true;
    }
    // The hold that takes the count to zero is the event awaitQuiesced waits
    // for, so it is the one that wakes it, and it does so under the gate: the
    // waiter reads the count only under the gate, so it cannot see zero,
    // return and free this entity before our unlock, which is our last touch.
    // Holds above the last leave without the gate.
    void releaseHold()
    {
        int c = lifetime_holds_.load(::std::memory_order_seq_cst);
        while (c > 1)
            if (lifetime_holds_.compare_exchange_weak(c, c - 1, ::std::memory_order_seq_cst))
                return;
        ::std::lock_guard<::std::mutex> lk(gate_mu_);
        if (lifetime_holds_.fetch_sub(1, ::std::memory_order_seq_cst) == 1)
            gate_cv_.notify_all();
    }

    // Callable from anywhere: has the gate closed on this entity? A false is
    // only a snapshot -- take a hold if you are about to USE it.
    bool isRetiring() const { return retiring_.load(::std::memory_order_seq_cst); }
    void beginRetire()      { retiring_.store(true, ::std::memory_order_seq_cst); }

    // Returns once nothing is inside. Call after beginRetire(): from then on
    // the last releaseHold() wakes this, so there is nothing to poll. No
    // deadline -- a walk that holds across an emit breaks the rule
    // ETCS_ASSERT_NO_LIFETIME_HOLD checks, and a wait that never ends is the
    // watchdog's to see, not a reason to free memory someone is reading.
    void awaitQuiesced()
    {
        ::std::unique_lock<::std::mutex> lk(gate_mu_);
        gate_cv_.wait(lk, [this] { return lifetime_holds_.load(::std::memory_order_seq_cst) == 0; });
    }
    int lifetimeHolds() const { return lifetime_holds_.load(::std::memory_order_seq_cst); }

    void getInterfaceFamilies(::std::vector<ETCS::Buffer>& result) const
    {
        ::std::lock_guard<::std::mutex> lock(m_tagMutex);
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
            ::std::shared_lock<::std::shared_mutex> through(remote_mu_);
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
            // Who called stays above the call, and with it the closure it is in.
            // An entity's own context has no caller: there the module is above.
            if (!forward.up) forward.setParent(&self_bundle.ctx);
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
    // Forwards only. The Buffer& overload makes every check (tag present,
    // bundle non-null, not a stream) in order; a pre-check here through
    // tags[tag_type] would insert on a miss (operator[]) and dereference a
    // bundle that is null for a bare type-tag marker.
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
 * The serving side of callRemote: a broker that accepted a connection hands
 * its fd to the entity that serves it, on a thread the broker owns. Reads the
 * offer, checks it against this runtime (the tag is here, its bundle is
 * loaded, and its hash equals the asking side's), answers, then runs the
 * offered work function on its own half under the same contract as an
 * in-process pair: a consumer inline, a producer through its trampoline and
 * waited out. The fd is this call's from the moment it is handed over --
 * closed on every path, refusal included.
 *
 * `serves` is the broker's own say on which actions it reaches here for this
 * connection, asked with the bare action before anything runs; none given
 * means every one the tag has.
 *
 * IN EVERY MODULE, unlike the untyped stream call below: a module is what
 * holds the socket, and nothing untyped is said here. The tag and the action
 * are the far caller's, checked against this node before anything runs.
 *
 * Returns true if the offered work function ran.
 */
    bool serveRemoteStream(int fd, SignalContext ctx = {},
                           const ::std::function<bool(const ETCS::Buffer&)>& serves = {})
    {
        ETCS::MirrorBuffer half;
        half.bindContext(ctx);
        ::std::string key;
        HASH_TYPE     offered_hash = 0;
        bool          produces     = false;
        if (!half.takeOffer(fd, key, offered_hash, produces, ctx))
        {
            ETCS_LOG("[SERVE]", "No whole stream offer arrived -- closing the connection.");
            ETCS::fdio::close(fd);
            return false;
        }
        auto refuse = [&](const ::std::string& why)
        {
            ETCS_LOG("[SERVE]", "Stream offer for " << key << " refused: " << why);
            half.answerOffer(fd, why, ctx);
            ETCS::fdio::close(fd);
            return false;
        };
        ETCS::Buffer tag, action;
        try
        {
            ETCS::Buffer k(key.c_str());
            auto [t, a] = parseConjugateActionKey(k);
            tag = t; action = a;
        }
        catch (const ::std::exception&) { return refuse("'" + key + "' is not Tag.action"); }
        if (!hasTag(tag))
            return refuse("this node has no tag " + ::std::string(tag.c_str()));
        if (serves && !serves(action))
            return refuse(::std::string(action.c_str()) + " is not reached on this link");
        // A verb asked of a surface goes on through its wire (call()). A stream
        // would run on the instance that stands here for the far one.
        if (remoteWire())
            return refuse("it stands here for a " + ::std::string(tag.c_str())
                          + " in another runtime, and a stream is not passed on");
        if (!half.carriesChainOf(this))
            return refuse("the surface does not carry this node's wrappers");
        ModuleBundle* b = safeBundleFor(tag, produces ? "producer" : "consumer");
        if (!b)
            return refuse("tag " + ::std::string(tag.c_str()) + " has no loaded bundle here");
        if (b->hash != offered_hash)
            return refuse("tag " + ::std::string(tag.c_str()) + " hashes differently here ("
                          + ::std::to_string(b->hash) + " vs offered "
                          + ::std::to_string(offered_hash) + ") -- not the same code");
        // This runtime's own end of the edge is its own RID; the far end
        // keeps the RID the far runtime sent (an identity there, not here).
        const uint64_t from = produces ? getRID() : half.producerRid();
        const uint64_t to   = produces ? half.consumerRid() : getRID();
        const EdgeFrame edge(this);
        if (!edge) return refuse("this node is being deleted");
        ETCS::SharedPage* page = ETCS::SharedPage::allocate(getArena(), getRID());
        ETCS::MirrorBuffer::makeRemoteHalf(half, produces, page, fd, from, to, this);
        half.setPairMasks(ETCS::TagMask{}, ETCS::resolvePairModuleMask(tag, tag));
        if (!half.answerOffer(fd, "", ctx))
        {
            ETCS_LOG("[SERVE]", "The asking side left before the answer to " << key << ".");
            ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
            return false;
        }
        ETCS::MBuffer transport;
        if (produces) half.packProducer(transport);
        else          half.packConsumer(transport);
        try
        {
            // A produce trampoline queues its body and returns; a consume
            // trampoline runs inline. Either way the body is waited out
            // below before the fd closes under it.
            (*b)(getRID(), myConjugateKey(), action, transport, ctx);
        }
        catch (const ::std::exception& e)
        {
            ETCS_LOG("[SERVE]", key << " failed: " << e.what());
        }
        if (!produces) half.closeRead();
        half.awaitProducers();
        ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
        return true;
    }
#if defined(ETCS_LOADER) || defined(ETCS_SHELL_HOST)
    /*
 * -----------------------------------------------------------------------
 * Untyped stream call - for whoever runs scripts.
 *
 * What a script line `a.X() -> b.Y()` is: two entities and two names, with
 * no types. The transport does not ask for them: both halves run here, so the
 * stream is a ring, as it is between any two (core/MirrorBuffer.h).
 *
 * OPENING THE PAIR IS AN EVENT, and that is what orders it. The mask both
 * halves carry comes from PairMaskEvent, on the loader's ordering thread, and
 * every event a body raises while the pair is live is ordered under it
 * (Bundles.h, ActivePairModuleMask). It is the same event from any image, so
 * the pair is the same whether the loader or a Shell opened it.
 *
 * NOT IN EVERY MODULE. Which entities are wired to which is a script's to
 * say. A module that runs none is compiled without this overload, and has the
 * typed one below for the types it knows.
 * -----------------------------------------------------------------------
 */
    void call(const ETCS::Buffer& conjugateAction,
              const ETCS::Buffer& conjugateActionRcv,
              const ETCS::Buffer& config,
              SignalContext        ctx = {})
    {
        call(this, conjugateAction, conjugateActionRcv, config, ctx);
    }
#endif
    /*
 * THE STREAM PAIR WITH ONE HALF IN ANOTHER RUNTIME (StrategySocket).
 *
 * An entity with a remote wire stands for a node in another runtime
 * (setRemoteWire). When one end of a stream pair is such an entity, the half
 * that names it is not this runtime's to run: the wire's RemoteStream opens a
 * connected fd whose far end will run it, and this runtime runs the other
 * half on that fd -- one MirrorBuffer, not a pair (makeRemoteHalf). The
 * produce/consume contract holds on this side exactly as in-process:
 *
 *   far half PRODUCES  -- the near consumer runs inline on this frame and owns
 *                         it; when it returns, the fd closes and the far
 *                         producer's next write fails.
 *   far half CONSUMES  -- the near producer is queued to the pool as on a ring;
 *                         this frame blocks until the far consumer has
 *                         returned (its runtime closes the fd), then waits out
 *                         the produce body, then tears down.
 *
 * Before any stream frame the far half is OFFERED (MirrorBuffer::offerRemote):
 * "Tag.action", that tag's hash as this runtime has it, and the edge. The far
 * runtime refuses a tag it does not have or hashes differently, and both
 * sides log why -- a mismatch ends the connection, it never streams.
 *
 * Returns false only when neither end has a wire (the pair is local); every
 * other outcome, refusal included, is handled here and returns true.
 * Both ends remote is refused: no half would run here, so this runtime has
 * no frame to own.
 *
 * The caller stands on both ends (EdgeFrame) until this returns.
 *
 * THE WRAPPERS ON THE EDGE ARE THE NODE'S (ontology/Remote.h): the far node's
 * own there, and here the surface's, which must be the same types in the same
 * order. So both halves take their chain from the entity that stands on the
 * edge, not from whichever entity happens to produce.
 */
private:
    bool callRemote(ETCS::Entity*        producer_entity,
                    const ETCS::Buffer&  conjugateAction,
                    const ETCS::Buffer&  conjugateActionRcv,
                    const ETCS::Buffer&  config,
                    SignalContext        ctx,
                    const ETCS::TagMask& tag_mask)
    {
        const bool far_produces = producer_entity->remoteWire() != nullptr;
        const bool far_consumes = remoteWire() != nullptr;
        if (!far_produces && !far_consumes) return false;
        if (far_produces && far_consumes)
        {
            ETCS_LOG("[CALL]", "Stream call refused -- both " << conjugateAction
                     << " and " << conjugateActionRcv << " are on remote nodes; "
                     "neither half would run in this runtime.");
            return true;
        }
        ETCS::Entity*       far_proxy = far_produces ? producer_entity : this;
        ETCS::Entity*       near      = far_produces ? this : producer_entity;
        const ETCS::Buffer& far_key   = far_produces ? conjugateAction : conjugateActionRcv;
        const ETCS::Buffer& near_key  = far_produces ? conjugateActionRcv : conjugateAction;
        auto [far_tag, far_action_b]   = parseConjugateActionKey(far_key);
        auto [near_tag_b, near_act_b]  = parseConjugateActionKey(near_key);
        (void)far_action_b;
        const ETCS::Buffer near_tag    = near_tag_b;   // named locals: captured below (C++17)
        const ETCS::Buffer near_action = near_act_b;
        const HASH_TYPE    far_hash    = far_proxy->tagHash(far_tag);
        if (!far_hash)
        {
            ETCS_LOG("[CALL]", "Stream call refused -- " << far_key << " has no loaded bundle "
                     "here to hash, so its far code cannot be checked against this side's.");
            return true;
        }
        int fd = -1;
        {
            ::std::shared_lock<::std::shared_mutex> through(far_proxy->remote_mu_);
            if (ETCS::IWireRemote* wire = far_proxy->remoteWire())
                fd = wire->RemoteStream(far_key, config, far_produces, ctx);
        }
        if (fd < 0)
        {
            ETCS_LOG("[CALL]", "Stream call failed -- the remote wire for " << far_key
                     << " opened no connection.");
            return true;
        }
        ETCS::SharedPage* page = ETCS::SharedPage::allocate(getArena(), getRID());
        ETCS::MirrorBuffer half(config, ctx);
        ETCS::MirrorBuffer::makeRemoteHalf(half, !far_produces, page, fd,
            producer_entity->getRID(), getRID(), far_proxy);
        half.setPairMasks(tag_mask, ETCS::resolvePairModuleMask(near_tag, near_tag));
        ::std::string why;
        if (!half.offerRemote(far_key, far_hash, why))
        {
            ETCS_LOG("[CALL]", "Stream call " << conjugateAction << " -> " << conjugateActionRcv
                     << " ended before streaming: " << why);
            ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
            return true;
        }
        ETCS::MBuffer transport;
        if (far_produces)
        {
            half.packConsumer(transport);
            try
            {
                if (ModuleBundle* b = near->safeBundleFor(near_tag, "consumer"))
                    (*b)(near->getRID(), near->myConjugateKey(), near_action, transport, ctx);
            }
            catch (const ::std::exception& e)
            {
                ETCS_LOG("[CALL]", "Consumer failed: " << e.what());
                ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
                throw;
            }
            ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
        }
        else
        {
            half.packProducer(transport);
            // Dispatch token: the same window the local pair closes (see
            // the untyped call below) -- raised before the enqueue.
            ETCS::ProducerLiveness* dispatch_token = half.producerEnter();
            near->getThreadPool().enqueue(
                ETCS::Priority::High, ctx,
                [near, near_tag, near_action, transport, ctx, dispatch_token]() mutable
            {
                ETCS::ProducerLiveGuard _dispatch_live(dispatch_token);
                try
                {
                    if (ModuleBundle* b = near->safeBundleFor(near_tag, "producer"))
                        (*b)(near->getRID(), near->myConjugateKey(),
                             near_action, transport, ctx);
                }
                catch (const ::std::exception& e)
                {
                    ETCS_LOG("[CALL]", "Producer failed: " << e.what());
                }
            });
            // The far consumer owns the pair's lifetime from its side:
            // its runtime closes the fd when its body returns. Then shut
            // this side too, so a body still writing gets EPIPE rather
            // than waiting on a reader that is gone, and wait it out.
            ETCS::MirrorBuffer::awaitFarClose(fd, ctx);
            ETCS::fdio::shut(fd, true);
            ETCS::fdio::shut(fd, false);
            half.awaitProducers();
            ETCS::MirrorBuffer::teardownRemoteHalf(half, page);
        }
        return true;
    }
public:
#if defined(ETCS_LOADER) || defined(ETCS_SHELL_HOST)
    /*
 * Producer action on producer_entity, consumer action on this.
 */
    void call(ETCS::Entity*        producer_entity,
              const ETCS::Buffer&  conjugateAction,
              const ETCS::Buffer&  conjugateActionRcv,
              const ETCS::Buffer&  config,
              SignalContext        ctx = {})
    {
        if (!producer_entity) return;
        EdgeFrame       from(producer_entity);
        const EdgeFrame to(this);
        refuseLeaving(from, conjugateAction, to, conjugateActionRcv);
        wire(producer_entity, ::std::move(from), conjugateAction, conjugateActionRcv, config, ctx);
    }
    /*
 * The same for whoever finds its two ends by name, as a script line does while
 * another script may be deleting one. The holds keep both here until the call
 * stands on them, and are dropped before anything is emitted
 * (ETCS_ASSERT_NO_LIFETIME_HOLD).
 */
    static void call(LifetimeHold&        producer,
                     const ETCS::Buffer&  conjugateAction,
                     LifetimeHold&        consumer,
                     const ETCS::Buffer&  conjugateActionRcv,
                     const ETCS::Buffer&  config,
                     SignalContext        ctx = {});
private:
    static void refuseLeaving(const EdgeFrame& from, const ETCS::Buffer& conjugateAction,
                              const EdgeFrame& to,   const ETCS::Buffer& conjugateActionRcv)
    {
        if (!from || !to)
            throw ::std::runtime_error((!from ? conjugateAction : conjugateActionRcv).toString()
                                       + ": what it is on is being deleted");
    }
    // The caller stands on this, the consumer, until this has returned.
    void wire(ETCS::Entity*        producer_entity,
              EdgeFrame            from,
              const ETCS::Buffer&  conjugateAction,
              const ETCS::Buffer&  conjugateActionRcv,
              const ETCS::Buffer&  config,
              SignalContext        ctx)
    {
        /*
     * NAMED LOCALS, not the structured bindings themselves. A lambda below
     * captures tag_type and action, and capturing a structured binding is a
     * C++20 extension -- this tree builds as C++17, so clang takes it and
     * warns, on every module, every build. The binding is still where the
     * two names come from; these are ordinary variables copied out of it, so
     * the capture is an ordinary capture.
     */
        auto [tag_type_b, action_b]     = parseConjugateActionKey(conjugateAction);
        auto [tag_type_r, action_r] = parseConjugateActionKey(conjugateActionRcv);
        const ETCS::Buffer tag_type = tag_type_b;
        const ETCS::Buffer action   = action_b;
        if (!producer_entity->hasTag(tag_type) || !hasTag(tag_type_r))
        {
            ETCS_LOG("[CALL]", "Stream call failed -- producer RID:"
                     << producer_entity->getRID() << " has " << tag_type << ": "
                     << producer_entity->hasTag(tag_type)
                     << ", consumer RID:" << getRID() << " has " << tag_type_r << ": "
                     << hasTag(tag_type_r));
            return;
        }
        // What the two ends state about their stream, before either starts
        // (DynamicLoader.h). A pair on a far node is asked about too: its type
        // is loaded here, and the far side refuses any other build of it.
        const ::std::string refused = etcs_pair_refusal(producer_entity->safeBundleFor(tag_type, "producer"), action,
                                                        safeBundleFor(tag_type_r, "consumer"), action_r);
        if (!refused.empty()) throw ::std::runtime_error(refused);
        // One end stands for a node in another runtime: that half runs there.
        if (callRemote(producer_entity, conjugateAction, conjugateActionRcv,
                       config, ctx, ETCS::TagMask{}))
            return;
        ETCS::LMAXSequentialSharedPage* page = openRing();
        ETCS::MirrorBuffer producer(config, ctx);
        ETCS::MirrorBuffer consumer(config, ctx);
        ETCS::MirrorBuffer::makePair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(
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
 * worker start this and call safeBundleFor on freed tags.
 *
 * Two nested raises, one drop each: this one covers DISPATCH (enqueue ->
 * trampoline returns), the trampoline's own covers the BODY. The body's
 * is raised before this one is released, so the count never dips to zero
 * in between and the pair's frame sees one continuous "busy" from enqueue
 * to the last line of the produce body.
 */
        ETCS::ProducerLiveness* dispatch_token = producer.producerEnter();
        producer_entity->getThreadPool().enqueue(
            ETCS::Priority::High, ctx,
            [producer_entity, from = ::std::move(from), tag_type, action, transportProducer, ctx, dispatch_token]() mutable
        {
            ETCS::ProducerLiveGuard _dispatch_live(dispatch_token);
            const EdgeFrame         _from(::std::move(from));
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
 * "This call returned" has to mean more than "the CONSUMER half finished".
 * The produce body keeps running on a pool worker afterwards, still
 * holding `self`, and without the wait below nothing anywhere can tell.
 * For a script edge that is a live crash: the closure drain (run_script)
 * joins the detached script the moment the consumer returns, the next
 * line Deletes the entity, and the produce body is still calling into it.
 *
 * NOT the enqueue's future: the task enqueued above runs the module's
 * produce TRAMPOLINE, and that trampoline enqueues the actual body onto
 * the module's pool and returns. Its future is ready almost
 * immediately and says nothing about the body. The flag on the shared
 * page is what the body itself raises and clears
 * (SharedPage::producers_live).
 *
 * Order is load-bearing. The wait comes AFTER the consumer returns (which
 * is what stops draining the ring, so a blocked producer can make
 * progress) and BEFORE teardownPair (which frees the very page the
 * producer writes through). A producer blocked in writeRaw is woken by
 * the signal, not by the teardown -- every MirrorBuffer wait tests
 * ctx.isInterrupted()/isTerminated() -- and the closure raise that ends a
 * script edge is exactly that signal.
 *
 * Woken, not polled: the last body to leave wakes this frame
 * (SharedPage::producerLeft). There is no deadline. A produce body that
 * ignores its interrupt is ended by the ThreadPool watchdog, and its
 * ProducerLiveGuard's leave on the way out is what wakes this frame.
 */
        auto wait_for_producer = [&]()
        {
            /*
 * SAY THE READER IS GONE BEFORE WAITING FOR THE WRITER.
 *
 * A consumer can end for reasons the transport knows nothing about --
 * Surface::ConsumeFrames returns when its surface retires, and no
 * interrupt is raised anywhere. The producer is then asleep on a full
 * ring that only a reader empties, with nothing to observe, while the
 * wait below is for that very body to leave.
 *
 * closeRead makes the reader's departure a fact on the ring and wakes
 * that writer: its write answers false and the body leaves the way it
 * leaves any stream that ended.
 */
            consumer.closeRead();
            producer.awaitProducers();
        };
        try
        {
            if (ModuleBundle* b = safeBundleFor(tag_type_r, "consumer"))
                (*b)(getRID(), myConjugateKey(), action_r, transportConsumer, ctx);
        }
        catch (const ::std::exception& e)
        {
            ETCS_LOG("[CALL]", "Consumer failed: " << e.what());
            wait_for_producer();
            ETCS::MirrorBuffer::teardownPair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(
                producer, consumer, page);
            throw;
        }
        wait_for_producer();
        ETCS::MirrorBuffer::teardownPair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(
            producer, consumer, page);
    }
public:
#endif /*
 * ETCS_LOADER || ETCS_SHELL_HOST
 * -----------------------------------------------------------------------
 * Typed stream call - available to all translation units.
 *
 * ProducerTag and ConsumerTag are the CRTP leaf tag types. They give the
 * pair its tag mask, and say which half is Remote. The transport is the
 * boundary's (core/MirrorBuffer.h): a ring here, a socket to a far half.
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
        static_assert(!(ETCS::IsRemote<ProducerTag>::value && ETCS::IsRemote<ConsumerTag>::value),
                      "Both stream tags are Remote: neither half would run in this runtime.");
        if (!producer_entity) return;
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
        EdgeFrame       from(producer_entity);
        const EdgeFrame to(this);
        if (!from || !to)
        {
            ETCS_LOG("[CALL]", "Stream call " << conjugateAction << " -> " << conjugateActionRcv
                     << " does not start -- RID:" << (!from ? producer_entity : this)->getRID()
                     << " is being deleted.");
            return;
        }
        // A Remote tag (compile time) or an entity with a remote wire (run
        // time) puts one half in another runtime; callRemote runs this side.
        if (callRemote(producer_entity, conjugateAction, conjugateActionRcv, config, ctx,
                       ETCS::streamPairMask<ProducerTag, ConsumerTag>()))
            return;
        if constexpr (ETCS::IsRemote<ProducerTag>::value || ETCS::IsRemote<ConsumerTag>::value)
        {
            // Never a RID as an fd: a Remote tag whose entity has no wire has
            // no connection to stream on.
            ETCS_LOG("[CALL]", "Stream call refused -- " << conjugateAction << " -> "
                     << conjugateActionRcv << " names a Remote tag, but neither entity "
                     "has a remote wire (setRemoteWire) to open the far half.");
            return;
        }
        else
        {
        ETCS::LMAXSequentialSharedPage* page = openRing();
        ETCS::MirrorBuffer producer(config, ctx);
        ETCS::MirrorBuffer consumer(config, ctx);
        ETCS::MirrorBuffer::makePair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(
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
            from.leave();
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
            consumer.closeRead();
            producer.awaitProducers();
            ETCS::MirrorBuffer::teardownPair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(producer, consumer, page);
            throw;
        }
        // Same wait as the untyped stream call, for the same reason: the
        // produce body runs on the module's pool and still holds this pair's
        // page and its entity after the consumer returns.
        consumer.closeRead();
        producer.awaitProducers();
        ETCS::MirrorBuffer::teardownPair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(producer, consumer, page);
        }
    }
 
    static ::std::pair<ETCS::Buffer, ETCS::Buffer> parseConjugateActionKey(const ETCS::Buffer& key)
    {
        const char* raw = key.c_str();
        // Bounded by written: the action length below is computed from it, so
        // a dot past it would underflow. "Tag." (empty action) is malformed too.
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
 * ETCS_TAG_DECLARE, and addTag<T>, both go through
 * MemoryArena::allocate<T>() directly, never an ordinary new-expression
 * on a concrete leaf type) - they exist for standard-conformance and
 * the unlikely case of direct construction. operator delete below is a
 * no-op; what an ordinary `delete` of ANY Entity-derived pointer needs
 * is done by ~Entity(), REGARDLESS of which allocation path was used.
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
 * operator delete - a no-op. The destructor has already run
 * (unconditionally, by C++ semantics, by the time operator delete
 * is ever reached), and ~Entity() is what unlinks a CHILD's own outer
 * record via forget() (NOT evokeDestructor - the destructor must never
 * run twice) -- see its comment for why there and not here. Without
 * that unlink the parent's eventual full arena sweep would call the
 * destructor again: undefined behavior, not merely
 * theoretical (GLFWWindow::~GLFWWindow(), for one, is not idempotent).
 *
 * Deliberately does NOT touch local_arena_ here - that is the "coyote
 * time" feature: this entity's OWN grandchildren (anything it
 * addTag<T>'d) remain fully live and addressable, parented to THIS
 * entity's local_arena_, which itself remains reachable through
 * parent_'s arena until something explicitly reaches in (a targeted
 * EntityUnloadEvent on this entity or one of its ancestors, or the
 * eventual cascade when parent_'s own root ancestor is unloaded).
 * Reaching into local_arena_ here would forfeit that
 * deliberately-preserved window.
 *
 * Root is not an Entity, so this operator delete is never invoked
 * for one.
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
 * against a header without it mis-dispatches nothing -- it simply never
 * calls this. (That does NOT make a mixed build safe. Everything
 * still has to be rebuilt together.)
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
 * over, and whoever asks for an ordering mask substitutes all() -- keeping
 * the fail-shut decision in the two functions that ask (etcs_target_mask and
 * etcs_emit_mask, below).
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
 * Entity*)'s own comment), NOT
 * myTagBuffer()/myTag() (the CONCRETE type's own identity, e.g.
 * "SqliteLocalDatabase"). Those two are only the same string for a
 * type that implements its own eponymous contract; for any type
 * implementing a DIFFERENT contract than its own name, myTagBuffer()
 * is simply the wrong key -- operator[] on it would silently default-
 * construct a fresh, empty TagEntry (bundle == nullptr) for this
 * to dereference, rather than finding the real one. .find() here,
 * with an explicit throw on a miss, fails loudly instead.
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
 * Nearest claimant only, then stop: MarkObserved bubbles upward itself
 * (ontology/ObservableBase.h), so walking past the first one would mark the
 * ancestors twice.
 *
 * isDestructed stops the walk rather than skipping the link -- past a
 * half-destroyed ancestor there is nothing trustworthy left to climb. Only
 * reachable under arena teardown, which is the one context tag modification
 * never sees.
 *
 * Callers hold no lock here. MarkObserved takes its own and walks parents.
 */
public:
    /*
 * THE SAME COORDINATE IN TWO FRAMES. getRID counts the instances of a type
 * from the start of the runtime. An Environmental's tree has a zero of its own,
 * and getLocalRID counts from there: the topmost Environmental gives it to each
 * entity as it comes under it (IWireEnvironmental::Joined). So what the outside
 * of the tree makes does not move it, and the same tree made in another runtime
 * gives the same one. In no such tree there is one frame, and the two are one.
 */
    RID  getLocalRID() const { return local_rid_ ? local_rid_ : static_cast<RID>(getRID()); }
    void setLocalRID(RID rid) { local_rid_ = rid; }

    // `child` is coming under `parent`: what tree that is in, if any, counts it.
    static void joinTree(Entity* parent, Entity* child)
    {
        static const ETCS::Buffer key("Environmental");
        ETCS::IWireEnvironmental* top = nullptr;
        for (Entity* n = parent; n; n = n->getParent())
        {
            if (n->isDestructed()) return;
            if (void* p = n->getInterfacePointer(key)) top = static_cast<ETCS::IWireEnvironmental*>(p);
        }
        if (top) top->Joined(child);
    }

    /*
 * Call `action` on `who` for the outside: a guest, or somebody at a terminal. In
 * a tree that keeps what enters, the call is an input of it
 * (IWireEnvironmental::Called), and in no such tree a call and nothing more.
 *
 * One for a Private, or under one, or that names one in its argument, is made
 * and not kept: its material reaches no record. A secret is named in an argument
 * and never written there, so there is no other to look for. Nor is the Delete
 * of the tree itself: what would keep it is what goes.
 */
    static void callFromOutside(Entity* who, const Buffer& action, Buffer& argument, const SignalContext& ctx);

    static void markStateChange(Entity* from, RID origin)
    {
        for (Entity* n = from; n; n = n->getParent())
        {
            if (n->isDestructed()) return;
            void* p = n->getInterfacePointer(ETCS::Buffer("Observable"));
            if (!p) continue;
            static_cast<ETCS::IWireObservable*>(p)->MarkObserved(origin);
            return;
        }
    }
private:

    static bool tagModifyImpl(Entity* target, const ETCS::Buffer& key, bool is_remove)
    {
        const bool changed = tagModifyBody(target, key, is_remove);
        if (!changed || !target) return changed;
        markStateChange(target, target->getRID());
        return changed;
    }

    // ~ScopeTag's own half of the scope flag: the last call of a label has
    // left, so the flag goes -- unless another of that label has started
    // since, whose flag it is now. Never a request to stop, which is what the
    // same key means coming from anyone else (tagModifyBody).
    static bool scopeLeftImpl(Entity* target, const ETCS::Buffer& key, bool)
    {
        const ::std::string label = key.toString().substr(::std::string(ETCS::ScopeTag::kPrefix).size());
        // Whoever waits for the flag to go may delete this entity then, so it is
        // held over the mark, which climbs to its parents and is made with no
        // lock. One that is going already has no hold to give and needs no mark.
        const bool held = target->tryHold();
        const bool gone = [&]
        {
            ::std::lock_guard<::std::mutex> gate(target->gate_mu_);
            {
                ::std::lock_guard<::std::mutex> lock(target->m_tagMutex);
                if (target->scope_.live(label) || target->flags_.erase(key) == 0) return false;
            }
            target->gate_cv_.notify_all();   // awaitScopesDrained
            return true;
        }();
        if (!held) return gone;
        if (gone) markStateChange(target, target->getRID());
        target->releaseHold();
        return gone;
    }

    static bool tagModifyBody(Entity* target, const ETCS::Buffer& key, bool is_remove)
    {
        if (!is_remove)
        {
            ::std::lock_guard<::std::mutex> lock(target->m_tagMutex);
            return target->flags_.emplace(key, true).second;
        }
 
        /*
 * Scope check FIRST, highest priority -- before even the
 * foundational-name check below (a scope key can never collide
 * with myTag()/getSourceTag() anyway, but this ordering makes
 * the precedence explicit rather than incidental). A hit means
 * `key` names the "active_scope_<label>" flag shared by every
 * currently-in-flight stream call carrying that label -- see
 * ScopeTag's own comment (Bundles.h). Interrupts the
 * SignalContext of every one of those calls and returns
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
                // Zero live scopes: fall through. The flag of a call that
                // has just left, asked for before ~ScopeTag took it down.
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
 * ETCS_MAKE_INSTANCE's generated constructor -- but removal would reach it,
 * because this lookup finds `tags` before falling through to flags_ and the
 * foundational-name check above only covers myTag()/getSourceTag().
 *
 * Removing one does not remove the family: the interface pointer is fixed at
 * construction and the type is still downcastable to it. All it does is
 * desynchronise hasTag from what the entity actually IS, so a
 * hasTag("Wrapper")-style membership check (MirrorBuffer's wrap-chain
 * resolution, verify_tag, a `requires` bracket) starts answering no about a
 * type that fulfils it.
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
            }
            else
            {
                changed = (target->flags_.erase(key) > 0);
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
 * addTagImpl in DynamicLoader.h. The child is already fully
 * constructed by the time this runs; this function only ever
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
 * Because every addTag<T> call across the whole process is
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
            static_assert(sizeof(RIDList<T*>) == sizeof(RIDList<Entity*>), "dropListIfEmpty gives back a list of any type");
            auto* list = parent->local_arena_->allocate<RIDList<T*>>(*parent->local_arena_);
            it = parent->typed_children_.emplace(tag, list->handle(tag.c_str())).first;
            /*
 * First time THIS tag type has ever been seen on this entity -
 * record it in insertion order. Deliberately NOT inside the
 * block below (which runs on every attach, not just the first
 * per type) - see typed_child_order_'s own comment for why
 * this is a type-level, not instance-level, record.
 */
            parent->orderChildType(tag);
        }
 
        RID rid = child->getRID(); // virtual call - no cast needed
        it->second.invoke_insert(rid, child);
 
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
     * is what the ordering mask should be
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
 * ctx is threaded through -- see Scope's own comment (Bundles.h) for why
 * the whole point of this type is to make each in-flight call's own
 * SignalContext reachable from ~Entity()'s own interrupt sweep, which
 * needs an actual ctx to register, not just a flag string.
 */
inline ETCS::ScopeTag::ScopeTag(ETCS::Entity* entity, const char* label,
                                 const ETCS::SignalContext& ctx,
                                 const ETCS::TagMask& extra)
    : call(entity ? entity->module_.parent : nullptr), e(entity), extra_mask(extra)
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
 * "active_scope_Listen" -- the label alone, no guard address. An address
 * would make every instance's flag unique, so the flag could only ever
 * express the fine-grained target, and express it as an unreadable
 * string no shell user could type. The label alone is a genuine flag
 * (a boolean fact: is a Listen running), shared by every concurrent
 * instance, and the per-instance targeting is a real interface that
 * can carry an index.
 */
    tag = ETCS::Buffer((::std::string(kPrefix) + label).c_str());
    /*
 * Register BEFORE addTag: registerScope is a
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
    ETCS_TRACK(opened_in = ScopeTracker::tag_opens(conjugate_key.toString() + "." + label);)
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
 * where it lives.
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
 * HOW MANY LIFETIME HOLDS THIS THREAD IS INSIDE, a turn on the mirror (FoundList)
 * counted as one.
 *
 * Not for correctness -- the counts on the entities are that -- but so the one
 * rule a held region carries can be CHECKED. A hold makes the loader's
 * ordering thread wait, and so does a turn; emitting an ordered event from
 * inside one makes this thread wait on the loader. Both at once is the
 * deadlock, and it is the only way to build one out of this mechanism.
 */
inline thread_local int lifetime_hold_depth = 0;

/*
 * A LIST FOUND BY NAME, AND THE TURN IT WAS FOUND IN (EventNode::mirror_turn).
 * The list is another module's, which may unload once the turn is over, so the
 * two are one object: what is wanted out of the list is taken while this
 * stands, and an entity that has to outlast it is held out of it (invoke_hold).
 *
 * Nothing is emitted inside one, for the reason nothing is inside a
 * LifetimeHold, and the same count checks it.
 */
class FoundList
{
public:
    FoundList() = default;
    explicit FoundList(ETCS::EventNode* owner) : turn_(owner->mirror_turn) { ++lifetime_hold_depth; }
    ~FoundList() { release(); }
    FoundList(FoundList&& o) noexcept : turn_(::std::move(o.turn_)), list_(o.list_) { o.list_ = nullptr; }
    FoundList& operator=(FoundList&&) = delete;

    // This turn with `list` as its answer. With none, the turn ends here.
    FoundList with(const RIDListHandle* list) &&
    {
        list_ = list;
        if (!list) release();
        return ::std::move(*this);
    }
    void release()
    {
        list_ = nullptr;
        if (!turn_.owns_lock()) return;
        turn_.unlock();
        --lifetime_hold_depth;
    }
    const RIDListHandle* operator->() const { return list_; }
    const RIDListHandle& operator*()  const { return *list_; }
    explicit operator bool() const { return list_ != nullptr; }
    bool operator==(::std::nullptr_t) const { return !list_; }
    bool operator!=(::std::nullptr_t) const { return list_ != nullptr; }
private:
    ::std::shared_lock<::std::shared_mutex> turn_;
    const RIDListHandle*                    list_ = nullptr;
};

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
inline FoundList etcs_ridmap_named(ETCS::EventNode* owner, const ETCS::Buffer& key)
{
    if (!owner || key.written == 0) return {};
    const ::std::string s = key.toString();
    const auto colon = s.rfind(':');
    const ::std::string wanted = (colon == ::std::string::npos)
                                 ? ::std::string() : s.substr(0, colon);
    const ETCS::Buffer bare = etcs_bare_family_key(key);
    FoundList turn(owner);
    auto answer = [&turn](const RIDListHandle* list) { return ::std::move(turn).with(list); };
    auto own    = [&]
    {
        auto it = owner->ridMap.find(bare);
        return answer(it != owner->ridMap.end() ? &it->second : nullptr);
    };

    /*
 * A NAMED MODULE IS ANSWERED BY THAT MODULE OR NOT AT ALL. The caller said
 * which; substituting a different provider's list would be answering a
 * question nobody asked.
 */
    if (!wanted.empty())
    {
        if (wanted == (owner->scope ? owner->scope : "")) return own();
        auto mirror = owner->ridMirror.find(bare);
        if (mirror != owner->ridMirror.end())
        {
            for (auto& row : mirror->second)
                if (row.module.toString() == wanted) return answer(&row.handle);
            // The name IS mirrored, just not by that module. A different
            // provider's list is not an answer to a question that named one.
            return {};
        }
        /*
 * NO MIRROR BUCKET AT ALL MEANS THERE IS ONLY ONE IMAGE, so this image is that
 * module -- and the own map is the answer whatever the qualifier says.
 *
 * THIS IS THE COLLAPSED BUILD. A mirror row is how a SEPARATE image announces
 * a list; under emscripten (and the kernel path later) the module's EventNode
 * IS the loader's, registerLoader detects the identity and skips the absorb,
 * so every module's list sits in ridMap and ridMirror is empty. A qualified
 * lookup that insisted on a mirror row would refuse there, with the list
 * sitting in the very map it declined to read.
 *
 * In a multi-image build this fires only when nothing mirrored the name, where
 * the own map is the sole candidate anyway -- so the rule is not a special case
 * for one platform, it is the general statement the mirror was always making.
 */
        return own();
    }

    /*
 * THE MIRROR FIRST, AND THE OWN MAP ONLY AS A FALLBACK -- the opposite of what
 * reads naturally, and the order matters.
 *
 * In a LOADER build the loader's own ridMap has a row for every family in
 * ontology.h, because ETCS_SUPERTYPE_BASE publishes one wherever the header is
 * included -- and every one of them is EMPTY, since nothing is ever constructed
 * in the loader's own image. Preferring the own map would therefore shadow the
 * mirror with an empty list: a live-count for a family would read 0 with
 * entities in it, and a multi-provider family would pass as unambiguous.
 *
 * So: one publisher is an answer, several is the ambiguity this refuses rather
 * than guesses, and none means nobody but possibly this image has the name.
 */
    auto mirror = owner->ridMirror.find(bare);
    if (mirror != owner->ridMirror.end())
    {
        auto& rows = mirror->second;
        if (rows.size() == 1) return answer(&rows.front().handle);
        if (rows.size() > 1)  return {};
    }
    return own();
}

/*
 * THE LIST THAT ACTUALLY HOLDS THAT RID -- own map first, then every image
 * that published the name.
 *
 * The RID is what makes a single answer possible where the name alone cannot
 * give one. Every provider publishes "Lifecycle"; exactly one of their lists
 * contains a given RID, so asking with the RID in hand is asking a question
 * that HAS one answer, and the mirror walk is how it is found. Without the
 * RID the honest answer is the set, which is collect_in_family's job.
 *
 * `which` reports the publishing module when the answer came out of the
 * mirror, and is left untouched when it came out of the caller's own map --
 * the ambiguity report and the unload log both want to name a provider, and
 * reconstructing one by parsing a key string is what this avoids.
 */
inline FoundList etcs_ridmap_row(ETCS::EventNode* owner,
                                 const ETCS::Buffer& key, RID rid,
                                 ETCS::Buffer* which = nullptr)
{
    if (!owner || key.written == 0 || rid == 0) return {};
    const ETCS::Buffer bare = etcs_bare_family_key(key);
    FoundList turn(owner);

    auto it = owner->ridMap.find(bare);
    if (it != owner->ridMap.end() && it->second.invoke_contains(rid))
        return ::std::move(turn).with(&it->second);

    auto mirror = owner->ridMirror.find(bare);
    if (mirror == owner->ridMirror.end()) return {};
    for (auto& row : mirror->second)
        if (row.handle.invoke_contains(rid))
        {
            if (which) *which = row.module;
            return ::std::move(turn).with(&row.handle);
        }
    return {};
}

/*
 * AN ENTITY FROM A BARE RID, WITH NO TYPE AND NO FAMILY -- own lists first,
 * then every image that published into the mirror.
 *
 * Sound because RIDs are runtime-unique, so the first hit is the only hit. USE
 * ONLY WHEN THE TYPE IS GENUINELY UNKNOWN: it touches every row, where naming
 * the type touches one.
 *
 * IT EXISTS HERE SO THAT IT EXISTS ONCE. ridMap is a public member and the loop
 * is three lines, so a module could write this walk itself; a copy in a module
 * is one more place a change to where the lists are stored has to be noticed,
 * and it fails silently when it is not. So the walk is an accessor, and a
 * module that wants a bare RID asks rather than iterates.
 */
inline Entity* etcs_resolve_rid_anywhere(ETCS::EventNode* owner, RID rid)
{
    if (!owner || rid == 0) return nullptr;
    const FoundList turn(owner);
    for (auto& entry : owner->ridMap)
        if (Entity* e = entry.second.invoke_get(rid)) return e;
    for (auto& bucket : owner->ridMirror)
        for (auto& row : bucket.second)
            if (Entity* e = row.handle.invoke_get(rid)) return e;
    return nullptr;
}

inline Entity* etcs_resolve_by_key(const ETCS::Buffer& conjugate_key, RID rid)
{
    if (rid == 0 || conjugate_key.written == 0) return nullptr;
    ETCS::EventNode* owner = etcs_loader_event_node();
    if (!owner) return nullptr;
    const FoundList h = etcs_ridmap_row(owner, conjugate_key, rid);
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
    ETCS_TRACK(ScopeTracker::tag_closes(opened_in);)
    ETCS::Entity* live = etcs_resolve_by_key(conjugate_key, rid);
    ETCS_TRACK(if (!live) ScopeTracker::wrong("ScopeTag", conjugate_key.toString() + " RID:" + ::std::to_string(rid) + " " + tag.toString(),
                                              "closed after its entity was gone");)
    if (!live) return;
    Scope::Removal rem = live->unregisterScope(scope_id);
    // Unregister first, THEN the flag: scopeLeftImpl reads the registry, and
    // this entry still in it would keep the flag up.
    if (rem.found && rem.last_of_label) live->retractScopeFlag(tag, extra_mask);
}
 
/*
 * Routed through Entity::anyScopeActive() -- scope_ is the actual,
 * authoritative registry (what ~Entity()'s own interrupt sweep walks);
 * the "active_scope_*" flags are a REPL-visible mirror of it, not the
 * other way around, so this does not walk flags_ to infer presence.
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
 * action -- and every such answer would differ only in the name it was given.
 *
 * So the leaves are the SOURCE REGION each name corresponds to: the span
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
 * not a fallback to a name hash. A name hash returned where a content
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
 * attachModule (and everything else that needs a host) takes
 * LifetimeOwner -- tagged to hold either an Entity* or a Root* -- so
 * Root has no reason to masquerade as an Entity just to satisfy an
 * `Entity&` parameter, and inheriting it is a real cost for no real
 * benefit: a Root that is an Entity pays for an entity-local sub-arena
 * (local_arena_, allocated off the GLOBAL arena in Entity's own
 * constructor) it never uses, and because ~Entity()'s own body never
 * reclaims that arena early and a Root is never arena-resident for
 * anything else to reclaim it via either, every Root constructed that
 * way would leak one 4KB MemoryArena until process exit.
 * Standalone, it simply doesn't have local_arena_ (or
 * tags/flags_/typed_children_) to leak in the first place.
 *
 * ROOT IS THE ENTRY POINT FOR THE ONTOLOGY; SHELL IS THE ENTRY POINT
 * FOR LIFETIMES AND SIGNALS. A Root is where a module gets attached and
 * where typed entities come from -- it answers "what exists". It holds
 * no signal authority of its own and starts no control thread, so it
 * cannot answer "what is running, and how do I stop it": that is the
 * executor's (CommandExecutor.h). A control thread is a script's
 * execution; its authority is a SignalContext chain and the jobs it
 * detaches are the registry's, each on a Root of its own. A Root spawns
 * a Shell, the provider type scripts are handed to, which holds the
 * outer edge of the closure it runs them in.
 *
 * Tag is deliberately lowercase ("root") - the ONE exception to the
 * TitleCase convention every other entity tag follows in this codebase.
 * That's intentional, structural marking: "root" can never collide with a
 * real dispatch tag (which are always TitleCase by convention). It is
 * also what generateRID<Root>() uses as its own Derived::TAG, seeding
 * Root's own RID sequence the identical, deterministic way every other
 * leaf type's RID sequence is seeded -- no clock, no address, no
 * randomness anywhere in that computation.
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
 * WHAT THIS TESTS. The dance below is unsafe
 * exactly when the machinery it needs is gone: ChangeModuleEvent is
 * synchronous on the loader's ordering thread, and EventNode::alive()
 * is false precisely once that thread has been joined in ~EventNode.
 * Alive means the event completes; dead means there is nothing left
 * to complete it and the OS reclaims the mapping anyway. A raised
 * signal, by itself, says nothing about either.
 *
 * NOT `ctx_.isInterrupted() || ctx_.isTerminated()`. A signal on this
 * Root's chain is a proxy for "the process is tearing itself down"
 * only while the ONLY thing that raises a signal is the process
 * stopping, and it is not: a closure ending raises the same authority
 * (SignalContext::raiseClosure) with the runtime very much alive.
 * Under that test a detached script's Root -- whose ctx_ IS that
 * closure's chain -- would take this branch and return WITHOUT
 * unregistering, leaving root_registry holding a pointer into a
 * thread stack that the closure drain has already joined and
 * unmapped, for findRootCandidate to hand to requestUnloadImpl.
 *
 * The race a signal test would also guard -- ~Root's vacate
 * firing a RequestUnloadEvent that dlclose's while the process
 * exits -- is closed at its own level, by
 * PendingUnloadRegistry::join_all (DynamicLoader.h). Guarding it
 * a second time here, with a condition that also drops registry
 * bookkeeping, would cost more than it buys.
 *
 * ctx_ is still carried and still load-bearing -- every entity this
 * Root hosts reaches it as signal authority -- it is just not
 * what decides this branch.
 */
        if (!ETCS::EventNode::alive())
        {
            /*
 * RETURNING EARLY IS NOT ENOUGH. module_ is a MEMBER, destroyed in
 * reverse declaration order regardless of what this body does, and
 * ~Module() has its OWN independent path to the identical cascade
 * (its "Root going out of scope" branch, DynamicLoader.h, gated only
 * on `parent && hosting_entity.kind == Root`), so silencing ~Root()'s
 * attempt alone leaves ~Module()'s to fire anyway.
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
 * Relying on ~Module() to do this would be an ownership inversion (Module is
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
 * == nullptr) entity. Both typed overloads share one shape: construct T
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
 *                                 how root entities are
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
 * local_arena_ comes off the global singleton).
 * Harmless today: every spawn yields parent_ == nullptr, and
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
 
 
inline ETCS::DestroyEvent::DestroyEvent(const char* key, ETCS::RID r, bool children)
        : Event(key), rid(r), delete_children(children) {};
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
inline bool etcs_try_hold(Entity* e) { return e && e->tryHold(); }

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
 * beneath it so the pair cannot drift.
 *
 * The two must name the same keys. Fanout inserts under the names
 * getInterfaceFamilies() returns, read out of interface_pointers_, so this
 * removes under those. A removal that walked getTags() instead -- a different
 * map -- and built qualified "Module:Tag" keys from it would never name the
 * same key, and the unqualified family lists would keep entities already
 * destructed. Those lists are what resolve_in_family checks FIRST, before
 * asking the loader.
 *
 * ONE REMOVAL IS ENOUGH, and that is a consequence of what the mirror holds.
 * A mirror row wraps the RIDList in the PUBLISHING MODULE's image -- the very
 * list `mine` below names -- so removing from this module's own list is already
 * removing from what every other image sees through it. A second removal
 * through the loader would be the same list a second time: a no-op in a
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

/*
 * THE DEFAULT ORDERING MASK OF AN EVENT ON ONE ENTITY, in the two places it can
 * be asked. A type's mask comes from its own structure and nobody writes one by
 * hand: its bit is its place in its module's tag list, fixed at compile time
 * (ETCS_TAG_DECLARE), and its closure is every type it has taken a typed
 * reference to (addTagTrampoline). So every stream that orders events on
 * entities already has a real default, and only has to ask for it.
 *
 *   etcs_target_mask   asked by whoever ORDERS the event: EventStream's default
 *                      mask_for, on an ordering thread. The type's bit and its
 *                      whole closure, wide and correct. It does not read the
 *                      causal edge: that belongs to the work function running
 *                      on the asking thread, and on an ordering thread that is
 *                      not the function that emitted the event.
 *
 *   etcs_emit_mask     asked where the event is EMITTED, on the emitting
 *                      thread: the type's bit and the edges the running work
 *                      function has been seen to touch (CausalEdgeMask,
 *                      Bundles.h), the whole closure until that has settled.
 *                      Narrow and correct. A stream that wants it carries it on
 *                      the event, as TagModifyEvent does. `extra` is the one
 *                      thing a caller supplies (ScopeTag's stream pair).
 *
 * Both fail shut: a type with no contract identity is the last thing to grant
 * independence from, so it orders against everything.
 */
inline ETCS::TagMask etcs_target_mask(const Entity& target)
{
    if (!target.myTagMask().any()) return ETCS::TagMask::all();
    return target.myTagClosure();
}
inline ETCS::TagMask etcs_emit_mask(const Entity& target,
                                    const ETCS::TagMask& extra = ETCS::TagMask{})
{
    ETCS::TagMask m = ETCS::CausalEdgeMask(target.myTagMask(), target.myTagClosure()) | extra;
    if (!m.any()) m = ETCS::TagMask::all();
    return m;
}

inline bool etcs_retire_entity(Entity* e)
{
    if (!e) return false;
    // Gate first: no new hold is granted, so no walk that has not started ever
    // will. destroyImpl does this around an explicit Delete; this covers the
    // arena's reclaim -- the other way every entity dies.
    e->beginRetire();
    // Then tell every body running on it to stop, before anything it is using
    // is taken away. Cooperative, so this does not wait: a body stops at its
    // next look at its own context. A body that starts after this is told at
    // once (registerScope). One an explicit Delete has told already is not told
    // a second time for it.
    e->tellAllScopes();
    // Then wait for what was already inside. After the interrupt,
    // deliberately: a body that has been asked to stop drains in one iteration.
    e->awaitQuiesced();
    // Release while the parent link is still live -- "unbind from what holds
    // you" is on its own list of jobs.
    bool released = false;
    if (void* raw = e->getInterfacePointer(ETCS::Buffer("Lifecycle")))
        released = static_cast<ETCS::IWireLifecycle*>(raw)->Release();
    /*
 * Then leave the parent's child list, for every entity. Left to ~Entity()
 * alone, a child is still answerable through getTypedChild
 * while its own destructor runs, and a caller that resolves it then reads a
 * vtable coming apart. reclaimEntity is the moment that
 * works -- before unlinkRecord, before ~T(), and ours to order.
 *
 * ~Entity() still makes the same call; removeTypedChild is a no-op once the RID
 * is gone, so neither path has to know about the other.
 */
    e->detachFromParent();
    /*
 * A CHILD LEAVING IS A SUBTREE CHANGE, and this is what says so.
 *
 * tagModifyImpl already marks for a tag going on or off, on the argument that
 * tags are the state surface and a transition on it makes every observer out
 * of date. A node being removed from the tree is the same claim with a larger
 * delta: what its parent would compose is no longer what it composed last
 * time. Nothing else covers it -- reparentChildrenTo, detachFromParent and
 * removeTypedChild are all pure bookkeeping, and none of the drawable leaf
 * types drop their own "established" flag on the way out -- so without this a
 * compositor's TakeObserved answers false and it re-blits a raster still
 * containing the deleted node until something unrelated (a moving scene, an
 * FPS label) wakes it for its own reasons.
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
    // Under a cascade or a teardown the parent is dying too, and the subtree's
    // root tells the tree above once, with its own retire (etcs_cascade_depth,
    // MemoryArena.h); a mark per child would be a climb to the root per child.
    if (etcs_cascade_depth == 0)
        Entity::markStateChange(e->getParent(), e->getRID());
    // And leave every registry it was published into, keyed the way it was
    // admitted. This is what turns "the RID resolved" into "it is alive".
    etcs_supertype_fanin(e);
    return released;
}

inline Entity* etcs_child_elsewhere(Entity* of, MemoryArena*& home)
{
    ::std::vector<::std::pair<ETCS::Buffer, RID>> children;
    of->getTypedChildren(children);
    for (const auto& [tag, rid] : children)
        if (Entity* child = of->getTypedChild(tag, rid); child && child->isModuleRoot())
        {
            home = &child->getOwningArena();
            return child;
        }
    return nullptr;
}

inline void etcs_supertype_fanout(Entity* e)
{
    if (!e) return;
    ::std::vector<ETCS::Buffer> families;
    e->getInterfaceFamilies(families);
    if (families.empty()) return;

    auto& ridMap = ETCS::EventNode::getInstance().ridMap;
    const RID rid = e->getRID();
    for (const ETCS::Buffer& family : families)
    {
        auto it = ridMap.find(family);
        if (it == ridMap.end()) continue;   // a family this module does not publish
        // insert_iface, not insert: this list's T is a base subobject
        // (Gate_*, Lifecycle_*), so the pointer it must store is the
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

    // One already taken by a list's own lookup (RIDListHandle::hold).
    static LifetimeHold adopt(Entity* held)
    {
        LifetimeHold h;
        if (held) { h.held_ = held; ++lifetime_hold_depth; }
        return h;
    }

    explicit operator bool() const { return held_ != nullptr; }
    Entity* get() const { return held_; }

    // Drop it early, which is what a walk does before it emits anything.
    void release()
    {
        if (!held_) return;
        ETCS_TRACK(if (lifetime_hold_depth <= 0)
                       ScopeTracker::wrong("LifetimeHold", "on RID:" + ::std::to_string(held_->getRID()), "closed on a thread that did not take it");)
        held_->releaseHold();
        held_ = nullptr;
        --lifetime_hold_depth;
    }

private:
    Entity* held_ = nullptr;
};

inline LifetimeHold Entity::holdTypedChild(const ETCS::Buffer& tag, RID rid) const
{
    ::std::lock_guard<::std::mutex> lock(m_tagMutex);
    auto it = typed_children_.find(tag);
    return LifetimeHold::adopt(it == typed_children_.end() ? nullptr : it->second.invoke_hold(rid));
}

// etcs_resolve_rid_anywhere, held the same way.
inline LifetimeHold etcs_hold_rid_anywhere(ETCS::EventNode* owner, RID rid)
{
    if (!owner || rid == 0) return {};
    const FoundList turn(owner);
    for (auto& entry : owner->ridMap)
        if (Entity* e = entry.second.invoke_hold(rid)) return LifetimeHold::adopt(e);
    for (auto& bucket : owner->ridMirror)
        for (auto& row : bucket.second)
            if (Entity* e = row.handle.invoke_hold(rid)) return LifetimeHold::adopt(e);
    return {};
}

// etcs_resolve_by_key, held the same way.
inline LifetimeHold etcs_hold_by_key(const ETCS::Buffer& conjugate_key, RID rid)
{
    if (rid == 0 || conjugate_key.written == 0) return {};
    ETCS::EventNode* owner = etcs_loader_event_node();
    if (!owner) return {};
    const FoundList h = etcs_ridmap_row(owner, conjugate_key, rid);
    return LifetimeHold::adopt(h ? h->invoke_hold(rid) : nullptr);
}

} // namespace ETCS
// Of the loader's node; of this image's own where no loader registered it.
inline ETCS::CallScope*& ETCS::CallScope::OnThisThread()
{
    EventNode* const loader = etcs_loader_event_node();
    return (loader ? loader : &EventNode::getInstance())->running_call();
}
inline ETCS::CallScope::CallScope(Entity* on, const char* label, const SignalContext* called_with)
    : e(EventNode::on_ordering_thread ? nullptr : on), name(label), ctx(called_with),
      running(OnThisThread()), outer(running)
{
    running = this;
}
inline ETCS::ScopeHold ETCS::HoldCall(const char* otherwise)
{
    CallScope* const c = CallScope::OnThisThread();
    if (!c || !c->e || EventNode::on_ordering_thread) return {};
    if (!c->held)
    {
        c->held.emplace();
        c->held->hold          = ScopeHold(new ScopeRecord);
        c->held->rid           = c->e->getRID();
        c->held->conjugate_key = c->e->myConjugateKey();
    }
    c->held->otherwise.writeString(otherwise);
    return c->held->hold;
}
inline bool ETCS::CallScope::settled()
{
    const ScopeRecord&        call = *held->hold.of;
    ::std::optional<ScopeTag> scope;
    if (call.holds.load(::std::memory_order_acquire) > 1)
    {
        // Opening the scope takes the ordering thread, so it can't be done under
        // the hold on the entity's lifetime; the frame keeps it there meanwhile.
        ::std::optional<Entity::EdgeFrame> here;
        if (const LifetimeHold live = etcs_hold_by_key(held->conjugate_key, held->rid)) here.emplace(live.get());
        if (here && *here) scope.emplace(e, name, *ctx);
        else if (here)     return false;   // it is being deleted
    }
    const SignalContext& told = scope ? scope->ctx() : *ctx;
    while (true)
    {
        const uint32_t seen = Crossings().load(::std::memory_order_acquire);
        const bool     last = call.holds.load(::std::memory_order_acquire) == 1;
        if (call.flag.load()) return false;
        if (last) return true;
        if (told.isInterrupted() || told.isTerminated()) return false;
        WaitCrossing(seen);
    }
}
namespace ETCS
{
inline Entity::EdgeFrame::EdgeFrame(Entity* on)
    : rid_(on->getRID()), key_(on->myConjugateKey())
{
    ::std::lock_guard<::std::mutex> gate(on->gate_mu_);
    if (on->leaving_) return;
    ++on->edges_;
    on_ = true;
}

// Held, because a reclaim does not wait for the frame.
inline void Entity::EdgeFrame::leave()
{
    if (!on_) return;
    on_ = false;
    const LifetimeHold live = etcs_hold_by_key(key_, rid_);
    ETCS_TRACK(if (!live) ScopeTracker::wrong("EdgeFrame", key_.toString() + " RID:" + ::std::to_string(rid_), "closed after its entity was gone");)
    if (!live) return;
    Entity* e = live.get();
    ::std::lock_guard<::std::mutex> gate(e->gate_mu_);
    if (--e->edges_ == 0) e->gate_cv_.notify_all();
}

#if defined(ETCS_LOADER) || defined(ETCS_SHELL_HOST)
inline void Entity::call(LifetimeHold& producer, const ETCS::Buffer& conjugateAction,
                         LifetimeHold& consumer, const ETCS::Buffer& conjugateActionRcv,
                         const ETCS::Buffer& config, SignalContext ctx)
{
    Entity* const   p = producer.get();
    Entity* const   c = consumer.get();
    if (!p || !c) return;
    EdgeFrame       from(p);
    const EdgeFrame to(c);
    producer.release();
    consumer.release();
    refuseLeaving(from, conjugateAction, to, conjugateActionRcv);
    c->wire(p, ::std::move(from), conjugateAction, conjugateActionRcv, config, ctx);
}
#endif

/*
 * A resolved interface pointer WITH the interval over which it stays valid.
 *
 * Falsy means the same thing a null resolve means -- not published, not
 * in the list, or gone -- plus one case a bare pointer cannot
 * express: being deleted right now. Truthy means the entity cannot be freed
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
 * STOPPING AT THE CALLER'S OWN NODE implements only the first of the two
 * questions and silently answers null to the second -- and null here is
 * indistinguishable from "no such entity", so every caller's `if (!x) return;`
 * turns a composed call into a no-op with nothing logged.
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
 * shares a number with the one meant. That is the same class of failure as
 * the silent null above: a wrong answer that looks exactly like a right one.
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
 * The grouping is the structure (EventNode::ridMirror), so the candidates for
 * a family are exactly one bucket lookup, and the provider each came from is a
 * field rather than a substring -- not a linear walk over every published
 * name, accepting any key that ENDS in ":Family".
 *
 * The ambiguity rule is the reason this is not a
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

    const FoundList turn(owner);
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
                         "process. This overload can only answer with one, so it answers with "
                         "none: use collect_in_family to get them all, or name the provider, "
                         "e.g. resolve_in_family(\"" << mod << ":" << bare << "\", rid).");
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
 * The matches ARE the information a caller needs
 * to choose between them, and throwing them away to return null leaves the
 * caller knowing only that something went wrong. Returning the set puts the
 * decision where it belongs.
 *
 * Appends rather than clearing, so a caller can accumulate across several
 * families into one list. Returns how many THIS call added.
 */
template <typename Base>
inline size_t collect_in_family(const char* family, RID rid, ::std::vector<Base*>& out)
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
 * EACH LIST AT MOST ONCE.
 *
 * In a multi-image build the caller's own map and the loader's are different
 * objects, so reading both is two different lists. Under a single-address-space
 * build (emscripten) they are THE SAME MAP, and reading both returns every
 * member duplicated. The identity check below is what makes one shape
 * correct in both builds instead of one being a spelling that only works in one.
 */
    if (!qualified)
    {
        auto it = mine_node->ridMap.find(bare);
        if (it != mine_node->ridMap.end())
            if (void* p = it->second.invoke_get_iface(rid))
            { out.push_back(static_cast<Base*>(p)); ++added; }
    }

    if (!owner) return added;

    const FoundList turn(owner);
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
            { out.push_back(static_cast<Base*>(p)); ++added; }
    }

    if (mirror == owner->ridMirror.end()) return added;
    for (auto& row : mirror->second)
    {
        if (qualified && row.module.toString() != wanted_module) continue;
        if (void* p = row.handle.invoke_get_iface(rid))
        { out.push_back(static_cast<Base*>(p)); ++added; }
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
    const FoundList h = etcs_ridmap_named(owner, ETCS::Buffer(qualified));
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
    const FoundList h = etcs_ridmap_named(owner, ETCS::Buffer(qualified));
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
inline void ETCS::Entity::callFromOutside(Entity* who, const Buffer& action, Buffer& argument, const SignalContext& ctx)
{
    static const Buffer keeps("Environmental"), secret("Private");
    IWireEnvironmental* top = nullptr;
    Entity*             root = nullptr;
    for (Entity* n = who; n; n = n->getParent())
    {
        if (n->getInterfacePointer(secret)) { who->call(action, argument, ctx); return; }
        if (void* p = n->getInterfacePointer(keeps)) { top = static_cast<IWireEnvironmental*>(p); root = n; }
    }
    if (who == root && ::std::string_view(action.buf, action.written) == who->getSourceTag().toString() + ".Delete") top = nullptr;
    EventNode* const    loader = etcs_loader_event_node();
    const ::std::string said(argument.buf, argument.written);
    for (size_t at = 0; top && at < said.size(); )
    {
        const size_t end = ::std::min(said.find_first_not_of("0123456789", at), said.size());
        const RID    rid = end > at ? ::std::strtoull(said.substr(at, end - at).c_str(), nullptr, 10) : 0;
        Entity*      e   = rid && loader ? etcs_resolve_rid_anywhere(loader, rid) : nullptr;
        if (e && e->getInterfacePointer(secret)) top = nullptr;
        at = end + 1;
    }
    if (top) top->Called(who, action, argument, ctx);
    else     who->call(action, argument, ctx);
}

#endif
