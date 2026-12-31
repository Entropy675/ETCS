#ifndef SUPERTYPE_ENVIRONMENTAL_H__
#define SUPERTYPE_ENVIRONMENTAL_H__

#include "../core_defs.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

/*
 * ── ENVIRONMENTAL ────────────────────────────────────────────────────────
 *
 * AN ENTITY WHOSE STATE CAN BE MADE PRESENT IN ANOTHER FRAME THAN THE ONE IT
 * WAS BUILT IN. There are two such frames, and they are one operation seen
 * from two sides:
 *
 *   LOCAL   rebuilt here, on a start, from this runtime's own store.
 *   REMOTE  reflected on the far side of a MirrorBuffer (ontology/Remote.h).
 *
 * Either way what rebuilds it is not a copy of its state but the ETCS actions
 * that produced it, replayed: the start script, run again. A local rebuild IS
 * the remote build without the boundary. Which frame an instance is in is a
 * fact of the graph (a reflection carries a Remote child), never something it
 * claims, so the family has one hook for both.
 *
 * OPT-IN. A type that never claims this family is never replayed and costs
 * nothing: the small fast types stay purely functional.
 *
 * TWO SURFACES, AND REPLAY PUTS BACK BOTH. The state surface (tags, types,
 * flags) is what the script puts back, flags included -- it is also what the
 * hash runs over. The value surface (rows, positions, anything a script cannot
 * say) is put back by a Record (ontology/Record.h): the tree's values at one
 * place N among its inputs, each keyed by (local RID, value name).
 * A Record saves replaying the N inputs before it, and nothing else depends on
 * it: with none, all of them are replayed.
 *
 * WHAT ENTERS IS KEPT BY WHO TAKES IT. A key, a click, anything the runtime
 * cannot derive is said by no script and is not a value either: it is what the
 * outside did, in order. So the entity that takes it keeps it, and there is
 * one way in (Enter): the base keeps the input whole and hands it to the type
 * as one step, so a type cannot take an input that was not kept. Something
 * that only passes events along keeps none, and a type that never claims the
 * family is never recorded, which is all a secret's taker has to do.
 *
 * PART OF AN INPUT CAN LIE BESIDE IT. What somebody said may have to go away
 * again, and an input never does: the chain runs over it. So a type can keep
 * the input with something in that part's place (its hash) and the part itself
 * loose, beside it. The chain is over what is kept, so it is the same with the
 * loose part there or gone. A later input can let go of it (LetGo), here and in
 * whatever stores the inputs. Without it the input still enters, and the type
 * says what that comes to.
 *
 * WHAT LIES BESIDE CAN BE LARGE (a picture), and then it is named and not said:
 * by its SHA-256 and by the type that stores it (Content). Never by where it
 * is, which changes. Whoever says a run back finds the bytes by that name, and a
 * name that nobody has bytes for ends a resume, which is not the same as having
 * let go. The tree holds equal bytes once, for every input that names them.
 *
 * A CALL FROM OUTSIDE IS AN INPUT TOO. What a guest calls over a link, or
 * somebody types, no script says again. It is kept with its action, at the member
 * it was for, and a replay calls it again (Entity::callFromOutside). While it runs
 * the tree takes nothing from anybody else, as with any other input.
 *
 * AN INPUT THAT ENTERED IS NOT YET ONE THAT IS STORED. Whoever stores a tree's
 * inputs stands on its order and says there how far it has come (RunKept,
 * RecordStream.h). Until it is stored, an input holds the call that took it in
 * (CallScope, core/Bundles.h), so that nobody is answered for one that a crash
 * could still take back. A tree that nobody stores holds no call.
 *
 * THE TREE REPLAYS, NOT THE ENTITY. The topmost Environmental of a tree gives
 * each input its place and holds it, so a tree has one order however many of
 * its members took them, and an input outlives the one that took it. The start
 * script makes the tree again, and each input goes back, in that order, to the
 * member that took it (etcs_entered_in_tree). An input handed on while another
 * is being taken is part of the first, which hands it on again, so only the
 * first is kept.
 *
 * THE TREE IS THE FRAME A REPLAY IS IN. A RID counts the instances of a type in
 * the whole runtime, so what the outside made is in that count, and a replay
 * does not make it again. The topmost Environmental counts from its own zero:
 * itself first, then each entity as it comes under it (Joined), and that is the
 * entity's local RID (Entity::getLocalRID). Everything that is kept or compared
 * says a member by its local RID. A count is never given twice, so one that is
 * gone leaves its place empty.
 *
 * HOW A REPLAY CAN TELL IT IS NOT THE SAME WORLD:
 *   - the start script's own hash, and that of every script it runs -- if one
 *     was edited, that is a new history, and it is reported before anything is
 *     handed back;
 *   - the place N of a Record, the chain over the inputs before it, and its
 *     state and data hash;
 *   - each type's tag hash -- if a type changed, its MigrateTo chain re-keys
 *     its value names, and the re-key is recorded as history (at N, type T
 *     moved a to b), never silently.
 *
 * RENAMING A TYPE IS DESTRUCTIVE. A RID derives from the type name, so a
 * renamed type is a different entity; MigrateTo re-keys value names only.
 *
 * THE LOCAL FRAME NEVER CROSSES. What rebuilds an entity here reads this
 * runtime's own store; a MirrorBuffer does not bridge it.
 *
 * Constraints and checks: ontology/etcs_ontology_constraint_sets.md §8.
 */
