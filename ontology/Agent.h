#ifndef SUPERTYPE_AGENT_H__
#define SUPERTYPE_AGENT_H__
#include "../core_defs.h"
#include <cstdint>

/*
 * ── AGENT ────────────────────────────────────────────────────────────────
 *
 * A RECURSIVE SELF-MODELER. Refines View, and through it Causal: every Causal
 * thing keeps a frame of each peer a crossing passed between, and the
 * environment witnesses the pair (ontology/Causal.h). An Agent is a view from
 * a position in the spacetime wave of the self; the active edge of that wave,
 * the head of its self frame, is where the self-interactions occur. It is the
 * Causal thing that also keeps a
 * frame of ITSELF, and in it a model of the other side's self: what it takes
 * another to think it is.
 *
 *   Think   a self-observation: a crossing with itself, a line in the self
 *           frame (me, me). Cross with this agent as `to` is the same call.
 *   Model   a thought about `peer`'s self: a Think that says whom it is about.
 *           It crosses with this agent and not with the peer, whose inside
 *           nobody else can hold.
 *           The pair frame's inner face -- Causal gives each side a frame of
 *           the other; an Agent's frame of an Agent includes a frame of that
 *           one's frame.
 *   Next    reading its thoughts: from `seq`, the next line about `about`
 *           (its own RID for its own thoughts, a peer's for its model of them).
 *
 * ONE STORE, AND IT IS THE AGENT'S. A model is not kept beside the agent's
 * thoughts; it is among them. Each thought's first 8 bytes are the RID it is
 * about, the rest are the words. Causal keeps no line, so the words are held
 * here, and the self frame holds their count and chain.
 *
 * A CROSSING WITH ITSELF. Between an agent and itself there is no distance in
 * space and no skin; what lies between is one tick of its own clock. The agent
 * as it is now crosses with the agent as it was one tick back, so the two sides
 * are never the same moment, and neither waits for the other. Of all Causal
 * things only an Agent is adjacent to itself.
 *
 *   what crosses   the words. With no words nothing crosses, and it is
 *                  refused.
 *   what it costs  motion, for every bit it keeps: the words, the RID they
 *                  are about, and the tick and the line in the self frame,
 *                  which cost what any emitter's do (Causal.h). It lands as
 *                  the agent's own heat, so no energy is lost and motion is:
 *                  an agent that has run down to heat has no thoughts until
 *                  something moves it. A model costs what a thought does.
 *   what it takes  one tick, like any crossing. Agents stand in order by that
 *                  clock (AgentBase.h), so a thought moves an agent in it.
 *   who holds it   the agent, once: both sides share the one frame. And its
 *                  environment, which can read the heat the thought made, and
 *                  so witnesses what made it: the pair is the agent twice, with
 *                  the head and the chain of its self frame. It holds that a
 *                  thought passed and not the words. An agent with no
 *                  environment thinks unwitnessed; in one at rest, which has
 *                  not the motion to witness, it does not think.
 *
 * DEPTH IS TIME. The self frame contains itself: each thought is folded into a
 * chain that already holds the chain before it, so what an agent thinks of a
 * thought is held on a later tick than the thought. Each level down is further
 * back, and the first is with the agent before it had any thought, so the
 * depth is the head of the frame and no level waits on itself. No copy of a
 * past self is kept: the head and the chain say which one it was.
 *
 * THE GAP IS A QUESTION. Between an agent's model of another and that other's
 * own self lies the gap that pairing narrows. Only a witness that holds both
 * can read it; an agent inside the world cannot, and must ask. No verb
 * computes it here.
 */
class Agent_ : virtual public ETCS::Entity
{
public:
    virtual ~Agent_() = default;

    // False when there are no words, more than a thought holds, or less motion
    // than they cost; then nothing is kept and no tick passes. The same for
    // Model.
    virtual bool Think(const ETCS::Buffer& line) = 0;
    virtual bool Model(uint64_t peer, const ETCS::Buffer& line) = 0;
    // From `seq` on, the next thought about `about`: its words in `out`,
    // `seq` moved past it. False when there is none.
    virtual bool Next(uint64_t about, uint64_t& seq, ETCS::Buffer& out) = 0;
};

#endif // SUPERTYPE_AGENT_H__
