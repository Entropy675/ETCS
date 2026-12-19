#ifndef SUPERTYPE_KINSHIP_H__
#define SUPERTYPE_KINSHIP_H__

#include "../core_defs.h"

// ---------------------------------------------------------------
// Kinship
// ---------------------------------------------------------------
//
// A RELATION ACROSS THIS RUNTIME'S EDGE, graded by how much of the far
// side is shared -- its degree of familiarity with this runtime. Refines
// Relational, exclusive with Symmetric (the relation inside the runtime,
// where everything is shared and anything can be undone).
//
// THE DEGREES are what can be checked, and in ETCS they come out discrete:
//
//   Remote    kin: the same type in the same epoch, in another runtime.
//             Its tag hash is checked before it binds, its wrapper chain
//             must agree, and its state replays into the surface here
//             (Environmental). Checkable, but every answer still crosses.
//   Foreign   a stranger: shares only a language. Nothing past the
//             relation replays, hashes or witnesses; every answer is
//             asked again.
//
// Kin is the repeating anticurrent-entropy causal structure: what the far
// side shares with this runtime is how much of this structure it carries.
// A relation moves between degrees only by what can be verified -- the
// same runtime unsigned is a stranger, signed in this epoch it is kin --
// and that is Trust's question, not this family's.
//
// WHAT BOTH DEGREES SHARE, and so what this family holds: the far thing is
// not here, so what the relation lands on is a LOCAL STAND-IN for it, bound
// by RID and checked against Targets when bound (BindStandIn, StandIn), and
// Apply lands only on that entity. The stand-in is a projection inside our
// Environment: its shape replays, what it says is asked again (from a
// stranger) or replayed from kin.
//
//   BindStandIn  the stand-in, by RID; refused unless it LandsOn
//   StandIn      the bound stand-in's RID, 0 when unbound
class Kinship_ : virtual public ETCS::Entity
{
public:
    virtual ~Kinship_() = default;
    virtual bool      BindStandIn(ETCS::RID stand_in) = 0;
    virtual ETCS::RID StandIn() const = 0;
};

#endif // SUPERTYPE_KINSHIP_H__
