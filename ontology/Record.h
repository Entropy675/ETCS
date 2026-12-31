#ifndef SUPERTYPE_RECORD_H__
#define SUPERTYPE_RECORD_H__

#include "../core_defs.h"
#include "Environmental.h"
#include "Ephemeral.h"
#include "Observable.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

/*
 * ── RECORD ───────────────────────────────────────────────────────────────
 *
 * WHAT AN ENTITY AND EVERYTHING UNDER IT HOLDS, SAID AS VALUES. A Record is
 * not active: it is the data, and it can be kept, compared and put back.
 *
 * TWO SURFACES, TWO HASHES, ONE WALK. The state surface is which entities
 * there are, of what type, with which tags and flags; its hash is getHash
 * (Observable.h). The data surface is the values behind them; its hash is
 * DataHash. Both walk the same tree in RID order. That a thing HAS a time is
 * state, a tag; what the time is, is data. Both say a member by its local RID
 * (Environmental.h): the same tree gives the same two wherever it is made.
 *
 * EVERY CHILD IS IN. Asking the top is asking the tree: the walk goes to each
 * child by itself, so a type states its own values and never its children's.
 * Three kinds of child state none:
 *
 *   Private            left out, with what is under it, and named nowhere.
 *   Ephemeral, not     has nothing to state: the start script leaves it as it
 *   moved since it     is. One that has moved is a gap, like any other.
 *   was made
 *   any other          a GAP. The Record says who it was.
 *
 * A RECORD WITH A GAP IS NOT WHOLE, and only a whole one can stand in for the
 * inputs before it. The hashes of one with a gap still check a replay, for
 * what they cover.
 *
 * HOW A TYPE STATES ITS VALUES: one list, in ValuesConcrete, each value once
 * under a name:
 *
 *     void ValuesConcrete(ETCS::Values& v) { v("radius", m_radius)("name", m_name); }
 *
 * The one list is what a snapshot copies out, what the hash runs over, what a
 * restore checks before it touches anything, and what it writes back. So no
 * value is copied out and forgotten on the way in, and adding a field to the
 * list is the whole of keeping it.
 *
 * WHAT GOES ON THE LIST is what an input can change: anything the start script
 * says again, or that is made from the other values, stays off. A type of
 * which all of it is one or the other has an empty list, and that is a
 * statement too.
 *
 * WHAT IT CHANGES OUTSIDE ITSELF goes on the list as well (Values::reaches).
 * If that is not in the tree, the Record would miss it, so it is not whole.
 *
 * A RESTORE PUTS BACK VALUES, NOT ENTITIES. The start script makes the
 * entities. If its state hash is not the Record's (an input made one, or moved
 * a tag), the Record does not fit, nothing is touched, and the inputs are
 * replayed from the start instead.
 *
 * REQUIRES OBSERVABLE, DOES NOT REFINE IT. View refines it already, so a
 * second road to ObservableBase would shut every View and Drawable out. A
 * claimant has Observable by its own claim or through View.
 *
 * Constraints and checks: ontology/etcs_ontology_constraint_sets.md §9.
 */
namespace ETCS
{

// Who is in the tree a Record is of: each member's RID and its local one.
struct RecordMembers
{
    ::std::map<RID, RID> local, here;
};

// One entity's value list, being gone through in one of four ways. `rid` is its
// local one.
class Values
{
public:
    // Hash and Say read the entity's values; Say copies them out as well.
    Values(RID rid, const RecordMembers& in) : m_rid(rid), m_in(in) {}
    Values(RID rid, const RecordMembers& in, const Buffer& type, EnvironmentState& into)
        : m_rid(rid), m_in(in), m_type(type), m_into(&into) {}
    // Ask checks that every value on the list is there and fits, and changes
    // nothing; Take writes them.
    Values(RID rid, const RecordMembers& in, const EnvironmentState& from, bool take)
        : m_rid(rid), m_in(in), m_from(&from), m_take(take) {}

    // True while the values are being written back, for a type whose list
    // has something to do besides (drop a cache made from the old ones).
    bool taking() const { return m_take; }

