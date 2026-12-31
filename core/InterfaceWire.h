#ifndef INTERFACE_WIRE_H__
#define INTERFACE_WIRE_H__

#include "Buffer.h"
#include "SignalContext.h"

namespace ETCS
{

// ---------------------------------------------------------------------------
// InterfaceWire — the slots the RUNTIME itself calls, one per ontology family
// that means something to it.
//
// THE PROBLEM THIS NAMES. Core sits underneath the ontology: ontology.h
// includes core, so core can never name a family type. But some families are
// not merely descriptive -- the runtime has to CALL them. A wrapper stage has
// to be invoked on every packet; a released entity has to be told before its
// memory goes. Without something in core to call through, each of those
// arrives as its own ad-hoc arrangement: a virtual bolted onto Entity, a
// function pointer the ontology installs at load, a reinterpret_cast justified
// in a comment somewhere else.
//
// SO THE ARRANGEMENT IS THE THING, and it gets a name and one home. A wire is
// a pure-virtual interface declared HERE, in core, which an ontology family
// inherits as its FIRST NON-VIRTUAL BASE. The runtime then takes the interface
// pointer the family already registers under its bare name
// (ETCS_MAKE_INSTANCE) and reinterprets it as the wire -- which is exact,
// because under the Itanium C++ ABI a first non-virtual base subobject sits at
// offset 0, so the two pointers are bit-identical.
//
// THAT OFFSET-ZERO REQUIREMENT IS A REAL DEPENDENCY on each family's declared
// base order, not a style note. Getting it wrong produces a silently
// mis-adjusted pointer at runtime rather than a compile error, which is why it
// is stated here once, next to every wire, instead of being rediscovered at
// each use site.
//
// The rule for whether a family needs one is narrow: does the RUNTIME call it,
// as against other entities calling it? Surface, Drawable and Orderable are
// called by their peers and need no wire. Wrapper and Lifecycle are called by
// the transport and the arena, which are underneath the ontology and have
// nothing else to reach them through.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// WireScope — a wrapper stage's own declaration of which transport
// strategies it applies to. Checked once per stage, at chain-resolution
// time (resolveWrapChain, DynamicLoader.h) — never per packet — since a
// wrapper's applicability to a given strategy is a fixed classification
// (Scope() is const), not something that varies call to call.
//
// NetworkOnly is the fit for anything whose whole purpose IS the wire
// (TLSWrapper, WebsocketWrapper) — LMAX never leaves the process, so
// wrapping it would be pure overhead with nothing to protect against.
// All is the fit for anything orthogonal to transport (access control,
// auditing) that should apply uniformly regardless of strategy.
// ---------------------------------------------------------------------------
enum class WireScope : uint8_t
{
    None        = 0,
    LMAX        = 1 << 0,
    Pipe        = 1 << 1,
    Socket      = 1 << 2,
    NetworkOnly = Pipe | Socket,
    All         = LMAX | Pipe | Socket,
};

// ---------------------------------------------------------------------------
// IWireWrapper — the transport's slot. Fulfilled by the Wrapper family
// (ontology/Wrapper.h), called by MirrorBuffer on every framed payload and by
// DynamicLoader when it resolves a chain.
//
// The wire the pattern is named after: declared in core, inherited first by
// Wrapper_, reinterpreted from the registered interface pointer.
// ---------------------------------------------------------------------------
struct IWireWrapper
{
    virtual ~IWireWrapper() = default;
    // A stage is one skin walked two ways, so each way can refuse. False from
    // either REFUSES the frame: on the way out, a stage that will not let it
    // leave; on the way in, a seal that does not match or a codec handed a
    // corrupt frame. Whoever runs the chain stops there (MirrorBuffer ends the
    // stream) rather than passing on what this stage would not vouch for.
    virtual bool Wrap(ETCS::MBuffer& io, ETCS::SignalContext ctx) = 0;
    virtual bool Unwrap(ETCS::MBuffer& io, ETCS::SignalContext ctx) = 0;
    virtual void Close(ETCS::MBuffer& io, ETCS::SignalContext ctx) { (void)io; (void)ctx; }
    virtual ETCS::WireScope Scope() const = 0;
};

// ---------------------------------------------------------------------------
// IWireLifecycle — the arena's slot. Fulfilled by the Lifecycle family
// (ontology/Lifecycle.h), called by MemoryArena immediately before an entity's
// memory is reclaimed, on every path that reclaims it.
//
// WHY THE RUNTIME NEEDS THIS ONE. An entity can die two ways -- a script's
// Delete, or the closure that made it ending -- and the second path needs a way
// to tell the type it is happening. The destructor is too late: by then the
// object is coming apart and the graph around it may be gone, so the things a
// release needs to do (unbind from something holding you, resolve a peer, stop
// a stream) are exactly the things it can no longer do.
//
// Release() returns whether THIS call did the work, so the two entry points can
// tell each other apart; the exactly-once guarantee is the family's, not the
// caller's (ontology/LifecycleBase.h).
// ---------------------------------------------------------------------------
struct IWireLifecycle
{
    virtual ~IWireLifecycle() = default;
    virtual bool Release() = 0;
    virtual bool Released() const = 0;
    virtual bool Established() const = 0;
};

// ---------------------------------------------------------------------------
// A RUNNING BODY HAS NO WIRE. Asking it to stop, reading that back, and the
// body saying it left are all in its scope (Bundles.h, ScopeTag): the scope's
// flag is the request, the context the body is handed is what it polls, and
// the scope unregistering is the body saying it left, which wakes whoever
// waits (Entity::awaitScopesDrained). The arena's reclaim funnel asks through
// the scope registry (etcs_retire_entity).
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// IWireObservable — the observation slot. Fulfilled by the Observable
// family (ontology/Observable.h).
//
// The general causal structure: something records the state of another and
// wants to know when that changes. Nothing about what is looked at, how, or
// what is made of it -- those are USERS of it. The hash in particular (the
// family's getHash) is its own cache that happens to fit this shape exactly;
// it observes and marks through here, on an edge of its own, rather than
// living on this wire.
//
// Dirty is PER OBSERVER, which is the whole reason this is a wire and not a
// bool. Two observers of one thing each need telling once; a single
// read-and-clear flag lets whichever looks first consume the other's
// invalidation.
// ---------------------------------------------------------------------------
// The observer's own end of one edge. Defined in core because it crosses the
// wire: two words, trivially copyable, fixed layout -- the same reason TBuffer
// exists rather than ::std::string.
//
// slot is a CACHE of the RID->position inversion, never a replacement for it.
// The RID stays the identity; the slot makes reading the edge a load and a
// compare instead of a search, and a handle whose slot has been vacated and
// reused fails its verify rather than silently addressing a stranger.
struct ObserverEdge
{
    uint64_t observer_rid = 0;
    uint16_t slot         = 0;
    bool valid() const { return observer_rid != 0; }
};

struct IWireObservable
{
    virtual ~IWireObservable() = default;

