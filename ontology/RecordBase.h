#ifndef BASE_RECORD_H__
#define BASE_RECORD_H__
#include "Record.h"
#include "CausalBase.h"
#include "DrawableBase.h"
#include "EnvironmentalBase.h"
#include "ObservableBase.h"
#include "Private.h"
#include "ViewBase.h"

#include <mutex>
#include <type_traits>

// A leaf owes its own list and nothing else (ValuesConcrete; Record.h says what
// goes on it). There is no default: an empty list is something a type states,
// not something it forgot.
ETCS_SUPERTYPE_BASE(Record)
{
    ETCS_MAKE_INSTANCE(Record)

    // What a list has before the leaf's own: the account of what entered, when
    // it is an Environmental, and its other families' values.
    void Values(ETCS::Values& v) override final
    {
        static_assert(::std::is_base_of_v<Observable_, Derived>,
                      "A Record's state hash is Observable's: claim Observable, or View, which refines it.");
        static_assert(!::std::is_base_of_v<Private_, Derived>,
                      "Private material reaches no record: claim one.");
        Derived* me = self();
        if constexpr (::std::is_base_of_v<Environmental_, Derived>) me->AccountValues(v);
        me->FamilyValues(v);
        me->ValuesConcrete(v);
    }

    // The rows, the view, the drawing: whichever of them this type claims. A
    // leaf whose rows say something the outside decides (where the desktop put
    // a window) declares its own and leaves that out.
    void FamilyValues(ETCS::Values& v)
    {
        (void)v;
        if constexpr (::std::is_base_of_v<Causal_, Derived>)   self()->CausalValues(v);
        if constexpr (::std::is_base_of_v<View_, Derived>)     self()->ViewValues(v);
        if constexpr (::std::is_base_of_v<Drawable_, Derived>) self()->DrawableValues(v);
    }

    uint64_t DataHash() override final
    {
        const auto lk = still();
        const ETCS::RecordMembers in = members();
        uint64_t h = 0;
        etcs_record_walk(self(), [&](ETCS::Entity* e)
        {
            Record_* r = etcs_record_of(e);
            if (!r) return;
            ETCS::Values v(e->getLocalRID(), in);
            r->Values(v);
            h = join(h, v.hash());
        });
        return h;
    }

    void Snapshot(ETCS::EnvironmentState& out) override final
    {
        const auto lk = still();
        out = ETCS::EnvironmentState();
        if constexpr (::std::is_base_of_v<Environmental_, Derived>)
        {
            const ETCS::EnteredOrder& order = self()->TreeOrder();
            out.seq   = order.places;
            out.chain = order.chain;
        }
        out.state_hash = self()->getHash();
        const ETCS::RecordMembers in = members();
        etcs_record_walk(self(), [&](ETCS::Entity* e)
        {
            const ETCS::Buffer type = typeOf(e);
            out.noteType(type, e->tagHash(e->getSourceTag()));
            if (Record_* r = etcs_record_of(e))
            {
                ETCS::Values v(e->getLocalRID(), in, type, out);
                r->Values(v);
                out.data_hash = join(out.data_hash, v.hash());
                return;
            }
            void* p = e->getInterfacePointer(ephemeralKey());
            if (!p || static_cast<Ephemeral_*>(p)->IsActive())
                out.gaps.push_back(ETCS::EnvironmentGap{ e->getRID(), type, 0 });
        });
        for (const auto& [from, to] : out.reached)
        {
            if (in.local.count(to)) continue;
            const ETCS::RID who = in.here.at(from);
            ETCS::LifetimeHold held = ETCS::etcs_hold_rid_anywhere(&ETCS::getLoader(), who);
            out.gaps.push_back(ETCS::EnvironmentGap{ who, held ? typeOf(held.get()) : ETCS::Buffer(""), to });
        }
    }

    ETCS::Restoring Fits(ETCS::EnvironmentState& from) override final
    {
        const auto lk = still();
        if (!from.whole() || self()->getHash() != from.state_hash) return ETCS::Restoring::Untouched;
        // A type built differently since says how its value names moved.
        etcs_record_walk(self(), [&from](ETCS::Entity* e)
        {
            const ETCS::Buffer type = typeOf(e);
            Environmental_* v = etcs_environmental_of(e);
            if (!v || !from.typeMoved(type, e->tagHash(e->getSourceTag()))) return;
            if (const size_t moved = from.migrate(type, v->MigrateTo().c_str()))
                ETCS_LOG("Record", type.c_str() << " changed since: " << moved << " value name(s) moved.");
        });
        const ETCS::RecordMembers in = members();
        bool     fits = true;
        uint64_t h    = 0;
        etcs_record_walk(self(), [&](ETCS::Entity* e)
        {
            Record_* r = etcs_record_of(e);
            if (!r || !fits) return;
            ETCS::Values v(e->getLocalRID(), in, from, false);
            r->Values(v);
            h    = join(h, v.hash());
            fits = v.missing().written == 0;
            if (!fits)
                ETCS_LOG("Record", typeOf(e).c_str() << " RID:" << e->getRID() << ": '" << v.missing().c_str()
                         << "' is not in the record, or not in this form. Nothing was put back.");
        });
        if (!fits) return ETCS::Restoring::Untouched;
        return from.moved || h == from.data_hash ? ETCS::Restoring::Same : ETCS::Restoring::Differs;
    }

    ETCS::Restoring Restore(ETCS::EnvironmentState& from) override final
    {
        const auto lk = still();
        const ETCS::Restoring fits = Fits(from);
        if (fits != ETCS::Restoring::Same) return fits;
        const ETCS::RecordMembers in = members();
        etcs_record_walk(self(), [&](ETCS::Entity* e)
        {
            Record_* r = etcs_record_of(e);
            if (!r) return;
            ETCS::Values v(e->getLocalRID(), in, from, true);
            r->Values(v);
        });
        bool taken = true;
        etcs_record_walk(self(), [&](ETCS::Entity* e)
        { if (Environmental_* v = etcs_environmental_of(e)) taken = v->Restored(from) && taken; });
        etcs_mark_observed(self());
        return taken && (from.moved || DataHash() == from.data_hash) ? ETCS::Restoring::Same : ETCS::Restoring::Differs;
    }

private:
    Derived* self() { return static_cast<Derived*>(this); }
    static const ETCS::Buffer& ephemeralKey() { static const ETCS::Buffer k("Ephemeral"); return k; }

    ETCS::RecordMembers members()
    {
        ETCS::RecordMembers in;
        etcs_record_walk(self(), [&in](ETCS::Entity* e)
        {
            in.local[e->getRID()]     = e->getLocalRID();
            in.here[e->getLocalRID()] = e->getRID();
        });
        return in;
    }

    // Held while the tree is gone through: no input is taken in the middle.
    ::std::unique_lock<::std::recursive_mutex> still()
    {
        if (Environmental_* v = etcs_environmental_of(self()))
            return ::std::unique_lock<::std::recursive_mutex>(v->TreeOrder().mu);
        return {};
    }

    static uint64_t join(uint64_t h, uint64_t v)
    {
        const uint64_t link[2] = { h, v };
        return XXH64(link, sizeof link, 0);
    }
    static ETCS::Buffer typeOf(ETCS::Entity* e)
    { return ETCS::Buffer((e->getSourceModule().toString() + ":" + e->getSourceTag().toString()).c_str()); }
};

#endif // BASE_RECORD_H__