namespace ETCS
{
// One value of one entity, as a capture keeps it.
struct EnvironmentValue
{
    RID    rid = 0;   // the entity's local RID
    Buffer type;      // the entity's type tag, so a migration finds its values
    Buffer name;      // the value's name on that type
    ::std::vector<char> value;   // its bytes, whole
};

// A type as it was when the capture was taken.
struct EnvironmentType
{
    Buffer   type;
    uint64_t tag_hash = 0;
};

// An entity whose part of the tree a capture does not hold.
struct EnvironmentGap
{
    RID    rid = 0;
    Buffer type;
    RID    reaches = 0;   // 0: it states no values. Otherwise: it changes this
                          // entity, which is not in the tree
};

struct EnvironmentState
{
    uint64_t                      seq = 0;          // the inputs before place N are in it
    uint64_t                      chain = 0;        // the tree's chain over them
    uint64_t                      state_hash = 0;
    uint64_t                      data_hash = 0;
    ::std::vector<EnvironmentType>  types;
    ::std::vector<EnvironmentValue> values;
    ::std::vector<EnvironmentGap>   gaps;
    ::std::vector<::std::pair<RID, RID>> reached;   // (who, what it changes)
    uint64_t                      moved = 0;        // value names re-keyed since

    bool whole() const { return gaps.empty(); }

    void noteType(const Buffer& type, uint64_t tag_hash)
    {
        for (const auto& t : types) if (t.type == type) return;
        types.push_back(EnvironmentType{ type, tag_hash });
    }
    // Whether `type` was captured under another tag hash than this one.
    bool typeMoved(const Buffer& type, uint64_t tag_hash) const
    {
        for (const auto& t : types) if (t.type == type) return t.tag_hash != tag_hash;
        return false;
    }

    // Apply one MigrateTo map ("old=new" per line, oldest first) to the value
    // names of `type`. Returns how many names moved, so the caller can record
    // the re-key; a line with no '=' or an empty side is skipped.
    size_t migrate(const Buffer& type, const char* map)
    {
        size_t count = 0;
        for (const char* at = map; *at; )
        {
            const char* nl = ::std::strchr(at, '\n');
            const size_t len = nl ? static_cast<size_t>(nl - at) : ::std::strlen(at);
            const char* eq = static_cast<const char*>(::std::memchr(at, '=', len));
            if (eq && eq != at && eq + 1 < at + len)
            {
                char from[256] = {0}, to[256] = {0};
                const size_t fl = static_cast<size_t>(eq - at), tl = len - fl - 1;
                if (fl < sizeof from && tl < sizeof to)
                {
                    ::std::memcpy(from, at, fl);
                    ::std::memcpy(to, eq + 1, tl);
                    const Buffer old_name(from);
                    for (auto& v : values)
                        if (v.type == type && v.name == old_name)
                        { v.name = Buffer(to); ++count; }
                }
            }
            if (!nl) break;
            at = nl + 1;
        }
        moved += count;
        return count;
    }
};
} // namespace ETCS

namespace ETCS
{
// How many of a type have come into a tree so far, the ones that are gone too.
struct TypeCount
{
    ::std::string type;
    uint64_t      made = 0;
};

// A tree's own frame: how many of each type there have been in it. Every member
// has one that begins with itself; the topmost's is in use.
class LocalFrame
{
public:
    LocalFrame(Entity* top, const char* module, const char* tag) { count(top, module, tag); }