    // Register something that watches this entity, and hand back its end of the
    // edge. An observer that is an ancestor does not need this -- see
    // MarkObserved.
    virtual ObserverEdge Observe(uint64_t observer_rid) = 0;
    virtual void Unobserve(uint64_t observer_rid) = 0;

    /*
     * This entity changed. Marks every registered observer, then bubbles to the
     * nearest Observable ancestor, which does the same -- so a change reaches
     * the root by composition rather than by anyone walking the whole tree.
     *
     * ORIGIN IS WHO CAUSED IT, and it is carried unchanged through every hop.
     * The observer whose RID equals it is skipped: you never need telling about
     * a change you made yourself.
     *
     * That one bit of identity is what a bare flag cannot express, and its
     * absence is a lost update rather than an inefficiency. A node that writes
     * its own cache marks itself along with everyone else, so it would have to
     * clear its own bit afterwards -- and that clear cannot tell its own mark
     * from one a concurrent writer left during the write, so it swallows it.
     * Skipping at the source removes the clear, and with it the race.
     */
    virtual void MarkObserved(uint64_t origin_rid) = 0;

    /*
     * Mark my own observers and STOP -- no walk in either direction.
     *
     * The primitive the DOWNWARD edge is built from. MarkObserved says "what I
     * contain changed", which is news to whoever holds a merged copy of me, so
     * it travels up. The opposite statement -- "the frame I hand my children
     * changed" -- is news to what is below me, and the two cannot be the same
     * call: a compositor recomposing its own pixels is not telling its children
     * their coordinates moved.
     *
     * On the wire because reaching a child's Observable half is a cross-family
     * hop like any other; the walk that uses it is family-level
     * (ObservableBase::MarkObservedBelow).
     */
    virtual void MarkObservedLocal(uint64_t origin_rid) = 0;