    template <typename T>
    Values& operator()(const char* name, T& v)
    {
        static_assert(is_plain<T>(), "one number, enum, or array of them to a name: a struct can hold "
                                     "padding, whose bytes are nobody's value.");
        return bytes(name, &v, sizeof v);
    }
    template <typename T>
    Values& operator()(const char* name, ::std::atomic<T>& v)
    {
        T now = v.load();
        (*this)(name, now);
        if (m_take) v.store(now);
        return *this;
    }
    Values& operator()(const char* name, ::std::string& v)
    { return run(name, [&] { return ::std::make_pair(v.data(), v.size()); },
                 [&](const char* p, size_t n) { v.assign(p, n); return true; }, 1); }
    template <typename T>
    Values& operator()(const char* name, ::std::vector<T>& v)
    {
        static_assert(is_plain<T>(), "a list of numbers or enums; for a list of structs, each().");
        return run(name,
                   [&] { return ::std::make_pair(reinterpret_cast<const char*>(v.data()), v.size() * sizeof(T)); },
                   [&](const char* p, size_t n) { v.resize(n / sizeof(T)); if (n) ::std::memcpy(v.data(), p, n); return true; },
                   sizeof(T));
    }

    // A list of structs: how many, then each one's own list under
    // "<name>/<index>/".
    template <typename T, typename F>
    Values& each(const char* name, ::std::vector<T>& v, F&& list)
    {
        uint64_t n = v.size();
        (*this)(name, n);
        if (m_missing.written) return *this;
        if (m_from && !m_take) ::std::memcpy(&n, find(m_prefix + name)->value.data(), sizeof n);
        ::std::vector<T> asked;
        if (m_from && !m_take) asked.resize(n);
        if (m_take) v.resize(n);
        ::std::vector<T>& at = (m_from && !m_take) ? asked : v;
        const ::std::string outer = m_prefix;
        for (size_t i = 0; i < at.size(); ++i)
        {
            m_prefix = outer + name + "/" + ::std::to_string(i) + "/";
            list(*this, at[i]);
        }
        m_prefix = outer;
        return *this;
    }

    // A value that is copied out and put back but is not in the hash: it is not
    // this tree's alone.
    template <typename T>
    Values& aside(const char* name, T& v)
    {
        m_aside = true;
        (*this)(name, v);
        m_aside = false;
        return *this;
    }

    // A value that says which entity: a member by its local RID, one that is
    // gone as 0. One outside the tree has none, so its RID is said, inverted.
    Values& who(const char* name, RID& rid)
    {
        RID said = 0;
        if (rid && !m_from)
        {
            const auto it = m_in.local.find(rid);
            if (it != m_in.local.end()) said = it->second;
            else if (etcs_resolve_rid_anywhere(&getLoader(), rid)) said = ~rid;
        }
        (*this)(name, said);
        if (!m_take || m_missing.written) return *this;
        const auto it = m_in.here.find(said);
        rid = it != m_in.here.end() ? it->second : etcs_resolve_rid_anywhere(&getLoader(), ~said) ? ~said : 0;
        return *this;
    }

    // An entity this one changes when it takes an input. Not a value: it is
    // what a Record has to hold too before it can be whole.
    Values& reaches(RID rid)
    {
        if (m_into && rid) m_into->reached.emplace_back(m_rid, rid);
        return *this;
    }

    // Every value gone through so far, as one number: the entity's own, or
    // those in the Record that Ask and Take go by.
    uint64_t hash() const { return m_hash; }
    // The first value that was not there or did not fit; empty when all did.
    const Buffer& missing() const { return m_missing; }

private:
    template <typename T>
    static constexpr bool is_plain()
    {
        using E = ::std::remove_all_extents_t<T>;
        return ::std::is_arithmetic_v<E> || ::std::is_enum_v<E>;
    }

    Values& bytes(const char* name, void* v, size_t size)
    {
        return run(name, [&] { return ::std::make_pair(static_cast<const char*>(v), size); },
                   [&](const char* p, size_t n) { ::std::memcpy(v, p, n); return true; }, 0, size);
    }

