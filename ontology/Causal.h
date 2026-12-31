#ifndef SUPERTYPE_CAUSAL_H__
#define SUPERTYPE_CAUSAL_H__

#include "../core_defs.h"
#include "OrderVector.h"

#include <mutex>

/*
 * ── CAUSAL ───────────────────────────────────────────────────────────────
 *
 * A THING THAT HAS AN ORDER VECTOR: a place, an energy with a direction, a
 * reach, a facing -- and so a history, since every crossing changes rows the
 * hash runs over (ontology/OrderVector.h).
 *
 * NOT A DRAWING RELATION. The rows are the constraint; a picture is a
 * projection a runtime may decline to make. With nothing drawn, a world runs
 * every crossing it would on screen and lands on the same rows.
 *
 * ONE RELATION: ADJACENCY, AND ONE EVENT: A CROSSING. Two Causal entities are
 * adjacent when a crossing can pass between them; a crossing is an OrderVector
 * (energy, at a place, from an identity, with or without a direction) that
 * leaves one and lands in the other, exactly. Two ways to be adjacent:
 *
 *   standing    a member and its container (its Causal parent).
 *   discovered  two members of one container whose reaches touch
 *               (OrderVector::MayInteractWith), in the container's frame.
 *
 * Each of those places a BOUNDARY between the two, and a boundary is a GATE
 * (ontology/Gate.h) claimed on the same type as the party it encloses. A
 * crossing passes every skin that encloses one side and not the other: the
 * member's, up or down; both members', between siblings. Without a Gate there
 * is no boundary, so nothing is adjacent; a closed Gate refuses the crossing
 * before anything leaves.
 *
 * An Agent has a third way, and no other Causal thing has it: it is adjacent
 * to itself, one tick of its own clock apart (ontology/Agent.h).
 *
 * THE ARROW IS AT THE GATE. Rows alone move both ways (Impulse). Passing a
 * gate is what makes history: the tick, the frames, the witness. Between an
 * Agent and itself there is no gate, and the tick is the boundary. A
 * Private thing is a gate that stays closed, with Reveal its one opening.
 *
 * Nothing crosses between entities that are not adjacent: Cross refuses it.
 *
 * WHAT DECIDES A CROSSING IS NOT HERE. How much heat a body sheds, what a
 * contact hands over, what a field does: that is physics, and physics is a
 * provider's. The family is the accounting every physics answers to -- the
 * crossing lands exactly, the emitter's clock ticks for it, and both sides and
 * their environment keep an account of it.
 *
 * THE ACCOUNTS OF CROSSINGS: a FRAME per peer and a WITNESS per pair. Each
 * crossing adds to the emitter's frame of the receiver, the receiver's frame
 * of the emitter, and, when both share an environment, that environment's
 * witness of the pair. An account is a HEAD, how many crossings, and a CHAIN
 * over their lines in order, and it only grows. A frame is a projection; the
 * witness is what the environment saw. They may
 * differ, and the difference is a question. Only an Agent crosses with itself,
 * so only an Agent has a frame of itself (ontology/Agent.h).
 *
 * AN ACCOUNT IS PAID FOR BY WHOEVER KEEPS IT, in motion, for the bits a line
 * writes over (OrderVector::Keep). The emitter pays for its tick and its frame
 * before anything leaves, the receiver for its own once the crossing has
 * landed, the environment for its witness, an Agent's thoughts among them. None
 * of the energy is lost: each has a little less motion and as much more heat.
 * If one of the three has not the motion, the crossing is refused before
 * anything leaves, so the three never disagree for want of it, and in an
 * environment at rest no two members cross.
 *
 * THE LINE IS NOT KEPT. It passes the skins, which judge it, and the chains,
 * which fold it, and this family does nothing else with it: a run's lines are
 * what its start script says again when it is replayed
 * (ontology/Environmental.h). Two accounts with the same head and chain hold
 * the same history, and that is what a replay is checked by.
 *
 * THE ENVIRONMENT IS AN EDGE, NOT A SURROUNDING: the boundary of a type's
 * surface, the edge of the causal structure that type can read. What matters
 * causally is what an environment witnessed. What a body does that crosses no
 * witnessed edge is outside the account.
 *
 * A RECORD IS A FRAME. An observer is anything where a state changes and
 * persists, so a record is a witness, and a witness's history of a body is
 * its frame of that body: each line one observation (a crossing into the
 * witness -- the pull), in the order it landed, the witness's skin deciding
 * the order. A record's head is FrameHead plus FrameChain, and appending to
 * it is a crossing.
 *
 * TIME IS THE COUNT OF CROSSINGS. CausalTicks is how many crossings this
 * entity has emitted, and nothing else.
 *
 * ONE TOTAL ORDER PER TREE. Every write to any rows in a tree happens in one
 * order. The tree's mutex (the topmost Causal entity's) is how this family
 * has it; it is on the interface only because the walk to the top crosses
 * providers through this vtable.
 *
 * The invariants, each with its check: ontology/etcs_ontology_constraint_sets.md §7.
 */