    // `who` and what stands under it already, which is what its constructor made.
    void Join(Entity* who)
    {
        count(who, who->getSourceModule().c_str(), who->getSourceTag().c_str());
        ::std::vector<::std::pair<Buffer, RID>> children;
        who->getTypedChildren(children);
        for (const auto& c : children)
            if (Entity* child = who->getTypedChild(c.first, c.second)) Join(child);
    }

    ::std::vector<TypeCount> Counts() const
    {
        ::std::lock_guard<::std::mutex> lk(m_mu);
        ::std::vector<TypeCount> all;
        for (const auto& [type, made] : m_made) all.push_back(TypeCount{ type, made });
        return all;
    }
    void Counts(const ::std::vector<TypeCount>& all)
    {
        ::std::lock_guard<::std::mutex> lk(m_mu);
        for (const TypeCount& t : all) m_made[t.type] = t.made;
    }

private:
    void count(Entity* who, const char* module, const char* tag)
    {
        ::std::lock_guard<::std::mutex> lk(m_mu);
        uint64_t& made = m_made[::std::string(module) + "." + tag];
        who->setLocalRID(ridAt(ridSeed(module, tag), made++));
    }

    mutable ::std::mutex             m_mu;
    ::std::map<::std::string, uint64_t> m_made;
};

// The chain over a tree's inputs, one further: which member took it, and it.
// The length goes in with the bytes, so where one input ends is part of what
// the chain says.
inline uint64_t etcs_entered_link(uint64_t chain, RID local, const Buffer& kept, const Buffer& action = Buffer())
{
    const uint64_t link[4] = { chain, local, XXH64(kept.buf, kept.written, kept.written),
                               XXH64(action.buf, action.written, action.written) };
    return XXH64(link, action.written ? sizeof link : 3 * sizeof link[0], 0);
}

// `said` with every number in it that is a RID to `of` as what that says it is
// there, and the others as they are (0: it is none). A call's argument names
// members of the tree by their RID, and is kept with the local one.
template <typename F>
inline Buffer etcs_renumbered(const Buffer& said, F&& of)
{
    const ::std::string all(said.buf, said.written);
    ::std::string       out;
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    for (size_t at = 0; at < all.size(); )
    {
        size_t end = at;
        while (end < all.size() && digit(all[end]) == digit(all[at])) ++end;
        const ::std::string part = all.substr(at, end - at);
        const RID           is   = digit(all[at]) ? of(static_cast<RID>(::std::strtoull(part.c_str(), nullptr, 10))) : RID(0);
        out += is ? ::std::to_string(static_cast<uint64_t>(is)) : part;
        at = end;
    }
    Buffer b;
    if (out.size() > Buffer::bufsize) return said;
    b.writeRaw(out.data(), out.size());
    return b;
}

// Bytes of any size, by name: what they hash to, how many they are, and the
// type that stores them (Provider:Type), if one does. The bytes themselves are
// here or not; where they are stored is nobody's to say but that type's.
struct Content
{
    ::std::string hash;      // SHA-256, in hex; empty: there is nothing
    ::std::string store;
    ::std::shared_ptr<const ::std::vector<char>> bytes;

    Content() = default;
    explicit Content(::std::vector<char> all) : hash(HashOf(all)), bytes(::std::make_shared<const ::std::vector<char>>(::std::move(all))) {}

    bool   none() const { return hash.empty(); }
    size_t size() const { return bytes ? bytes->size() : 0; }

    static ::std::string HashOf(const ::std::vector<char>& all)
    {
        picohash_ctx_t c;
        unsigned char  digest[PICOHASH_SHA256_DIGEST_LENGTH];
        picohash_init_sha256(&c);
        picohash_update(&c, all.data(), all.size());
        picohash_final(&c, digest);
        static const char digits[] = "0123456789abcdef";
        ::std::string out;
        for (unsigned char d : digest) { out += digits[d >> 4]; out += digits[d & 15]; }
        return out;
    }
};

// One input of a tree: where it stands in the order, who took it (its RID, and
// its local one), and it: what is kept, what lies beside that, and the place of
// the one it let go of plus one, or 0. One that is a call says its action, and
// what is kept is the argument.
struct EnteredInput
{
    uint64_t place = 0;
    RID      rid   = 0;
    RID      local = 0;
    Buffer   action;
    Buffer   input;
    Content  loose;
    uint64_t let_go = 0;
};

// A tree's inputs in their order. Every member has one; the topmost's is in use,
// and it holds them, so they are still here when the one that took them is gone.
// Recursive because taking an input can hand another one on inside the tree.
struct EnteredOrder
{
    ::std::recursive_mutex mu;
    uint32_t               taking = 0;   // inputs being taken, one inside another
    uint64_t               places = 0;   // inputs kept so far
    uint64_t               chain  = 0;   // over them all: who took each, and it
    uint64_t               stored  = 0;  // the inputs before this place are in a store
    uint32_t               calling = 0;  // a call from outside runs, and so do those in it
    uint32_t               keepers = 0;  // who is storing them, now
    bool                   unkept  = false;   // the last who did has left

