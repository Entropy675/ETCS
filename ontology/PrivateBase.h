#ifndef BASE_PRIVATE_H__
#define BASE_PRIVATE_H__
#include "Private.h"
#include "EphemeralBase.h"

// A private type is ephemeral: its material is state that can be put back to
// nothing (Reset, was Wipe) and asked whether there is any (IsActive, was
// Holds). The leaf answers those through EphemeralBase and the edge here.
ETCS_SUPERTYPE_BASE(Private), public EphemeralBase<Derived>
{
    ETCS_MAKE_INSTANCE(Private)
    ETCS_DISPATCH_METHOD_CONST( bool, Reveal,  (ETCS::Buffer&, out));
    ETCS_DISPATCH_METHOD(       bool, Receive, (const ETCS::Buffer&, in));
};

#endif // BASE_PRIVATE_H__
