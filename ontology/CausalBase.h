#ifndef BASE_CAUSAL_H__
#define BASE_CAUSAL_H__
#include "Causal.h"
#include "Gate.h"
#include "Record.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

/*
 * CausalBase: the accounting of crossings, and nothing about what decides one.
 *
 * Rows on their own move both ways (Impulse, PoseUnder). What makes a crossing
 * history -- the tick, the frames, the witness -- is passing a Gate: every
 * party's skin (a Gate claimed on the same type) that encloses one side and
 * not the other must be open, or nothing leaves. An Agent's crossing with
 * itself is the one with no skin in its way (AgentBase.h).
 *
 * The family's whole state is here: the rows, the clock, and the accounts. A
 * concrete type adds physics by calling Impulse and Cross; it never writes the
 * rows or the accounts any other way, so the ledger and the accounts cannot
 * drift apart (both are written in the one place a crossing happens).
 *
 * An account only grows: a head and a chain, folded from each line as it
 * passes. The line itself is not kept (Causal.h).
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
        Causal_* env = nullptr;
        {
            ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
            // Adjacency is read under the tree's lock: a member can leave its
            // container or move out of reach, and the answer must hold for the
            // whole crossing.
            if (!AdjacentTo(to)) return false;
            // The arrow is at the gate: each skin between the two is asked
            // before anything leaves, so a closed one refuses a whole crossing.
            if (!skinsBetween(to, /*open*/ true, &line)) return false;

            // Siblings have a shared environment, and it witnesses the pair.
            // Across a standing edge the container is itself a party; its
            // frame of the member is the account.
            env = Environment();
            if (env && env != to->Environment()) env = nullptr;

            // Worked out on copies first: each account is paid for by whoever
            // keeps it, and one that cannot be paid for refuses the crossing
            // whole. The rows make the crossing: each part is capped at what
            // this entity holds once its own line is paid for, so what lands
            // is exactly what left. The receiver can pay with what lands.
            const uint64_t me = self()->getRID(), them = to->getRID();
            OrderVector from = m_rows, into = to->Order4();
            if (!from.Keep(emitBits(FrameHead(them)))) return false;
            const OrderVector h = from.EmitEvent(heat, Fixed::One());
            const OrderVector k = from.CrossOut(ordered, Fixed::One());
            if (!h.energy.IsPositive() && !k.energy.IsPositive()) return false;
            into.Absorb(h);
            into.Absorb(k);
            if (!into.Keep(frameBits(to->FrameHead(me)))) return false;
            if (!canWitness(env, me, them)) return false;

            m_rows = from;
            ++m_ticks;
            writeFrame(them, line);
            to->AbsorbUnder(h);
            to->AbsorbUnder(k);
            to->FrameUnder(me, line);
            if (env) env->WitnessUnder(me, them, line);
        }
        markCrossing(to, env);
        return true;
    }

    // One number, read without the tree's lock: finding that lock walks the
    // parents, and an order made of clocks (AgentBase.h) is read by a parent
    // that is holding its own list. Whoever needs the clock and the rows of
    // one moment holds TreeMutex() for both.
    uint64_t CausalTicks() const override { return m_ticks.load(::std::memory_order_relaxed); }

    // Rows, clock, and the digest of every line that passed here (Causal.h:
    // values only; the members are the state surface's). The digest is folded
    // as the line passes, in the same call that adds to the account, so this
    // costs the same however long the history: nothing here needs a cache.
    uint64_t CausalHash() override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        uint64_t h = fixed_mix(m_rows.Hash(), static_cast<int64_t>(CausalTicks()));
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
        return it == m_frames.end() ? 0 : it->second.head;
    }

    uint64_t FrameChain(uint64_t peer) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        auto it = m_frames.find(peer);
        return it == m_frames.end() ? 0 : it->second.chain;
    }

    uint64_t WitnessHead(uint64_t a, uint64_t b) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        auto it = m_witness.find(pairKey(a, b));
        return it == m_witness.end() ? 0 : it->second.head;
    }

    uint64_t WitnessChain(uint64_t a, uint64_t b) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        auto it = m_witness.find(pairKey(a, b));
        return it == m_witness.end() ? 0 : it->second.chain;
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
        if (m_rows.Keep(frameBits(FrameHead(peer)))) writeFrame(peer, line);
    }

    void WitnessUnder(uint64_t a, uint64_t b, const ETCS::Buffer& line) override
    {
        if (!m_rows.Keep(witnessBits(WitnessHead(a, b)))) return;
        const auto k = pairKey(a, b);
        const uint64_t d = lineDigest(line);
        m_witness[k].add(d);
        fold(k.first ^ (k.second * 0x9e3779b97f4a7c15ull), d);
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
    // stages run open -> closed -> released -> deleted; Close is the Gate's
    // own, Release is this, Delete takes the body.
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

    // The rows, the clock and the accounts, as a Record holds them (Record.h).
    void CausalValues(ETCS::Values& v)
    {
        ::std::lock_guard<::std::recursive_mutex> lk(TreeMutex());
        static_assert(sizeof(OrderVector) % sizeof(int64_t) == 0 && ::std::has_unique_object_representations_v<OrderVector>,
                      "every byte of the rows is a row's");
        int64_t rows[sizeof(OrderVector) / sizeof(int64_t)];
        ::std::memcpy(rows, &m_rows, sizeof rows);
        ::std::vector<uint64_t> frames, witness;
        for (const auto& [peer, a] : m_frames)
            frames.insert(frames.end(), { peer, a.head, a.chain });
        for (const auto& [pair, a] : m_witness)
            witness.insert(witness.end(), { pair.first, pair.second, a.head, a.chain });
        uint64_t ticks = CausalTicks();
        v("rows", rows)("ticks", ticks)("story", m_story)("frames", frames)("witness", witness);
        if (!v.taking()) return;
        ::std::memcpy(static_cast<void*>(&m_rows), rows, sizeof rows);
        m_ticks = ticks;
        m_frames.clear();
        for (size_t i = 0; i + 2 < frames.size(); i += 3)
            m_frames[frames[i]] = Account{ frames[i + 1], frames[i + 2] };
        m_witness.clear();
        for (size_t i = 0; i + 3 < witness.size(); i += 4)
            m_witness[{ witness[i], witness[i + 1] }] = Account{ witness[i + 2], witness[i + 3] };
    }

protected:
    // A write to this body's value surface that is not a crossing (a pose, a
    // lens): marks its own watchers, climbs nowhere.
    void markValue() { changed(); }

    // The account of a crossing with itself: the line's bits, the tick's and
    // the frame's paid for in motion (OrderVector::Keep), one tick, one line in
    // the one frame both sides share, and the witness of the environment, left
    // in `env` for markCrossing. False when either has not the motion, and then none of
    // it happened. Only AgentBase calls this, holding the tree's lock; Cross
    // above refuses the same body on both sides.
    bool CrossSelfUnder(const ETCS::Buffer& line, Causal_*& env)
    {
        const uint64_t me = self()->getRID();
        env = Environment();
        if (!canWitness(env, me, me)) return false;
        if (!m_rows.Keep(uint64_t(line.written) * 8 + emitBits(FrameHead(me)))) return false;
        ++m_ticks;
        writeFrame(me, line);
        if (env) env->WitnessUnder(me, me, line);
        return true;
    }

    // Whoever watches a body that a crossing changed is told, with the emitter
    // named, since it is the cause on the others as on itself. `to` is null for
    // a crossing with itself, `env` where there was no witness.
    void markCrossing(Causal_* to, Causal_* env)
    {
        const uint64_t cause = self()->getRID();
        valueChanged(self(), cause);
        valueChanged(to, cause);
        valueChanged(env, cause);
    }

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
     * A VALUE CHANGE STAYS AT THE BODY. Rows, clock and accounts are the value
     * surface (Causal.h, CausalHash), so a write to them marks this body's own
     * observer edges and climbs nowhere: one hop, MarkObservedLocal. Only a
     * state change (a body entering or leaving, a tag) climbs, and the tag
     * machinery makes those marks itself (Entity::markStateChange). So a pull
     * descends only where the state surface moved; a value that shifted under
     * an unmarked child is read by whoever asks that RID, and by nobody else.
     *
     * A container that wants its members' values holds its own Observe edge
     * on them.
     *
     * THE MARK NAMES ITS CAUSE, the RID whose crossing it was, so it is news to
     * every edge but that one's, and to the body's own edge on itself when
     * somebody else moved its rows. A body with no edges of its own (it does
     * not claim Observable) hands the mark to the nearest one above that has
     * them, for the same one hop: a claim forgotten blurs the news and does
     * not lose it (Observable.h).
     */
    static void valueChanged(ETCS::Entity* body, uint64_t cause)
    {
        for (ETCS::Entity* n = body; n; n = n->getParent())
            if (void* p = n->getInterfacePointer(ETCS::Buffer("Observable")))
            { static_cast<ETCS::IWireObservable*>(p)->MarkObservedLocal(cause); return; }
    }
    void changed() { valueChanged(self(), self()->getRID()); }

    static ::std::pair<uint64_t, uint64_t> pairKey(uint64_t a, uint64_t b)
    { return a < b ? ::std::make_pair(a, b) : ::std::make_pair(b, a); }

    // What one line writes over for whoever keeps the account, in bits: its
    // head, its chain and the digest of every line. The first line also says
    // whose account it is. The emitter writes over its clock beside that.
    static constexpr uint64_t WORD = 64;
    static constexpr uint64_t frameBits(uint64_t head)   { return (head ? 3 : 4) * WORD; }
    static constexpr uint64_t witnessBits(uint64_t head) { return (head ? 3 : 5) * WORD; }
    static constexpr uint64_t emitBits(uint64_t head)    { return WORD + frameBits(head); }

    // Whether `env` has the motion for one more line of its witness of a and b.
    // With no environment there is nobody to ask.
    static bool canWitness(Causal_* env, uint64_t a, uint64_t b)
    {
        if (!env) return true;
        OrderVector around = env->Order4();
        return around.Keep(witnessBits(env->WitnessHead(a, b)));
    }

    // One line into the frame of `peer`, already paid for.
    void writeFrame(uint64_t peer, const ETCS::Buffer& line)
    {
        const uint64_t d = lineDigest(line);
        m_frames[peer].add(d);
        fold(peer, d);
    }

    static uint64_t lineDigest(const ETCS::Buffer& line)
    {
        uint64_t d = 14695981039346656037ull;
        for (size_t i = 0; i < line.written; ++i) { d ^= static_cast<unsigned char>(line.buf[i]); d *= 1099511628211ull; }
        return d;
    }

    void fold(uint64_t key, uint64_t digest)
    {
        m_story = fixed_mix(fixed_mix(m_story, static_cast<int64_t>(key)), static_cast<int64_t>(digest));
    }

    // One account of crossings: how many lines passed, and the chain over
    // them in order.
    struct Account
    {
        uint64_t head  = 0;
        uint64_t chain = 0;
        void add(uint64_t digest)
        {
            ++head;
            chain = fixed_mix(fixed_mix(chain, static_cast<int64_t>(head)), static_cast<int64_t>(digest));
        }
    };

    OrderVector m_rows{};
    ::std::atomic<uint64_t> m_ticks{0};   // written under the tree's lock
    uint64_t    m_story = 0;
    ::std::map<uint64_t, Account> m_frames;                              // by peer
    ::std::map<::std::pair<uint64_t, uint64_t>, Account> m_witness;      // by pair of members
    ::std::recursive_mutex m_tree_mu;
};

#endif // BASE_CAUSAL_H__