    // Keep `one` at the next place, which it is told, and let go of what it says.
    void Keep(EnteredInput& one)
    {
        one.place = places++;
        chain     = etcs_entered_link(chain, one.local, one.input, one.action);
        if (!one.loose.none()) m_loose.emplace(one.place, one.loose);
        if (one.action.written) m_actions.emplace(one.place, one.action);
        if (one.let_go) letGo(one.let_go - 1);
        m_bytes.insert(m_bytes.end(), one.input.buf, one.input.buf + one.input.written);
        m_kept.push_back(Kept{ m_bytes.size(), one.rid, one.local, one.let_go });
    }
    // The bytes this tree has under that hash already, in the place of the same
    // ones brought again.
    void Share(Content& c)
    {
        if (!c.bytes) return;
        ::std::weak_ptr<const ::std::vector<char>>& here = m_bodies[c.hash];
        if (auto held = here.lock()) c.bytes = ::std::move(held); else here = c.bytes;
    }
    // Nobody holds the bytes under it any more: its name goes too.
    void Unshare(const ::std::string& hash)
    {
        const auto body = m_bodies.find(hash);
        if (body != m_bodies.end() && body->second.expired()) m_bodies.erase(body);
    }
    // How many bodies are held, and how many bytes they are.
    ::std::pair<size_t, size_t> Bodies() const
    {
        ::std::pair<size_t, size_t> all{ 0, 0 };
        for (const auto& b : m_bodies) if (auto held = b.second.lock()) { ++all.first; all.second += held->size(); }
        return all;
    }
    // The input at `place`. False when there is none, or a Record stands for it.
    bool At(uint64_t place, EnteredInput& one) const
    {
        const uint64_t before = places - m_kept.size();
        if (place < before || place >= places) return false;
        const size_t i  = static_cast<size_t>(place - before);
        const size_t at = i ? m_kept[i - 1].end : 0;
        one.place  = place;
        one.rid    = m_kept[i].rid;
        one.local  = m_kept[i].local;
        one.let_go = m_kept[i].let_go;
        one.input.clear();
        one.input.writeRaw(m_bytes.data() + at, m_kept[i].end - at);
        const auto beside = m_loose.find(place);
        one.loose = beside == m_loose.end() ? Content() : beside->second;
        const auto action = m_actions.find(place);
        one.action = action == m_actions.end() ? Buffer() : action->second;
        return true;
    }
    // A Record stands for all there were.
    void Drop()
    {
        m_kept.clear();
        m_bytes.clear();
        m_loose.clear();
        m_actions.clear();
        m_bodies.clear();
    }

    // All of these under `mu`. Who says Stored, Stand or Leave crosses after it.
    //
    // The input at `place` was kept, in the call that runs here, if one does.
    void Holds(uint64_t place)
    {
        if (calling || (!keepers && !unkept)) return;
        ScopeHold call = HoldCall("NOT STORED YET");
        if (!call.of) return;
        if (keepers) calls.emplace_back(place, ::std::move(call));
        else         GiveUp(call);
    }
    // The inputs before `places` are in the store.
    void Stored(uint64_t places)
    {
        stored = ::std::max(stored, places);
        calls.erase(::std::remove_if(calls.begin(), calls.end(),
                        [this](const auto& c) { return c.first < stored; }), calls.end());
    }
    // Around a call from outside, which waits for all that entered in it once it
    // is over. Nothing in it does.
    struct Calling
    {
        explicit Calling(EnteredOrder& in) : o(in) { ++o.calling; }
        ~Calling() { --o.calling; }
        Calling(const Calling&)            = delete;
        Calling& operator=(const Calling&) = delete;
        EnteredOrder& o;
    };
    // How many calls wait for one to be.
    size_t Waiting() const { return calls.size(); }
    void Stand() { ++keepers; unkept = false; }
    void Leave()
    {
        if (--keepers) return;
        unkept = true;
        GiveUpAll();
    }
    ~EnteredOrder() { GiveUpAll(); }

private:
    // The inputs' bytes end to end, and each one's end. What lies beside one is
    // under its place, and so is the action of one that is a call.
    struct Kept { size_t end; RID rid; RID local; uint64_t let_go; };
    ::std::vector<char>          m_bytes;
    ::std::vector<Kept>          m_kept;
    ::std::map<uint64_t, Content> m_loose;
    ::std::map<uint64_t, Buffer>  m_actions;
    ::std::map<::std::string, ::std::weak_ptr<const ::std::vector<char>>> m_bodies;   // by hash

