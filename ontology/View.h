#ifndef SUPERTYPE_VIEW_H__
#define SUPERTYPE_VIEW_H__


#include "../core_defs.h"
#include "Device.h"
#include "Gate.h"
#include "Causal.h"
#include "Fixed.h"
#include "OrderVector.h"
#include <cstdint>
#include <vector>

// ---------------------------------------------------------------
// View
// ---------------------------------------------------------------
//
// A PROJECTION: A STATE OF MORE DIMENSIONS SEEN ON A PLANE OF FEWER.
//
// A view takes what its subject is, in n dimensions, and keeps m of
// them, m <= n, under n - m constraints. Each constraint is a direction
// the view projects through, and what lay along it does not arrive: a
// point (x, y, z) held to x + y + z = 0 is a point on a hexagonal plane,
// and nothing on the plane says how far off it the point was. Any n to
// any m, so any number of constraints, not one. It is a linear
// transformation, and what can be said of one is what the lineage
// already says: it is a relation, and it has a way back only where it
// projects through nothing.
//
// SCALE, ROTATION AND TRANSLATION ARE THE CASE WITH NO CONSTRAINT, n to
// n, and this is their one place: where a view stands (row 0 of its
// pose), which way it faces (row 3) and how far it reaches about its
// pivot (row 2). What a view projects THROUGH is its lens.
//
// A REFINEMENT OF OBSERVABLE, and through it of Relational. An
// observation keeps one bit of what it looks at; a view keeps a
// projection of it as well. So every view is a link in an observation
// chain: it looks at its subject, whoever looks through it holds an
// edge on it, and the one bit says whether what it shows is still what
// its subject is, before anyone pays to project again. Everything
// that stands somewhere and looks -- a layer in a stack, a locale, a
// history, an eye on a scene, whatever composes those into one picture
// -- is a view, and is told apart by what its projection keeps.
//
// ALSO A REFINEMENT OF ORDERABLE AND OF CAUSAL: "where do I stand" is
// the question Orderable answers, and a view is what that answer becomes
// once the order has a HERE. Reading what is near a view is Orderable's
// (Neighbourhood, Resident). The pose is its Causal rows, so there is
// one position per view and it is stored where every body's is.
//
// WHAT A VIEW HOLDS, and only that:
//
//   the subject   the RID of what it is a view of (itself by default)
//   the pose      its Causal rows: the unconstrained part, above
//   the lens      ViewLens below: what the projection goes through
//   the device    whether to project through a Device child, if one is
//                 ready
//
// THE PROJECTION IS HERE; THE INK IS NOT. Subject, pose and lens say
// which transformation this is. Writing it down as a matrix (Mat.h),
// casting rays, clipping, culling, rasterising are ways of carrying it
// out, and they belong to whatever type reads a view and its subject. A
// view that named them would be describing one renderer.
//
// A RID FOR THE SUBJECT, not a pointer, because the subject may live
// in another module, and a view outliving its subject should find out
// by failing to resolve rather than by dereferencing.

// The projection's parameters, set together: changing any of them
// changes what the image is of, and a lens whose parts could be set
// one at a time has a moment where it describes no image at all.
//
// fov_y of zero is the FLAT lens: it projects through nothing, the one a
// plane is seen through. A lens with an angle projects through depth:
// one constraint, three dimensions onto two. That is how one Drawable
// family (which refines this one) covers both flat and deep subjects --
// a flat subject needs nothing from the lens but its size, a deep one
// needs the angle too. width and height are the size of the plane
// projected onto; there is no second answer for it anywhere else.
struct ViewLens
{
    Fixed    fov_y;        // radians; zero = flat
    Fixed    near_plane;
    Fixed    far_plane;
    uint32_t width  = 0;
    uint32_t height = 0;
};

class View_ : virtual public ETCS::Entity
{
public:
    virtual ~View_() = default;

    // What this is a view of. The RID of this view itself when it is its
    // own subject, which is the honest answer for most of them.
    virtual ETCS::RID Subject() const = 0;

    virtual const OrderVector& Pose() const = 0;
    virtual const ViewLens&    Lens() const = 0;

    // A standing preference: project through a Device child when one is
    // ready. It defaults to yes, so attaching a Device is the whole of
    // switching. What a provider branches on is DeviceProjection() below,
    // which is the preference AND a device still being there, so the two
    // can never disagree. There is always a CPU, so the host is what a
    // view falls back to, never what it has to be told to leave.
    virtual bool DeviceProjectionRequested() const = 0;

    /*
 * THE DEVICE THIS VIEW CAN REACH, or null. Typed children asked by family
 * name, resolved at the point of use rather than cached, since children come
 * and go. First ready one wins: picking among several is a policy, and what
 * this answers is only "is there one".
 */
    Device_* DeviceSource()
    {
        ::std::vector<::std::pair<ETCS::Buffer, ETCS::RID>> kids;
        this->getTypedChildren(kids);
        for (const auto& entry : kids)
        {
            ETCS::Entity* child = this->getTypedChild(entry.first, entry.second);
            if (!child) continue;
            void* iface = child->getInterfacePointer(ETCS::Buffer("Device"));
            if (!iface) continue;
            // Ready is the device's skin being open (Device.h).
            void* skin = child->getInterfacePointer(ETCS::Buffer("Gate"));
            if (skin && static_cast<Gate_*>(skin)->IsOpen()) return static_cast<Device_*>(iface);
        }
        return nullptr;
    }

    bool DeviceProjection() { return DeviceProjectionRequested() && DeviceSource() != nullptr; }
};

#endif
