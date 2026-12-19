#ifndef BASE_CAUSAL_H__
#define BASE_CAUSAL_H__
#include "Causal.h"
#include "Gate.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

/*
 * CausalBase: the accounting of crossings, and nothing about what decides one.
 *
 * Rows on their own move both ways (Impulse, PoseUnder). What makes a crossing
 * history -- the tick, the frame lines, the witness -- is passing a Gate: every
 * party's skin (a Gate claimed on the same type) that encloses one side and
 * not the other must be open, or nothing leaves.
 *
 * The family's whole state is here: the rows, the clock, and the records. A
 * concrete type adds physics by calling Impulse and Cross; it never writes the
 * rows or the records any other way, so the ledger and the record cannot drift
 * apart (both are written in the one place a crossing happens).
 *
 * Frames are append only. A line is a Buffer copied in; it is never edited
 * or removed, and a read past the head is refused rather than clamped.
 */
ETCS_SUPERTYPE_BASE(Causal)
{
    ETCS_MAKE_INSTANCE(Causal)

    const OrderVector& Order4() const override { return m_rows; }

    void Impulse(Fixed dx, Fixed dy, Fixed dz, Fixed joules) override
    {
        {
            ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
            m_rows.Impulse(dx, dy, dz, joules);
        }
        changed();
    }

    bool Cross(Causal_* to, Fixed heat, Fixed ordered, const ETCS::Buffer& line) override
    {
        if (!to || to == static_cast<Causal_*>(this)) return false;
        {
            ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
            // Adjacency is read under the tree's lock: a member can leave its
            // container or move out of reach, and the answer must hold for the
            // whole crossing.
            if (!AdjacentTo(to)) return false;
            // The arrow is at the gate: each skin between the two is asked
            // before anything leaves, so a closed one refuses a whole crossing.
            if (!skinsBetween(to, /*open*/ true, &line)) return false;

            // The rows make the crossing: each part is capped at what this
            // entity holds, so what lands is exactly what left.
            const OrderVector h = m_rows.EmitEvent(heat, Fixed::One());
            const OrderVector k = m_rows.CrossOut(ordered, Fixed::One());
            if (!h.energy.IsPositive() && !k.energy.IsPositive()) return false;

            to->AbsorbUnder(h);
            to->AbsorbUnder(k);
            ++m_ticks;

            const uint64_t me = self()->getRID(), them = to->getRID();
            FrameUnder(them, line);
            to->FrameUnder(me, line);
            // Siblings have a shared environment, and it witnesses the pair.
            // Across a standing edge the container is itself a party; its
            // frame of the member is the record.
            Causal_* env = Environment();
            if (env && env == to->Environment()) env->WitnessUnder(me, them, line);
        }
        changed();
        valueChanged(to);
        return true;
    }

    uint64_t CausalTicks() const override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(const_cast<CausalBase*>(this)->TreeMutex());
        return m_ticks;
    }

    // Rows, clock, and the digest of every line appended here (Causal.h:
    // values only; the members are the state surface's). The digest is folded
    // at append time from the same call that appends, so it is the record and
    // not a copy of it -- which is also why this costs the same however long
    // the history: nothing here needs a cache.
    uint64_t CausalHash() override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        uint64_t h = fixed_mix(m_rows.Hash(), static_cast<int64_t>(m_ticks));
        return fixed_mix(h, static_cast<int64_t>(m_story));
    }

    Causal_* Environment() override
    {
        for (ETCS::Entity* n = self()->getParent(); n; n = n->getParent())
            if (void* p = n->getInterfacePointer(causalKey())) return static_cast<Causal_*>(p);
        return nullptr;
    }

    bool AdjacentTo(Causal_* other) override
    {
        if (!other || other == static_cast<Causal_*>(this)) return false;
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        Causal_* env = Environment();
        const bool placed =
               other == env                                                 // standing, up
            || other->Environment() == static_cast<Causal_*>(this)          // standing, down
            || (env && other->Environment() == env                          // discovered
                && m_rows.MayInteractWith(other->Order4()));
        // Where there is no gate there is no boundary, and so nothing to cross.
        return placed && skinsBetween(other, /*open*/ false);
    }

    uint64_t FrameHead(uint64_t peer) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        auto it = m_frames.find(peer);
        return it == m_frames.end() ? 0 : it->second.size();
    }

    uint64_t FrameChain(uint64_t peer) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        auto it = m_chains.find(peer);
        return it == m_chains.end() ? 0 : it->second;
    }

    bool FrameLine(uint64_t peer, uint64_t seq, ETCS::Buffer& out) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        auto it = m_frames.find(peer);
        if (it == m_frames.end() || seq >= it->second.size()) return false;
        out = it->second[seq];
        return true;
    }

    uint64_t WitnessHead(uint64_t a, uint64_t b) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        auto it = m_witness.find(pairKey(a, b));
        return it == m_witness.end() ? 0 : it->second.size();
    }

    bool WitnessLine(uint64_t a, uint64_t b, uint64_t seq, ETCS::Buffer& out) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        auto it = m_witness.find(pairKey(a, b));
        if (it == m_witness.end() || seq >= it->second.size()) return false;
        out = it->second[seq];
        return true;
    }

    // The topmost Causal entity's mutex. Recursive because a crossing holds it
    // while calling into the peer, which takes it again.
    ::std::recursive_mutex& TreeMutex() override
    {
        Causal_* top = nullptr;
        for (ETCS::Entity* n = self()->getParent(); n; n = n->getParent())
            if (void* p = n->getInterfacePointer(causalKey())) top = static_cast<Causal_*>(p);
        return top ? top->TreeMutex() : m_tree_mu;
    }

    void AbsorbUnder(const OrderVector& crossing) override { m_rows.Absorb(crossing); }

    void FrameUnder(uint64_t peer, const ETCS::Buffer& line) override
    {
        m_frames[peer].push_back(line);
        uint64_t& c = m_chains[peer];
        c = fixed_mix(fixed_mix(c, static_cast<int64_t>(m_frames[peer].size())),
                      static_cast<int64_t>(lineDigest(line)));
        fold(peer, line);
    }

    void WitnessUnder(uint64_t a, uint64_t b, const ETCS::Buffer& line) override
    {
        const auto k = pairKey(a, b);
        m_witness[k].push_back(line);
        fold(k.first ^ (k.second * 0x9e3779b97f4a7c15ull), line);
    }

    static const ETCS::Buffer& causalKey() { static const ETCS::Buffer k("Causal"); return k; }
    static const ETCS::Buffer& gateKey()   { static const ETCS::Buffer k("Gate");   return k; }

    static Gate_* gateOf(Causal_* c)
    {
        void* p = c ? c->getInterfacePointer(gateKey()) : nullptr;
        return static_cast<Gate_*>(p);
    }

    // Asked, not composed: a body that has let go of what it holds has a skin
    // that will not open again, whatever its Gate says. The skin's one-way
    // stages run open -> halted -> stopped -> released -> deleted; Halt is the
    // Gate's own Close (ThreadedBase), Release is this, Delete takes the body.
    static const ETCS::Buffer& lifecycleKey() { static const ETCS::Buffer k("Lifecycle"); return k; }
    static bool releasedSkin(Causal_* c)
    {
        void* p = c ? c->getInterfacePointer(lifecycleKey()) : nullptr;
        return p && static_cast<ETCS::IWireLifecycle*>(p)->Released();
    }

    // The skins a crossing between this and `other` passes: whichever party
    // is enclosed by the other (a member, up or down), or both members when
    // they are siblings. The container that encloses both is not crossed.
    // With open false, only that every skin is a Gate; with open true, that
    // every one is open now and none belongs to a released body; with a line,
    // also that every skin accepts this crossing (Gate_::Accepts).
    bool skinsBetween(Causal_* other, bool open, const ETCS::Buffer* line = nullptr)
    {
        Causal_* me = static_cast<Causal_*>(this);
        Causal_* skins[2] = { nullptr, nullptr };
        if (other == Environment())             skins[0] = me;
        else if (other->Environment() == me)    skins[0] = other;
        else                                    { skins[0] = me; skins[1] = other; }
        for (Causal_* c : skins)
        {
            if (!c) continue;
            Gate_* g = gateOf(c);
            if (!g || (open && (!g->IsOpen() || releasedSkin(c)))) return false;
            if (open && line)
            {
                ETCS::Buffer io = *line;   // the skin's key for it is not this crossing's business
                if (!g->Accepts(io)) return false;
            }
        }
        return true;
    }

