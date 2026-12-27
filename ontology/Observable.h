#ifndef SUPERTYPE_OBSERVABLE_H__
#define SUPERTYPE_OBSERVABLE_H__

#include "../core_defs.h"
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Observable — something records the state of another and wants to know when
// that changes.
//
// THE ONE-BIT RELATION. A relation applies a transformation to what it lands
// on and holds for as long as it is kept (Relational.h). An observation is
// that with everything but one bit taken out: the edge between the two is the
// relation, and all it carries is "what you hold of me has expired". So this
// family refines Relational, and it is worth having apart from the relation it
// stands for because the bit is cheap to ask: an observer peeks at it and pays
// for the rest only when it is set.
//
// INFORMATION TRAVELS ONLY ALONG THESE EDGES, by a push and a pull. The push
// (MarkObserved, or Apply to one observer) sets bits and computes nothing. The
// pull (TakeObserved) is the observer's, when it next acts, and that is where
// anything is paid for. Whatever changed between two pulls arrives as one set
// bit: the passive changes are not recorded one by one, and the next pull has
// all of them in it.
//
// THE DIRTY BIT BELONGS TO THE RELATION, not to either end of it. Not a
// property of the observed (it has no single state of being stale -- it is
// stale to one watcher and current to another), and not one of the observer
// (which holds a cache, not a claim about someone else). What it is, is one
// bit per EDGE, and everything below follows from that:
//
//   - two observers of one thing each have their own edge, so neither can
//     consume the other's invalidation. A single read-and-clear flag on the
//     observed is the bug this shape makes impossible;
//   - an edge that does not exist carries nothing, which is why an
//     unregistered observer is told true: it has no edge to have been told
//     along, so it cannot claim to be current.
//
// EDGES ARE INTRINSIC ONLY FOR PARENT/CHILD, AND THEY RUN BOTH WAYS. Containment
// is one relation carrying two different statements, and each is news to the
// opposite side:
//
//   upward    MarkObserved       "what I contain changed" -- so anything holding
//                                a merged copy of me is stale. Bubbles to the
//                                nearest Observable ancestor, which does the same.
//   downward  MarkObservedBelow  "the frame I hand you changed" -- so anything
//                                you derive FROM me is stale. Marks direct
//                                children; each continues when it acts.
//
// Neither implies the other, which is why they are two calls. A container
// rebuilding what it holds tells its parent something and its children nothing;
// a container MOVING tells its children that what they derive from it shifted,
// and tells its parent something else entirely. One call for both would make
// every rebuild look like a reparenting to everything underneath it.
//
// Both directions are intrinsic because containment is what makes them true: a
// child no more registers to hear that its parent moved than an ancestor
// registers to hear that a descendant changed. EVERY OTHER edge is declared with
// Observe(): anything that keeps a copy of, or a value derived from, something
// it does not contain.
//
// SELF-OBSERVATION IS REGISTERED, not intrinsic, and the distinction is not
// pedantic. A node watching its own subtree is not its own parent; the edge
// from a node to itself has to be stated like any other, which is what
// ObservableBase::ObserveSelf is for. A node that caches something derived
// from below it and skips that registration gets the unregistered answer --
// true, forever -- and rebuilds on every pull with nothing to report it.
//
// NOTHING HERE SAYS WHAT IS LOOKED AT OR HOW. What an observer makes of what it
// looks at is a projection, and that is View (View.h), which refines this.
//
// ETCS::IWireObservable first and non-virtual -- see core/InterfaceWire.h.
// ---------------------------------------------------------------------------
class Observable_ : public ETCS::IWireObservable, virtual public ETCS::Entity
{
public:
    virtual ~Observable_() = default;

    ETCS::ObserverEdge Observe(uint64_t observer_rid) override = 0;
    void Unobserve(uint64_t observer_rid) override = 0;
    void MarkObserved(uint64_t origin_rid) override = 0;
    virtual bool MarkObservedHop(uint64_t origin_rid) = 0;
    // THE HASH. This entity's state and everything under it, as one number:
    // type tags, tags, flags and which children exist, composed in RID order.
    // The state is what a thing is, so it is what its hash is over; values are
    // not state and are not in it (each RID answers its own, Causal.h).
    // Pulled lazily: see ObservableBase::getHash.
    virtual uint64_t getHash() = 0;
    void BeginBatch() override = 0;
    void EndBatch() override   = 0;
    bool TakeObserved(const ETCS::ObserverEdge& edge) override = 0;
    bool TakeObserved(uint64_t observer_rid) override = 0;

