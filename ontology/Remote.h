#ifndef SUPERTYPE_REMOTE_H__
#define SUPERTYPE_REMOTE_H__

#include "../core_defs.h"

/*
 * ── REMOTE ───────────────────────────────────────────────────────────────
 *
 * THE MARK THAT AN ENTITY IN THIS GRAPH IS NOT IN THIS RUNTIME, and the wire to
 * where it is: an edge out of the ETCS runtime.
 *
 * KIN: Kinship at its closest degree across the edge (Kinship.h). It refines
 * Kinship, exclusive with Foreign: the far side IS ETCS, the same type in the
 * same epoch, so it can be checked (the tag hash, the wrapper chain) and its
 * state replays here -- where a stranger's can only be asked again. Its
 * stand-in (Kinship's) is the SURFACE below. Claimed by a child: the entity
 * above it is a SURFACE, a local instance of the same type as a node living in
 * another runtime, and what the surface is asked is asked of the far node
 * instead (Entity::setRemoteWire, Entity::call).
 *
 * THE SURFACE IS THE REAL TYPE, built by the script like anything else, so it
 * claims every family that type claims, the ordinary way. What makes that
 * honest is that both runtimes run the SAME type: the far node's tag hash must
 * equal the surface's before a Remote child binds, and each verb and stream
 * half names its action's hash, which the far side checks against its own. A
 * type that differs is not bound, rather than bound and misread.
 *
 * THE WRAPPER CHAIN IS THE AUTHORITY. A node's wrappers (ontology/Wrapper.h)
 * are what every frame to or from it passes; the surface must carry the same
 * ones or the far side will not bind it. So what a runtime can reach of another
 * is exactly what it can fulfil with the types it holds.
 *
 * THE CALLER STILL SAYS BOTH HALVES. `a.State -> b.Apply` names the producer
 * and consumer actions exactly as it does in-process; the runtime asks the far
 * side for its half (IWireRemote, core/InterfaceWire.h) and runs the near half
 * itself. A verb is the same with a Buffer instead of a socket.
 *
 * A LOST LINK ENDS THE STREAM. There is no reconnect inside a call: a new
 * connection is a new crossing, and what the far node holds comes across again
 * through its Environmental reflection (ontology/Environmental.h).
 *
 * THE REMOTE FRAME OF ENVIRONMENTAL. When the far node claims Environmental,
 * binding replays it here and the surface is handed its state through
 * Restored: a reflection starts out showing what the node holds. What is this
 * runtime's own (its store, its secrets) is never bound across.
 *
 * The child's own verbs (binding, reporting) are the only ones answered
 * locally, so nothing the far node can be asked is shadowed by something only
 * this side understands. ETCS::Remote is the compile-time marker for the same
 * fact (core/MirrorBuffer.h, StrategyFor), and a Wrapper can never be one.
 */
class Remote_ : public ETCS::IWireRemote, public ETCS::Remote, virtual public ETCS::Entity
{
public:
    virtual ~Remote_() = default;
    // Both entries are IWireRemote's, declared there because the runtime calls
    // them before any family type is visible to it.
};

#endif // SUPERTYPE_REMOTE_H__
