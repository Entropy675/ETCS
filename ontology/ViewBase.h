#ifndef BASE_VIEW_H__
#define BASE_VIEW_H__
#include "View.h"
#include "OrderableBase.h"
#include "CausalBase.h"
#include "Observable.h"

// Carries the lineage: this is where a View becomes an Orderable and a
// Causal. A view stands somewhere among its siblings (Orderable) and it
// stands somewhere in spacetime (Causal), and those are the same standing:
// the pose IS the Causal rows, so there is one position per view and no
// second copy kept in step. An Agent is a view from a position in its own
// wave; a Drawable is a view that is part of a picture (AgentBase.h,
// DrawableBase.h). Each reaches CausalBase and OrderableBase once, through
// here, so a leaf claims both exactly once.
//
// IT IS THE UNIQUENESS TRAIT FOR ORDERABILITY. OrderableBase<Derived> is
// composed non-virtually, so a second base in a leaf's lineage that also
// claimed Orderable would give the leaf two OrderableBase subobjects and
// every comparison through them would be ambiguous -- a compile error, not
// a silent double answer. One place in a lineage claims orderability, and
// claiming it here excludes every base downstream from claiming it again.
//
// The requirement rides along unchanged: a concrete view declares
// bool operator<(const T&) const, checked at compile time (OrderableBase.h).
//
// THE BASE HOLDS THE DATA, and a leaf owes nothing but its operator<. A view
// is its subject, pose, lens and device preference; there is no behaviour
// in it for a leaf to supply. Each setter marks the view observed, because
// whoever reads it has to look again -- a moved view is a change like any
// other. SetPose is a placement (CausalBase::PoseUnder), not a crossing.
//
// A concrete view registers THREE interface pointers -- "View", "Orderable"
// and "Causal".
ETCS_SUPERTYPE_BASE(View), public OrderableBase<Derived>, public CausalBase<Derived>
{
    ETCS_MAKE_INSTANCE(View)

public:
    ETCS::RID Subject() const override { return m_subject ? m_subject : this->getRID(); }
    const OrderVector& Pose() const override { return this->Order4(); }
    const ViewLens&    Lens() const override { return m_lens; }
    bool DeviceProjectionRequested() const override { return m_device; }

    // Zero makes the view its own subject again.
    void SetSubject(ETCS::RID subject) { m_subject = subject; changed(); }

    // Where the view stands and which way it faces; the rest of `pose` is
    // ignored. Row 0 keeps this view's own RID.
    void SetPose(const OrderVector& pose) { this->PoseUnder(pose); changed(); }

    void SetLens(const ViewLens& lens) { m_lens = lens; changed(); }
    void SetDeviceProjection(bool on) { m_device = on; changed(); }

private:
    // Subject, pose, lens and projection are this view's values (Causal.h:
    // values, not state), so a change marks this view's own watchers and
    // climbs nowhere. Was etcs_mark_observed, which climbed to the nearest
    // Observable ancestor on every pose. Whoever composes this view holds an
    // Observe edge on it.
    void changed() { this->markValue(); }

    ETCS::RID   m_subject = 0;
    ViewLens    m_lens;
    bool        m_device = true;
};

#endif
