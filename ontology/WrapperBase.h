#ifndef BASE_WRAPPER_H__
#define BASE_WRAPPER_H__
#include "Wrapper.h"
#include "GateBase.h"

// The locality rule rides in a private empty base -- see ETCS::WrapperIsLocal
// (Wrapper.h) for why it cannot be a static_assert in this body, and how that
// went unnoticed until the family had its first concrete leaf. AFTER Wrapper_,
// so Wrapper_ stays the first non-virtual base and the offset-0 pointer
// identity MirrorBuffer depends on is untouched.
//
// A wrapper is a gate walked two ways: Wrap on the way out, Unwrap on the way
// in. So the base refines Gate, AFTER Wrapper_ and the locality rule, keeping
// Wrapper_ the first non-virtual base. The leaf owes Gate's verbs as any gate
// does; the two Close verbs are told apart by their arguments (the gate's
// standing close, and the stream's close with the frame and its context).
ETCS_SUPERTYPE_BASE(Wrapper), private ETCS::WrapperIsLocal<Derived>, public GateBase<Derived>
{
    ETCS_MAKE_INSTANCE(Wrapper)
    using GateBase<Derived>::Close;

    // Both ways through the skin are the family's to guard, as Causal guards a
    // crossing: a closed stage refuses every frame, in or out, and the leaf is
    // not asked. The leaf's halves judge only frames an open stage lets reach
    // them. Written out by hand because the macro's forward has no room for
    // the check; what the leaf owes is the same pure virtual pair.
    virtual bool WrapConcrete(ETCS::MBuffer& io, ETCS::SignalContext ctx) = 0;
    bool Wrap(ETCS::MBuffer& io, ETCS::SignalContext ctx) override
    {
        Derived* leaf = static_cast<Derived*>(this);
        return leaf->IsOpenConcrete() && leaf->WrapConcrete(io, ctx);
    }
    virtual bool UnwrapConcrete(ETCS::MBuffer& io, ETCS::SignalContext ctx) = 0;
    bool Unwrap(ETCS::MBuffer& io, ETCS::SignalContext ctx) override
    {
        Derived* leaf = static_cast<Derived*>(this);
        return leaf->IsOpenConcrete() && leaf->UnwrapConcrete(io, ctx);
    }
    ETCS_DISPATCH_METHOD(       void, Close,     (ETCS::MBuffer&, io), (ETCS::SignalContext, ctx));
    ETCS_DISPATCH_METHOD_CONST( ETCS::WireScope, Scope);
};
#endif