    // `unit` is the size its length must be a multiple of, or 0 for exactly
    // `exact`.
    template <typename Read, typename Write>
    Values& run(const char* name, Read&& read, Write&& write, size_t unit, size_t exact = 0)
    {
        if (m_missing.written) return *this;
        const ::std::string full = m_prefix + name;
        if (!m_from)
        {
            const auto [p, n] = read();
            link(full, p, n);
            if (m_into)
            {
                EnvironmentValue one;
                one.rid  = m_rid;
                one.type = m_type;
                one.name = Buffer(full.c_str());
                one.value.assign(p, p + n);
                m_into->values.push_back(::std::move(one));
            }
            return *this;
        }
        const EnvironmentValue* v = find(full);
        const bool fits = v && (unit ? v->value.size() % unit == 0 : v->value.size() == exact);
        if (!fits) { m_missing = Buffer(full.c_str()); return *this; }
        link(full, v->value.data(), v->value.size());
        if (m_take) write(v->value.data(), v->value.size());
        return *this;
    }

    void link(const ::std::string& name, const char* p, size_t n)
    {
        if (m_aside) return;
        const uint64_t on[4] = { m_hash, m_rid, XXH64(name.data(), name.size(), 0), XXH64(p, n, n) };
        m_hash = XXH64(on, sizeof on, 0);
    }

    // They were copied out in the order they are asked for, so the next one is
    // nearly always the one after the last.
    const EnvironmentValue* find(const ::std::string& name)
    {
        const auto& all = m_from->values;
        for (size_t tried = 0; tried < all.size(); ++tried)
        {
            const EnvironmentValue& v = all[(m_next + tried) % all.size()];
            if (v.rid == m_rid && name == v.name.c_str())
            { m_next = (m_next + tried + 1) % all.size(); return &v; }
        }
        return nullptr;
    }

    RID                     m_rid;
    const RecordMembers&    m_in;
    Buffer                  m_type;
    EnvironmentState*       m_into = nullptr;
    const EnvironmentState* m_from = nullptr;
    bool                    m_take = false;
    bool                    m_aside = false;
    uint64_t                m_hash = 0;
    size_t                  m_next = 0;
    ::std::string           m_prefix;
    Buffer                  m_missing;
};

// What a restore came to, or would (Record_::Fits).
enum class Restoring : uint8_t
{
    Untouched,   // the Record does not fit what stands here; nothing was changed
    Differs,     // its values are not the ones its data hash was made over
    Same,
};

} // namespace ETCS

class Record_ : virtual public ETCS::Entity
{
public:
    virtual ~Record_() = default;

    // This entity's own list, gone through the way `v` says.
    virtual void Values(ETCS::Values& v) = 0;

    // The values of this and everything under it as one number.
    virtual uint64_t DataHash() = 0;

    // The same values, copied out with both hashes and the place among the
    // tree's inputs. No input is taken while it is being made.
    virtual void Snapshot(ETCS::EnvironmentState& out) = 0;

    // What putting them back would come to, with nothing changed. `from` is not
    // const because an older build's value names are changed to this one's in it
    // (Environmental_::MigrateTo); the hash was made over the old names, so then
    // it says nothing.
    virtual ETCS::Restoring Fits(ETCS::EnvironmentState& from) = 0;

    // Puts them back. All or nothing: only one that Fits says Same of.
    virtual ETCS::Restoring Restore(ETCS::EnvironmentState& from) = 0;
};

inline Record_* etcs_record_of(ETCS::Entity* e)
{
    static const ETCS::Buffer key("Record");
    return e ? static_cast<Record_*>(e->getInterfacePointer(key)) : nullptr;
}

// `at` on this entity and everything under it, in the order of their local RIDs
// at each level: the order the state hash is composed in. What is Private is not
// walked into.
template <typename F>
inline void etcs_record_walk(ETCS::Entity* e, F&& at)
{
    static const ETCS::Buffer hidden("Private");
    if (e->getInterfacePointer(hidden)) return;
    at(e);
    ::std::vector<::std::pair<ETCS::Buffer, ETCS::RID>> children;
    e->getTypedChildren(children);
    ::std::map<ETCS::RID, const ::std::pair<ETCS::Buffer, ETCS::RID>*> order;
    for (const auto& c : children)
        if (ETCS::LifetimeHold held = e->holdTypedChild(c.first, c.second)) order[held.get()->getLocalRID()] = &c;
    for (const auto& [local, c] : order)
        if (ETCS::LifetimeHold held = e->holdTypedChild(c->first, c->second)) etcs_record_walk(held.get(), at);
}

#endif // SUPERTYPE_RECORD_H__
