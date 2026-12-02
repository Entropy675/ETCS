#ifndef BASE_TRACE_H__
#define BASE_TRACE_H__
#include "Trace.h"
#include "Present.h"
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

/*
 * THE TRACE LIVES HERE: the lines kept, who this copy is and whose trace it
 * follows, the seats open into an authority, a mirror's outbox, and the
 * generation a stream is checked against. The leaf says only what a line
 * does, what "as made" is, and what its hash covers.
 *
 * ONE LOCK, AND IT IS THIS ONE. A leaf's lines change what its frame edge
 * reads, so the leaf's state and the trace's are under one mutex (m_mu):
 * every *Locked call here and in Lockstep expects it held, and every
 * Concrete is called with it held. Present's lock (beside) is taken before
 * it, never under it.
 *
 *   ApplyConcrete    one line, as its author; false refuses it (and an
 *                    authority keeps no line it refused)
 *   RestartConcrete  everything as made: what a session begins from
 *   HashConcrete     the traced state's hash (not what is drawn)
 *   OpeningConcrete  the line a seat opens with, taken as that seat
 *                    (default: none); the authority's own seat too
 *   LeavingConcrete  the line a seat's stream ending is taken as, as that
 *                    seat (default: none)
 *   EndedConcrete    the authority's trace ended under a mirror: it said
 *                    so (`end`, the last message of a trace it ended)
 *   LostConcrete     the stream a mirror followed went without `end` --
 *                    a link lost, not a trace ended; the pair is opened
 *                    again if the link heals (IWireRemote::RemoteResume)
 *   BackConcrete     a mirror that lost its stream follows again
 *   ReadyConcrete    whether lines may be applied yet (default: always);
 *                    a mirror's lines wait until it is, and readyLocked
 *                    applies them once it says so
 *   ResyncedConcrete a mirror that differed at `at` is the authority again,
 *                    its trace replayed (default: nothing)
 *   DiffersConcrete  a mirror is not the authority at `at` even replayed, said once
 *
 * A SEAT IS AN IDENTITY (Trace.h): its key's fingerprint over a link, its
 * label from this runtime. Each stream that sits holds a TOKEN; only the
 * newest stream of a seat is heard, and only its ending is the seat's. A
 * name that is the authority's own is never a seat.
 */
