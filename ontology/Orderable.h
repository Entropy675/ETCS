#ifndef SUPERTYPE_ORDERABLE_H__
#define SUPERTYPE_ORDERABLE_H__


#include "../core_defs.h"
#include <algorithm>
#include <cstdint>
#include <vector>

// ---------------------------------------------------------------
// Orderable
// ---------------------------------------------------------------
//
// A type whose instances stand in an order relative to each other,
// and which can say when that standing has changed.
//
// The most basic family in the ontology by design: it adds no
// domain meaning at all, only the claim that a comparison exists
// and the one call that re-establishes position after the answer
// moves. Anything that lives in a list somebody reads in order
// composes it -- drawables stacked back to front, a priority queue
// of jobs, entries in a sorted index.
//
// WHERE THE ORDER ACTUALLY GETS USED. RIDList<T> (core/RIDList.h)
// orders by the POINTEE's operator<, detected at compile time. T is
// always a pointer there (its own static_assert says so), and a
// pointer comparison is the built-in one -- you cannot overload
// operator< for two pointers at all, and `a < b` on two T would
// silently order by ADDRESS, deterministically, looking exactly
// like it worked. So the relation lives on the pointee, which for
// an entity's typed-children list IS the concrete leaf: the type
// declares its own operator<, and its own list is ordered by it.
//
// ONE OPERATOR IS REQUIRED, THE REST ARE DERIVED. A leaf declares
// operator< and nothing else; OrderableBase supplies >, <=, >=, ==
// and != from it, so there is exactly one place a type states what
// its order means and no way for five spellings of the same
// question to drift apart. The requirement is checked -- see
// OrderableBase.h.
//
// == IS EQUIVALENCE, NOT IDENTITY, and that distinction is sharper
// here than in ordinary C++ code. Derived from the ordering, a == b
// means "neither precedes the other" -- two DIFFERENT entities with
// the same standing compare equal, which is correct for a sort and
// wrong for anything asking "is this the same thing". Entity
// identity is the RID and only the RID. If a comparison is deciding
// whether two handles name one entity, it wants getRID(), not this.

class Orderable_ : virtual public ETCS::Entity
{
public:
    /*
 * SEARCH IS A PROPERTY OF THIS FAMILY, and of no other, because this family is
 * the only thing that says what a search would be BY.
 *
 * A list is bisectable only in the key it was sorted with, and the key
 * RIDList sorts with is the pointee's operator< -- this relation. A type that
 * claims nothing here leaves its list with no order and therefore no search;
 * one that claims this gets both from the same declaration. So searchability
 * is not an extra thing a type opts into, it is what having an order already
 * means.
 *
 * BY EXEMPLAR, so nothing is added to what a leaf must declare. A leaf still
 * states operator< and nothing else (OrderableBase derives the rest), and the
 * search compares against an instance of the leaf rather than against some
 * separate key type every implementor would have to invent and keep in step
 * with the comparison. The call surface is shaped at this boundary instead --
 * which is what the boundary is for.
 *
 * RETURNS A RANGE. == here is equivalence, not identity (see this file's own
 * note above), so many entities can share a standing and picking one of them
 * would be answering a different question than the one asked.
 *
 * QUALIFIED "Provider:Type", not a bare family, because the comparison belongs
 * to one concrete type. Identity searches fan out across providers -- a RID
 * means the same everywhere -- but an order does not: comparing against
 * another type's relation is not a narrower search, it is a question with no
 * answer. See ETCS::search_in_family.
 */
    template <typename Leaf>
    static size_t Search(const char* qualified_type, const Leaf& exemplar,
                         ::std::vector<ETCS::RID>& out)
    {
        return ETCS::search_in_family<Leaf>(qualified_type, exemplar, out);
    }

    /*
 * AND THE FORM THAT NEEDS NO TYPE AT ALL: name the exemplar by RID and the
 * list looks it up itself.
 *
 * This is the one most callers want, and it is what keeps the question from
 * being confined to the module that owns the relation. A loader, another
 * provider, or a script verb holds RIDs and Entity pointers, never leaf types
 * -- and "everything that stands where this one stands" is a perfectly good
 * question for any of them to ask. The comparison stays the type's; only the
 * asking is opened up.
 */
    static size_t Search(const char* qualified_type, ETCS::RID exemplar,
                         ::std::vector<ETCS::RID>& out)
    {
        return ETCS::search_in_family(qualified_type, exemplar, out);
    }

public:
    virtual ~Orderable_() = default;