class Causal_ : virtual public ETCS::Entity
{
public:
    virtual ~Causal_() = default;

    // The record: where and how this thing is. Read under TreeMutex() for one
    // whole state.
    virtual const OrderVector& Order4() const = 0;

    // Work done on it from outside -- the only way |K| rises.
    virtual void Impulse(Fixed dx, Fixed dy, Fixed dz, Fixed joules) = 0;

    // THE CROSSING. This entity's rows give up `heat` joules of heat and
    // `ordered` joules of motion (each capped at what the rows hold: the rows
    // make the crossing, so it cannot carry more than left), `to` absorbs
    // exactly what left, this clock ticks once, and `line` is folded into both
    // frames and the shared environment's witness. False when `to` is not
    // adjacent, when a gate between them is closed, when one of the three has
    // not the motion its account costs, or when nothing left. An empty line
    // records the crossing with no words. `to` being this entity is refused by
    // every Causal thing but an Agent, for which it is a thought: the line
    // crosses, and its length sets the price and not the joules
    // (ontology/Agent.h).
    virtual bool Cross(Causal_* to, Fixed heat, Fixed ordered, const ETCS::Buffer& line) = 0;

    // This entity's own clock: crossings emitted, an Agent's with itself
    // among them.
    virtual uint64_t CausalTicks() const = 0;

    // This body's VALUES as one number: its rows, its clock and the digest of
    // its accounts. Its own and nothing else.
    //
    // VALUES, NOT STATE, the split the tag-types already make: which bodies
    // exist, under whom, of what type with which tags is the STATE surface,
    // and a change there is marked by the tag machinery (addTag, retire,
    // tagModify) through Observable. A body's numbers are the VALUE surface,
    // keyed by its RID. So this does not walk members: a member entering or
    // leaving is a state change, and folding members in here would make the
    // value hash answer a state question it never hears about. Whatever pulls
    // a whole tree walks the state surface, down the paths its marks say
    // moved, and asks each RID here.
    virtual uint64_t CausalHash() = 0;

    // The container, or null at the open boundary.
    virtual Causal_* Environment() = 0;

    // Is `other` adjacent to this one now (standing or discovered, with a
    // Gate on every skin between them)? Itself: only for an Agent.
    virtual bool AdjacentTo(Causal_* other) = 0;

    // ── the accounts ────────────────────────────────────────────────────
    // Frame of `peer` (one's own RID: an Agent's thoughts): how many lines
    // have passed into it.
    virtual uint64_t FrameHead(uint64_t peer) = 0;
    // The chain over every line of the frame of `peer`, in order: two copies
    // with the same FrameHead and FrameChain hold the same history; a copy that
    // does not has missed or invented a line, and is rebuilt by replay rather
    // than argued with. Zero for an empty frame.
    virtual uint64_t FrameChain(uint64_t peer) = 0;
    // As an environment: the witness of members a and b, the same two numbers,
    // whichever way the pair is asked.
    virtual uint64_t WitnessHead(uint64_t a, uint64_t b) = 0;
    virtual uint64_t WitnessChain(uint64_t a, uint64_t b) = 0;

    // ── the protocol (see above) ────────────────────────────────────────
    virtual ::std::recursive_mutex& TreeMutex() = 0;
    // The halves of a crossing, for a caller holding the tree's lock. A line
    // is paid for as it is added; without the motion for it, none is.
    virtual void AbsorbUnder(const OrderVector& crossing) = 0;
    virtual void FrameUnder(uint64_t peer, const ETCS::Buffer& line) = 0;
    virtual void WitnessUnder(uint64_t a, uint64_t b, const ETCS::Buffer& line) = 0;
};

#endif // SUPERTYPE_CAUSAL_H__
