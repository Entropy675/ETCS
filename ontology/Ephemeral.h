#ifndef SUPERTYPE_EPHEMERAL_H__
#define SUPERTYPE_EPHEMERAL_H__


#include "../core_defs.h"

// Ephemeral_ -- state that can be put back to where it began.
//
// THE ONE STAGE OF A SKIN THAT RUNS BACKWARDS. Every other stage only moves
// forward (halted, stopped, released, deleted) and may lose where it came
// from. To Reset, a thing has to hold its first state, or there is nothing to
// go back to: the one that forgets is the only one that remembers what it was.
// A causal body alone is reversible for the same reason; the arrow is at the
// skin (Gate).
//
//   Reset     back to the first state; false if refused
//   IsActive  has it moved since then
class Ephemeral_ : virtual public ETCS::Entity
{
public:
    virtual ~Ephemeral_() = default;
    virtual bool Reset() = 0;
    virtual bool IsActive() const = 0;
};

#endif // SUPERTYPE_EPHEMERAL_H__