protected:
    // A write to this body's value surface that is not a crossing (a pose, a
    // lens, a line about itself): marks its own watchers, climbs nowhere.
    void markValue() { valueChanged(static_cast<Causal_*>(this)); }

    // For a concrete type placing itself before any crossing: the one write to
    // the rows that is not a crossing or an impulse. Its RID goes in row 0.
    void PlaceUnder(Fixed px, Fixed py, Fixed pz)
    {
        m_rows.rid = self()->getRID();
        m_rows.PlaceAt(px, py, pz);
    }

    // The same placement with the facing: row 0's point and row 3's spinor
    // from `pose`, nothing else. The order, the reach and the ledger stay as
    // they are, because placing a body moves no energy -- it is where the body
    // is seen to stand, not a crossing.
    void PoseUnder(const OrderVector& pose)
    {
        m_rows.rid = self()->getRID();
        m_rows.PlaceAt(pose.x, pose.y, pose.z);
        m_rows.qx = pose.qx; m_rows.qy = pose.qy; m_rows.qz = pose.qz; m_rows.qw = pose.qw;
    }

private:
    Derived* self() { return static_cast<Derived*>(this); }

    /*
     * A VALUE CHANGE STAYS AT THE BODY. Rows, clock and records are the value
     * surface (Causal.h, CausalHash), so a write to them marks this body's own
     * observer edges and climbs nowhere: one hop, MarkObservedLocal. Only a
     * state change (a body entering or leaving, a tag) climbs, and the tag
     * machinery makes those marks itself (Entity::markStateChange). So a pull
     * descends only where the state surface moved; a value that shifted under
     * an unmarked child is read by whoever asks that RID, and by nobody else.
     *
     * Was Entity::markStateChange, which climbed to every Observable ancestor
     * on every impulse and crossing -- every value change pushed up the state
     * surface. A container that wants its members' values now holds its own
     * Observe edge on them.
     */
    static void valueChanged(Causal_* c)
    {
        if (!c) return;
        if (void* p = c->getInterfacePointer(ETCS::Buffer("Observable")))
            static_cast<ETCS::IWireObservable*>(p)->MarkObservedLocal(c->getRID());
    }
    void changed() { valueChanged(static_cast<Causal_*>(this)); }

    static ::std::pair<uint64_t, uint64_t> pairKey(uint64_t a, uint64_t b)
    { return a < b ? ::std::make_pair(a, b) : ::std::make_pair(b, a); }

    static uint64_t lineDigest(const ETCS::Buffer& line)
    {
        uint64_t d = 14695981039346656037ull;
        for (size_t i = 0; i < line.written; ++i) { d ^= static_cast<unsigned char>(line.buf[i]); d *= 1099511628211ull; }
        return d;
    }

    void fold(uint64_t key, const ETCS::Buffer& line)
    {
        const uint64_t d = lineDigest(line);
        m_story = fixed_mix(fixed_mix(m_story, static_cast<int64_t>(key)), static_cast<int64_t>(d));
    }

    OrderVector m_rows{};
    uint64_t    m_ticks = 0;
    uint64_t    m_story = 0;
    ::std::map<uint64_t, ::std::vector<ETCS::Buffer>> m_frames;
    ::std::map<uint64_t, uint64_t> m_chains;   // per frame: the chain over its lines
    ::std::map<::std::pair<uint64_t, uint64_t>, ::std::vector<ETCS::Buffer>> m_witness;
    ::std::recursive_mutex m_tree_mu;
};

#endif // BASE_CAUSAL_H__
