#ifndef SUPERTYPE_DEVICE_H__
#define SUPERTYPE_DEVICE_H__


#include "../core_defs.h"

// ---------------------------------------------------------------
// Device -- a body work can cross into: somewhere other than host
// memory that work can be done and pixels can live. A GPU is the one
// that exists; the family says nothing about which.
// ---------------------------------------------------------------
//
// A BODY WITH A SKIN, and nothing more of its own. It refines Causal
// and Gate (DeviceBase), so it is exclusive with the other bodies with
// skins -- Threaded, View, Wrapper -- and a view that can project
// through a device OWNS one as a child rather than being one.
//
// WHAT IT ONCE HELD, and where each went:
//   DeviceReady   "zero until the backing device exists, so declared
//                 and usable are never the same answer" -- a skin not
//                 yet open. The leaf opens its skin (Gate::Open) once
//                 the backing device exists; IsOpen is the old answer.
//   DeviceKey     "the value anything living on this device answers
//                 with too: equality is what says the thing is
//                 somewhere this entity can already reach" -- that is
//                 adjacency. What lives on a device is a member of its
//                 body (its Environment is the device), and the device's
//                 RID is the key.
//
// CAPABILITY AS STRUCTURE still holds, and is why this stays a family
// rather than a flag: there is always a CPU, so a device is an
// ADDITION, which in this ontology is a child. An entity that can reach
// a device has a Device under it; two Devices under one entity are two
// devices available to it, enumerable by the same typed-child walk as
// everything else, on the state surface, marking observers when one
// appears or goes.
class Device_ : virtual public ETCS::Entity
{
public:
    virtual ~Device_() = default;
    // No verbs of its own: Causal and Gate say everything a device is.
};

#endif
