#ifndef SUPERTYPE_PARSER_H__
#define SUPERTYPE_PARSER_H__


#include "../core_defs.h"

// A parser's state is ephemeral: what it holds between frames is dropped by a
// Reset with nothing kept, so ParserBase refines EphemeralBase and Reset and
// IsActive are Ephemeral's verbs, not restated here.
class Parser_ : virtual public ETCS::Entity {
public:
    virtual ~Parser_() = default;

    /**
     * @brief The primary entry point for protocol processing.
     * @param io The MirrorBuffer pair (Consumer side usually)
     * @param ctx Signal context for interrupts/backpressure
     */
    virtual void Parse(ETCS::MirrorBuffer& io, ETCS::SignalContext ctx) = 0;
};

#endif
