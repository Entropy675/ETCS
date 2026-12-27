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
 *   Think   a self-observation: an interaction with itself, a line in the
 *           self frame (me, me). Causal refuses a crossing with oneself; an
 *           Agent is what admits one. No environment witnesses it: nothing
 *           crossed out of the agent.
 *   Model   a thought about `peer`'s self: a Think that says whom it is about.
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
 * THE GAP IS A QUESTION. Between an agent's model of another and that other's
 * own self lies the gap that pairing narrows. Only a witness that holds both
 * can read it; an agent inside the world cannot, and must ask. No verb
 * computes it here.
 *
 * OPEN, named and not decided: recursion depth -- how far a self frame
 * contains itself.
 */
class Agent_ : virtual public ETCS::Entity
{
public:
    virtual ~Agent_() = default;

    virtual bool Think(const ETCS::Buffer& line) = 0;
    virtual bool Model(uint64_t peer, const ETCS::Buffer& line) = 0;
    // From `seq` on, the next thought about `about`: its words in `out`,
    // `seq` moved past it. False when there is none.
    virtual bool Next(uint64_t about, uint64_t& seq, ETCS::Buffer& out) = 0;
};

#endif // SUPERTYPE_AGENT_H__