    // NOTHING ELSE. The four above are the wire, answered by the base for
    // every claimant, so this family adds no dispatched method of its own and
    // `ace ontology` correctly reports it as having none -- the same shape
    // Lifecycle has.
    //
    // "Is anyone watching" (Observed) and "who" (ObserverRids) both live on
    // ObservableBase instead: declared here they would be pure virtuals no
    // leaf implements, a lineage claim with nothing behind it, and the tool
    // flags one. Nothing outside this family asks either of these.
};

// This entity's Observable half, or null if it never claimed the family.
// Reached by family name like every other cross-family hop -- a caller holding
// another family's interface pointer has no static route to it, by design.
inline ETCS::IWireObservable* etcs_observable_of(ETCS::Entity* e)
{
    if (!e) return nullptr;
    void* p = e->getInterfacePointer(ETCS::Buffer("Observable"));
    return p ? static_cast<ETCS::IWireObservable*>(p) : nullptr;
}

/*
 * Mark the nearest Observable at or above `from`.
 *
 * One call reaches every holder above: MarkObserved bubbles to ITS nearest
 * Observable ancestor, which does the same, so the walk to the root is made
 * by composition and is not written out here.
 *
 * Starts AT `from` rather than at its parent, so a writer outside the tree
 * passes the node it wrote to and a node that changed itself passes `this` --
 * both the same statement.
 *
 * Walks up when `from` has no Observable half rather than giving up: a leaf
 * that never claimed the family still gets its ancestors told, so forgetting
 * the claim degrades the signal instead of dropping it.
 *
 * ORIGIN IS `from`, WHICH EXCLUDES from's OWN SELF EDGE (MarkObservedLocal
 * skips the edge whose observer is the origin -- a node is not news to itself).
 * So a writer reaching a node from outside marks every edge INTO that node and
 * not the node's edge to itself: a node asking "did my subtree change"
 * correctly hears nothing about what someone wrote straight into it, while
 * everyone holding a copy of it is told. A cache gated on the self edge alone
 * therefore never sees foreign writes; gate it on the edge to whoever is reading.
 */
inline void etcs_mark_observed(ETCS::Entity* from)
{
    for (ETCS::Entity* n = from; n; n = n->getParent())
        if (ETCS::IWireObservable* o = etcs_observable_of(n))
        { o->MarkObserved(from->getRID()); return; }
}

/*
 * A batch on whatever Observable `target` is, for the length of a scope.
 *
 * The family verbs are on ObservableBase (BeginBatch/EndBatch, which say why),
 * and a caller in another module holds neither the leaf type nor the base -- it
 * holds an RID or an Entity*. So the hop is by family name like every other one
 * here, and a target that never claimed Observable is simply not batched rather
 * than an error: the sequence still runs and still marks per write.
 *
 * SCOPED, because the one thing a batch must not do is leak. An early return or
 * a throw between Begin and End would leave an entity that never announces
 * anything again, which presents as every copy of it frozen for no visible
 * reason -- far worse than announcing too often.
 */
class etcs_observed_batch
{
public:
    explicit etcs_observed_batch(ETCS::Entity* target)
        : m_o(etcs_observable_of(target))
    { if (m_o) m_o->BeginBatch(); }

    ~etcs_observed_batch() { if (m_o) m_o->EndBatch(); }

    etcs_observed_batch(const etcs_observed_batch&)            = delete;
    etcs_observed_batch& operator=(const etcs_observed_batch&) = delete;

    bool held() const { return m_o != nullptr; }

private:
    ETCS::IWireObservable* m_o = nullptr;
};

/*
 * The downward counterpart: say that what `from` hands its children has moved.
 *
 * Free-function form for the same reason etcs_mark_observed has one -- a caller
 * holding another family's pointer or writing from outside the tree has no route to the
 * family, and a leaf that never claimed Observable should degrade rather than
 * drop the statement.
 *
 * Deliberately NOT a walk to the leaves. One level, and each child that acts on
 * the mark passes it on; see ObservableBase::MarkObservedBelow.
 */
inline void etcs_mark_observed_below(ETCS::Entity* from)
{
    if (!from) return;
    ::std::vector<::std::pair<ETCS::Buffer, ETCS::RID>> kids;
    from->getTypedChildren(kids);
    for (const auto& entry : kids)
    {
        ETCS::Entity* child = from->getTypedChild(entry.first, entry.second);
        if (!child) continue;
        if (ETCS::IWireObservable* o = etcs_observable_of(child))
            o->MarkObservedLocal(from->getRID());
    }
}

#endif // SUPERTYPE_OBSERVABLE_H__
