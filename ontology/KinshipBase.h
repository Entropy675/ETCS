#ifndef BASE_KINSHIP_H__
#define BASE_KINSHIP_H__
#include "Kinship.h"
#include "RelationalBase.h"

#include <atomic>

// The stand-in, held once for every degree (moved here from ForeignBase).
ETCS_SUPERTYPE_BASE(Kinship), public RelationalBase<Derived>
{
    ETCS_MAKE_INSTANCE(Kinship)

    bool BindStandIn(ETCS::RID stand_in) override final
    {
        ETCS::Entity* e = stand_in ? ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), stand_in) : nullptr;
        if (!e || !this->LandsOn(*e)) return false;
        m_stand_in.store(stand_in, std::memory_order_release);
        return true;
    }
    ETCS::RID StandIn() const override final { return m_stand_in.load(std::memory_order_acquire); }

    // A relation across the edge lands on its stand-in and nothing else.
    bool Apply(ETCS::Entity& target, ETCS::SignalContext ctx) override final
    {
        const ETCS::RID bound = StandIn();
        if (bound == 0 || target.getRID() != bound || !this->LandsOn(target)) return false;
        return static_cast<Derived*>(this)->ApplyConcrete(target, ctx);
    }

private:
    std::atomic<ETCS::RID> m_stand_in{0};
};

#endif // BASE_KINSHIP_H__
