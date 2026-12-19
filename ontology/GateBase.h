#ifndef BASE_GATE_H__
#define BASE_GATE_H__
#include "Gate.h"

ETCS_SUPERTYPE_BASE(Gate)
{
    ETCS_MAKE_INSTANCE(Gate)
    ETCS_DISPATCH_METHOD(       bool, Open, (const ETCS::Buffer&, config));
    ETCS_DISPATCH_METHOD(       bool, Close);
    ETCS_DISPATCH_METHOD_CONST( bool, IsOpen);

    // The skin's judgement of one crossing. A leaf that judges writes its own
    // AcceptsConcrete; otherwise this one takes everything, key unchanged.
    bool Accepts(ETCS::Buffer& io) const override
    { return static_cast<const Derived*>(this)->AcceptsConcrete(io); }
    bool AcceptsConcrete(ETCS::Buffer&) const { return true; }
};

#endif // BASE_GATE_H__
