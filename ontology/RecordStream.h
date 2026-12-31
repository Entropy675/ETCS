#ifndef RECORD_STREAM_H__
#define RECORD_STREAM_H__

#include "../core_defs.h"
#include "Environmental.h"
#include "Record.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

/*
 * A RUN ON A STREAM: what entered a tree as it lands, and a Record of the tree
 * now and then. The shape is here because its two ends are types of different
 * providers and neither names the other: one says a run (a Shell), one keeps it
 * and says it back (a database).
 *
 * The same messages go both ways, in this order:
 *
 *     Start    run, places, own, top, its         which run, and how far it is.
 *              type, when                         own: go on from there as a run
 *                                                 of its own
 *     Script   path, body                         one per script it began with
 *     Record   place, chain, state, data,         a Record's hashes. When its
 *              whole, how many values             values follow, so many Value
 *                                                 or Again come right after
 *     Value    rid, type, tag hash, name, bytes,  lost: what names the bytes, when
 *              lost                               no store that is open has them
 *     Again    rid, type, tag hash, name, n       the bytes of value n of the
 *                                                 Record before this one
 *     Input    place, rid, bytes, loose: hash,    loose: what lies beside it, by
 *              store, bytes; let go, chain,       name, and the bytes if a store
 *              action                             that is open has them. Let go:
 *                                                 the place of the one whose loose
 *                                                 part goes, plus one, or 0.
 *                                                 Chain: the tree's, with it.
 *                                                 Action: of one that is a call
 *     End                                         nothing was cut off
 *
 * `top` is a RID, which the start script gives again. The others are local ones
 * (Environmental.h).
 *
 * A message is as long as it is: it goes out in as many frames as it takes. The
 * first carries which message, whether more follow that belong with it, and its
 * length. Whoever keeps a run keeps what belongs together or none of it, and
 * says how far it is to the tree itself (RunKept): the stream goes one way.
 */
namespace ETCS
{
enum class RunSays : uint8_t { Start = 1, Script, Record, Value, Again, Input, End };

// A message's fields, one after another. Reading past the end reads nothing
// and says so (ok).
class RunWords
{
public:
    RunWords& operator<<(uint64_t v) { return put(&v, sizeof v); }
    RunWords& operator<<(const ::std::string& s) { return bytes(s.data(), s.size()); }
    RunWords& operator<<(const Buffer& b) { return bytes(b.buf, b.written); }
    RunWords& operator<<(const ::std::vector<char>& v) { return bytes(v.data(), v.size()); }

    RunWords& operator>>(uint64_t& v) { return get(&v, sizeof v); }
    RunWords& operator>>(::std::string& s)
    { const uint64_t n = length(); s.assign(m_all.data() + m_at, n); m_at += n; return *this; }
    RunWords& operator>>(::std::vector<char>& v)
    { const uint64_t n = length(); v.assign(m_all.begin() + m_at, m_all.begin() + m_at + n); m_at += n; return *this; }
    RunWords& operator>>(Buffer& b)
    {
        const uint64_t n = length();
        b.clear();
        m_ok = m_ok && n <= Buffer::bufsize;
        if (m_ok) b.writeRaw(m_all.data() + m_at, n);
        m_at += n;
        return *this;
    }

    bool ok() const { return m_ok; }
    const ::std::vector<char>& all() const { return m_all; }
    void take(::std::vector<char>&& all) { m_all = ::std::move(all); m_at = 0; m_ok = true; }

private:
    RunWords& put(const void* p, size_t n)
    { const char* c = static_cast<const char*>(p); m_all.insert(m_all.end(), c, c + n); return *this; }
    RunWords& bytes(const char* p, size_t n) { *this << static_cast<uint64_t>(n); return put(p, n); }
    RunWords& get(void* p, size_t n)
    {
        m_ok = m_ok && n <= m_all.size() - m_at;
        if (m_ok) { ::std::memcpy(p, m_all.data() + m_at, n); m_at += n; }
        return *this;
    }
    uint64_t length()
    {
        uint64_t n = 0;
        *this >> n;
        m_ok = m_ok && n <= m_all.size() - m_at;
        return m_ok ? n : 0;
    }

