/*
 * DrawableOntologyTesterLoader — a compile-and-run proof for the Drawable
 * lineage, with no module and no backend anywhere in it. The leaves are
 * defined right here and allocated straight off the arena: what is under test
 * is the ONTOLOGY, and a backend in the picture would only mean a second
 * thing that could be wrong.
 *
 * What it proves, in order:
 *
 *   1.  A Drawable leaf compiles owing only operator<, and one inheritance
 *       registers six interface pointers that answer for the same entity.
 *   2.  A node's drawable children come out in painter's order across
 *       concrete types, and the order follows Order() when it moves.
 *   3.  Orderable derives five comparisons from the leaf's one.
 *   4.  A typed-children list orders by the leaf's operator<; Reorder() is
 *       the seam for a key that moves, and an insert needs none.
 *   5.  A search on that order returns the whole range of equal standing.
 *   6.  The dirty bit is one per EDGE: two observers of one thing cannot
 *       consume each other's news.
 *   7.  An edge is addressed by its handle, and a stale handle is detected.
 *   8.  Self-observation is registered, settles, and hears its subtree.
 *   9.  A child entering and a type releasing are state changes, and a
 *       family marker cannot be removed.
 *   10. A change below reaches an observer above with nothing registered
 *       between them.
 *   11. A tag going on or off is a state transition, and a tag operation
 *       that moves nothing wakes no one.
 *   12. The containment edge runs both ways, one level per mark.
 *   13. MarkObservedLocal marks its own edges and walks nowhere.
 *   14. A mark from elsewhere survives a node's own change.
 *   15. Edges past one word continue in further blocks, origin still exact.
 *   16. A view reaches a device as a child whose skin is open, and the
 *       projection toggle stores only the request.
 */
#undef ETCS_PRODUCTION_BUILD
#ifndef ETCS_MODULE_NAME
#define ETCS_MODULE_NAME "DrawableOntologyTester"
#endif
#include "../ETCS.h"
#include <iostream>
#include <string>
#include <utility>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;
static void check(bool ok, const std::string& what)
{
    if (ok) { ++g_pass; std::cout << "  ok    " << what << "\n"; }
    else    { ++g_fail; std::cout << "  FAIL  " << what << "\n"; }
}

// ---------------------------------------------------------------------------
// A node in a picture.
//
// It claims Drawable and nothing else; View, Observable, Relational, Orderable
// and Causal arrive with it. The root and every node under it are the SAME
// class -- the root is just the one nobody nested inside anything else.
// ---------------------------------------------------------------------------
class BoxNode : public DrawableBase<BoxNode>
{
public:
    WIRE_TYPE_IDENTITY(BoxNode)

    int32_t z = 0;

    // The ONE comparison Orderable requires. >, <=, >=, == and != are
    // derived from it by OrderableBase -- there is nothing else to declare
    // and no way to make the six disagree.
    bool operator<(const BoxNode& o) const { return z < o.z; }

    // The scalar a parent merges children of several types by.
    int32_t Order() const override { return z; }
};

// ---------------------------------------------------------------------------
// A second concrete type of node. Identical obligations; the only difference
// is that it is another type, so it sits in another list and shares no
// operator< with a BoxNode.
// ---------------------------------------------------------------------------
class TriangleNode : public DrawableBase<TriangleNode>
{
public:
    WIRE_TYPE_IDENTITY(TriangleNode)

    int32_t z = 0;

    bool operator<(const TriangleNode& o) const { return z < o.z; }
    int32_t Order() const override { return z; }
};

// ---------------------------------------------------------------------------
// A node that also claims Lifecycle, so Release has something to fire on.
// ---------------------------------------------------------------------------
class ReleasableNode : public DrawableBase<ReleasableNode>,
                       public LifecycleBase<ReleasableNode>
{
public:
    WIRE_TYPE_IDENTITY(ReleasableNode)

    bool operator<(const ReleasableNode& o) const { return this->getRID() < o.getRID(); }

    bool released_ran = false;
    void ReleaseConcrete() { released_ran = true; }
};

