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
// ONE OF MANY VIEWS OF THE SAME SUBJECT, STANDING SOMEWHERE AND
// LOOKING AT IT.
//
// A refinement of Orderable: "where do I stand" is the question
// Orderable answers, and a view is what that answer becomes once the
// order has a HERE. A layer stack, a locale, a history, a camera on a
// scene -- each is a set of views of one subject, each positioned by a
// value, and what tells them apart is what the value MEASURES. Reading
// what is near a view is Orderable's (Neighbourhood, Resident); what a
// view adds is what it is a view OF and how it looks at it.
//
// WHAT A VIEW HOLDS, and only that:
//
//   the subject   the RID of what it is a view of (itself by default)
//   the pose      its Causal rows: row 0 is where it stands, row 3 which
//                 way it faces (View refines Causal as well as Orderable)
//   the lens      ViewLens below, the projection's parameters
//   the device    whether to project through a Device child, if one is
//                 ready
//
// HOW THE IMAGE IS MADE IS NOT HERE. Projection matrices, rays, clip
// space, culling, rasterising -- those are transformations, and they
// belong to whatever provider reads a view and its subject. The data
// stays in the ontology; the provider is the transformations. A view
// that named them would be describing one renderer.
//
// A RID FOR THE SUBJECT, not a pointer, because the subject may live
// in another module, and a view outliving its subject should find out
// by failing to resolve rather than by dereferencing.

// The projection's parameters, set together: changing any of them
// changes what the image is of, and a lens whose parts could be set
// one at a time has a moment where it describes no image at all.
//
// fov_y of zero is the FLAT lens: an identity projection, the one a
// plane is seen through. That is how one Drawable family (which refines
// this one) covers both flat and deep subjects -- a flat subject needs nothing from the lens
// but its size, a deep one needs the angle too. width and height are
// the size of the image plane; there is no second answer for it
// anywhere else.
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