    void letGo(uint64_t place)
    {
        const auto it = m_loose.find(place);
        if (it == m_loose.end()) return;
        const ::std::string hash = it->second.hash;
        m_loose.erase(it);
        Unshare(hash);
    }

    void GiveUpAll()
    {
        for (auto& c : calls) GiveUp(c.second);
        calls.clear();
    }
    ::std::vector<::std::pair<uint64_t, ScopeHold>> calls;   // an input's place, and the call it holds
};
} // namespace ETCS

// ETCS::IWireEnvironmental first and non-virtual -- see core/InterfaceWire.h.
// Enter, Called, Entered, EnteredHead and EnteredChain are the wire's.
class Environmental_ : public ETCS::IWireEnvironmental, virtual public ETCS::Entity
{
public:
    virtual ~Environmental_() = default;

    // The topmost Environmental's, this one's own if there is none above. On
    // the interface only because the walk to the top crosses providers.
    virtual ETCS::EnteredOrder& TreeOrder() = 0;

    // After this entity's script has run and its values are back on its
    // surface, in either frame: what the type does with them (most: nothing).
    // `state` is the whole capture; this entity's values are those with its
    // local RID. False refuses the rebuild.
    virtual bool Restored(const ETCS::EnvironmentState& state) = 0;

    // An input that nothing lies beside.
    bool Enter(const ETCS::Buffer& input) { return Enter(input, ETCS::Content()); }
    using ETCS::IWireEnvironmental::Enter;

    // An input as it came, from what is kept of it and what lay beside. False
    // if that is not what lay beside this one, or the two are more than a Buffer.
    virtual bool Whole(const ETCS::Buffer& kept, const ETCS::Content& loose, ETCS::Buffer& whole) const = 0;

    // How earlier builds' value names map to this build's: "old=new" per line,
    // oldest first. The ETCS surface only grows, so an old script still
    // replays; only named values can have moved.
    virtual ETCS::Buffer MigrateTo() const = 0;
};

inline Environmental_* etcs_environmental_of(ETCS::Entity* e)
{
    static const ETCS::Buffer key("Environmental");
    return e ? static_cast<Environmental_*>(e->getInterfacePointer(key)) : nullptr;
}

// What entered the tree `e` is in from place `from` on, in its order, as far as
// it is still held: a Record that was put back stands for the inputs before it.
inline ::std::vector<ETCS::EnteredInput> etcs_entered_in_tree(ETCS::Entity* e, uint64_t from = 0)
{
    ::std::vector<ETCS::EnteredInput> all;
    Environmental_* v = etcs_environmental_of(e);
    if (!v) return all;
    ETCS::EnteredOrder& order = v->TreeOrder();
    ::std::lock_guard<::std::recursive_mutex> lk(order.mu);
    ETCS::EnteredInput one;
    for (uint64_t place = from; place < order.places; ++place)
        if (order.At(place, one))
        {
            // The reader's own: what frees the bytes At gives is code of the module the tree is in.
            if (one.loose.bytes) one.loose.bytes = ::std::make_shared<const ::std::vector<char>>(*one.loose.bytes);
            all.push_back(one);
        }
    return all;
}

// Which entity stands at each local RID under `e`, itself included, now.
inline void etcs_local_members(ETCS::Entity* e, ::std::map<ETCS::RID, ETCS::RID>& at)
{
    at[e->getLocalRID()] = e->getRID();
    ::std::vector<::std::pair<ETCS::Buffer, ETCS::RID>> children;
    e->getTypedChildren(children);
    for (const auto& c : children)
        if (ETCS::LifetimeHold held = e->holdTypedChild(c.first, c.second)) etcs_local_members(held.get(), at);
}

#endif // SUPERTYPE_ENVIRONMENTAL_H__