// ---------------------------------------------------------------------------
// A device as the ontology has it: a body with a skin, and nothing more of
// its own. Closed is the ordinary state of a device between being spawned and
// its backing existing.
// ---------------------------------------------------------------------------
class TestDevice : public DeviceBase<TestDevice>
{
public:
    WIRE_TYPE_IDENTITY(TestDevice)

    bool OpenConcrete(const ETCS::Buffer&) override { m_open = true;  return true; }
    bool CloseConcrete() override                   { m_open = false; return true; }
    bool IsOpenConcrete() const override            { return m_open; }

private:
    bool m_open = false;
};

int main()
{
    shell_startup();
    WIRE_CONTEXT();

    auto& arena = ETCS::MemoryArena::getInstance();

    std::cout << "=== Drawable ontology ===\n";

    // -- 1. one inheritance, six families ----------------------------------
    BoxNode* canvas = arena.allocate<BoxNode>();

    check(canvas->getInterfacePointer(ETCS::Buffer("Drawable")) != nullptr,
          "leaf registers Drawable");
    for (const char* family : { "View", "Observable", "Relational", "Orderable", "Causal" })
        check(canvas->getInterfacePointer(ETCS::Buffer(family)) != nullptr,
              std::string("leaf registers ") + family + " (inherited lineage)");

    // Reached the way foreign code actually reaches it: by family name, with
    // no static_cast from the concrete type and no knowledge of which leaf
    // answered.
    {
        View_*   as_view   = static_cast<View_*>(
            canvas->getInterfacePointer(ETCS::Buffer("View")));
        Causal_* as_causal = static_cast<Causal_*>(
            canvas->getInterfacePointer(ETCS::Buffer("Causal")));
        check(as_view && as_view->Subject() == canvas->getRID(),
              "View_ interface pointer answers for this entity: it is its own subject");
        check(as_view && as_causal && &as_view->Pose() == &as_causal->Order4(),
              "View_ and Causal_ name ONE position: the pose is the causal rows");
    }

    // -- 2. painter's order -------------------------------------------------
    //
    //   canvas
    //     panel
    //       tri  (TriangleNode, Order 2)
    //       dot  (BoxNode,      Order 1)
    //
    // dot and tri are two concrete types, so they sit in two lists with no
    // operator< between them, and tri's list was attached first. What orders
    // them is the scalar every member answers, Order(): lower comes first, so
    // higher ends up on top.
    {
        BoxNode* panel = canvas->addTag<BoxNode>();
        TriangleNode* tri = panel->addTag<TriangleNode>();
        tri->z = 2;
        BoxNode* dot = panel->addTag<BoxNode>();
        dot->z = 1;

        std::vector<Drawable_::ChildRef> top, under;
        canvas->collectDrawableChildren(top);
        panel->collectDrawableChildren(under);
        check(top.size() == 1
           && canvas->resolveChild(top[0]) == static_cast<Drawable_*>(panel)
           && under.size() == 2
           && panel->resolveChild(under[0]) == static_cast<Drawable_*>(dot)
           && panel->resolveChild(under[1]) == static_cast<Drawable_*>(tri),
              "a node lists its own drawable children, ascending Order()");

        // Raised past tri with nothing else said: the merge reads Order() at
        // every collect, and each of the two is alone in its own type's list.
        dot->z = 5;
        panel->collectDrawableChildren(under);
        check(under.size() == 2
           && panel->resolveChild(under[0]) == static_cast<Drawable_*>(tri)
           && panel->resolveChild(under[1]) == static_cast<Drawable_*>(dot),
              "raising a node's Order() lists it last");
    }
    arena.deleteEntity(canvas, true);

    // -- 3. Orderable: one operator required, five derived -----------------
    {
        BoxNode* lo   = arena.allocate<BoxNode>();
        BoxNode* hi   = arena.allocate<BoxNode>();
        BoxNode* same = arena.allocate<BoxNode>();
        lo->z   = 1;
        hi->z   = 7;
        same->z = 1;

        check(*hi >  *lo && !(*lo >  *hi),   "operator> derived from the leaf's operator<");
        check(*lo <= *hi && !(*hi <= *lo),   "operator<= derived");
        check(*hi >= *lo && !(*lo >= *hi),   "operator>= derived");
        check(*lo != *hi && !(*lo != *same), "operator!= derived");

        check(*lo == *same && !(*lo == *hi),
              "== is EQUIVALENCE under the ordering -- two distinct entities, equal standing");
        check(lo->getRID() != same->getRID(),
              "...and identity is still the RID, which they do not share");

        arena.deleteEntity(lo, true);
        arena.deleteEntity(hi, true);
        arena.deleteEntity(same, true);
    }

    // -- 4. the RIDList orders a homogeneous list by the leaf's operator< --
    //
    // Five boxes under one parent, spawned in an order that has nothing to
    // do with their z. A plain enumeration of the list they live in is by RID,
    // which says nothing about z either; the ordered view is by z.
    {
        BoxNode* stack = arena.allocate<BoxNode>();

        const int32_t zs[] = {40, 10, 50, 20, 30};
        std::vector<BoxNode*> made;
        for (int32_t z : zs)
        {
            BoxNode* n = stack->addTag<BoxNode>();
            n->z = z;
            made.push_back(n);
        }

        std::vector<std::pair<ETCS::Buffer, ETCS::RID>> ordered;
        stack->getOrderedTypedChildren(ordered);
        bool ascending = ordered.size() == 5;
        int32_t prev = -1;
        for (const auto& e : ordered)
        {
            ETCS::Entity* c = stack->getTypedChild(e.first, e.second);
            if (!c) { ascending = false; break; }
            int32_t z = static_cast<BoxNode*>(c->getTrueType())->z;
            if (z < prev) ascending = false;
            prev = z;
        }
        check(ascending, "RIDList orders a homogeneous list by the pointee's operator<");

        // The stale case no container can see: the key moves, membership
        // does not. Without the explicit seam the view keeps its old answer.
        made[2]->z = 5;    // was 50, the last; now 5, the first
        made[2]->Reorder();

        std::vector<std::pair<ETCS::Buffer, ETCS::RID>> after;
        stack->getOrderedTypedChildren(after);
        ETCS::Entity* first = after.empty()
            ? nullptr : stack->getTypedChild(after[0].first, after[0].second);
        check(first != nullptr
           && static_cast<BoxNode*>(first->getTrueType())->z == 5,
              "Reorder() re-establishes position after the key moves under the list");

        // And the seam that needs no cooperation: a push marks it stale by
        // itself, so a newly attached child lands in the right place.
        BoxNode* late = stack->addTag<BoxNode>();
        late->z = -1;

        std::vector<std::pair<ETCS::Buffer, ETCS::RID>> after_push;
        stack->getOrderedTypedChildren(after_push);
        ETCS::Entity* now_first = after_push.empty()
            ? nullptr : stack->getTypedChild(after_push[0].first, after_push[0].second);
        check(after_push.size() == 6
           && now_first != nullptr
           && static_cast<BoxNode*>(now_first->getTrueType())->z == -1,
              "an insert marks the view stale by itself -- no Reorder() needed at a seam");

        arena.deleteEntity(stack, true);
    }

    // -- 5. search_ordered: bisect the order, and return the RANGE ----------
    //
    // The order is what makes a search possible, so this is the only search
    // the ontology can offer -- and because Orderable's == is EQUIVALENCE
    // rather than identity, matching has to return every entity that shares a
    // standing, not one of them. Three boxes at z=20 is the case that tells a
    // find from an equal_range, so three is what this builds.
    {
        ETCS::RIDList<BoxNode*> list(arena);
        const int32_t zs[] = {40, 20, 10, 20, 30, 20};
        std::vector<BoxNode*> nodes;
        for (int32_t z : zs)
        {
            BoxNode* n = arena.allocate<BoxNode>();
            n->z = z;
            nodes.push_back(n);
            list.insert(n->getRID(), n);
        }

        // The exemplar: a standing to search by, held by no list.
        BoxNode* probe = arena.allocate<BoxNode>();

        std::vector<ETCS::RID> hits;
        probe->z = 20;
        list.search_ordered(*probe, hits);
        check(hits.size() == 3, "search_ordered returns the whole equivalence range ("
              + std::to_string(hits.size()) + " of 3 at z=20)");

        bool all20 = !hits.empty();
        for (ETCS::RID r : hits) if (list.get_typed(r)->z != 20) all20 = false;
        check(all20, "and every entity it returns actually has that standing");

        hits.clear();
        probe->z = 40;
        list.search_ordered(*probe, hits);
        check(hits.size() == 1, "a standing held by one entity returns exactly it");

        hits.clear();
        probe->z = 999;
        list.search_ordered(*probe, hits);
        check(hits.empty(), "a standing nothing holds returns nothing, not the nearest");

        // The bound the bisection depends on: search AFTER a key moves must see
        // the new position, or it is reading a stale index.
        nodes[0]->z = 20;              // was 40, alone; now a fourth at 20
        list.reorder();
        hits.clear();
        probe->z = 20;
        list.search_ordered(*probe, hits);
        check(hits.size() == 4, "after Reorder the search sees the new standing ("
              + std::to_string(hits.size()) + " of 4)");

        arena.deleteEntity(probe, true);
        for (BoxNode* n : nodes) arena.deleteEntity(n, true);
    }

    // -- 6. Observable: the dirty bit is an EDGE, not a state ---------------
    //
    // The whole reason the family exists. Everything here fails against a
    // single read-and-clear flag on the observed.
    //
    // A change is stated the way any writer states one: etcs_mark_observed on
    // the entity that changed.
    {
        BoxNode* src = arena.allocate<BoxNode>();

        ETCS::IWireObservable* obs = etcs_observable_of(src);
        check(obs != nullptr, "a Drawable leaf is Observable (through View)");

        // Two observers of one thing. An observer is named by RID and nothing
        // here resolves one, so two numbers that name nothing serve.
        const uint64_t watchA = 1001, watchB = 1002;
        obs->Observe(watchA);
        obs->Observe(watchB);

        check(obs->TakeObserved(watchA), "a new observer starts dirty -- it has read nothing yet");
        check(obs->TakeObserved(watchB), "...and so does the second, independently");
        check(!obs->TakeObserved(watchA), "reading clears it FOR THAT OBSERVER");

        etcs_mark_observed(src);
        check(obs->TakeObserved(watchA), "a change tells the first observer");
        check(obs->TakeObserved(watchB),
              "AND the second -- one flag would let whichever looked first eat the other's");
        check(!obs->TakeObserved(watchA) && !obs->TakeObserved(watchB),
              "...and both settle again");

        check(obs->TakeObserved(9999),
              "an unregistered observer is told true: no edge, so no claim to be current");

        // Registration is what an edge IS, so dropping it drops the bit.
        obs->Unobserve(watchA);
        etcs_mark_observed(src);
        check(obs->TakeObserved(watchB), "an observer still registered still hears");
        check(src->Observed(), "Observed() is 'is anyone watching'");
        obs->Unobserve(watchB);
        check(!src->Observed(), "...and false once the last edge is gone");

        arena.deleteEntity(src, true);
    }

    // -- 7. The edge handle: addressing without a search --------------------
    {
        BoxNode* src = arena.allocate<BoxNode>();

        const uint64_t watchA = 7001, watchB = 7002;
        ETCS::ObserverEdge ea = src->Observe(watchA);
        ETCS::ObserverEdge eb = src->Observe(watchB);
        check(ea.valid() && eb.valid(), "Observe hands back the observer's end of the edge");
        check(ea.slot != eb.slot, "distinct observers get distinct slots");
        check(ea.observer_rid == watchA, "and the RID stays the identity the slot caches");

        check(src->TakeObserved(ea), "a fresh edge is set -- that is its default state");
        check(!src->TakeObserved(ea), "...and reading it clears that one edge");
        check(src->TakeObserved(eb), "...leaving the other observer's edge untouched");

        // Re-registering is idempotent and returns the SAME edge, not a second one.
        ETCS::ObserverEdge again = src->Observe(watchA);
        check(again.slot == ea.slot, "re-observing hands back the edge already held");

        // A handle into a vacated slot verifies rather than aliasing a stranger.
        src->Unobserve(watchA);
        check(src->TakeObserved(ea),
              "a stale handle reports true -- no live edge, so no claim to be current");
        check(src->Observed(), "the other observer is still watching");

        arena.deleteEntity(src, true);
    }

    // -- 8. Observable: self-observation settles ----------------------------
    //
    // A node caching something derived from its own subtree registers an edge
    // to ITSELF -- not intrinsic, since a node is not its own parent. This is
    // the check that catches a forgotten ObserveSelf, whose only other symptom
    // is rebuilding on every pull, with correct output throughout.
    {
        BoxNode* node = arena.allocate<BoxNode>();
        node->ObserveSelf();

        check(node->TakeObserved(node->getRID()), "a self-observer starts dirty");
        check(!node->TakeObserved(node->getRID()),
              "...and SETTLES -- an unregistered one would answer true forever");

        // A CHILD changing is what a self-observer is watching for. Its own
        // change is not -- see below.
        BoxNode* kid = node->addTag<BoxNode>();
        (void)node->TakeObserved(node->getRID());
        etcs_mark_observed(kid);
        check(node->TakeObserved(node->getRID()), "its own subtree changing wakes it");

        etcs_mark_observed(node);
        check(!node->TakeObserved(node->getRID()),
              "a node's own change is not news to it -- skipped at the source, no clear needed");

        /*
         * A CHILD BEING DELETED IS A SUBTREE CHANGE, exactly as much as that
         * child changing was two checks ago: in both cases what the parent
         * would compose is no longer what it composed last.
         *
         * Settled first, so this asserts the DELETE woke it and not something
         * earlier.
         *
         * getOwningArena(), not the root arena: a child allocated through
         * addTag<T> lives in its PARENT's arena, and deleteEntity only walks
         * the dtor list of the arena it is called on -- on any other arena it
         * is a silent no-op, and this check would then read a node that was
         * never deleted.
         */
        (void)node->TakeObserved(node->getRID());
        kid->getOwningArena().deleteEntity(kid, true);
        check(node->TakeObserved(node->getRID()),
              "a child being DELETED wakes its parent -- a subtree that lost a "
              "node composes differently than one that did not");

        arena.deleteEntity(node, true);
    }

    // -- 9. The rest of the state surface -----------------------------------
    //
    // Claiming Observable is enough to inherit observation of the runtime's
    // OWN transitions. The surface is the tags: origin-affixed ones and flags.
    // These are the funnels that move it, other than the flag write of
    // section 11 and the delete of section 8.
    {
        BoxNode* parent = arena.allocate<BoxNode>();
        parent->ObserveSelf();
        (void)parent->TakeObserved(parent->getRID());

        // CREATION. The mirror of the delete check: a typed child is an
        // origin-affixed tag appearing, so it moves the surface. Marked in the
        // one funnel every addTag<T> passes through.
        BoxNode* born = parent->addTag<BoxNode>();
        check(parent->TakeObserved(parent->getRID()),
              "a child ENTERING wakes its parent -- a member appearing is a state change");

        // A BARE IS-A MARKER IS NOT PART OF THE SURFACE, because it is not
        // mutable in either direction. Removing it would not remove the
        // family -- the interface pointer is fixed at construction -- it would
        // only desynchronise hasTag from what the type actually is.
        check(born->hasTag(ETCS::Buffer("Drawable")),
              "a leaf carries its family markers");
        check(!born->removeTag(ETCS::Buffer("Drawable")),
              "a family marker refuses removal -- it is a capability, not a relation");
        check(born->hasTag(ETCS::Buffer("Drawable")),
              "...and is still there afterwards");
        check(born->getInterfacePointer(ETCS::Buffer("Drawable")) != nullptr,
              "...which is what the interface pointer said all along");

        arena.deleteEntity(parent, true);
    }

    // RELEASE. A type letting go of what it held is a state change whether or
    // not it goes on to leave the tree, so it marks from the entity itself
    // rather than from its parent.
    {
        BoxNode* watcher = arena.allocate<BoxNode>();
        ReleasableNode* r = watcher->addTag<ReleasableNode>();

        ETCS::ObserverEdge e = r->Observe(watcher->getRID());
        (void)r->TakeObserved(e);
        check(!r->TakeObserved(e), "the observer of a live node settles");

        check(!r->Established(), "no Create has said it came up");
        r->Establish();
        check(r->Established() && r->hasTag(ETCS::Buffer("established")), "Establish raises the flag that Established reads");
        check(r->TakeObserved(e), "...and wakes whatever observes the node");
        r->Establish();
        check(!r->TakeObserved(e), "said again, it moves nothing");

        check(r->Release(), "the first Release does the work");
        check(r->released_ran, "...and reached the leaf's own body");
        check(r->TakeObserved(e),
              "releasing wakes whatever observes the released node");

        arena.deleteEntity(watcher, true);
    }

    // -- 10. Observable: parent/child edges are intrinsic -------------------
    {
        BoxNode* parent = arena.allocate<BoxNode>();
        BoxNode* child = parent->addTag<BoxNode>();

        const uint64_t watcher = 2001;
        parent->Observe(watcher);
        (void)parent->TakeObserved(watcher);          // settle

        etcs_mark_observed(child);
        check(parent->TakeObserved(watcher),
              "a change below bubbles up with NOTHING registered between them");

        arena.deleteEntity(parent, true);
    }

    // -- 11. Observable: a tag change is a state transition -----------------
    {
        BoxNode* node = arena.allocate<BoxNode>();
        const uint64_t watcher = 3001;
        node->Observe(watcher);
        (void)node->TakeObserved(watcher);            // settle

        check(node->addTag(ETCS::Buffer("hot")), "adding a new flag reports the transition");
        check(node->TakeObserved(watcher), "...and marks observers: tags ARE the state surface");

        check(!node->addTag(ETCS::Buffer("hot")), "re-adding a present flag moves nothing");
        check(!node->TakeObserved(watcher), "...so it must not wake anyone");

        check(node->removeTag(ETCS::Buffer("hot")), "removing it is a transition too");
        check(node->TakeObserved(watcher), "...and marks");

        check(!node->removeTag(ETCS::Buffer("hot")), "removing an absent flag moves nothing");
        check(!node->TakeObserved(watcher), "...so it must not wake anyone either");

        arena.deleteEntity(node, true);
    }

    // -- 12. Observable: the containment edge runs BOTH ways ----------------
    //
    // Upward and downward are different statements about the same edge, and the
    // whole point of separating them is that neither implies the other.
    {
        BoxNode* parent = arena.allocate<BoxNode>();
        BoxNode* child = parent->addTag<BoxNode>();
        BoxNode* grandchild = child->addTag<BoxNode>();

        const uint64_t above = 4001;
        parent->Observe(above);
        child->ObserveSelf();
        grandchild->ObserveSelf();
        (void)parent->TakeObserved(above);
        (void)child->TakeObserved(child->getRID());
        (void)grandchild->TakeObserved(grandchild->getRID());

        // Downward: the frame the children sit in moved.
        parent->MarkObservedBelow();
        check(child->TakeObserved(child->getRID()),
              "a downward mark reaches the direct child");
        check(!parent->TakeObserved(above),
              "...and does NOT travel up -- moving is not the same as changing content");
        check(!grandchild->TakeObserved(grandchild->getRID()),
              "...nor past one level: the rest is reached by composition, as upward is");

        // The child continuing the statement is what carries it the rest of the way.
        child->MarkObservedBelow();
        check(grandchild->TakeObserved(grandchild->getRID()),
              "a child that acts on the mark passes it on, and the subtree is covered");

        // Upward is unchanged, and still does not leak downward.
        (void)child->TakeObserved(child->getRID());
        etcs_mark_observed(grandchild);
        check(parent->TakeObserved(above),
              "a change below still bubbles to an observer above");
        check(child->TakeObserved(child->getRID()),
              "...marking every Observable it passes on the way, which is the upward path");

        arena.deleteEntity(parent, true);
    }

    // -- 13. Observable: MarkObservedLocal is the primitive, and it stays put --
    {
        BoxNode* parent = arena.allocate<BoxNode>();
        BoxNode* child = parent->addTag<BoxNode>();

        const uint64_t above = 5001;
        parent->Observe(above);
        child->ObserveSelf();
        (void)parent->TakeObserved(above);
        (void)child->TakeObserved(child->getRID());

        child->MarkObservedLocal(0);
        check(child->TakeObserved(child->getRID()), "a local mark marks my own observers");
        check(!parent->TakeObserved(above), "...and walks nowhere at all");

        arena.deleteEntity(parent, true);
    }

    // -- 14. A foreign mark survives a node's own change --------------------
    //
    // The lost update the origin exists to prevent. With a bare flag, a node
    // changing itself marks ITSELF along with everyone else, so it has to
    // clear its own bit afterwards -- and that clear cannot tell its own mark
    // from one another writer left during the change. This is that exact
    // interleaving.
    {
        BoxNode* node = arena.allocate<BoxNode>();
        node->ObserveSelf();
        (void)node->TakeObserved(node->getRID());          // settle

        etcs_mark_observed(node);                           // my own change
        check(!node->TakeObserved(node->getRID()),
              "my own change does not mark my own edge");

        node->MarkObservedLocal(0);                         // origin: not me
        etcs_mark_observed(node);                           // and my change goes on

        check(node->TakeObserved(node->getRID()),
              "a foreign mark arriving during my own change SURVIVES it");

        arena.deleteEntity(node, true);
    }

    // -- 15. The chain: capacity past one word, origin exact at depth -------
    //
    // Extension blocks are STORAGE, not observers -- this entity's slot table
    // continued elsewhere, reached by pointer and never addressed as an edge.
    // So no bits are reserved for them, marks propagate into them eagerly
    // carrying the original origin, and an RID being a global identity means
    // depth changes where a slot lives, never what the edge is.
    {
        BoxNode* src = arena.allocate<BoxNode>();

        // One past a single word, so at least one extension block is forced.
        const unsigned N = ETCS_OBSERVABLE_EDGE_BITS + 8;
        std::vector<ETCS::ObserverEdge> edges;
        for (unsigned k = 0; k < N; ++k)
            edges.push_back(src->Observe(9000 + k));

        bool all_valid = true, spans_blocks = false;
        for (const auto& e : edges)
        {
            if (!e.valid()) all_valid = false;
            if (e.slot >= ETCS_OBSERVABLE_EDGE_BITS) spans_blocks = true;
        }
        check(all_valid, "capacity extends past one word");
        check(spans_blocks, "...into a second block, by index");
        check(src->Observed(), "and the entity reports as watched");

        for (const auto& e : edges) (void)src->TakeObserved(e);   // settle every edge

        // A change caused by ONE observer must reach all the others and skip
        // only that one -- including when cause and observer are in different
        // blocks, which is the case the chain could have blurred.
        const uint64_t cause = 9000 + (ETCS_OBSERVABLE_EDGE_BITS + 2);   // in block 1
        src->MarkObservedLocal(cause);

        unsigned told = 0, cause_told = 0;
        for (const auto& e : edges)
        {
            const bool dirty = src->TakeObserved(e);
            if (e.observer_rid == cause) cause_told += dirty ? 1 : 0;
            else                          told      += dirty ? 1 : 0;
        }
        check(told == N - 1, "every other edge is told, across both blocks");
        check(cause_told == 0, "and the cause is not told about its own change, at depth");

        // The edge in the far block still round-trips by RID as well as handle.
        const uint64_t far = 9000 + ETCS_OBSERVABLE_EDGE_BITS;
        src->MarkObservedLocal(0);
        check(src->TakeObserved(far), "an edge in an extension block reads by RID too");
        check(!src->TakeObserved(far), "...and clears just that one");

        arena.deleteEntity(src, true);
    }

    /*
     * -- 16. Device: capability as structure, and the toggle it enables -----
     *
     * THERE IS ALWAYS A CPU, so host projection is the floor and needs no
     * declaration; a device is strictly an addition, and in this ontology an
     * addition is a child. That makes "can this view reach a device" a fact
     * about the entity graph rather than a flag beside it -- enumerable by the
     * same typed-child walk everything else uses. Ready is the device's skin
     * being open.
     *
     * The toggle stores only the REQUEST. The effective mode is that request
     * AND a ready device still being there, derived when it is read, so the
     * two cannot disagree -- which is what makes losing the device a silent,
     * correct fallback instead of a state to repair.
     */
    {
        BoxNode* view = arena.allocate<BoxNode>();

        check(view->DeviceSource() == nullptr,
              "a view with no Device child reaches no device");
        check(view->DeviceProjectionRequested(),
              "a view WANTS a device by default -- attaching one is meant to "
              "be the whole of switching");
        check(!view->DeviceProjection(),
              "...and is still on the host, because wanting one is not having "
              "one: there is always a CPU and it needed no declaring");

        // Declared but not ready: the child exists, its skin is not open.
        TestDevice* dev = view->addTag<TestDevice>();
        check(view->DeviceSource() == nullptr,
              "a Device whose skin is closed is not a device the view can reach -- "
              "declared and usable are different answers");

        dev->Open(ETCS::Buffer(""));
        check(view->DeviceSource() == static_cast<Device_*>(dev),
              "once its skin is open, the child IS the capability -- found by the "
              "ordinary typed-child walk, with nothing registered beside it");
        check(view->DeviceProjection(),
              "AND THE VIEW IS ON IT, with nothing else said -- attaching the "
              "capability is what switches");

        // The override, which is the only thing the toggle is for.
        view->SetDeviceProjection(false);
        check(view->DeviceSource() != nullptr && !view->DeviceProjection(),
              "and it can still be held on the host deliberately -- the "
              "device is reachable, the view just is not using it");
        view->SetDeviceProjection(true);
        check(view->DeviceProjection(), "...and handed back");

        // WHICH device is the same mechanism as WHETHER -- a second child is a
        // second device available, no new concept. Whichever of the two has
        // its skin open is the one reached.
        TestDevice* dev2 = view->addTag<TestDevice>();
        dev2->Open(ETCS::Buffer(""));
        dev->Close();
        Device_* with_second = view->DeviceSource();
        dev->Open(ETCS::Buffer(""));
        dev2->Close();
        Device_* with_first = view->DeviceSource();
        check(with_second == static_cast<Device_*>(dev2)
           && with_first  == static_cast<Device_*>(dev),
              "two Devices under one view are two devices available to it");

        // AND THE FALLBACK IS FREE. Close the last open skin with the request
        // still standing.
        dev->Close();
        check(view->DeviceProjectionRequested(),
              "the request survives the device going away -- it is what "
              "was asked, not what is happening");
        check(!view->DeviceProjection(),
              "...but the view is back on the host, with nothing to reset: "
              "there is always a CPU");

        // Through its OWN arena, as for any child made by addTag<T>.
        dev->Open(ETCS::Buffer(""));
        const bool on_device = view->DeviceProjection();
        dev->getOwningArena().deleteEntity(dev, true);
        check(on_device && view->DeviceSource() == nullptr && !view->DeviceProjection(),
              "and deleting the child is the same answer by the same route");

        arena.deleteEntity(view, true);
    }

    std::cout << "=== Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
    return g_fail == 0 ? 0 : 1;
}