    /*
 * Re-establish this entity's position in whatever ordered list holds
 * it. Concrete at the family level, like ObservableBase's edge
 * registry: the mechanism is finding the list and
 * marking its ordered view stale, which is backend-independent and
 * has no business being reimplemented per leaf.
 *
 * WHY IT IS EXPLICIT. Membership changes are already covered without
 * anyone calling anything: a push or a pull along a seam -- an insert
 * or an erase on the list itself -- marks the view stale where it
 * happens (RIDList::insert/remove), so entities arriving and leaving
 * never need a poke. What is NOT covered is the key moving while
 * membership stays put: the entity is still in the same list, the list
 * has not been touched, and the ordering it computed is now a lie. No
 * container can observe that, which is exactly why an ordered
 * container keyed on mutable state is a bug rather than an
 * optimisation. This call is the seam for that case, and the reason
 * the ordering is safe to cache at all.
 *
 * Cheap and idempotent: it marks stale, it does not sort. The next
 * ordered read pays for the rebuild, and a burst of reorders before
 * one read costs one rebuild.
 *
 * A root-level entity is in no parent's list and this is a no-op for
 * it -- not an error. Nothing is holding it in an order.
 */
    void Reorder()
    {
        if (ETCS::Entity* p = getParent()) p->reorderTypedChild(getRID());
    }
    /*
 * THE CROSS-TYPE KEY. operator< orders one concrete type's own list (RIDList
 * sorts each tag's members by it) and cannot compare two unrelated leaves:
 * requiring that would be requiring a lie. A reader merging several types'
 * lists in one order -- a parent stacking its children, a queue of mixed jobs
 * -- needs a scalar every member can answer whatever it is, and this is it.
 * Lower comes first; ties keep each list's own operator< order, so merge with
 * a stable sort.
 *
 * Concrete and 0 by default: most members never share a merged order with
 * another type and should not have to answer.
 */
    virtual int32_t Order() const { return 0; }

    /*
 * WHAT IS NEAR ME, bounded, in the holding list's own order -- the read half
 * of Reorder() above, concrete for the same reason: the mechanism is finding
 * the list that holds me and asking it, which no leaf should rewrite.
 *
 * THE CENTRE IS NEVER A PARAMETER. It asks the list that HOLDS this entity --
 * its parent's, never a global one -- so "near" is always relative to where
 * the entity stands, and there is no process-wide "which is on top" because
 * there is no process-wide frame to ask it in.
 *
 * `before` and `after` are counts, because counts are what the comparison
 * alone delivers. Every index -- a sorted vector, a kd-tree choosing which
 * coordinate operator< reads at each level, an interval tree -- answers "the
 * n on either side of me" by walking its own structure with operator<; a
 * radius would need a metric this family does not have. What varies between
 * indexes is only the list, and RIDList dispatches its ordered reads through
 * function pointers, so a spatial list fills those in and this does not
 * change.
 *
 * Bounded reads are also what make residency expressible: storage for a
 * family read only in neighbourhoods is bounded by "how much is near at
 * once", and its slots are reused as the frame of reference moves.
 *
 * Returns this entity's own index within `out`, or SIZE_MAX when no list holds
 * it -- a root-level entity, or one already removed. Neither is an error.
 */
    size_t Neighbourhood(size_t before, size_t after, ::std::vector<ETCS::RID>& out)
    {
        out.clear();
        ETCS::Entity* p = getParent();
        if (!p) return static_cast<size_t>(-1);

        ::std::vector<ETCS::RID> ordered;
        if (!p->collectSiblingOrder(getRID(), ordered)) return static_cast<size_t>(-1);

        size_t self_at = static_cast<size_t>(-1);
        for (size_t i = 0; i < ordered.size(); ++i)
            if (ordered[i] == getRID()) { self_at = i; break; }
        if (self_at == static_cast<size_t>(-1)) return static_cast<size_t>(-1);

        const size_t lo = (self_at > before) ? (self_at - before) : 0;
        const size_t hi = ::std::min(ordered.size(), self_at + after + 1);
        out.assign(ordered.begin() + static_cast<long>(lo),
                   ordered.begin() + static_cast<long>(hi));
        return self_at - lo;
    }

    // Is anything holding me in an order at all? The cheap half of the
    // question above.
    bool Resident()
    {
        ETCS::Entity* p = getParent();
        if (!p) return false;
        ::std::vector<ETCS::RID> ordered;
        return p->collectSiblingOrder(getRID(), ordered);
    }
};
#endif
