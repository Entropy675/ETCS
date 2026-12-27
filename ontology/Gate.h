#ifndef SUPERTYPE_GATE_H__
#define SUPERTYPE_GATE_H__


#include "../core_defs.h"

// Gate_ -- a skin: the boundary a crossing passes (CausalBase::Cross asks it).
//
// A SWITCH IS THIS SKIN WITH NO CONFIG. Anything that can be turned on,
// turned off, and asked which it currently is -- a server, a scheduler, a
// recording session -- turns on with Open(""), off with Close, and answers
// IsOpen. One family holds the shape, so a leaf has one answer to "is it on"
// and whatever crosses it knows which answer counts.
//
// ACCEPTS IS THE SKIN JUDGING ONE CROSSING, where IsOpen is the skin's
// standing state, so it lives on the skin. Accepts returns a KEY, not merely
// a yes/no: `io` arrives holding a
// descriptor of the thing trying to cross and leaves holding the equivalence
// class it belongs to, so two candidates presenting the same invite key
// resolve to the same receiver without the skin knowing what it routes to.
// CONST, because a skin is asked speculatively about crossings it will not
// receive; reserving or binding belongs to whatever receives the crossing.
// The base accepts everything with `io` unchanged, so a skin that judges
// nothing writes nothing.
class Gate_ : virtual public ETCS::Entity
{
public:
    virtual ~Gate_() = default;
    virtual bool Open(const ETCS::Buffer& config) = 0;
    virtual bool Close() = 0;
    virtual bool IsOpen() const = 0;
    // true  -> accepted; `io` carries this crossing's equivalence key.
    // false -> declined; `io` is not read.
    virtual bool Accepts(ETCS::Buffer& io) const = 0;
};

#endif // SUPERTYPE_Gate_H__