ETCS_SUPERTYPE_BASE(Trace)
{
    ETCS_MAKE_INSTANCE(Trace)

    virtual bool        ApplyConcrete(const std::string& author, const std::string& line) = 0;
    virtual void        RestartConcrete() = 0;
    virtual std::string HashConcrete() = 0;
    virtual std::string OpeningConcrete() { return std::string(); }
    virtual std::string LeavingConcrete() { return std::string(); }
    virtual void        EndedConcrete() {}
    virtual void        LostConcrete() {}
    virtual void        BackConcrete() {}
    virtual void        DiffersConcrete(uint64_t at, const std::string& mine, const std::string& theirs) { (void)at; (void)mine; (void)theirs; }
    virtual bool        ReadyConcrete() { return true; }
    virtual void        ResyncedConcrete(uint64_t at) { (void)at; }

    // ── sessions ───────────────────────────────────────────────────────
    // Alone: the authority of a trace nobody follows, so none is kept.
    void Practice(const std::string& name)
    {
        uint64_t was = 0;
        {
            std::lock_guard<std::mutex> g(m_mu);
            was = m_gen;
            beginLocked(name, name, true, false);
        }
        awaitEnd(was);
    }
    // The authority of a trace others may follow and sit in.
    bool Host(const std::string& name)
    {
        if (name.empty()) return false;
        uint64_t was = 0;
        {
            std::lock_guard<std::mutex> g(m_mu);
            was = m_gen;
            beginLocked(name, name, true, true);
        }
        awaitEnd(was);
        return true;
    }
    // A mirror of `owner`'s trace, from its first line; this copy's seat
    // is named `name` by its stream's first message.
    bool Join(const std::string& name, const std::string& owner)
    {
        if (name.empty() || owner.empty() || name == owner || name.find(' ') != std::string::npos) return false;
        uint64_t was = 0;
        {
            std::lock_guard<std::mutex> g(m_mu);
            was = m_gen;
            beginLocked(name, owner, false, true);
            std::random_device rd;
            char n[17];
            std::snprintf(n, sizeof n, "%08x%08x", rd(), rd());
            m_nonce = n;
            m_seat_line = name + " " + m_nonce;
            m_outbox.push_back(m_seat_line);
        }
        awaitEnd(was);
        return true;
    }
    // A mirror's seat stream opening again (a healed link): its first
    // message is the seat's again, so the authority hears the same key take
    // the same seat (Trace.h). Before anything else still waiting to leave.
    void Resit(uint64_t gen)
    {
        std::lock_guard<std::mutex> g(m_mu);
        if (gen != m_gen || m_authority || !m_seat_sent) return;
        m_seat_sent = false;
        m_outbox.push_front(m_seat_line);
    }
    // The streams producing this trace, by generation. A trace that ends
    // says `end` on each (etcs_trace_produce), and whoever ended it waits
    // for them to have said it (awaitEnd) -- so a host that closes, and then
    // drops its room, has told every mirror its trace ended rather than
    // leaving them to take the room going for a link lost.
    void ProducerIn(uint64_t gen)  { std::lock_guard<std::mutex> g(m_mu); ++m_producing[gen]; }
    void ProducerOut(uint64_t gen)
    {
        std::lock_guard<std::mutex> g(m_mu);
        auto it = m_producing.find(gen);
        if (it != m_producing.end() && --it->second <= 0) m_producing.erase(it);
        m_grew.notify_all();
    }
    // The stream a mirror followed went without the authority saying `end`.
    void Lost(uint64_t gen)
    {
        std::lock_guard<std::mutex> g(m_mu);
        if (gen != m_gen || !m_session || m_authority) return;
        m_lost = true;
        LostConcrete();
    }
    // Out of the session; the state stays where its last line left it.
    void Leave()
    {
        uint64_t was = 0;
        {
            std::lock_guard<std::mutex> g(m_mu);
            was = m_gen;
            nextGenerationLocked();
            m_me.clear(); m_owner.clear(); m_authority = false; m_session = false;
            m_seats.clear(); m_outbox.clear(); m_parked.clear();
            m_seat_line.clear(); m_seat_sent = false; m_lost = false;
        }
        awaitEnd(was);
    }
    // Until every stream producing generation `gen` has said its `end` --
    // they wake at once (m_grew), so this is the time a local pipe takes. A
    // reader that will not take it (a stalled link) is not waited on past a
    // bound: the `end` is a courtesy to the mirrors, and holding the owner
    // on a peer that has stopped reading would hand that peer the owner.
    void awaitEnd(uint64_t gen)
    {
        std::unique_lock<std::mutex> g(m_mu);
        m_grew.wait_for(g, std::chrono::seconds(2), [&] { return m_producing.find(gen) == m_producing.end(); });
    }

    // ── Trace_ ─────────────────────────────────────────────────────────
    bool Follow(uint64_t gen, const std::string& msg) override
    {
        std::lock_guard<std::mutex> g(m_mu);
        if (gen != m_gen) return false;
        if (m_authority) return true;
        if (m_lost) { m_lost = false; BackConcrete(); }
        uint64_t seq = 0; std::string author, line;
        const uint64_t next = m_lines.size() + m_parked.size();
        if (!ParseLine(msg, seq, author, line) || seq < next) return true;
        if (seq > next)
        {
            ETCS_LOG("Trace", "line " << seq << " follows " << next << " -- a gap; this mirror stops here.");
            return false;
        }
        // Not ready (a page still making what the lines are about): it waits.
        if (!m_parked.empty() || !ReadyConcrete()) { m_parked.emplace_back(author, line); return true; }
        followLocked(author, line, true);
        return true;
    }
    bool Lines(uint64_t gen, uint64_t from, std::vector<std::string>& out) override
    {
        std::unique_lock<std::mutex> g(m_mu);
        m_grew.wait_for(g, std::chrono::milliseconds(200), [&] { return gen != m_gen || m_lines.size() > from; });
        if (gen != m_gen) return false;
        for (uint64_t i = from; i < m_lines.size() && out.size() < kLinesAtOnce; ++i) out.push_back(m_lines[i]);
        return true;
    }
    uint64_t Sit(uint64_t gen, const std::string& seat, const std::string& label, const std::string& nonce) override
    {
        std::lock_guard<std::mutex> g(m_mu);
        if (gen != m_gen || !m_authority || seat.empty() || seat == m_me || seat.find(' ') != std::string::npos)
            return 0;
        const std::string shown = label.empty() || label.find(' ') != std::string::npos ? seat : label;
        auto it = m_seats.find(seat);
        const bool back = it != m_seats.end();
        const uint64_t token = ++m_tokens;
        m_seats[seat] = token;
        keepLocked(seat, "seat " + (nonce.empty() ? std::string("-") : nonce) + " " + shown);
        m_labels[seat] = shown;
        if (back) return token;              // its seat again: no second opening
        const std::string open = OpeningConcrete();
        if (!open.empty()) takeLocked(seat, open);
        return token;
    }
    bool Take(uint64_t gen, const std::string& seat, uint64_t token, const std::string& line) override
    {
        std::lock_guard<std::mutex> g(m_mu);
        if (gen != m_gen) return false;
        auto it = m_seats.find(seat);
        if (it != m_seats.end() && it->second == token && !familyLineLocked(line)) takeLocked(seat, line);
        return true;
    }
    void Rise(uint64_t gen, const std::string& seat, uint64_t token) override
    {
        std::lock_guard<std::mutex> g(m_mu);
        auto it = m_seats.find(seat);
        if (gen != m_gen || it == m_seats.end() || it->second != token) return;
        m_seats.erase(it);
        const std::string leaving = LeavingConcrete();
        if (!leaving.empty()) takeLocked(seat, leaving);
    }
    bool NextEmit(uint64_t gen, std::string& out, bool& stale) override
    {
        std::lock_guard<std::mutex> g(m_mu);
        stale = gen != m_gen;
        if (stale || m_outbox.empty()) return false;
        out = std::move(m_outbox.front());
        m_outbox.pop_front();
        if (!m_seat_line.empty() && out == m_seat_line) m_seat_sent = true;
        return true;
    }
    void Ended(uint64_t gen) override
    {
        std::lock_guard<std::mutex> g(m_mu);
        if (gen == m_gen && m_session && !m_authority) EndedConcrete();
    }
    uint64_t    Generation() override { std::lock_guard<std::mutex> g(m_mu); return m_gen; }
    std::string Owner() override      { std::lock_guard<std::mutex> g(m_mu); return m_owner; }
    std::string Snapshot() override   { std::lock_guard<std::mutex> g(m_mu); return std::to_string(m_snap_at) + " " + m_snap_hash; }

    // "<seq> <author> <line>" apart; false for anything else.
    static bool ParseLine(const std::string& msg, uint64_t& seq, std::string& author, std::string& line)
    {
        const size_t a = msg.find(' ');
        const size_t b = a == std::string::npos ? a : msg.find(' ', a + 1);
        if (b == std::string::npos) return false;
        seq = std::strtoull(msg.c_str(), nullptr, 10);
        author = msg.substr(a + 1, b - a - 1);
        line = msg.substr(b + 1);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        return !line.empty() && !author.empty();
    }

protected:
    // A line the family itself writes, which no seat may (Lockstep adds `tick`).
    virtual bool familyLineLocked(const std::string& line) const
    {
        return line.compare(0, 5, "hash ") == 0 || line.compare(0, 5, "seat ") == 0;
    }
    // What a seat calls itself, for people: its label, or the seat itself.
    std::string labelLocked(const std::string& seat) const
    {
        auto it = m_labels.find(seat);
        return it == m_labels.end() ? seat : it->second;
    }
    virtual bool applyLineLocked(const std::string& author, const std::string& line) { return ApplyConcrete(author, line); }
    // Before a line is kept by the authority (Lockstep: the ticks so far go first).
    virtual void beforeKeepLocked(const std::string& line) { (void)line; }
    virtual void restartLocked()
    {
        m_lines.clear();
        m_labels.clear();
        m_snap_at = 0; m_snap_hash = "-"; m_differed = false;
        RestartConcrete();
    }
    void nextGenerationLocked() { ++m_gen; m_grew.notify_all(); }
    // The leaf is ready: the lines that waited for it, applied in order.
    void readyLocked()
    {
        while (!m_parked.empty() && ReadyConcrete())
        {
            std::pair<std::string, std::string> l = std::move(m_parked.front());
            m_parked.pop_front();
            followLocked(l.first, l.second, true);
        }
    }
    // Replaying its own trace to put a mirror right (checkLocked): a leaf's
    // RestartConcrete may keep what is this runtime's alone (keys, the eye).
    bool replayingLocked() const { return m_replaying; }

    // A line applied as `author` and kept: the authority's act.
    bool takeLocked(const std::string& author, const std::string& line)
    {
        beforeKeepLocked(line);
        if (!applyLineLocked(author, line)) return false;
        keepLocked(author, line);
        return true;
    }
    // This copy's own line: taken, by an authority; sent, by a mirror.
    void proposeLocked(const std::string& line)
    {
        if (m_authority) takeLocked(m_me, line);
        else if (m_session) m_outbox.push_back(line);
    }
    // Kept only in a session: alone, nobody could follow it.
    void keepLocked(const std::string& author, const std::string& line)
    {
        if (!m_session) return;
        if (m_authority) beforeKeepLocked(line);
        m_lines.push_back(std::to_string(m_lines.size()) + " " + author + " " + line);
        m_grew.notify_all();
    }
    // Where this copy stands at `at`; an authority says so, as a line.
    void snapLocked(uint64_t at)
    {
        m_snap_at = at;
        m_snap_hash = HashConcrete();
        if (m_authority) keepLocked(m_me, "hash " + std::to_string(at) + " " + m_snap_hash);
    }

    std::mutex  m_mu;
    uint64_t    m_gen = 0;
    std::string m_me, m_owner;       // this copy's name; whose trace it is
    bool        m_authority = false, m_session = false;
    uint64_t    m_snap_at = 0;
    std::string m_snap_hash = "-";
    std::vector<std::string> m_lines;   // the trace: "<seq> <author> <line>", seq the index

private:
    static constexpr size_t kLinesAtOnce = 512;

    void beginLocked(const std::string& me, const std::string& owner, bool authority, bool session)
    {
        nextGenerationLocked();
        m_me.clear(); m_owner.clear(); m_authority = false; m_session = false;
        m_seats.clear(); m_outbox.clear(); m_nonce.clear(); m_parked.clear();
        m_seat_line.clear(); m_seat_sent = false; m_lost = false;
        restartLocked();
        m_me = me; m_owner = owner; m_authority = authority; m_session = session;
        if (!authority) return;
        const std::string open = OpeningConcrete();
        if (!open.empty()) takeLocked(me, open);
    }
    // A mirror at `seat <nonce> <label>`: that seat's label, and -- its nonce
    // being this copy's -- the seat this copy is, as the authority knows it.
    void seatedLocked(const std::string& seat, const std::string& line)
    {
        std::istringstream in(line.substr(5));
        std::string nonce, label;
        in >> nonce >> label;
        m_labels[seat] = label.empty() ? seat : label;
        if (!m_nonce.empty() && nonce == m_nonce) m_me = seat;
    }
    // One of the authority's lines, as a mirror: applied (or checked, or a
    // seat learnt) and kept. `check` false is a replay: a hash is only kept.
    void followLocked(const std::string& author, const std::string& line, bool check)
    {
        if (line.compare(0, 5, "hash ") == 0) { if (check) checkLocked(line); }
        else if (line.compare(0, 5, "seat ") == 0) seatedLocked(author, line);
        else if (!applyLineLocked(author, line))
            ETCS_LOG("Trace", "line " << m_lines.size() << " (" << author << " " << line << ") refused here -- this copy is not " << m_owner << "'s.");
        keepLocked(author, line);
    }
    /*
     * A mirror at the authority's `hash <at> <hash>`: the same lines, so the
     * same hash. One that differs got there some way the lines do not say
     * (a line applied before the leaf was ready for it, a state changed by
     * hand). It has every line, so it PUTS ITSELF RIGHT: everything as
     * made, and its own trace again from the first line -- nothing asked of
     * the authority. If it still differs, the lines do not decide the state
     * (the leaf is not deterministic): that is reported, once, and it stops
     * trying.
     */
    void checkLocked(const std::string& line)
    {
        const size_t sp = line.find(' ', 5);
        if (sp == std::string::npos) return;
        const uint64_t at = std::strtoull(line.c_str() + 5, nullptr, 10);
        const std::string theirs = line.substr(sp + 1);
        m_snap_at = at;
        m_snap_hash = HashConcrete();
        if (m_snap_hash == theirs || m_differed) return;
        replayLocked();
        m_snap_at = at;
        m_snap_hash = HashConcrete();
        if (m_snap_hash == theirs) { ResyncedConcrete(at); return; }
        m_differed = true;
        DiffersConcrete(at, m_snap_hash, theirs);
    }
    void replayLocked()
    {
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<std::string> kept;
        kept.swap(m_lines);
        m_replaying = true;
        restartLocked();
        for (const std::string& msg : kept)
        {
            uint64_t seq = 0; std::string author, line;
            if (ParseLine(msg, seq, author, line)) followLocked(author, line, false);
        }
        m_replaying = false;
        ETCS_LOG("Trace", "replayed " << kept.size() << " lines in "
                 << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms");
    }

    std::condition_variable  m_grew;    // a line kept, or the generation moved
    std::map<std::string, uint64_t>    m_seats;    // each seat's newest stream
    std::map<std::string, std::string> m_labels;   // what each seat calls itself
    uint64_t                 m_tokens = 0;
    std::string              m_nonce;   // a mirror's: how it knows its own seat
    std::deque<std::string>  m_outbox;  // a mirror's: its seat's name first, then its lines
    std::string              m_seat_line;          // a mirror's: its seat's first message, said again on a healed link
    bool                     m_seat_sent = false;  // ...and whether it has left on a stream since
    bool                     m_lost = false;       // a mirror whose followed stream went without `end`
    std::map<uint64_t, int>  m_producing;          // streams producing this trace, by generation (awaitEnd)
    bool                     m_differed = false;
    bool                     m_replaying = false;
    std::deque<std::pair<std::string, std::string>> m_parked;   // a mirror's lines (author, line) waiting for ReadyConcrete
};

/*
 * THE STREAMS. Spelled once here; each verb is the leaf's, since a verb
 * belongs to its type's own module. A stream's edges are presence when the
 * leaf is also Present (ontology/Present.h, beside this family): a seat
 * arrives when it sits and departs when its stream ends, and a mirror's
 * owner is here for as long as the trace it follows.
 */
template <class Leaf>
inline uint64_t etcs_trace_arrive(Leaf& self, const std::string& who)
{
    if constexpr (std::is_base_of<Present_, Leaf>::value) return self.Arrive(who);
    else { (void)self; (void)who; return 0; }
}
template <class Leaf>
inline void etcs_trace_depart(Leaf& self, uint64_t pgen, const std::string& who)
{
    if constexpr (std::is_base_of<Present_, Leaf>::value) self.Depart(pgen, who);
    else { (void)self; (void)pgen; (void)who; }
}

// trace.Trace(<from>) -> ...: this copy's lines from `from`, then each as kept.
// A trace that ends under its stream (another session begun) says `end` last:
// a stream that stops without it was cut, not ended (etcs_trace_follow).
template <class Leaf, class Stream>
inline void etcs_trace_produce(Leaf& self, Stream& stream, ETCS::SignalContext ctx, uint64_t from)
{
    const uint64_t gen = self.Generation();
    struct Producing
    {
        Leaf& s; uint64_t g;
        Producing(Leaf& s_, uint64_t g_) : s(s_), g(g_) { s.ProducerIn(g); }
        ~Producing() { s.ProducerOut(g); }
    } producing(self, gen);
    std::vector<std::string> batch;
    while (!ctx.isInterrupted() && !ctx.isTerminated() && !stream.readerGone())
    {
        batch.clear();
        if (!self.Lines(gen, from, batch)) { stream.writeMessage(std::string("end")); return; }
        for (const auto& l : batch) { if (!stream.writeMessage(l)) return; ++from; }
    }
}
// theirs.Trace(0) -> mine.Follow(): a mirror, for as long as the trace lasts.
// ENDED IS SAID, LOST IS NOT: the authority's `end` ends the trace here; a
// stream that stops without one lost its link, and the mirror waits as it
// was -- the pair is opened again on the healed link and follows from the
// first line again, the lines it has already passed over (Follow).
template <class Leaf, class Stream>
inline void etcs_trace_follow(Leaf& self, Stream& stream, ETCS::SignalContext ctx)
{
    const uint64_t gen = self.Generation();
    const std::string owner = self.Owner();
    const uint64_t pgen = etcs_trace_arrive(self, owner);
    std::string m;
    bool ended = false, cut = true;
    while (!ctx.isInterrupted() && stream.readMessage(m, 1u << 20))
    {
        if (m == "end") { ended = true; cut = false; break; }
        if (!self.Follow(gen, m)) { cut = false; break; }
    }
    etcs_trace_depart(self, pgen, owner);
    if (ended) self.Ended(gen);
    else if (cut && !ctx.isInterrupted()) self.Lost(gen);
}
// mine.Emit() -> theirs.Take(): a mirror's seat, "<label> <nonce>" and then its lines.
template <class Leaf, class Stream>
inline void etcs_trace_emit(Leaf& self, Stream& stream, ETCS::SignalContext ctx)
{
    const uint64_t gen = self.Generation();
    self.Resit(gen);                       // opened again on a healed link: the seat first
    std::string line;
    bool stale = false;
    while (!ctx.isInterrupted() && !ctx.isTerminated() && !stream.readerGone())
    {
        if (!self.NextEmit(gen, line, stale))
        {
            if (stale) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (!stream.writeMessage(line)) break;
    }
}
// ... -> authority.Take(): a seat, from its first message to its stream's
// end. The seat is the key the link proved (SignalContext::peer); a stream
// of this runtime's own is named by its label.
template <class Leaf, class Stream>
inline void etcs_trace_take(Leaf& self, Stream& stream, ETCS::SignalContext ctx)
{
    const uint64_t gen = self.Generation();
    std::string first, line, label, nonce;
    if (!stream.readMessage(first, 256)) return;
    std::istringstream in(first);
    in >> label >> nonce;
    std::string seat = label;
    if (ctx.peer.known()) { char fp[17]; ctx.peer.fingerprint(fp); seat = fp; }
    const uint64_t token = self.Sit(gen, seat, label, nonce);
    if (!token) return;
    const uint64_t pgen = etcs_trace_arrive(self, seat);
    while (!ctx.isInterrupted() && stream.readMessage(line, 1u << 16))
        if (!self.Take(gen, seat, token, line)) break;
    etcs_trace_depart(self, pgen, seat);
    self.Rise(gen, seat, token);
}

#endif // BASE_TRACE_H__
