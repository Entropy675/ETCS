#ifndef BASE_FOREIGN_H__
#define BASE_FOREIGN_H__
#include "Foreign.h"
#include "KinshipBase.h"

// The stand-in and the landing are Kinship's; a stranger adds its language
// and the exchange in it.
ETCS_SUPERTYPE_BASE(Foreign), public KinshipBase<Derived>
{
    ETCS_MAKE_INSTANCE(Foreign)
    ETCS_DISPATCH_METHOD_CONST( ETCS::Buffer, Speaks);
    ETCS_DISPATCH_METHOD(       bool, Exchange,
        (const ETCS::NBuffer&, question), (ETCS::NBuffer&, answer), (ETCS::SignalContext, ctx));
};

#endif
