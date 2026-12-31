#ifndef BASE_ENVIRONMENTAL_H__
#define BASE_ENVIRONMENTAL_H__
#include "Environmental.h"
#include "Gate.h"
#include "Private.h"
#include "Record.h"

#include <type_traits>

// Restored defaults to "nothing to do", MigrateTo to "nothing moved", and
// EnterConcrete to "nothing comes in here": what is only the top of a tree
// claims the family and writes none of the three. KeepConcrete and WholeConcrete
// default to "an input is kept as it came", and TakeConcrete to "put the two
// together again and take that".
ETCS_SUPERTYPE_BASE(Environmental)
{
    ETCS_MAKE_INSTANCE(Environmental)

    bool Restored(const ETCS::EnvironmentState& state) override
    { return static_cast<Derived*>(this)->RestoredConcrete(state); }
    bool RestoredConcrete(const ETCS::EnvironmentState&) { return true; }

    ETCS::Buffer MigrateTo() const override
    { return static_cast<const Derived*>(this)->MigrateToConcrete(); }
    ETCS::Buffer MigrateToConcrete() const { return ETCS::Buffer(""); }

    // Take one input. False if it is not one of this type's.
    bool EnterConcrete(const ETCS::Buffer&) { return false; }

    // Take one that comes as what is kept of it and what lies beside. For a type
    // whose inputs bring more than a Buffer: what is kept has to name the bytes
    // (their hash), because the chain is over that alone.
    bool TakeConcrete(const ETCS::Buffer& kept, const ETCS::Content& beside)
    {
        ETCS::Buffer whole;
        return Whole(kept, beside, whole) && static_cast<Derived*>(this)->EnterConcrete(whole);
    }

    // What is kept of an input, and what lies beside it. `loose` comes empty.
    ETCS::Buffer KeepConcrete(const ETCS::Buffer& input, ETCS::Buffer&) const { return input; }
    // The two together again. With nothing in `loose` it is what is kept, and
    // EnterConcrete takes that too.
    ETCS::Buffer WholeConcrete(const ETCS::Buffer& kept, const ETCS::Buffer&) const { return kept; }

    // Taken apart again, the two give what is kept, or they don't belong together.
    bool Whole(const ETCS::Buffer& kept, const ETCS::Content& loose, ETCS::Buffer& whole) const override final
    {
        const Derived* me = static_cast<const Derived*>(this);
        ETCS::Buffer   beside;
        if (loose.none()) { whole = kept; return true; }
        if (!loose.bytes || loose.size() > ETCS::Buffer::bufsize) return false;
        beside.writeRaw(loose.bytes->data(), loose.size());
        whole = me->WholeConcrete(kept, beside);
        beside.clear();
        return me->KeepConcrete(whole, beside) == kept;
    }

    // The one way in. A type that is also a Gate takes nothing while it is
    // shut. The tree's order is held while the type takes it, so whoever asks
    // what entered waits for an input that is being handed over.
    using Environmental_::Enter;
    bool Enter(const ETCS::Buffer& input, const ETCS::Content& beside) override final
    {
        const bool took = enter(input, beside);
        if (took) ETCS::Cross();   // whoever keeps this tree's inputs is asleep on it
        return took;
    }

    // Taken in its place among the inputs, and held until it is stored, as an
    // answer to a post is. A call that brings its own inputs into the tree is
    // not one more: what it entered is kept, and is what a replay needs. The
    // wait is out here, on the tree: inside, the order is held, and the store
    // could not read it; and `who` may be gone by then.
    void Called(ETCS::Entity* who, const ETCS::Buffer& action, ETCS::Buffer& argument, const ETCS::SignalContext& ctx) override final
    {
        ETCS::EnteredOrder& order = TreeOrder();
        // What a stream's body calls holds nothing (CallScope), a replay's among it.
        ETCS::CallScope* const by = ETCS::CallScope::OnThisThread();
        ETCS::CallScope        call(by && !by->e ? nullptr : static_cast<Derived*>(this), action.buf, &ctx);
        {
            ::std::lock_guard<::std::recursive_mutex> lk(order.mu);
            ETCS::EnteredInput one;
            one.rid    = who->getRID();
            one.local  = who->getLocalRID();
            one.action = action;
            one.input  = ETCS::etcs_renumbered(argument, [this](ETCS::RID rid) -> ETCS::RID
            {
                ETCS::Entity* const e = ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), rid);
                for (ETCS::Entity* n = e; n; n = n->getParent())
                    if (n->getRID() == static_cast<Derived*>(this)->getRID()) return e->getLocalRID();
                return 0;
            });
            const uint64_t before = order.places;
            {
                ETCS::EnteredOrder::Calling inside(order);
                who->call(action, argument, ctx);
            }
            if (order.taking) return;   // part of an input that is being taken
            if (order.places == before) order.Keep(one);
            order.Holds(order.places - 1);
        }
        ETCS::Cross();
        call.Settle(argument);
    }

    bool Entered(uint64_t seq, uint64_t& place, ETCS::Buffer& input) override final
    {
        ETCS::EnteredOrder& order = TreeOrder();
        ::std::lock_guard<::std::recursive_mutex> lk(order.mu);
        ETCS::EnteredInput one;
        if (seq < m_before || seq - m_before >= m_places.size() || !order.At(m_places[seq - m_before], one)) return false;
        place = one.place;
        input = one.input;
        return true;
    }

    uint64_t EnteredHead() override final
    { ::std::lock_guard<::std::recursive_mutex> lk(TreeOrder().mu); return m_before + m_places.size(); }

    uint64_t EnteredChain() override final
    { ::std::lock_guard<::std::recursive_mutex> lk(TreeOrder().mu); return m_chain; }

    ETCS::EnteredOrder& TreeOrder() override final
    {
        Environmental_* top = nullptr;
        for (ETCS::Entity* n = static_cast<Derived*>(this)->getParent(); n; n = n->getParent())
            if (Environmental_* v = etcs_environmental_of(n)) top = v;
        return top ? top->TreeOrder() : m_order;
    }

    void Joined(ETCS::Entity* who) override final { m_frame.Join(who); }

    // The account of what entered and of who has come in, as a Record holds it
    // (Record.h). Put back, it stands for the inputs, which are not here, and
    // the next one to come in gets the local RID it would have had.
    void AccountValues(ETCS::Values& v)
    {
        uint64_t head = m_before + m_places.size();
        v("entered.head", head)("entered.chain", m_chain);
        v("entered.places", m_order.places)("entered.tree", m_order.chain);
        ::std::vector<ETCS::TypeCount> made = m_frame.Counts();
        v.each("entered.made", made, [](ETCS::Values& t, ETCS::TypeCount& at) { t("type", at.type)("made", at.made); });
        if (!v.taking()) return;
        m_frame.Counts(made);
        m_before = head;
        m_places.clear();
        m_order.Drop();
    }