    /*
     * A SEQUENCE OF WRITES IS ONE CHANGE -- open one, and the marks inside it
     * set observers' edges without walking upward until it closes, which then
     * makes the single statement the sequence was.
     *
     * On the wire for the same reason MarkObservedLocal is: the caller that
     * needs it is usually in another module, writing into a raster it reached by
     * family, and it holds neither the leaf type nor the base. Use
     * etcs_observed_batch (ontology/Observable.h) rather than these directly --
     * a Begin without its End is an entity that never announces again.
     *
     * Not a lock. It changes when a statement is made, not who may write.
     */
    virtual void BeginBatch() = 0;
    virtual void EndBatch()   = 0;

    // Read-and-clear through a held edge: index, verify, test-and-clear. No
    // search, and a stale handle is detected rather than aliased.
    virtual bool TakeObserved(const ObserverEdge& edge) = 0;

    // Has this changed since `observer` last looked? Read-and-clear, and only
    // for that observer.
    virtual bool TakeObserved(uint64_t observer_rid) = 0;
};

// ---------------------------------------------------------------------------
// IWireRemote — the call's slot, and the runtime's edge out of itself. CLAIMED
// by the Remote family: an entity that stands, in this runtime, for a node in
// ANOTHER one.
//
// Entity::call is what reaches it, which is why it is a wire. A verb on such
// an entity is not this image's to run, and neither half of a stream pair
// that names it is either -- but the CALLER still says both halves, exactly
// as it does in-process (the produce/consume contract, ETCS_API.h). So the
// runtime asks the entity for the far half and runs the near half itself:
//
//   RemoteWork   -- run `action` (bare, no tag) on the far node with this
//                   Buffer; the answer comes back in it, as a local work
//                   function's does. False: not delivered, nothing written.
//   RemoteStream -- a connected socket whose far end is running `action` on
//                   the far node, as the producer (`produces`) or consumer
//                   of the pair, with this config. The near half is then an
//                   ordinary pair on it. -1 if none opened.
//
// A link that is lost ends the stream that ran on it: whoever wants the pair
// again asks for it again, and that is a new crossing.
// ---------------------------------------------------------------------------
struct IWireRemote
{
    virtual ~IWireRemote() = default;
    virtual bool RemoteWork(const Buffer& action, Buffer& data, const SignalContext& ctx) = 0;
    virtual int  RemoteStream(const Buffer& action, const Buffer& config, bool produces,
                              const SignalContext& ctx) = 0;
};

// ---------------------------------------------------------------------------
// IWireEnvironmental — the replay's slot. Fulfilled by the Environmental
// family (ontology/Environmental.h).
//
// What comes in from outside the runtime is said again by no script, so the
// entity that takes it keeps it. A replay hands it back the way it came:
// through Enter, on an entity whose type it does not know.
//
//   Enter       -- one input, whole, or what is kept of one and the bytes that
//                  lie beside it. Kept and handed to the type as one step, so
//                  the order kept is the order the type took them in. False:
//                  not taken, and nothing was kept.
//   Called      -- a call of the outside's, on `who`, in the tree this is the
//                  topmost of (Entity::callFromOutside): made here, and kept.
//   Entered     -- input `seq` (0-based) as it came, and its place among all
//                  that entered the tree this stands in. False past the head.
//   EnteredHead, EnteredChain -- how many, and the chain over them in order:
//                  two entities handed the same inputs hold the same two.
//   Joined      -- `who` comes under this, the topmost of its tree, on the
//                  thread that orders it: count it in the tree's own frame
//                  (Entity::getLocalRID).
// ---------------------------------------------------------------------------
struct Content;
struct IWireEnvironmental
{
    virtual ~IWireEnvironmental() = default;
    virtual bool     Enter(const Buffer& input, const Content& beside) = 0;
    virtual void     Called(Entity* who, const Buffer& action, Buffer& argument, const SignalContext& ctx) = 0;
    virtual bool     Entered(uint64_t seq, uint64_t& place, Buffer& input) = 0;
    virtual uint64_t EnteredHead() = 0;
    virtual uint64_t EnteredChain() = 0;
    virtual void     Joined(Entity* who) = 0;
};

} // namespace ETCS

#endif
