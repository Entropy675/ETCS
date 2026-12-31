#ifndef BASE_AGENT_H__
#define BASE_AGENT_H__
#include "Agent.h"
#include "ViewBase.h"

#include <cstring>
#include <mutex>
#include <vector>

// An Agent IS A VIEW from a position in the spacetime wave of the self, and
// through ViewBase it is Observable, Causal and Orderable, each reached once. Its subject
// is itself by default. The active edge of that wave -- the head of the self
// frame -- is where the self-interactions occur. The self frame is Causal's
// own frame keyed by this agent's RID, and a crossing with itself is the only
// thing that writes it. It holds the count and chain of the agent's thoughts;
// their words are kept here.
ETCS_SUPERTYPE_BASE(Agent), public ViewBase<Derived>
{
    ETCS_MAKE_INSTANCE(Agent)

    // WHERE AN AGENT STANDS is how far along its own crossings it is, so the
    // family states the order once and a leaf owes none: the count of
    // crossings, thoughts among them, is the only account of time there is.
    // Each tick moves the key, so each says Reorder. It orders agents by
    // their own histories -- who has crossed more, not who came first; an
    // order that holds between agents is their shared environment's witness
    // lines. Ties fall to the RID, which is deterministic.
    bool operator<(const Derived& o) const
    {
        const uint64_t a = this->CausalTicks(), b = o.CausalTicks();
        return a != b ? a < b : this->getRID() < o.getRID();
    }

    // To itself, a thought; to anything else, Causal's own crossing.
    bool Cross(Causal_* to, Fixed heat, Fixed ordered, const ETCS::Buffer& line) override
    {
        if (to == static_cast<Causal_*>(this)) return Think(line);
        if (!CausalBase<Derived>::Cross(to, heat, ordered, line)) return false;
        this->Reorder();
        return true;
    }

    // One tick apart from itself, always (Agent.h).
    bool AdjacentTo(Causal_* other) override
    { return other == static_cast<Causal_*>(this) || CausalBase<Derived>::AdjacentTo(other); }

    bool Think(const ETCS::Buffer& line) override
    { return crossSelf(static_cast<Derived*>(this)->getRID(), line); }

    bool Model(uint64_t peer, const ETCS::Buffer& line) override
    {
        if (!peer || peer == static_cast<Derived*>(this)->getRID()) return false;   // its own is Think
        return crossSelf(peer, line);
    }

    bool Next(uint64_t about, uint64_t& seq, ETCS::Buffer& out) override
    {
        ::std::lock_guard<::std::recursive_mutex> lk(this->TreeMutex());
        for (; seq < m_thoughts.size(); ++seq)
        {
            const ETCS::Buffer& raw = m_thoughts[seq];
            uint64_t a = 0;
            if (raw.written < sizeof a) continue;
            ::std::memcpy(&a, raw.buf, sizeof a);
            if (a != about) continue;
            out.clear();
            out.writeRaw(raw.buf + sizeof a, raw.written - sizeof a);
            ++seq;
            return true;
        }
        return false;
    }

private:
    // Every thought passes here: paid for, one tick, one line in the self
    // frame, its words kept.
    bool crossSelf(uint64_t about, const ETCS::Buffer& line)
    {
        if (!line.written) return false;
        ETCS::Buffer tagged;
        if (!tagged.writeRaw(&about, sizeof about) || !tagged.writeRaw(line.buf, line.written)) return false;
        Causal_* env = nullptr;
        {
            ::std::lock_guard<::std::recursive_mutex> lk(this->TreeMutex());
            if (!this->CrossSelfUnder(tagged, env)) return false;
            m_thoughts.push_back(tagged);
        }
        this->markCrossing(nullptr, env);
        this->Reorder();
        return true;
    }

    // Every thought, in order: the RID it is about, then the words.
    ::std::vector<ETCS::Buffer> m_thoughts;
};

#endif // BASE_AGENT_H__
