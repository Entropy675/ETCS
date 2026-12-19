#ifndef BASE_REMOTE_H__
#define BASE_REMOTE_H__
#include "Remote.h"
#include "KinshipBase.h"

// Remote_ stays the first non-virtual base of a leaf that claims this, so the
// registered interface pointer IS the IWireRemote (core/InterfaceWire.h).
// Kinship comes after it: kin is the closest degree across the edge, and its
// stand-in is the surface (Remote.h).
ETCS_SUPERTYPE_BASE(Remote), public KinshipBase<Derived>
{
    ETCS_MAKE_INSTANCE(Remote)
    ETCS_DISPATCH_METHOD(bool, RemoteWork,
        (const ETCS::Buffer&, action), (ETCS::Buffer&, data), (const ETCS::SignalContext&, ctx));
    ETCS_DISPATCH_METHOD(int,  RemoteStream,
        (const ETCS::Buffer&, action), (const ETCS::Buffer&, config), (bool, produces),
        (const ETCS::SignalContext&, ctx));
};

#endif // BASE_REMOTE_H__