    ::std::vector<char> m_all;
    size_t              m_at = 0;
    bool                m_ok = true;
};

// `more`: another message follows that belongs with this one.
template <typename Stream>
inline bool etcs_run_say(Stream& stream, RunSays what, const RunWords& words, bool more)
{
    const ::std::vector<char>& all = words.all();
    const uint8_t  head[2] = { static_cast<uint8_t>(what), static_cast<uint8_t>(more) };
    const uint64_t size    = all.size();
    Buffer frame;
    frame.writeRaw(head, sizeof head);
    frame.writeRaw(&size, sizeof size);
    for (size_t at = 0; ; )
    {
        const size_t n = ::std::min(all.size() - at, Buffer::bufsize - frame.written);
        frame.writeRaw(all.data() + at, n);
        at += n;
        if (!stream.writeRaw(frame)) return false;
        if (at == all.size()) return true;
        frame.reset();
    }
}

// False at the end of the stream, and for a message that was cut off by it.
template <typename Stream>
inline bool etcs_run_hear(Stream& stream, RunSays& what, RunWords& words, bool& more)
{
    Buffer   frame;
    uint8_t  head[2] = { 0, 0 };
    uint64_t size    = 0;
    if (!stream.readRaw(frame) || !frame.readRaw(head, sizeof head) || !frame.readRaw(&size, sizeof size)) return false;
    what = static_cast<RunSays>(head[0]);
    more = head[1] != 0;
    ::std::vector<char> all(frame.buf + frame.read_offset, frame.buf + frame.written);
    while (all.size() < size)
    {
        if (!stream.readRaw(frame)) return false;
        all.insert(all.end(), frame.buf, frame.buf + frame.written);
    }
    if (all.size() != size) return false;
    words.take(::std::move(all));
    return true;
}

// A Record's hashes, and how many values come after them.
struct RunRecord
{
    uint64_t place = 0, chain = 0, state_hash = 0, data_hash = 0, whole = 0, values = 0;

    RunWords said() const { RunWords w; w << place << chain << state_hash << data_hash << whole << values; return w; }
    bool heard(RunWords& w)
    { w >> place >> chain >> state_hash >> data_hash >> whole >> values; return w.ok(); }
};

/*
 * WHOEVER STORES A RUN STANDS ON THE TREE IT COMES FROM, from its Start to the
 * end of the body that stores it, and says after each group that is in the
 * store how far that is. Each of these is a crossing, and so is leaving,
 * however it comes about: the stream is over, the store refused, or the body
 * was ended.
 *
 * It stands on nothing when the tree is not in this runtime, or when the run is
 * of a part of a tree: the places are the whole tree's, and it stores some.
 */
class RunKept
{
public:
    RunKept() = default;
    ~RunKept() { if (m_on) at([](EnteredOrder& o) { o.Leave(); }); }
    RunKept(const RunKept&)            = delete;
    RunKept& operator=(const RunKept&) = delete;

    // `places`: how far the run is that it goes on with.
    void Stand(RID top, uint64_t places)
    {
        if (m_on) return;
        m_top = top;
        at([&](EnteredOrder& o) { o.Stand(); o.Stored(places); m_on = true; });
    }
    // The inputs before place `places` are in the store.
    void Stored(uint64_t places)
    {
        if (m_on) at([places](EnteredOrder& o) { o.Stored(places); });
    }

private:
    template <typename Fn>
    void at(Fn&& tell)
    {
        {
            LifetimeHold    held = etcs_hold_rid_anywhere(&getLoader(), m_top);
            Environmental_* v    = held ? etcs_environmental_of(held.get()) : nullptr;
            if (!v) return;
            for (Entity* n = held.get()->getParent(); n; n = n->getParent())
                if (etcs_environmental_of(n)) return;
            EnteredOrder& order = v->TreeOrder();
            ::std::lock_guard<::std::recursive_mutex> lk(order.mu);
            tell(order);
        }
        Cross();
    }

    RID  m_top = 0;
    bool m_on  = false;
};
} // namespace ETCS

#endif // RECORD_STREAM_H__