protected:
    // The place the input that is being taken gets if it is kept. For
    // EnterConcrete, which can keep it to let go of that input later.
    uint64_t PlaceTaken() { return TreeOrder().places; }

    // Let go of what lies beside the input at `place`, one of this entity's. For
    // EnterConcrete, once in an input that it then takes.
    void LetGo(uint64_t place) { m_let_go = place + 1; }

private:
    static const ETCS::Buffer& gateKey() { static const ETCS::Buffer k("Gate"); return k; }

    bool enter(const ETCS::Buffer& input, ETCS::Content beside)
    {
        static_assert(!::std::is_base_of_v<Private_, Derived>,
                      "Private material reaches no record, and Environmental keeps what enters: claim one.");
        Derived* me = static_cast<Derived*>(this);
        if (void* p = me->getInterfacePointer(gateKey()))
        {
            Gate_* g = static_cast<Gate_*>(p);
            ETCS::Buffer io = input;   // the skin's key for it is not this input's business
            if (!g->IsOpen() || !g->Accepts(io)) return false;
        }
        ETCS::EnteredOrder& order = TreeOrder();
        ::std::lock_guard<::std::recursive_mutex> lk(order.mu);
        if (!order.taking) m_let_go = 0;
        order.Share(beside);
        ++order.taking;
        const bool took = beside.none() ? me->EnterConcrete(input) : me->TakeConcrete(input, beside);
        --order.taking;
        if (!took || order.taking)
        {
            const ::std::string hash = ::std::exchange(beside, ETCS::Content()).hash;
            order.Unshare(hash);
            return took;
        }
        ETCS::EnteredInput one;
        one.rid    = me->getRID();
        one.local  = me->getLocalRID();
        one.input  = input;
        if (beside.none())
        {
            ETCS::Buffer loose;
            one.input = me->KeepConcrete(input, loose);
            if (loose.written) beside = ETCS::Content(::std::vector<char>(loose.buf, loose.buf + loose.written));
            order.Share(beside);
        }
        one.loose  = ::std::move(beside);
        one.let_go = m_let_go;
        order.Keep(one);
        m_places.push_back(one.place);
        m_chain = ETCS::etcs_entered_link(m_chain, 0, one.input);
        order.Holds(one.place);
        return true;
    }

    uint64_t                m_let_go = 0;
    ::std::vector<uint64_t> m_places;   // of the inputs this one took
    uint64_t                m_before = 0;   // inputs a Record stands for
    uint64_t                m_chain = 0;
    ETCS::EnteredOrder      m_order;
    ETCS::LocalFrame        m_frame{ static_cast<ETCS::Entity*>(this), ETCS_MODULE_NAME, Derived::CONTRACT_TAG };
};

#endif // BASE_ENVIRONMENTAL_H__
