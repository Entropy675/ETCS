#ifndef BASE_DEVICE_H__
#define BASE_DEVICE_H__
#include "Device.h"
#include "CausalBase.h"
#include "GateBase.h"

// A device is a body with a skin: the leaf answers the Gate verbs (its skin
// opens once the backing device exists) and the rest is Causal's. See Device.h.
ETCS_SUPERTYPE_BASE(Device), public CausalBase<Derived>, public GateBase<Derived>
{
    ETCS_MAKE_INSTANCE(Device)
};

#endif
