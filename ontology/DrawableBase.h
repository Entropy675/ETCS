#ifndef BASE_DRAWABLE_H__
#define BASE_DRAWABLE_H__
#include "Drawable.h"
#include "ViewBase.h"

// Carries the lineage: this is where a Drawable becomes a View, and through
// ViewBase an Observable, an Orderable and a Causal. A drawable that could not say where it stands among
// its siblings has no answer to "what is on top", which is not optional for
// something in a picture; ViewBase makes the one Orderable claim in the
// lineage, so every drawable leaf declares bool operator<(const T&) const,
// checked at compile time (OrderableBase.h).
//
// A concrete drawable owes only its operator<, and registers "Drawable",
// "View", "Observable", "Relational", "Orderable" and "Causal" interface
// pointers. It claims none of those again: ViewBase's note says why.
//
// HIDDEN LIVES HERE, stated once on the node, because every other way of
// being present and not shown makes "is it showing" a second fact that can
// disagree with the first: unparenting moves a subtree out of a tree other
// things hold RIDs into, and parking it off the canvas leaves it hit and
// composited with "closed" as a coordinate. Readers ask Hidden() before they
// draw or hit a node, and skip its children with it.
ETCS_SUPERTYPE_BASE(Drawable), public ViewBase<Derived>
{
    ETCS_MAKE_INSTANCE(Drawable)

public:
    // Marked, because whoever holds a merged copy of this node has to rebuild
    // without it: appearing and disappearing are changes like any other.
    //
    // AND IT CLIMBS, unlike a pose: hiding takes this node and everything
    // under it out of the picture, which is which bodies are present -- the
    // state surface's question, as a member leaving would be -- not a number
    // of this body's.
    void SetHidden(bool hidden)
    {
        if (m_hidden == hidden) return;
        m_hidden = hidden;
        etcs_mark_observed(static_cast<Derived*>(this));
    }
    bool Hidden() const override { return m_hidden; }

    void DrawableValues(ETCS::Values& v) { v("hidden", m_hidden); }   // Record.h

private:
    bool m_hidden = false;
};

#endif
