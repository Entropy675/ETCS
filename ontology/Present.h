#ifndef SUPERTYPE_PRESENT_H__
#define SUPERTYPE_PRESENT_H__


#include "../core_defs.h"
#include <cstdint>
#include <string>

// ---------------------------------------------------------------
// Present
// ---------------------------------------------------------------
//
// WHO IS HERE IS WHOSE STREAM IS OPEN. A participant is present for as
// long as a stream between it and this entity lasts: it ARRIVES when the
// stream opens and DEPARTS when it ends, however it ends -- a page
// closed, a link dropped, a session left. Nobody says they are here and
// nobody is polled; the edge is the saying. Beside Trace, not in it: a
// Trace's streams are where a session's edges are (a seat's into the
// authority, the trace a mirror follows out of it -- TraceBase.h says
// which), but anything with streams has edges.
//
// THE HALL is the same thing one level up: the owner of a session says
// "<name> <kind> <id> <...>" in the site's Directory (ontology/
// Directory.h), whose entries last exactly as long as the link they
// came over -- an edge again -- kept current, and withdrawn when it goes.
//
//   Arrive    `who`'s stream opened: the presence's generation (0 for
//             nobody). Here while any stream of it is open: a second at
//             once -- a link come back before the old one went -- is not
//             a second arrival, nor is the first one's end a departure
//   Depart    that stream ended; ignored once the generation is another's
//   Here      who is, one name a line
//   Announce  the hall's line on the owner, said again if it changed
//   Reannounce  the hall's line said again whether or not it changed: the
//             link it came over was lost and has healed, and a hall
//             withdraws what a lost link said (Lobby, EdgeWatch)
class Present_ : virtual public ETCS::Entity
{
public:
    virtual ~Present_() = default;

    virtual uint64_t    Arrive(const std::string& who) = 0;
    virtual void        Depart(uint64_t gen, const std::string& who) = 0;
    virtual std::string Here() = 0;
    virtual void        Announce() = 0;
    virtual void        Reannounce() = 0;
};

#endif // SUPERTYPE_PRESENT_H__
