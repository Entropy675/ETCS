#ifndef SUPERTYPE_DRAWABLE_H__
#define SUPERTYPE_DRAWABLE_H__


#include "../core_defs.h"
#include "Orderable.h"
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

// ---------------------------------------------------------------
// Drawable
// ---------------------------------------------------------------
//
// A NODE IN A PICTURE: it has a place inside its parent, it is or is
// not shown, it stands above or below its siblings, and the things
// nested inside it are Drawables in exactly the same sense.
//
// A REFINEMENT OF VIEW. A view is one of many views of a subject,
// standing somewhere and looking at it; a drawable is a view that is
// also part of a picture. Its pose is its place in its parent (row 0
// where it stands, row 3 which way it faces, row 2 the pivot and how
// far it reaches), its subject is itself unless it shows something
// else, and its lens says whether it is seen flat. So there is one
// position per node, the View's, and no second copy kept in step.
//
// ONE FAMILY FOR FLAT AND DEEP. A flat drawable is a deep one whose z
// is zero, under a flat lens; nothing about being a node in a picture
// depends on how many axes the picture has. Projection, hit tests,
// depth queries and the drawing itself are transformations, and they
// belong to the provider that reads the views. What stays here is what
// every provider must agree on to draw the same picture: the tree, the
// order, and whether a node is shown.
//
// Z ORDER IS STATED BY THE NODE, not inferred from the tree. The typed
// children come out grouped by tag type, and each tag's own RIDList is
// sorted by that leaf's operator< -- a real relation, but only within
// one concrete type. The merge across types needs a scalar every member
// can answer whatever it is: Orderable's Order(). Lower draws first, so higher ends
// up on top, and a pick walks the same list backwards, which keeps "what
// you see" and "what you hit" one answer. stable_sort keeps the
// within-type order wherever Order() ties.
//
// A CHILD THAT IS NOT A DRAWABLE IS SKIPPED, not treated as an error.
// Entities nest for many reasons, and "is part of the picture" is
// exactly the question getInterfacePointer answers. Children are named
// by RID and resolved at the point of use, never held as pointers across
// a walk: a subtree can be reclaimed while a reader is partway through
// it, and a held pointer is how that reader ends up in a vtable coming
// apart.

class Drawable_ : virtual public ETCS::Entity
{
public:
    virtual ~Drawable_() = default;

    // Present but not drawn, and not hit either: if you cannot see it, you
    // cannot hit it. Its children go with it. DrawableBase owns the flag.
    virtual bool Hidden() const { return false; }

    // A child named the way every reader names one: by tag and RID, with the
    // order snapshotted because only the sort needs it.
    struct ChildRef { ETCS::Buffer tag; ETCS::RID rid; int32_t order; };

    // The drawable children in painter's order. Public because its callers
    // are providers and sibling families reaching in by interface pointer,
    // not subclasses.
    void collectDrawableChildren(::std::vector<ChildRef>& out) const
    {
        out.clear();
        ::std::vector<::std::pair<ETCS::Buffer, ETCS::RID>> kids;
        getOrderedTypedChildren(kids);
        out.reserve(kids.size());
        for (const auto& entry : kids)
        {
            ETCS::Entity* child = getTypedChild(entry.first, entry.second);
            if (!child || !child->getInterfacePointer(ETCS::Buffer("Drawable"))) continue;
            void* o = child->getInterfacePointer(ETCS::Buffer("Orderable"));
            const int32_t order = o ? static_cast<Orderable_*>(o)->Order() : 0;
            out.push_back(ChildRef{entry.first, entry.second, order});
        }
        ::std::stable_sort(out.begin(), out.end(),
                           [](const ChildRef& a, const ChildRef& b) { return a.order < b.order; });
    }

    // Resolve one child at the moment it is needed. Null when it has gone,
    // or when it is not a Drawable; either way, skip it.
    Drawable_* resolveChild(const ChildRef& c) const { return resolve(c.tag, c.rid); }

private:
    Drawable_* resolve(const ETCS::Buffer& tag, ETCS::RID rid) const
    {
        ETCS::Entity* child = getTypedChild(tag, rid);
        if (!child) return nullptr;
        void* iface = child->getInterfacePointer(ETCS::Buffer("Drawable"));
        return iface ? static_cast<Drawable_*>(iface) : nullptr;
    }
};

#endif
