#ifndef SUPERTYPE_PRIVATE_H__
#define SUPERTYPE_PRIVATE_H__

#include "../core_defs.h"

/*
 * ── PRIVATE ──────────────────────────────────────────────────────────────
 *
 * READABLE ONLY INSIDE THIS LOADER: one installation as it runs, a browser
 * sandbox being its own. A claim about the medium, not the use. Between runs
 * the medium is the OS keystore.
 *
 * WHAT A PRIVATE TYPE OWES:
 *   - its material never reaches the value surface, so no hash, capture,
 *     record or reflection carries it;
 *   - it is never bound across a MirrorBuffer;
 *   - it is wiped when it goes: Buffer zeroes its bytes only in clear(), so
 *     Reset and the destructor clear() every Buffer that held material.
 *
 * A script never carries the material: a line names the entity, and the edge
 * that needs the bytes (a Foreign leaf) asks for them -- Reveal on the way
 * out, Receive on the way in.
 *
 *   IsActive is there material here   (Ephemeral's; was Holds)
 *   Reset    forget it, now             (Ephemeral's; was Wipe)
 *   Reveal   the material, for the edge writing it out
 *   Receive  material from the edge; false if it is not this type's form
 */
class Private_ : virtual public ETCS::Entity
{
public:
    virtual ~Private_() = default;

    // WHAT HOLDS AND WIPE WERE. Private refines Ephemeral (PrivateBase):
    // "is there material here" is Ephemeral's IsActive -- has anything been
    // put here since the first state -- and "forget it, now" is its Reset,
    // back to the first state. A leaf answers those two there. What this
    // family adds is the edge and the claim: material leaves only by Reveal,
    // arrives only by Receive, and never crosses anything else.
    virtual bool Reveal(ETCS::Buffer& out) const = 0;
    virtual bool Receive(const ETCS::Buffer& in) = 0;
};

#endif // SUPERTYPE_PRIVATE_H__
