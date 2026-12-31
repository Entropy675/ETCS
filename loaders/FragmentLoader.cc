// FragmentLoader.cc
//
// WALKS THE STATES A TYPE CAN REACH AND WRITES EACH WAY THERE AS A SCRIPT.
//
// It starts from a type's first state and tries every line a script could say
// next. Where a line lands is a state, and a state seen before is not walked
// again, however many paths lead to it, so loops end by themselves. What comes
// out is the shortest script to every state, one script for every move between
// two states, and one that says every line that moves nothing. Each is an
// ordinary .etcs file that replays with plain `etcs`. A line that crashes,
// hangs, throws or breaks a trait's promise is written too, apart, with what it
// did; so is a script that ends right and then goes wrong leaving.
//
// A LINE THAT WAITS IS TOLD TO STOP BEFORE IT IS JUDGED. What has not ended by
// the limit gets the signal a loader answers (SIGTERM), as often as the watchdog
// counts to (ThreadPool.h). One that leaves at the first, and whose process then
// closes down right, is "signal blocked": it passed, and is marked so. One that
// needs more, that the watchdog has to end, or that nothing ends, failed.
//
// WHAT ONE STATE IS. The state surface, read off the ontology and nothing else:
// a body's tags, its flags, how each trait it claims stands, and its children
// in the order their own relation holds them (operator< where the type has one,
// arrival where it has none). Equal siblings side by side are one or several,
// so making one more of the same is not a new state for ever. Values (an Order
// key, causal rows, what an Environmental kept) are not the state: they are
// read, and compared on replay. A line that moves only a value stays.
//
// WHAT IS WALKED ONCE. Scripts whose lines commute under those relations land
// on one state. A line said to one of several bodies that does to it what it
// does to it alone, and touches no other, commutes with whatever the others do:
// that is checked, counted, and not multiplied out.
//
// VALUES CAN STILL DECIDE WHAT COMES NEXT, so every state is asked: all the
// lines that stay there are said one after another in one process, and if the
// state moves, a value carried it. That is a path like any other. It is cut
// down to the lines it needs and walked on from.
//
// THE TYPE'S NAME IS ONLY ITS ADDRESS. It is handed back to the runtime to make
// another body and to ask for a published action, and never read. Fragments are
// filed by trait arrangement and named by what they walk.
//
// EVERY TRY IS A NEW PROCESS, in an empty directory and on a network with
// nothing in it, so no try sees another and a crash is one failed line. RIDs
// come from per-type counters, so the same lines make the same bodies each
// time. Core's own parser and executor run them (run_script), one at a time so
// the state can be read between two.
//
// WHAT TO SAY IS READ OFF THE EXPORT (ActionTakes, core/ETCS_API.h). An action
// that states its fields is given values of their types; one that takes a
// Buffer states none, and is tried with the few texts in VALUES below.
//
// A STREAM IS TWO ENDS OVER ONE MACHINE, so it is taken apart. The machine is
// the pair in core, and --ring walks its states once, for every stream there is.
// Each end is then said alone, against a stand-in that plays the other end by
// the contract: it sends, it takes, it takes nothing until there is no room, it
// leaves, it is raised. What a producing end sent is kept by its frame's name
// and is what a consuming end of that name is given. Two ends that are each
// right against the contract and name one frame are right together; --pairs
// checks that every pair wired in a script names one.
//
// IT IS BOUNDED AND SAYS SO: in values, and in which frames it had to send. A
// walk that ran out of new states is "closed" over the lines it said, and one
// that hit a limit is "cut".
//
//   ./Run_FragmentLoader <Module>[::<Type>] ...     walk, write, replay
//   ./Run_FragmentLoader --replay <dir or file>     replay what was written
//   ./Run_FragmentLoader --pairs <script or dir> ...
//                                                   do wired ends name one frame
//   ./Run_FragmentLoader --ring                     every state of a two-slot ring
//   ./Run_FragmentLoader --help                     options, values, traits
//
// It calls everything a module publishes. Linux only.

#include "../ETCS.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <net/if.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

using Lines = std::vector<std::string>;

// How often something that went wrong is asked again, to tell always from sometimes.
constexpr int kAskAgain = 5;

// ── what is tried ──────────────────────────────────────────────────────────

// `$` is the body the line is said to. For an action that takes a Buffer: a
// field the text does not fill reads as the action reads an empty payload.
const char* const VALUES[] = { "", "0, 0, 0, 0", "1, 1, 1, 1", "x", "@$, @$, @$" };

// For a field of a stated type, the first being the one the others are held at
// while one field goes through its own. The last is the edge of the type.
Lines values_of(const std::string& type)
{
    if (type.find("RID") != std::string::npos)    return { "@$", "0", "18446744073709551615" };
    if (type.find("string") != std::string::npos) return { "x", "" };
    if (type == "bool")                           return { "1", "0" };
    if (type == "float" || type == "double")      return { "1", "0", "0.5", "-1", "1e30" };
    if (type == "uint8_t")                        return { "1", "0", "255" };
    if (type == "uint16_t")                       return { "1", "0", "65535" };
    if (type == "uint32_t")                       return { "1", "0", "4294967295" };
    if (type == "uint64_t" || type == "size_t")   return { "1", "0", "18446744073709551615" };
    if (type == "int64_t")                        return { "1", "0", "-1", "9223372036854775807" };
    if (type == "int32_t" || type == "int")       return { "1", "0", "-1", "2147483647" };
    return { "1", "0" };
}

struct Options
{
    fs::path    out      = "fragments";
    size_t      states   = 256;     // per type
    size_t      tries    = 20000;   // per type
    size_t      members  = 2;       // bodies of its own kind a body is given
    unsigned    jobs     = std::max(1u, std::thread::hardware_concurrency());
    int         limit_s  = 5;       // how long a child has before it is told to stop, and between two stops
    bool        replay   = true;
    bool        share_network = false;
    Lines       lines;              // said besides the published actions
    Lines       values;             // tried besides VALUES
} opt;

// ── text ───────────────────────────────────────────────────────────────────

std::string escape(const std::string& s)
{
    std::string out;
    char        hex[4];
    for (unsigned char c : s)
        if (c < 0x20 || c == '%' || c >= 0x7f) { std::snprintf(hex, sizeof hex, "%%%02x", c); out += hex; }
        else out += static_cast<char>(c);
    return out;
}

std::string unescape(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] == '%' && i + 2 < s.size()) { out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)); i += 2; }
        else out += s[i];
    return out;
}

std::vector<std::string> split(const std::string& s, char at)
{
    std::vector<std::string> out;
    size_t from = 0;
    for (size_t end; (end = s.find(at, from)) != std::string::npos; from = end + 1) out.push_back(s.substr(from, end - from));
    out.push_back(s.substr(from));
    return out;
}

std::string replaced(std::string s, const std::string& what, const std::string& with)
{
    if (!what.empty())
        for (size_t at = 0; (at = s.find(what, at)) != std::string::npos; at += with.size()) s.replace(at, what.size(), with);
    return s;
}

std::string hex(uint64_t v)
{
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}
std::string hashed(const std::string& s) { return hex(XXH64(s.data(), s.size(), 0)); }

std::string joined(const Lines& l, const char* by)
{
    std::string out;
    for (size_t i = 0; i < l.size(); ++i) out += (i ? by : "") + l[i];
    return out;
}

// "(uint32_t, w), (uint32_t, h)" is the fields as their macro was given them.
Lines types_in(const std::string& takes)
{
    Lines out;
    for (size_t at = 0; (at = takes.find('(', at)) != std::string::npos; ++at) out.push_back(takes.substr(at + 1, takes.find(',', at) - at - 1));
    return out;
}

// What an action is given: each field through its values with the others held,
// then every field at its edge together, then nothing at all.
Lines arguments_for(const std::string& takes)
{
    const Lines types = types_in(takes);
    Lines out;
    auto add = [&out](const std::string& v) { if (std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v); };
    if (types.empty())
    {
        for (const char* v : VALUES) add(v);
        for (const std::string& v : opt.values) add(v);
        return out;
    }
    std::vector<Lines> each;
    for (const std::string& t : types) each.push_back(values_of(t));
    auto given = [&each](const std::function<const std::string&(size_t)>& of)
    { Lines l; for (size_t i = 0; i < each.size(); ++i) l.push_back(of(i)); return joined(l, ", "); };
    for (size_t f = 0; f < each.size(); ++f)
        for (const std::string& v : each[f])
            add(given([&](size_t i) -> const std::string& { return i == f ? v : each[i][0]; }));
    add(given([&](size_t i) -> const std::string& { return each[i].size() > 1 ? each[i][1] : each[i][0]; }));
    add(given([&](size_t i) -> const std::string& { return each[i].back(); }));
    add("");
    return out;
}

// ── reading one body ───────────────────────────────────────────────────────
//
// How each trait stands, as (trait, word). `state` is the state surface;
// `value` is what else can be read, kept out of the state and compared on
// replay. A trait with nothing to say for itself (Foreign, Symmetric, Wrapper,
// Agent, Device, Remote) shows only as claimed.

using Words = std::vector<std::pair<std::string, std::string>>;

template <typename I>
I* as(ETCS::Entity* e, const char* family)
{
    void* p = e->getInterfacePointer(ETCS::Buffer(family));
    return p ? static_cast<I*>(p) : nullptr;
}

const char* const FAMILIES[] = {
    "Agent", "Causal", "Device", "Drawable", "Environmental", "Ephemeral", "Foreign", "Gate", "Kinship",
    "Lifecycle", "Observable", "Orderable", "Private", "Relational", "Remote", "Symmetric", "View", "Wrapper",
};

void read_traits(ETCS::Entity* e, Words& state, Words& value)
{
    auto yes = [](bool b, const char* y, const char* n) { return std::string(b ? y : n); };
    if (Gate_* g = as<Gate_>(e, "Gate"))                state.emplace_back("Gate", yes(g->IsOpen(), "open", "shut"));
    if (Ephemeral_* p = as<Ephemeral_>(e, "Ephemeral")) state.emplace_back("Ephemeral", yes(p->IsActive(), "moved", "first"));
    if (Lifecycle_* l = as<Lifecycle_>(e, "Lifecycle"))
        state.emplace_back("Lifecycle", yes(l->Released(), "released", l->Established() ? "established" : "held"));
    if (Kinship_* k = as<Kinship_>(e, "Kinship"))       state.emplace_back("Kinship", yes(k->StandIn() != 0, "bound", "unbound"));
    if (Relational_* r = as<Relational_>(e, "Relational"))
        if (const ETCS::Buffer t = r->Targets(); t.written) state.emplace_back("Relational", t.toString());
    if (Drawable_* d = as<Drawable_>(e, "Drawable"))    state.emplace_back("Drawable", yes(d->Hidden(), "hidden", "shown"));
    if (View_* v = as<View_>(e, "View"))
        state.emplace_back("View", yes(v->Subject() == e->getRID(), "of-itself", "of-another")
                                   + yes(v->DeviceProjectionRequested(), "", "-flat"));

    if (Orderable_* o = as<Orderable_>(e, "Orderable")) value.emplace_back("Orderable", std::to_string(o->Order()));
    if (Causal_* c = as<Causal_>(e, "Causal"))
        value.emplace_back("Causal", std::to_string(c->CausalTicks()) + "/" + hex(c->CausalHash()) + "/" + hex(c->Order4().Hash()));
    if (Environmental_* v = as<Environmental_>(e, "Environmental"))
        value.emplace_back("Environmental", std::to_string(v->EnteredHead()) + "/" + hex(v->EnteredChain()));
    if (Observable_* o = as<Observable_>(e, "Observable")) value.emplace_back("Observable", hex(o->getHash()));
}

struct Body
{
    std::string              name;          // @a, or where it hangs: @a/ChessGame.0
    std::string              kind, claims;
    Words                    state, value;
    std::set<std::string>    tags, flags;   // live call state left out
    std::vector<ETCS::RID>   kids;          // in their relation's order
};

struct Reading
{
    std::map<ETCS::RID, Body> bodies;       // everything under a named body
    std::vector<ETCS::RID>    tops;         // named bodies held by no other named one
    std::map<std::string, ETCS::RID> named; // the names that still resolve
    std::map<std::string, size_t> loose;    // live bodies nobody in the script holds, by kind
};

void read_body(ETCS::Entity* e, const std::string& name, Reading& out)
{
    const ETCS::RID rid = e->getRID();
    if (out.bodies.count(rid)) return;
    Body& b = out.bodies[rid];
    b.name = name;
    b.kind = e->getSourceModule().toString() + "::" + e->getSourceTag().toString();
    for (const char* f : FAMILIES)
        if (e->getInterfacePointer(ETCS::Buffer(f))) b.claims += (b.claims.empty() ? "" : "+") + std::string(f);
    read_traits(e, b.state, b.value);

    std::vector<ETCS::Buffer> tags, flags;
    e->getTags(tags);
    e->getFlags(flags);
    for (const ETCS::Buffer& t : tags) b.tags.insert(t.toString());
    for (const ETCS::Buffer& f : flags)
        if (f.toString().rfind("active_scope_", 0) != 0) b.flags.insert(f.toString());

    std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
    e->getTypedChildren(kids);
    std::map<ETCS::RID, ETCS::Buffer> key;
    for (const auto& k : kids) key[k.second] = k.first;
    for (const auto& k : kids)
    {
        if (std::find(b.kids.begin(), b.kids.end(), k.second) != b.kids.end()) continue;
        std::vector<ETCS::RID> in_order;
        if (!e->collectSiblingOrder(k.second, in_order)) in_order.assign(1, k.second);
        for (ETCS::RID r : in_order)
            if (key.count(r)) b.kids.push_back(r);
    }
    const std::vector<ETCS::RID> in_order = b.kids;
    size_t n = 0;
    for (ETCS::RID r : in_order)
        if (ETCS::LifetimeHold held = e->holdTypedChild(key[r], r))
            read_body(held.get(), name + "/" + held.get()->getSourceTag().toString() + "." + std::to_string(n++), out);
}

Reading read_all(const Lines& names, const ETCS::ExecutionContext& env)
{
    Reading out;
    std::map<ETCS::RID, std::string> called;
    for (const std::string& n : names)
        if (auto b = env.lookup(n))
            if (ETCS::Entity* e = ETCS::resolve_bound_entity(*b)) { out.named[n] = b->rid; called[b->rid] = "@" + n; (void)e; }
    for (const auto& n : out.named)
    {
        ETCS::Entity* e = ETCS::resolve_entity_anywhere(n.second);
        ETCS::Entity* p = e ? e->getParent() : nullptr;
        while (p && !called.count(p->getRID())) p = p->getParent();
        if (e && !p) { out.tops.push_back(n.second); read_body(e, "@" + n.first, out); }
    }
    for (auto& b : out.bodies)
        if (called.count(b.first)) b.second.name = called[b.first];

    for (const auto& m : ETCS::EventNode::getInstance().stream.module_registry)
    {
        if (!m.second || !m.second->hasLibrary() || !m.second->type_catalog) continue;
        for (const auto& t : m.second->catalog())
            if (const ETCS::FoundList h = ETCS::get_handle(m.first, t.first))
            {
                std::vector<ETCS::RID> live;
                h->invoke_collect_rids(live);
                for (ETCS::RID r : live)
                    if (!out.bodies.count(r)) ++out.loose[m.first + "::" + t.first];
            }
    }
    return out;
}

// RIDs differ between two paths to one state, so a known body's RID is written
// as its name wherever it shows in a tag, a flag or an answer.
std::string without_rids(std::string s, const Reading& r)
{
    for (const auto& b : r.bodies) s = replaced(s, std::to_string(b.first), b.second.name);
    return s;
}

// `named_too` false leaves out the bodies the script has its own name for.
std::string body_text(ETCS::RID rid, const Reading& r, bool named_too = true)
{
    const Body& b = r.bodies.at(rid);
    std::string s = b.kind + "{";
    for (const auto& w : b.state) s += " " + w.first + ":" + without_rids(w.second, r);
    std::string extra;
    for (const std::string& t : b.tags)
        if (b.kind.compare(b.kind.rfind(':') + 1, std::string::npos, t) != 0 && ("+" + b.claims + "+").find("+" + t + "+") == std::string::npos) extra += " " + without_rids(t, r);
    if (!extra.empty())    s += " tags:" + extra;
    for (const std::string& f : b.flags) s += " ." + without_rids(f, r);
    if (!b.kids.empty())
    {
        Lines runs;
        std::vector<size_t> many;
        for (ETCS::RID k : b.kids)
        {
            const auto kid = r.bodies.find(k);
            if (!named_too && kid != r.bodies.end() && kid->second.name.find('/') == std::string::npos) continue;
            const std::string t = kid != r.bodies.end() ? body_text(k, r, named_too) : std::string("?");
            if (!runs.empty() && runs.back() == t) ++many.back();
            else { runs.push_back(t); many.push_back(1); }
        }
        if (!runs.empty()) s += " [";
        for (size_t i = 0; i < runs.size(); ++i) s += " " + std::string(many[i] > 1 ? "several " : "") + runs[i];
        if (!runs.empty()) s += " ]";
    }
    return s + " }";
}

// The state, as text: equal text is one state.
std::string state_text(const Reading& r)
{
    std::string s;
    for (ETCS::RID t : r.tops) s += (s.empty() ? "" : " ") + body_text(t, r);
    if (s.empty()) s = "gone";
    for (const auto& l : r.loose) s += " and " + std::string(l.second > 1 ? "several" : "one") + " loose " + l.first;
    return s;
}

// The state again, taken apart by named body: how they hold each other first,
// then each one alone, "$" where it speaks of itself.
Lines parts_text(const Reading& r)
{
    Lines out{ "" };
    for (const auto& b : r.bodies)
    {
        std::string held;
        for (ETCS::RID k : b.second.kids)
            if (const auto kid = r.bodies.find(k); kid != r.bodies.end() && kid->second.name.find('/') == std::string::npos) held += " " + kid->second.name;
        if (!held.empty()) out[0] += b.second.name + "[" + held + " ]";
    }
    for (const auto& l : r.loose) out[0] += " " + std::to_string(l.second) + " " + l.first;
    for (const auto& n : r.named)
        if (r.bodies.count(n.second)) out.push_back(n.first + "\x02" + replaced(body_text(n.second, r, false), "@" + n.first, "$"));
    return out;
}

// The values besides, in body order. RIDs are written out: a replay has the same.
std::string value_text(const Reading& r)
{
    std::string s;
    for (const auto& b : r.bodies)
    {
        s += (s.empty() ? "" : " ") + b.second.name + "=" + std::to_string(b.first);
        for (const auto& w : b.second.value) s += " " + w.first + ":" + w.second;
    }
    return s;
}

// ── what a line did, in words ──────────────────────────────────────────────
//
// These words name the fragment, so they are the traits' and never the type's.

Lines moves(const Reading& was, const Reading& is)
{
    Lines out;
    auto say = [&out](const std::string& w) { if (std::find(out.begin(), out.end(), w) == out.end()) out.push_back(w); };
    for (const auto& b : is.bodies)
    {
        const auto old = was.bodies.find(b.first);
        if (old == was.bodies.end()) { say(was.bodies.empty() ? "made" : "came"); continue; }
        const Body &o = old->second, &n = b.second;
        for (const auto& w : n.state)
            if (std::find(o.state.begin(), o.state.end(), w) == o.state.end()) say(w.first + "-" + (w.first == "Relational" ? "aimed" : w.second));
        if (n.flags != o.flags) say(n.flags.size() < o.flags.size() ? "unflagged" : "flagged");
        if (n.tags != o.tags)   say(n.tags.size() < o.tags.size() ? "untagged" : "tagged");
        std::vector<ETCS::RID> a = o.kids, c = n.kids;
        std::sort(a.begin(), a.end());
        std::sort(c.begin(), c.end());
        if (a == c && o.kids != n.kids) say("reordered");
    }
    for (const auto& b : was.bodies) if (!is.bodies.count(b.first)) { say("gone"); break; }
    if (was.loose != is.loose) say("loose");
    return out;
}

// ── promises that hold in every state ──────────────────────────────────────
//
// TraitTesterLoader asks a trait's promises of a first state. These are the ones
// that can be asked of any state without moving it, so each line of a walk is
// asked them again. Each is a header's own statement.

struct Watch { ETCS::ObserverEdge edge; };
const uint64_t kWatcher = 0x467261676d656e74ull;

Lines broken_promises(const Reading& was, const Reading& is, std::map<ETCS::RID, Watch>& watch)
{
    Lines out;
    auto word = [](const Words& w, const char* trait) -> std::string
    { for (const auto& p : w) if (p.first == trait) return p.second; return ""; };

    for (const auto& b : is.bodies)
    {
        ETCS::Entity* e = ETCS::resolve_entity_anywhere(b.first);
        if (!e) continue;
        const auto  old = was.bodies.find(b.first);
        const bool  had = old != was.bodies.end();

        // Lifecycle.h: "THE SKIN'S STAGES, in order, each one way".
        if (had && word(old->second.state, "Lifecycle") == "released" && word(b.second.state, "Lifecycle") != "released")
            out.push_back("[Lifecycle] a released body is held again");
        // constraint sets, section 7.3: "The rows hold."
        if (Causal_* c = as<Causal_>(e, "Causal"))
            if (!c->Order4().Holds()) out.push_back("[Causal] the rows do not hold");
        // Causal.h: ticks count crossings; Environmental.h: what entered is kept.
        if (had && std::strtoull(word(b.second.value, "Causal").c_str(), nullptr, 10)
                 < std::strtoull(word(old->second.value, "Causal").c_str(), nullptr, 10))
            out.push_back("[Causal] the clock went back");
        if (had && std::strtoull(word(b.second.value, "Environmental").c_str(), nullptr, 10)
                 < std::strtoull(word(old->second.value, "Environmental").c_str(), nullptr, 10))
            out.push_back("[Environmental] an input that was kept is no longer there");
        // Observable.h: tags, flags and children are the state, and a change to
        // the state is news to every edge but the one that caused it.
        if (Observable_* o = as<Observable_>(e, "Observable"))
        {
            const bool first = !watch.count(b.first);
            if (first) watch[b.first].edge = o->Observe(kWatcher);
            const bool told = o->TakeObserved(watch[b.first].edge);
            if (!first && had && !told
                && (old->second.tags != b.second.tags || old->second.flags != b.second.flags || old->second.kids != b.second.kids))
                out.push_back("[Observable] its state moved and its observer was not told");
        }
    }
    return out;
}

// ── one end of a stream, against a stand-in ────────────────────────────────
//
// A line only this loader reads, and a comment to every other reader:
//
//   #~ a.ConsumePixels() : sends 5058..,00ff..   those frames, then the end
//   #~ a.ConsumePixels() : raises                no frame, and the call is raised
//   #~ a.ProducePixels() : takes                 reads what comes, then raises
//   #~ a.ProducePixels() : full                  reads nothing, and raises once
//                                                there is no room
//   #~ a.ProducePixels() : leaves                is gone before the first frame
//
// The pair is the one a script line gets (Entity::call): a Pipe, both halves
// under one context, the consumer owning the frame. The stand-in keeps its side
// of the contract, so it leaves when it is raised. A line is over when the body
// has left; one whose body does not is told to stop by the limit on its process.
//
// "takes" and "full" raise once the producer has been quiet for a moment, since
// nothing else says that it is waiting. How long that moment is changes how many
// frames are seen and never the verdict, which is only that the body left.

const char* const STAND_IN = "#~ ";
constexpr int     kQuietMs = 40;
constexpr size_t  kFrames  = 16;    // as many of a producer's frames as are kept

struct EndLine { std::string name, action, config, plays, frames; };

bool is_end_line(const std::string& l) { return l.rfind(STAND_IN, 0) == 0; }

EndLine read_end_line(const std::string& l)
{
    EndLine e;
    const size_t dot = l.find('.'), open = l.find('('), close = l.rfind(") : ");
    if (dot == std::string::npos || open == std::string::npos || close == std::string::npos || open < dot || close < open) return e;
    e.name = l.substr(3, dot - 3); e.action = l.substr(dot + 1, open - dot - 1); e.config = l.substr(open + 1, close - open - 1);
    e.plays = l.substr(close + 4);
    if (const size_t s = e.plays.find(' '); s != std::string::npos) { e.frames = e.plays.substr(s + 1); e.plays.resize(s); }
    return e;
}

std::string hex_of(const ETCS::Buffer& b)
{
    std::string out;
    char        two[3];
    for (size_t i = 0; i < b.written; ++i) { std::snprintf(two, sizeof two, "%02x", static_cast<unsigned char>(b.buf[i])); out += two; }
    return out;
}

ETCS::Buffer from_hex(const std::string& s)
{
    ETCS::Buffer b;
    for (size_t i = 0; i + 1 < s.size() && b.written < ETCS::Buffer::bufsize; i += 2)
        b.buf[b.written++] = static_cast<char>(std::stoi(s.substr(i, 2), nullptr, 16));
    return b;
}

struct EndSaid { bool ok = false; std::string answer; Lines frames, broken; };

EndSaid say_end(const std::string& line, ETCS::ExecutionContext& script)
{
    EndSaid out;
    const EndLine l = read_end_line(line);
    const auto    b = script.lookup(l.name);
    ETCS::Entity* e = b ? ETCS::resolve_bound_entity(*b) : nullptr;
    if (!e) { out.answer = "nothing is called '" + l.name + "'"; return out; }
    auto&      registry = ETCS::EventNode::getInstance().stream.module_registry;
    const auto module   = registry.find(b->module);
    if (module == registry.end() || !module->second) { out.answer = b->module + " is not loaded"; return out; }
    ETCS::ModuleBundle& bundle = module->second->catalog()[b->tag];
    const ETCS::Buffer  action(l.action);
    const auto          found = bundle.actions.find(action);
    if (found == bundle.actions.end() || !found->second.isStream) { out.answer = l.action + " is no stream of it"; return out; }
    const ETCS::WorkBundle& w = found->second;

    ETCS::Buffer config;
    config.write(ETCS::substitute_name_tokens(l.config, script).c_str());
    ETCS::SignalFlag    raised;
    ETCS::SignalContext sig;
    sig.tag = action;
    sig.interrupt = &raised;
    sig.setParent(script.sig);
    // The ring a script's own line would open; "full" gives it little room.
    ETCS::LMAXSequentialSharedPage* page = ETCS::LMAXSequentialSharedPage::allocate(e->getArena(), e->getRID(), l.plays == "full" ? 4 : 64);
    ETCS::MirrorBuffer producer(config, sig), consumer(config, sig);
    ETCS::MirrorBuffer::makePair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(producer, consumer, page, e->getRID(), e->getRID(), w.produces ? e : nullptr);
    const ETCS::TagMask pair = ETCS::resolvePairModuleMask(ETCS::Buffer(b->tag), ETCS::Buffer(b->tag));
    producer.setPairMasks(ETCS::TagMask{}, pair);
    consumer.setPairMasks(ETCS::TagMask{}, pair);
    ETCS::MBuffer transport;
    const ETCS::RID    rid = e->getRID();
    const ETCS::Buffer key = e->myConjugateKey();
    try
    {
        if (!w.produces)
        {
            consumer.packConsumer(transport);
            std::thread far([&]
            {
                for (const std::string& f : l.frames.empty() ? Lines{} : split(l.frames, ','))
                    if (!producer.writeRaw(from_hex(f))) break;
                if (l.plays == "raises") raised.store(1);
                producer.closeWrite();
            });
            struct Joined { std::thread& t; ETCS::MirrorBuffer& c; ~Joined() { c.closeRead(); t.join(); } } joined{ far, consumer };
            bundle(rid, key, action, transport, sig);
        }
        else
        {
            if (l.plays == "leaves") consumer.closeRead();
            producer.packProducer(transport);
            bundle(rid, key, action, transport, sig);
            auto nap   = [] { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
            auto quiet = [&]
            {
                for (int ms = 0; ms < kQuietMs; ++ms, nap())
                    if (consumer.hasData() || !consumer.isOpen()) return false;
                return true;
            };
            if (l.plays == "takes")
            {
                ETCS::Buffer f;
                size_t n = 0;
                for (;;)
                {
                    if (!raised.load() && (n >= kFrames || quiet())) raised.store(1);
                    if (!consumer.readRaw(f)) break;
                    if (n++ < kFrames) out.frames.push_back(hex_of(f));
                    if (w.frameBytes && f.written != w.frameBytes)
                        out.broken = { "[stream] it states a " + w.takes.toString() + " of " + std::to_string(w.frameBytes) + " bytes and sent one of " + std::to_string(f.written) };
                }
            }
            if (l.plays == "full")
            {
                for (int ms = 0; ms < kQuietMs && !page->isFull() && consumer.isOpen(); ++ms) nap();
                raised.store(1);
                producer.awaitProducers();
            }
            consumer.closeRead();
            producer.awaitProducers();
        }
        out.ok     = true;
        out.answer = "it left";
    }
    catch (const std::exception& x) { out.answer = std::string("it threw: ") + x.what(); }
    producer.awaitProducers();
    ETCS::MirrorBuffer::teardownPair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(producer, consumer, page);
    return out;
}

// ── --play: one script, in this process ────────────────────────────────────
//
// Says what each line did on `fd`: "line", its number, its status, its answer,
// the state, the values, the moves, the promises broken, and the names that
// still resolve with their flags, the state taken apart, and the frames a
// producing end sent. The number goes out alone first, so a line that never
// comes back is known.

bool is_an_end(ETCS::ExecuteStatus s) { return s == ETCS::ExecuteStatus::Vanished || s == ETCS::ExecuteStatus::Exit; }

void tell(int fd, const std::string& s) { ssize_t n = ::write(fd, s.data(), s.size()); (void)n; }

int play(const std::string& path, int fd, bool leave_at_once)
{
    ETCS::set_log_to_file(false);
    shell_startup();
    WIRE_CONTEXT();
    ETCS::ExecutionContext script(&root, &ctx);
    (void)env;

    std::ifstream file(path);
    Lines         text;
    for (std::string l; std::getline(file, l); )
        if (const size_t s = l.find_first_not_of(" \t\r"); s != std::string::npos && (l[s] != '#' || is_end_line(l))) text.push_back(l);

    Lines   names;
    Reading was;
    std::map<ETCS::RID, Watch> watch;
    for (size_t i = 0; i < text.size(); ++i)
    {
        std::istringstream            in(text[i]);
        std::vector<ETCS::ScriptLine> parsed;
        ETCS::read_script(in, parsed);
        for (const ETCS::ScriptLine& p : parsed)
            if (const auto* a = std::get_if<ETCS::CmdAcquire>(&p.cmd))           names.push_back(a->name);
            else if (const auto* c = std::get_if<ETCS::CmdChildAcquire>(&p.cmd)) names.push_back(c->name);

        tell(fd, "at\t" + std::to_string(i) + "\n");
        std::ostringstream  said;
        ETCS::ExecuteStatus status = ETCS::ExecuteStatus::Ok;
        const bool          end_line = is_end_line(text[i]);
        EndSaid             end;
        if (end_line)
        {
            ETCS::LogSinkGuard sink(&said);
            end = say_end(text[i], script);
            if (!end.ok) status = ETCS::ExecuteStatus::Error;
        }
        else
        {
            ETCS::LogSinkGuard sink(&said);
            in.clear();
            in.seekg(0);
            ETCS::run_script(in, loader.origin, script, &status);
        }
        // Told to stop from outside, and the line came back: nothing is said
        // after it, and the process leaves the way `etcs` does.
        if (g_sig_term) return drive_main_loop_then_exit(ctx, 0);
        // What an action left in its payload is its answer, and the executor's
        // last word on the line. A line that stopped the script says why.
        std::string       answer = said.str();
        const std::string mark   = status == ETCS::ExecuteStatus::Ok ? "[workFunc]: " : "stopping: ";
        const size_t      from   = answer.rfind(mark);
        answer = from == std::string::npos ? "" : answer.substr(from + mark.size());
        while (!answer.empty() && answer.back() == '\n') answer.pop_back();
        if (end_line) answer = end.answer;

        const Reading is     = read_all(names, script);
        Lines         broken = broken_promises(was, is, watch);
        broken.insert(broken.end(), end.broken.begin(), end.broken.end());
        std::string   live;
        for (const auto& n : is.named)
        {
            live += (live.empty() ? "" : ";") + n.first;
            for (const std::string& f : is.bodies.at(n.second).flags) live += "," + f;
        }
        // A line may end its own script (a window that closes ends the closure that
        // opened it). That is a place to arrive, like any other.
        const bool  ended = is_an_end(status) && is.named.empty();
        Lines       moved = moves(was, is);
        if (ended) moved.insert(moved.begin(), "ended");
        std::string claims = is.named.count("a") ? is.bodies.at(is.named.at("a")).claims : "";
        tell(fd, "line\t" + std::to_string(i) + "\t" + ETCS::execute_status_name(status)
                 + "\t" + escape(without_rids(answer, is)) + "\t" + escape((ended ? "the script ended, " : "") + state_text(is)) + "\t" + escape(value_text(is))
                 + "\t" + joined(moved, ".") + "\t" + escape(joined(broken, "\n")) + "\t" + escape(live) + "\t" + claims + "\t" + escape(joined(parts_text(is), "\x01")) + "\t" + joined(end.frames, ",") + "\n");
        if (status != ETCS::ExecuteStatus::Ok) break;
        was = is;
    }
    std::vector<ETCS::RID> running;
    for (const auto& n : was.named)
        if (const ETCS::LifetimeHold e = ETCS::etcs_hold_rid_anywhere(&ETCS::getLoader(), n.second))
            ETCS::collect_running(*e.get(), running);
    if (!running.empty()) tell(fd, "stands\n");
    tell(fd, "end\n");
    if (leave_at_once) ::_exit(0);
    // The runtime stays up while a body runs, and a signal is what closes one.
    g_sig_term = 1;
    return drive_main_loop_then_exit(ctx, 0);
}

// ── a try: one script, in a process of its own ─────────────────────────────

struct Step
{
    std::string status, answer, state, values, claims, frames;
    Lines       moved, broken;
    std::map<std::string, Lines> live;   // name to flags
    std::string held;                    // which named body holds which
    std::map<std::string, std::string> parts;   // each named body without the others
    bool fine() const { return status == "ok" || state.rfind("the script ended, ", 0) == 0; }
};

// What waits for something that did not come, and leaves when it is told to.
const char* const SIGNAL_BLOCKED = "it waits until it is told to stop, and leaves at the first signal";
constexpr int     kStops = 3;            // the third is what the watchdog cancels at

struct Outcome
{
    std::vector<Step> steps;
    bool        ended = false;           // every line was said and read
    bool        stands = false;          // something it started still ran at the end
    int         told = 0;                // how often it was told to stop, by itself leaving or from here
    bool        waited = false;          // it was still there at the limit
    bool        killed = false;          // and after every stop
    int         sig = 0, code = 0;
    std::string printed;                 // its log, and of plain etcs its stderr
    bool clean() const { return ended && !waited && !sig && !code; }
    std::string how() const
    {
        if (sig && !killed) return std::string(ended ? "the process died leaving, " : waited ? "it waits, and dies when it is told to stop, " : "") + strsignal(sig);
        if (code)           return "exit status " + std::to_string(code);
        if (waited)
        {
            const bool        cancelled = printed.find("Requesting cancellation of thread") != std::string::npos;
            const std::string what = ended ? "its process did not end" : "it did not come back";
            if (killed)    return what + (cancelled ? ", and the watchdog could not end it" : ", and it answers no signal");
            if (cancelled) return what + ": it does not answer its signal, and the watchdog ended it";
            return told == 1 ? SIGNAL_BLOCKED : what + " until it was told to stop " + std::to_string(told) + " times";
        }
        if (!ended) return "the process left in the middle of it";
        return "";
    }
};

struct Scratch
{
    fs::path dir;
    Scratch()
    {
        std::string t = (fs::temp_directory_path() / "etcs_fragments_XXXXXX").string();
        if (::mkdtemp(t.data())) dir = t;
    }
    ~Scratch() { std::error_code ec; if (!dir.empty()) fs::remove_all(dir, ec); }
};

fs::path self_path() { return fs::read_symlink("/proc/self/exe"); }

// A network of its own, with nothing in it but a loopback that is up: two tries
// never meet on a port, and none reaches a machine outside. As the same user.
constexpr int kNoNetwork = 126;

// Called between fork and exec, so by system call and not by name: open, close
// and socket are the loader's own here (core/SandboxGuard.h) and take a lock
// another thread may have held at the fork.
bool own_network(const std::string (&who)[2])
{
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) return false;
    auto say = [](const char* file, const char* text, size_t n)
    {
        const long fd = ::syscall(SYS_openat, AT_FDCWD, file, O_WRONLY, 0);
        const bool ok = fd >= 0 && ::syscall(SYS_write, fd, text, n) == static_cast<long>(n);
        ::syscall(SYS_close, fd);
        return ok;
    };
    if (!say("/proc/self/uid_map", who[0].data(), who[0].size())
     || !say("/proc/self/setgroups", "deny", 4)
     || !say("/proc/self/gid_map", who[1].data(), who[1].size())) return false;
    const long s = ::syscall(SYS_socket, AF_INET, SOCK_DGRAM, 0);
    ifreq      lo{};
    std::memcpy(lo.ifr_name, "lo", 3);
    lo.ifr_flags = IFF_UP | IFF_RUNNING;
    const bool up = s >= 0 && ::syscall(SYS_ioctl, s, SIOCSIFFLAGS, &lo) == 0;
    ::syscall(SYS_close, s);
    return up;
}

// Runs `argv` in an empty directory, its report on fd 3 if `reports`.
Outcome run_child(const Lines& argv, const fs::path& cwd, bool reports)
{
    Outcome out;
    std::error_code ec;
    fs::create_directories(cwd, ec);
    int report[2], err[2];
    if (::pipe2(report, O_CLOEXEC) != 0) { out.code = -1; return out; }
    if (::pipe2(err, O_CLOEXEC) != 0)    { ::close(report[0]); ::close(report[1]); out.code = -1; return out; }

    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    const std::string who[2] = { std::to_string(::getuid()) + " " + std::to_string(::getuid()) + " 1",
                                 std::to_string(::getgid()) + " " + std::to_string(::getgid()) + " 1" };
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (!opt.share_network && !own_network(who)) ::_exit(kNoNetwork);
        const long none = ::syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDWR, 0);
        if (none < 0 || ::chdir(cwd.c_str()) != 0) ::_exit(127);
        ::syscall(SYS_dup3, none, 0, 0);
        ::syscall(SYS_dup3, reports ? err[1] : none, 1, 0);   // the log says what the watchdog did
        ::syscall(SYS_dup3, err[1], 2, 0);
        if (reports && report[1] != 3) ::syscall(SYS_dup3, report[1], 3, 0);
        else if (reports) ::syscall(SYS_fcntl, 3, F_SETFD, 0);
        ::execv(args[0], args.data());
        ::_exit(127);
    }
    ::close(report[1]);
    ::close(err[1]);

    std::string text;
    int         sent = 0;
    if (pid > 0)
    {
        // Both ends close when the process is gone, so end of file is its end.
        auto       stop = std::chrono::steady_clock::now() + std::chrono::seconds(opt.limit_s);
        pollfd     p[2] = { { report[0], POLLIN, 0 }, { err[0], POLLIN, 0 } };
        char       buf[4096];
        while (p[0].fd >= 0 || p[1].fd >= 0)
        {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(stop - std::chrono::steady_clock::now()).count();
            if (left <= 0 || ::poll(p, 2, static_cast<int>(left)) == 0)
            {
                out.waited = true;
                if (sent == kStops) { out.killed = true; ::kill(pid, SIGKILL); break; }
                ::kill(pid, SIGTERM);
                ++sent;
                stop = std::chrono::steady_clock::now() + std::chrono::seconds(opt.limit_s);
                continue;
            }
            for (int i = 0; i < 2; ++i)
            {
                if (p[i].fd < 0 || !p[i].revents) continue;
                const ssize_t n = ::read(p[i].fd, buf, sizeof buf);
                if (n > 0) (i ? out.printed : text).append(buf, static_cast<size_t>(n));
                else p[i].fd = -1;
            }
        }
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (WIFSIGNALED(status) && !out.killed) out.sig = WTERMSIG(status);
        if (WIFEXITED(status)) out.code = WEXITSTATUS(status);
    }
    else out.code = -1;
    ::close(report[0]);
    ::close(err[0]);

    for (const std::string& l : split(text, '\n'))
    {
        const Lines f = split(l, '\t');
        if (f[0] == "end") out.ended = true;
        if (f[0] == "stands") out.stands = true;
        if (f[0] != "line" || f.size() < 12) continue;
        Step s;
        s.status = f[2]; s.answer = unescape(f[3]); s.state = unescape(f[4]); s.values = unescape(f[5]); s.claims = f[9]; s.frames = f[11];
        if (!f[6].empty()) s.moved  = split(f[6], '.');
        if (!f[7].empty()) s.broken = split(unescape(f[7]), '\n');
        if (!f[8].empty())
            for (const std::string& n : split(unescape(f[8]), ';'))
            {
                Lines w = split(n, ',');
                s.live[w[0]] = Lines(w.begin() + 1, w.end());
            }
        const Lines parts = split(unescape(f[10]), '\x01');
        s.held = parts[0];
        for (size_t i = 1; i < parts.size(); ++i) { const Lines p = split(parts[i], '\x02'); s.parts[p[0]] = p[1]; }
        out.steps.push_back(std::move(s));
    }
    out.told = sent + (reports && out.ended);   // one that said every line raises its own stop to leave
    if (!reports) out.ended = !out.waited;
    fs::remove_all(cwd, ec);
    return out;
}

const fs::path& scratch() { static Scratch s; return s.dir; }
std::atomic<size_t> g_runs{0};

Outcome try_lines(const Lines& lines)
{
    const std::string n = std::to_string(g_runs.fetch_add(1));
    const fs::path script = scratch() / (n + ".etcs");
    { std::ofstream f(script); for (const std::string& l : lines) f << l << "\n"; }
    Outcome o = run_child({ self_path().string(), "--play", script.string(), "at-once" }, scratch() / n, true);
    fs::remove(script);
    return o;
}

template <typename Do>
void in_parallel(size_t count, Do work)
{
    std::atomic<size_t> next{0};
    std::vector<std::thread> hands;
    for (unsigned j = 0; j < opt.jobs; ++j)
        hands.emplace_back([&] { for (size_t i; (i = next.fetch_add(1)) < count; ) work(i); });
    for (std::thread& h : hands) h.join();
}

std::vector<Outcome> try_all(const std::vector<Lines>& scripts)
{
    std::vector<Outcome> out(scripts.size());
    in_parallel(scripts.size(), [&](size_t i) { out[i] = try_lines(scripts[i]); });
    return out;
}

// ── the walk of one type ───────────────────────────────────────────────────

struct State
{
    std::string text;
    Lines       path, moved;             // how it is reached, and what each line moved
    std::map<std::string, Lines> live;
    std::map<std::string, std::string> stays;   // line that stays here, and its answer
    std::set<std::string> said;                 // every line said here
};

struct Move { size_t from, to; std::string line; Lines moved; size_t alike = 0; };

struct Failure
{
    Lines       path;                    // the last line is the one that failed
    Lines       moved;
    std::string what;
    size_t      alike = 0;               // other paths that end the same way
    int         again = 0, asked = 0;    // how often it did so when asked again
    bool blocked() const { return what == SIGNAL_BLOCKED; }   // it passed, and waits
};

// A published action, as its export states it.
struct Action
{
    std::string type, name, takes;
    bool        stream = false, produces = false;
    uint32_t    bytes = 0;
    Lines       values;                  // what it is given
    std::string states() const { return !stream ? "takes " + takes : std::string(produces ? "produces " : "consumes ") + takes + (bytes ? ", " + std::to_string(bytes) + " bytes" : ""); }
    // The frames it names: one, or for a consuming end each kind it takes.
    Lines frames() const
    {
        Lines out;
        std::string f;
        for (std::stringstream ss(takes); std::getline(ss >> std::ws, f, ','); ) out.push_back(f);
        return out;
    }
    // What the loader knows it by, for asking it which ends go together.
    ETCS::WorkBundle bundle() const { return { type, name, nullptr, 0, stream, produces, takes, bytes }; }
};

// What producing ends sent, by the frame they name: the shortest whole streams.
std::map<std::string, std::set<std::string>> g_sent;
std::mutex                                   g_sent_mu;
constexpr size_t kSent = 3;

void keep_sent(const std::string& frame, const std::string& frames)
{
    if (frames.empty()) return;
    std::lock_guard<std::mutex> lk(g_sent_mu);
    std::set<std::string>& kept = g_sent[frame];
    kept.insert(frames);
    if (kept.size() > kSent)
        kept.erase(std::max_element(kept.begin(), kept.end(), [](const std::string& a, const std::string& b) { return a.size() < b.size(); }));
}

// What a consuming end can be given of it.
std::set<std::string> sent_for(const Action& to)
{
    std::set<std::string> out;
    std::lock_guard<std::mutex> lk(g_sent_mu);
    for (const auto& s : g_sent)
        if (ETCS::etcs_pair_refusal(ETCS::WorkBundle("", "", nullptr, 0, true, true, s.first), to.bundle()).empty())
            out.insert(s.second.begin(), s.second.end());
    return out;
}

struct Walk
{
    std::string kind, claims;            // Module::Type, and its arrangement
    std::vector<Action> actions;
    bool        consuming = false;       // the producing ends have all been said
    std::vector<State>    states;
    std::map<std::string, size_t> at;    // state text to index
    std::vector<Move>     moves;
    std::vector<Failure>  failures;
    std::map<std::string, size_t> fell;  // a line's action and values, to how often it failed
    std::map<std::pair<std::string, std::string>, std::string> alone;   // a body alone and a line, to what it becomes
    size_t tried = 0, carried = 0, answers = 0, commute = 0;
    bool   cut = false;
};

std::string on(const std::string& tmpl, const std::string& name) { return replaced(tmpl, "$", name); }

// `verb` is the line with its arguments off: what two failures have in common.
// Of a stream end, what the stand-in played is part of it.
std::string verb_of(const std::string& line)
{
    if (is_end_line(line)) { const EndLine e = read_end_line(line); return "." + e.action + " : " + e.plays; }
    const size_t dot = line.find('.'), open = line.find('(');
    return dot == std::string::npos || open == std::string::npos ? line : line.substr(dot, open - dot);
}

void add_failure(Walk& w, Lines path, Lines moved, const std::string& what)
{
    for (Failure& f : w.failures)
        if (f.what == what && verb_of(f.path.back()) == verb_of(path.back()))
        {
            ++f.alike;
            if (path.size() < f.path.size()) { f.path = std::move(path); f.moved = std::move(moved); }
            return;
        }
    Failure f;
    f.path = std::move(path); f.moved = std::move(moved); f.what = what;
    w.failures.push_back(std::move(f));
}

// A line that has failed or waited from this many states is not said from more
// of them. One that waited counts for its action with any argument: each costs
// the whole limit.
constexpr size_t kEnough = 3;
std::string said_as(const std::string& line) { return line.substr(std::min(line.find('.'), line.size())); }
bool given_up(const Walk& w, const std::string& line)
{
    for (const std::string& as : { said_as(line), verb_of(line) })
        if (const auto f = w.fell.find(as); f != w.fell.end() && f->second >= kEnough) return true;
    return false;
}
void fell(Walk& w, const std::string& line, const Outcome& o) { ++w.fell[o.waited ? verb_of(line) : said_as(line)]; }

// A line said to one of several bodies COMMUTES with the others when it does to
// that body what it does to it alone, and nothing to any other or to who holds
// whom. The states it leads to are then every pairing of states already walked:
// they are counted and not multiplied out.
bool commutes(Walk& w, const Step& was, const Step& is, const std::string& line)
{
    const std::string name = line.substr(0, line.find('.'));
    const auto a = was.parts.find(name), b = is.parts.find(name);
    if (a == was.parts.end()) return false;
    const auto key = std::make_pair(a->second, replaced(said_as(line), "@" + name, "@$"));
    if (was.parts.size() == 1)
    {
        w.alone[key] = b == is.parts.end() ? "gone" : b->second;
        return false;
    }
    if (b == is.parts.end() || was.held != is.held || was.parts.size() != is.parts.size()) return false;
    for (const auto& p : was.parts)
        if (const auto q = is.parts.find(p.first); q == is.parts.end() || (p.first != name && q->second != p.second)) return false;
    const auto known = w.alone.find(key);
    return known != w.alone.end() && known->second == b->second;
}

// The state `o` ended in, new or known. npos when the limit on states is met.
size_t arrive(Walk& w, const Lines& path, Lines moved, const Step& last)
{
    const auto known = w.at.find(last.state);
    if (known != w.at.end()) return known->second;
    if (w.states.size() >= opt.states) { w.cut = true; return std::string::npos; }
    State s;
    s.text = last.state; s.path = path; s.moved = std::move(moved); s.live = last.live;
    w.at[s.text] = w.states.size();
    w.states.push_back(std::move(s));
    return w.states.size() - 1;
}

void add_move(Walk& w, size_t from, size_t to, const std::string& line, const Lines& moved)
{
    for (Move& m : w.moves)
        if (m.from == from && m.to == to && verb_of(m.line) == verb_of(line) && m.line.substr(0, m.line.find('.')) == line.substr(0, line.find('.')))
        { ++m.alike; return; }
    w.moves.push_back({ from, to, line, moved, 0 });
}

// What went wrong with the last line of a try, or "" if nothing did.
std::string wrong(const Outcome& o, size_t lines)
{
    if (o.steps.size() < lines || !o.ended) { const std::string h = o.how(); return h.empty() ? "it was not reached" : h; }
    const Step& s = o.steps.back();
    if (!s.fine()) return "it stopped the script (" + s.status + "): " + s.answer;
    return "";
}

// Every line in `say(state)` from every state in the frontier, until no new
// state turns up.
void spread(Walk& w, std::vector<size_t> frontier, const std::function<Lines(const State&)>& say)
{
    while (!frontier.empty())
    {
        std::vector<Lines>                           scripts;
        std::vector<std::pair<size_t, std::string>>  what;
        for (size_t s : frontier)
            for (const std::string& line : say(w.states[s]))
            {
                if (given_up(w, line) || !w.states[s].said.insert(line).second) continue;
                if (w.tried + scripts.size() >= opt.tries) { w.cut = true; break; }
                Lines path = w.states[s].path;
                path.push_back(line);
                scripts.push_back(std::move(path));
                what.emplace_back(s, line);
            }
        w.tried += scripts.size();
        const std::vector<Outcome> done = try_all(scripts);
        std::vector<size_t> next;
        for (size_t i = 0; i < done.size(); ++i)
        {
            const size_t   from = what[i].first;
            const Outcome& o    = done[i];
            const size_t   n    = scripts[i].size();
            if (o.steps.size() + 1 >= n && n >= 2 && o.steps[n - 2].state != w.states[from].text)
            {
                add_failure(w, w.states[from].path, w.states[from].moved, "the same lines led to another state this time: " + o.steps[n - 2].state);
                continue;
            }
            Lines moved = w.states[from].moved;
            if (o.steps.size() == n) moved.insert(moved.end(), o.steps.back().moved.begin(), o.steps.back().moved.end());
            if (const std::string bad = wrong(o, n); !bad.empty())
            {
                fell(w, what[i].second, o);
                add_failure(w, scripts[i], moved, bad);
                continue;
            }
            const Step& last = o.steps.back();
            for (const std::string& b : last.broken) add_failure(w, scripts[i], moved, b);
            if (is_end_line(what[i].second))
                for (const Action& a : w.actions) if (a.name == read_end_line(what[i].second).action) keep_sent(a.takes, last.frames);
            if (last.state == w.states[from].text) { w.states[from].stays[what[i].second] = last.answer; continue; }
            if (n >= 2 && commutes(w, o.steps[n - 2], last, what[i].second)) { ++w.commute; continue; }
            const size_t before = w.states.size();
            const size_t to     = arrive(w, scripts[i], moved, last);
            if (to == std::string::npos) continue;
            if (to == before) next.push_back(to);
            add_move(w, from, to, what[i].second, last.moved);
        }
        frontier = std::move(next);
    }
}

Lines tour_of(const Walk& w, const State& s)
{
    Lines path = s.path;
    for (const auto& l : s.stays) if (!given_up(w, l.first)) path.push_back(l.first);
    return path;
}

// Says every line that stays in a state, in one process. Where the state moves
// after all, a value carried it there: the lines that were needed are kept, and
// the state it reached is returned if it is new.
std::vector<size_t> ask_values(Walk& w, size_t s)
{
    std::vector<size_t> found;
    for (int round = 0; round < 16; ++round)
    {
        const Lines   path = tour_of(w, w.states[s]);
        const size_t  head = w.states[s].path.size();
        if (path.size() <= head + 1) break;
        ++w.tried;
        const Outcome o = try_lines(path);
        size_t bad = head;
        while (bad < o.steps.size() && o.steps[bad].fine() && o.steps[bad].state == w.states[s].text) ++bad;
        if (bad == path.size() && o.ended)
        {
            for (size_t i = head; i < path.size(); ++i) w.answers += o.steps[i].answer != w.states[s].stays[path[i]];
            break;
        }
        if (bad >= path.size()) break;

        // Keep a line only if leaving it out loses the outcome.
        const bool        failed = bad >= o.steps.size() || !o.steps[bad].fine();
        const std::string want = failed ? wrong(o, bad + 1) : o.steps[bad].state;
        Lines keep(path.begin(), path.begin() + static_cast<long>(bad) + 1);
        auto is_it = [&](const Lines& l, const Outcome& t)
        {
            return failed ? wrong(t, l.size()) == want : t.steps.size() == l.size() && t.steps.back().state == want;
        };
        auto same = [&](const Lines& l) { ++w.tried; return is_it(l, try_lines(l)); };

        // One line before it is usually enough, and those are tried all at once.
        std::vector<Lines> pairs;
        for (size_t i = head; i + 1 < keep.size(); ++i)
        {
            Lines l(keep.begin(), keep.begin() + static_cast<long>(head));
            l.push_back(keep[i]);
            l.push_back(keep.back());
            pairs.push_back(std::move(l));
        }
        w.tried += pairs.size();
        const std::vector<Outcome> pair = try_all(pairs);
        for (size_t i = 0; i < pairs.size(); ++i) if (is_it(pairs[i], pair[i])) { keep = pairs[i]; break; }
        for (size_t size = std::max<size_t>(1, (keep.size() - head) / 2); size; size /= 2)
            for (size_t i = head; i + 1 < keep.size(); )
            {
                const size_t n = std::min(size, keep.size() - 1 - i);
                Lines less = keep;
                less.erase(less.begin() + static_cast<long>(i), less.begin() + static_cast<long>(i + n));
                if (same(less)) keep = std::move(less); else i += n;
            }

        ++w.tried;
        const Outcome k = try_lines(keep);
        Lines moved;
        for (const Step& st : k.steps) moved.insert(moved.end(), st.moved.begin(), st.moved.end());
        w.states[s].stays.erase(path[bad]);
        if (failed) { fell(w, path[bad], o); add_failure(w, keep, moved, want); continue; }
        if (k.steps.size() != keep.size() || k.steps.back().state != want)
        { add_failure(w, keep, moved, "the same lines led to another state this time"); continue; }
        ++w.carried;
        const size_t before = w.states.size();
        const size_t to     = arrive(w, keep, moved, k.steps.back());
        if (to == std::string::npos) continue;
        if (to == before) found.push_back(to);
        w.moves.push_back({ s, to, joined(Lines(keep.begin() + static_cast<long>(head), keep.end()), "\n"), k.steps.back().moved, 0 });
    }
    return found;
}

// The streams a consuming end is given: none, then what a producing end of its
// frame sent, whole and cut off after its first frame, then what is no such
// frame. Where nobody sent one, a stated size is filled instead.
Lines streams_for(const Action& a)
{
    Lines out{ "sends", "raises" };
    std::set<std::string> frames{ "sends 00", "sends " + std::string(2 * ETCS::Buffer::bufsize, 'f') };
    for (const std::string& f : sent_for(a))
    {
        frames.insert("sends " + f);
        frames.insert("sends " + f.substr(0, f.find(',')));
        frames.insert("raises " + f);
    }
    if (a.bytes)
        for (const char* byte : { "00", "01", "ff" })
        {
            std::string f;
            for (uint32_t i = 0; i < a.bytes; ++i) f += byte;
            frames.insert("sends " + f);
        }
    out.insert(out.end(), frames.begin(), frames.end());
    return out;
}

// One body, alone: every published action with its values, and every end of a
// stream with everything the other end can do.
Lines said_alone(const Walk& w, const State& s)
{
    Lines out;
    if (!s.live.count("a")) return out;
    for (const Action& a : w.actions)
        if (!a.stream)
            for (const std::string& v : a.values) out.push_back(on("$." + a.name + "(" + v + ")", "a"));
        else if (a.produces)
            for (const std::string& v : a.values)
                for (const char* plays : { "takes", "full", "leaves" }) out.push_back(on(STAND_IN + ("$." + a.name) + "(" + v + ") : " + plays, "a"));
        else if (w.consuming)
            for (const std::string& plays : streams_for(a)) out.push_back(STAND_IN + ("a." + a.name) + "(x) : " + plays);
    for (const std::string& l : opt.lines) out.push_back(on(l, "a"));
    for (const std::string& f : s.live.at("a")) out.push_back("a.unflag(" + f + ")");
    return out;
}

void walk_alone(Walk& w, std::vector<size_t> next)
{
    auto alone = [&w](const State& s) { return said_alone(w, s); };
    while (!next.empty())
    {
        const size_t from = w.states.size();
        spread(w, next, alone);
        std::vector<size_t> ask = next;
        for (size_t s = from; s < w.states.size(); ++s) if (std::find(ask.begin(), ask.end(), s) == ask.end()) ask.push_back(s);
        next.clear();
        for (size_t s : ask)
            for (size_t n : ask_values(w, s)) next.push_back(n);
    }
}

void walk_type(Walk& w)
{
    const Lines   first{ "spawn " + w.kind + " a" };
    const Outcome o = try_lines(first);
    if (const std::string bad = wrong(o, 1); !bad.empty()) { add_failure(w, first, {}, bad); return; }
    w.claims = o.steps[0].claims.empty() ? "none" : o.steps[0].claims;
    arrive(w, first, o.steps[0].moved, o.steps[0]);
    walk_alone(w, { 0 });
    if (!opt.members) return;

    // Holding others of its own kind: the lines that moved a state above or an
    // Order key, said to any of them. This is where one body's walk is chained
    // to another's, and where the sibling order is a state.
    std::set<std::string> chain;
    for (const Move& m : w.moves)
        if (m.line.find('\n') == std::string::npos && m.line.find(".unflag(") == std::string::npos && !is_end_line(m.line)) chain.insert(m.line);
    if (("+" + w.claims + "+").find("+Orderable+") != std::string::npos)
        for (const auto& l : w.states[0].stays)
        {
            if (is_end_line(l.first)) continue;
            const Outcome t = try_lines({ w.states[0].path[0], l.first });
            ++w.tried;
            auto key = [](const Step& s) { const size_t i = s.values.find("Orderable:"); return s.values.substr(i, s.values.find(' ', i) - i); };
            if (t.steps.size() == 2 && key(t.steps[0]) != key(t.steps[1])) chain.insert(l.first);
        }
    auto held = [&w, &chain](const State& s)
    {
        Lines out;
        size_t names = 0;
        for (const std::string& l : s.path) names += l.rfind("spawn ", 0) == 0 || l.find(".spawn(") != std::string::npos;
        if (s.live.count("a") && names <= opt.members)
            out.push_back("a.spawn(" + w.kind + " " + std::string(1, static_cast<char>('a' + names)) + ")");
        if (names > 1)
            for (const auto& n : s.live)
            {
                for (const std::string& l : chain)
                    out.push_back(n.first + replaced(l.substr(1), "@a", "@" + n.first));
                for (const std::string& f : n.second) out.push_back(n.first + ".unflag(" + f + ")");
            }
        return out;
    };
    std::vector<size_t> all;
    for (size_t s = 0; s < w.states.size(); ++s) all.push_back(s);
    spread(w, all, held);
}

// The consuming ends, once every producing end asked for has been said: what the
// one sent is what the other is given.
void walk_consumers(Walk& w)
{
    if (std::none_of(w.actions.begin(), w.actions.end(), [](const Action& a) { return a.stream && !a.produces; })) return;
    w.consuming = true;
    std::vector<size_t> alone;
    for (size_t s = 0; s < w.states.size(); ++s)
        if (std::count_if(w.states[s].path.begin(), w.states[s].path.end(), [](const std::string& l) { return l.find("spawn") != std::string::npos; }) == 1) alone.push_back(s);
    walk_alone(w, alone);
}

// ── writing ────────────────────────────────────────────────────────────────

struct Written { fs::path file; bool failing; };

// Named by what it walks, in order; the hash tells two of one name apart.
std::string name_of(const Lines& moved, const std::string& tail, const Lines& path)
{
    Lines words;
    for (const std::string& m : moved)
        if (words.empty() || words.back() != m) words.push_back(m);
    std::string s = joined(words, ".") + tail;
    if (s.size() > 120) s = s.substr(0, 117) + "...";
    return (s.empty() ? "nothing" : s) + "-" + hashed(joined(path, "\n")).substr(0, 8) + ".etcs";
}

Written write_fragment(const Walk& w, const Lines& path, const Lines& moved, const std::string& tail,
                       const std::string& state, const Lines& notes, const std::string& fails)
{
    const bool blocked = fails == SIGNAL_BLOCKED, failing = !fails.empty() && !blocked;
    fs::path dir = opt.out / (failing ? "failing" : "") / (w.claims.empty() ? "unmade" : w.claims);
    fs::create_directories(dir);
    const fs::path file = dir / name_of(moved, tail, path);
    std::ofstream  f(file);
    f << "#!/usr/bin/env etcs\n";
    for (const std::string& n : notes) f << "# " << n << "\n";
    if (std::any_of(path.begin(), path.end(), is_end_line))
        f << "# a line that begins with #~ is said by Run_FragmentLoader alone: one end of a stream, and what a stand-in plays at the other\n";
    if (blocked)      f << "# signal blocked: " << fails << "\n";
    else if (failing) f << "# fails: " << escape(fails) << "\n";
    else              f << "# ends: " << escape(state) << "\n";
    f << "\n";
    for (const std::string& l : path) f << l << "\n";
    return { file, failing };
}

std::vector<Written> write_walk(const Walk& w)
{
    std::vector<Written> out;
    std::set<std::string> have;
    auto write = [&](const Lines& path, const Lines& moved, const std::string& tail, const std::string& state, const Lines& notes)
    { if (have.insert(joined(path, "\n")).second) out.push_back(write_fragment(w, path, moved, tail, state, notes, "")); };
    for (const State& s : w.states)
        write(s.path, s.moved, "", s.text, { "the shortest path to this state" });
    for (const Move& m : w.moves)
    {
        Lines path = w.states[m.from].path, moved = w.states[m.from].moved;
        for (const std::string& l : split(m.line, '\n')) path.push_back(l);
        moved.insert(moved.end(), m.moved.begin(), m.moved.end());
        Lines notes{ "one move: the last line" };
        if (m.line.find('\n') != std::string::npos)
            notes[0] = "one move, carried by a value: the last line does nothing here without the ones before it";
        if (m.alike) notes.push_back(std::to_string(m.alike) + " more of the values tried do the same");
        write(path, moved, "", w.states[m.to].text, notes);
    }
    for (const State& s : w.states)
        if (tour_of(w, s).size() > s.path.size())
            write(tour_of(w, s), s.moved, ".stays-" + std::to_string(tour_of(w, s).size() - s.path.size()), s.text,
                  { "every line that was tried here and leaves this state as it is" });
    for (const Failure& f : w.failures)
    {
        Lines notes{ f.blocked() ? "the last line is the one that waits" : "the last line is the one that fails" };
        if (f.alike) notes.push_back(std::to_string(f.alike) + " more tries of this action end the same way");
        notes.push_back("asked again " + std::to_string(f.asked) + " times, it did so " + std::to_string(f.again));
        out.push_back(write_fragment(w, f.path, f.moved, f.blocked() ? ".blocked" : ".fails", "", notes, f.what));
    }
    return out;
}

// ── --replay ───────────────────────────────────────────────────────────────
//
// Two new processes per fragment. One is this loader, which reads the state it
// ends in and then leaves the way `etcs` does; the other is plain `etcs`, which
// must run every line and exit. It stays up while a body runs, so a script that
// leaves one gets a Delete for what it named. One that is signal blocked has to
// wait again in both, and leave at the first signal in both.

struct Replayed { bool good = false, blocked = false; std::string what; };

Replayed replay(const fs::path& file, bool as_written = true)
{
    std::string ends, fails;
    Lines       lines;
    {
        std::ifstream f(file);
        for (std::string l; std::getline(f, l); )
            if (l.rfind("# ends: ", 0) == 0)       ends  = unescape(l.substr(8));
            else if (l.rfind("# fails: ", 0) == 0) fails = unescape(l.substr(9));
            else if (l.rfind("# signal blocked: ", 0) == 0) fails = l.substr(18);
            else if (!l.empty() && (l[0] != '#' || is_end_line(l))) lines.push_back(l);
    }
    const std::string n    = "r" + std::to_string(g_runs.fetch_add(1));
    const std::string path = fs::absolute(file).string();
    const fs::path    etcs = self_path().parent_path() / "etcs";
    Replayed r;
    const Outcome o = run_child({ self_path().string(), "--play", path, "leave" }, scratch() / n, true);
    if (!fails.empty() && as_written)
    {
        std::string now = wrong(o, lines.size());
        if (now.empty())
            for (const std::string& b : o.steps.back().broken) if (b == fails) now = b;
        if (now.empty() && !ends.empty()) now = replay(file, false).what;
        r.good    = now == fails;
        r.blocked = fails == SIGNAL_BLOCKED;
        r.what    = now.empty() ? (r.blocked ? "it does not wait this time" : "it does not fail this time") : now;
        if (r.good && r.blocked && fs::exists(etcs) && !is_end_line(lines.back()))
            if (const std::string how = run_child({ etcs.string(), path }, scratch() / (n + "e"), false).how(); how != fails)
                { r.good = false; r.what = "plain etcs: " + (how.empty() ? "it does not wait" : how); }
        return r;
    }
    if (const std::string bad = wrong(o, lines.size()); !bad.empty()) { r.what = bad; return r; }
    if (o.steps.back().state != ends) { r.what = "it ended in another state: " + o.steps.back().state; return r; }
    if (!o.clean()) { r.what = o.how(); return r; }

    if (fs::exists(etcs))
    {
        // One that leaves something running stays up for it, so there it also
        // deletes what it named, the last one first.
        std::string said = path;
        if (o.stands)
        {
            said = (scratch() / (n + ".etcs")).string();
            std::ofstream f(said);
            for (const std::string& l : lines) f << l << "\n";
            const auto& live = o.steps.back().live;
            for (auto name = live.rbegin(); name != live.rend(); ++name) f << name->first << ".Delete()\n";
        }
        const Outcome p = run_child({ etcs.string(), said }, scratch() / (n + "e"), false);
        const size_t  s = p.printed.find("stopping: ");
        if (!p.clean())                       { r.what = "plain etcs: " + p.how(); return r; }
        if (s != std::string::npos && o.steps.back().status == "ok") { r.what = "plain etcs: " + p.printed.substr(s, p.printed.find('\n', s) - s); return r; }
    }
    // Same lines, same state: the values beside it are compared by a second go.
    const Outcome again = run_child({ self_path().string(), "--play", path, "at-once" }, scratch() / (n + "v"), true);
    if (again.steps.size() == o.steps.size())
        for (size_t i = 0; i < o.steps.size(); ++i)
            if (again.steps[i].values != o.steps[i].values || again.steps[i].answer != o.steps[i].answer)
            { r.what = "values differ from run to run after: " + lines[i]; break; }
    r.good = true;
    return r;
}

// A fragment that reaches its state and then goes wrong, now or then, is filed
// with the ones that fail, under both words.
void set_apart(const fs::path& file, const std::string& what, int again)
{
    std::string text;
    {
        std::ifstream f(file);
        for (std::string l; std::getline(f, l); )
        {
            const bool waits = l.rfind("# signal blocked: ", 0) == 0;
            if (waits || l.rfind("# ends: ", 0) == 0)
                text += "# asked again " + std::to_string(kAskAgain) + " times, it did so " + std::to_string(again) + "\n# fails: " + escape(what) + "\n";
            if (!waits) text += l + "\n";
        }
    }
    std::string name = file.filename().string();
    name.insert(name.rfind('-'), ".fails");
    const fs::path to = opt.out / "failing" / fs::relative(file.parent_path(), opt.out);
    fs::create_directories(to);
    std::ofstream(to / name) << text;
    fs::remove(file);
}

int replay_all(const std::vector<fs::path>& files, bool walked, std::ostream& out)
{
    std::vector<Replayed> done(files.size());
    in_parallel(files.size(), [&](size_t i)
    {
        done[i] = replay(files[i]);
        if (done[i].good) return;
        int again = 0;
        for (int n = 0; n < kAskAgain; ++n) again += !replay(files[i]).good;
        if (walked) set_apart(files[i], done[i].what, again);
        done[i].what += "\n           asked again " + std::to_string(kAskAgain) + " times, " + std::to_string(again) + " did not end as written";
    });
    size_t bad = 0, values = 0, blocked = 0;
    for (size_t i = 0; i < files.size(); ++i)
    {
        blocked += done[i].good && done[i].blocked;
        if (!done[i].good) { ++bad; out << "  DIFFERS  " << files[i].string() << "\n           " << done[i].what << "\n"; }
        else if (done[i].what.rfind("values differ", 0) == 0) { ++values; out << "  values   " << files[i].string() << "\n           " << done[i].what << "\n"; }
    }
    out << "replayed " << files.size() << ": " << files.size() - bad << " as written, " << blocked << " of them signal blocked, " << bad << " not; in "
        << values << " a value differs from run to run\n";
    return bad ? 1 : 0;
}

// ── the summary ────────────────────────────────────────────────────────────

void describe(const Walk& w, std::ostream& out)
{
    const auto blocked = std::count_if(w.failures.begin(), w.failures.end(), [](const Failure& f) { return f.blocked(); });
    out << w.kind << "  [" << w.claims << "]\n"
        << "  " << w.states.size() << " states, " << w.moves.size() << " moves, " << w.failures.size() - static_cast<size_t>(blocked) << " failing, "
        << blocked << " signal blocked, "
        << w.actions.size() << " actions, " << w.tried << " tries, "
        << (w.cut ? "CUT at a limit" : "closed over the lines tried") << "\n";
    for (const Action& a : w.actions)
        if (a.stream)
            out << "  " << a.name << " " << a.states()
                << (a.produces || !sent_for(a).empty() ? "" : a.bytes ? ": nobody sent one here, so it was given filled ones" : ": nobody sent one here") << "\n";
    if (w.carried) out << "  " << w.carried << " moves were carried by a value\n";
    if (w.commute) out << "  " << w.commute << " moves commute with the other bodies held, and were not multiplied out\n";
    if (w.answers) out << "  " << w.answers << " answers depend on a value, not on the state\n";
    for (size_t i = 0; i < w.states.size(); ++i) out << "    (" << i << ") " << escape(w.states[i].text) << "\n";
    for (const Move& m : w.moves)
        out << "    (" << m.from << ") -> (" << m.to << ")  " << replaced(m.line, "\n", " ; ")
            << (m.alike ? "  and " + std::to_string(m.alike) + " like it" : "") << "\n";
    for (const Failure& f : w.failures)
        out << (f.blocked() ? "    BLOCKED  " : "    FAILS  ") << joined(f.path, " ; ") << "\n           " << escape(f.what)
            << (f.alike ? "  (and " + std::to_string(f.alike) + " like it)" : "") << ", again " << f.again << " of " << f.asked << "\n";
    out << "\n";
    out.flush();
}

int help(const char* self)
{
    std::printf("%s <Module>[::<Type>] ...      walk each type, write its fragments, replay them\n"
                "%s --replay <dir or file> ...  replay fragments: 0 when all end as written\n\n"
                "  --out <dir>      where fragments go                     (%s)\n"
                "  --states <n>     stop a type at this many states        (%zu)\n"
                "  --tries <n>      stop a type at this many tries         (%zu)\n"
                "  --members <n>    bodies of its own kind a body holds    (%zu)\n"
                "  --jobs <n>       processes at once                      (%u)\n"
                "  --limit <s>      tell a process to stop that has not ended, up to three\n"
                "                   times this far apart, then kill it     (%d)\n"
                "  --line '<line>'  try this line too, $ for the body; repeatable,\n"
                "                   e.g. '$.RowProduce(select 1) -> $.RowConsume()'\n"
                "                   (streams are said an end at a time without it)\n"
                "  --value '<text>' try this too with each action that takes a Buffer; repeatable,\n"
                "                   e.g. 'select 1'\n"
                "  --pairs          the scripts named after the modules: does each pair wired in\n"
                "                   them name one frame. Walks nothing\n"
                "  --ring           every state of a ring of two slots. Walks nothing else\n"
                "  --no-replay      write only\n"
                "  --share-network  where the system gives no private networks: one process\n"
                "                   at a time, on this machine's own network\n\n"
                "An action that states its fields is given values of their types, one field at a\n"
                "time. One that takes a Buffer is tried with:\n",
                self, self, opt.out.c_str(), opt.states, opt.tries, opt.members, opt.jobs, opt.limit_s);
    for (const char* v : VALUES) std::printf("  (%s)\n", v);
    std::printf("where $ is the body it is said to. Traits read:");
    for (const char* f : FAMILIES) std::printf(" %s", f);
    std::printf("\n");
    return 0;
}

// A Root that leaves a module empty has it unloaded a moment later, on a thread
// of its own. Those finish first, so that no module is let go of twice at once.
void let_modules_go()
{
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    unload_modules();
}

// The types a module can make, with their published actions.
bool catalog(const std::string& module, const std::string& only, std::vector<Walk>& out)
{
    WIRE_CONTEXT();
    if (!ETCS::resolve_module(module, loader, env.root_entity)) return false;
    auto& registry = ETCS::EventNode::getInstance().stream.module_registry;
    auto  it       = registry.find(module);
    if (it == registry.end() || !it->second) return false;
    std::vector<Walk> found;
    for (const auto& t : it->second->catalog())
    {
        if (!only.empty() && t.first != only) continue;
        Walk w;
        w.kind = module + "::" + t.first;
        for (const auto& a : t.second.actions)
        {
            Action x;
            x.type = t.first; x.name = a.first.toString(); x.takes = a.second.takes.toString(); x.bytes = a.second.frameBytes;
            x.stream = a.second.isStream; x.produces = a.second.produces;
            x.values = arguments_for(x.stream ? "Buffer" : x.takes);
            w.actions.push_back(std::move(x));
        }
        std::sort(w.actions.begin(), w.actions.end(), [](const Action& a, const Action& b) { return a.name < b.name; });
        found.push_back(std::move(w));
    }
    std::sort(found.begin(), found.end(), [](const Walk& a, const Walk& b) { return a.kind < b.kind; });
    for (Walk& w : found) out.push_back(std::move(w));
    (void)ctx;
    return !found.empty();
}

// ── --pairs: do two wired ends name one frame ──────────────────────────────

// Every `a.X() -> b.Y()` in the scripts, against the modules beside this loader.
// A name's type is where the script says it: spawn, attach, ensure or requires.
int check_pairs(const Lines& scripts)
{
    std::vector<Walk> types;
    for (const auto& f : fs::directory_iterator(self_path().parent_path()))
        if (f.path().extension() == DL_EXTENSION) catalog(f.path().stem().string(), "", types);
    std::map<std::string, const Walk*> by_tag;
    for (const Walk& w : types) by_tag[w.kind.substr(w.kind.find("::") + 2)] = &w;
    auto action = [&by_tag](const std::string& tag, const std::string& name) -> const Action*
    {
        const auto t = by_tag.find(tag);
        if (t != by_tag.end()) for (const Action& a : t->second->actions) if (a.stream && a.name == name) return &a;
        if (t != by_tag.end()) return nullptr;
        // A line on an entity its caller names, or known by a trait: what every
        // stream of that name states, when they all state the same.
        const Action* all = nullptr;
        for (const auto& k : by_tag)
            for (const Action& a : k.second->actions)
                if (!a.stream || a.name != name) continue;
                else if (!all) all = &a;
                else if (all->takes != a.takes || all->produces != a.produces) return nullptr;
        return all;
    };

    std::map<std::string, std::pair<Lines, Lines>> frames;
    for (const auto& t : by_tag)
        for (const Action& a : t.second->actions)
            for (const std::string& f : a.stream ? a.frames() : Lines()) (a.produces ? frames[f].first : frames[f].second).push_back(t.first + "." + a.name + (a.bytes ? ":" + std::to_string(a.bytes) : ""));
    for (const auto& f : frames)
        std::cout << f.first << "\n    from " << (f.second.first.empty() ? "nobody" : joined(f.second.first, ", "))
                  << "\n    to   " << (f.second.second.empty() ? "nobody" : joined(f.second.second, ", ")) << "\n";
    std::cout << "\n";

    std::vector<fs::path> files;
    for (const std::string& s : scripts)
        if (!fs::is_directory(s)) files.push_back(s);
        else for (const auto& e : fs::recursive_directory_iterator(s)) if (e.path().extension() == ".etcs") files.push_back(e.path());
    std::sort(files.begin(), files.end());

    size_t agree = 0, differ = 0, unknown = 0;
    for (const fs::path& f : files)
    {
        std::ifstream                 in(f);
        std::vector<ETCS::ScriptLine> lines;
        ETCS::read_script(in, lines);
        std::map<std::string, std::string> tag_of;
        for (const ETCS::ScriptLine& l : lines)
        {
            if (const auto* a = std::get_if<ETCS::CmdAcquire>(&l.cmd))           tag_of[a->name] = a->tag;
            else if (const auto* c = std::get_if<ETCS::CmdChildAcquire>(&l.cmd)) tag_of[c->name] = c->tag;
            else if (const auto* r = std::get_if<ETCS::CmdRequires>(&l.cmd))
            { for (const std::string& t : r->tags) if (by_tag.count(t)) tag_of[r->name] = t; }
            const auto* s = std::get_if<ETCS::CmdAction>(&l.cmd);
            if (!s || !s->is_stream) continue;
            const Action* from = action(tag_of[s->receiver], s->action);
            const Action* to   = action(tag_of[s->consumer_receiver], s->consumer_action);
            const std::string pair = tag_of[s->receiver] + "." + s->action + " -> " + tag_of[s->consumer_receiver] + "." + s->consumer_action
                                   + "    " + f.string() + ":" + std::to_string(l.number);
            if (!from || !to)              { ++unknown; std::cout << "  UNKNOWN  " << pair << "\n"; }
            else if (const std::string why = ETCS::etcs_pair_refusal(from->bundle(), to->bundle()); !why.empty())
            { ++differ; std::cout << "  REFUSED  " << why << "    " << f.string() << ":" << l.number << "\n"; }
            else ++agree;
        }
    }
    std::cout << agree + differ + unknown << " pairs in " << files.size() << " scripts: " << agree << " name one frame, " << differ << " do not, "
              << unknown << " name an entity or an action not known here\n";
    let_modules_go();
    return differ ? 1 : 0;
}

// ── --ring: every state of a two-slot ring ─────────────────────────────────
//
// The ring under every pair of one type (LMAXSequentialSharedPage), through the
// MirrorBuffer halves that use it: two writers, one reader, two slots. The steps
// are the ring's own: a writer claims, publishes, or does both (writeRaw), and
// closes; the reader reads, and leaves. All are tried in every order, one at a
// time on one thread, so what is exhausted is their order and not the order of
// the loads and stores inside one.
//
// A state is what can still be told apart: which slot is next, each frame in the
// ring with whose it is and whether it is published, who holds a claim, who has
// closed. Beside the ring runs a plain list saying what the contract promises,
// and after every step the two are asked the same questions.

struct RingOwner : virtual public ETCS::Entity { WIRE_TYPE_IDENTITY(RingOwner); };

struct Ring
{
    struct Slot { char whose; std::string text; bool published; };

    ETCS::LMAXSequentialSharedPage* page;
    ETCS::MirrorBuffer a{ ETCS::Buffer(""), {} }, b{ ETCS::Buffer(""), {} }, reader{ ETCS::Buffer(""), {} };
    ETCS::Buffer       held[2];                  // a claimed frame, until it is published
    uint64_t           claim[2] = { UINT64_MAX, UINT64_MAX };
    // what the contract says of it
    std::deque<Slot>   in;
    bool               closed[2] = { false, false }, left = false;
    uint64_t           reads = 0, writes = 0;
    std::string        wrong;

    // The typed call's own way (Entity::call): makePair, then each half crosses
    // packed, a producing one once per writer.
    explicit Ring(RingOwner& owner)
        : page(ETCS::LMAXSequentialSharedPage::allocate(owner.getArena(), 2, 2))
    {
        ETCS::MirrorBuffer p(ETCS::Buffer(""), {}), c(ETCS::Buffer(""), {});
        ETCS::MirrorBuffer::makePair<ETCS::StrategyLMAX, ETCS::LMAXSequentialSharedPage>(p, c, page, 1, 2, &owner);
        ETCS::MBuffer first, second, third;
        p.packProducer(first);
        p.packProducer(second);
        c.packConsumer(third);
        if (!a.unpack(first, &owner) || !b.unpack(second, &owner) || !reader.unpack(third, &owner)) wrong = "a half did not unpack";
    }

    bool over() const { return left || (closed[0] && closed[1]); }
    bool full() const { return in.size() == 2; }

    std::string state() const
    {
        std::string s = std::to_string(reads % 2) + "|";
        for (const Slot& f : in) s += f.published ? f.whose : static_cast<char>(f.whose + 32);
        return s + (closed[0] ? "|A closed" : "") + (closed[1] ? "|B closed" : "") + (left ? "|reader left" : "");
    }

    Lines steps() const
    {
        Lines out;
        for (int w : { 0, 1 })
        {
            const std::string n(1, static_cast<char>('A' + w));
            if (closed[w]) continue;
            if (claim[w] != UINT64_MAX) { out.push_back(n + " publishes"); continue; }
            out.push_back(n + " claims");
            if (!full() || over()) out.push_back(n + " writes");   // writeRaw waits for room, so not when there is none
            out.push_back(n + " closes");
        }
        if (!left) { out.push_back("it reads"); out.push_back("the reader leaves"); }
        return out;
    }

    void must(bool ok, const std::string& what) { if (!ok && wrong.empty()) wrong = what; }

    // Two ways to one state must have left the ring the same, so every step asks
    // it for all it holds: a frame is there once it and all before it are published.
    void say(const std::string& step)
    {
        if (!wrong.empty()) return;   // a broken ring may never answer
        step_once(step);
        bool ready = true;
        for (size_t i = 0; i < in.size(); ++i)
        {
            ready = ready && in[i].published;
            const ETCS::LBuffer* at = page->acquireRead(reads + i);
            must(ready == (at != nullptr), ready ? "a published frame is not there to read" : "a frame is there before it is published");
            const ETCS::Buffer* frame = nullptr;
            if (at) std::memcpy(&frame, at->buf, sizeof frame);
            if (ready && at) must(frame->toString() == in[i].text, "'" + frame->toString() + "' lies where '" + in[i].text + "' was written");
        }
        must(page->isFull() == full(), "the ring and the contract differ on whether there is room");
        must(page->tombstoned.load() == over(), "the ring and the contract differ on whether it is over");
    }

    void step_once(const std::string& step)
    {
        const int w = step[0] == 'B';
        ETCS::MirrorBuffer& half = w ? b : a;
        const char whose = static_cast<char>('A' + w);
        const std::string text = std::string(1, whose) + std::to_string(writes);
        if (step == "it reads")
        {
            const bool ready = !in.empty() && in.front().published;
            if (!ready && !over()) return;                          // it would wait
            if (!ready && !in.empty()) return;                      // closed over a claim: its writer still has to publish
            ETCS::Buffer got;
            const bool some = reader.readRaw(got);
            must(some == ready, ready ? "a published frame was not read" : "a frame came after the end");
            if (some && ready)
            {
                must(got.toString() == in.front().text, "read '" + got.toString() + "' where '" + in.front().text + "' was next");
                in.pop_front();
                ++reads;
            }
        }
        else if (step == "the reader leaves") { reader.closeRead(); left = true; }
        else if (step.find("closes") != std::string::npos) { half.closeWrite(); closed[w] = true; }
        else if (step.find("publishes") != std::string::npos)
        {
            ETCS::LBuffer      at;
            const ETCS::Buffer* p = &held[w];
            std::memcpy(at.buf, &p, sizeof p);
            at.written = sizeof p;
            page->publish(claim[w], 1, at);
            for (Slot& f : in) if (f.whose == whose && !f.published) f.published = true;
            claim[w] = UINT64_MAX;
        }
        else
        {
            const bool may = !full() && !over();
            ETCS::Buffer frame;
            frame.writeRaw(text.data(), text.size());
            bool did;
            if (step.find("claims") != std::string::npos)
            {
                claim[w] = page->claim();
                held[w]  = frame;
                did      = claim[w] != UINT64_MAX;
                must(!did || claim[w] == reads + in.size(), "a claim is not the next in order");
                if (did) in.push_back({ whose, text, false });
            }
            else
            {
                did = half.writeRaw(frame);
                if (did) in.push_back({ whose, text, true });
            }
            must(did == may, may ? "a write was refused with room and somebody reading" : "a write was taken with no room, or nobody there");
            if (did) ++writes;
        }
    }
};

int walk_ring()
{
    ETCS::set_log_to_file(true);
    RingOwner owner;
    std::map<std::string, Lines> at;                // each state, and the shortest way there
    std::deque<std::string>      next;
    std::set<std::string>        wrong;
    size_t moves = 0;
    auto after = [&](const Lines& path)
    {
        Ring r(owner);
        for (const std::string& s : path) r.say(s);
        const std::string s = r.state();
        if (!r.wrong.empty() && wrong.insert(r.wrong).second) std::cout << "  WRONG  " << r.wrong << "\n         " << joined(path, " ; ") << "\n";
        return std::make_pair(s, r.steps());
    };
    const auto start = after({});
    at[start.first] = {};
    next.push_back(start.first);
    while (!next.empty())
    {
        const Lines path = at[next.front()];
        next.pop_front();
        for (const std::string& step : after(path).second)
        {
            Lines l = path;
            l.push_back(step);
            ++moves;
            const std::string s = after(l).first;
            if (at.emplace(s, l).second) next.push_back(s);
        }
    }
    size_t longest = 0;
    for (const auto& s : at) longest = std::max(longest, s.second.size());
    std::cout << "a ring of two slots, two writers and a reader: " << at.size() << " states, " << moves << " moves, none more than "
              << longest << " steps from the start; " << wrong.size() << " of what the contract promises broken\n";
    return wrong.empty() ? 0 : 1;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 4 && std::string(argv[1]) == "--play")
    {
        const int code = play(argv[2], 3, std::string(argv[3]) == "at-once");
        let_modules_go();
        return code;
    }

    Lines what;
    bool  only_replay = false, only_pairs = false, only_ring = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--help" || a == "-h") return help(argv[0]);
        else if (a == "--out")       opt.out     = next();
        else if (a == "--states")    opt.states  = std::strtoull(next().c_str(), nullptr, 10);
        else if (a == "--tries")     opt.tries   = std::strtoull(next().c_str(), nullptr, 10);
        else if (a == "--members")   opt.members = std::min<size_t>(25, std::strtoull(next().c_str(), nullptr, 10));
        else if (a == "--jobs")      opt.jobs    = std::max(1, std::atoi(next().c_str()));
        else if (a == "--limit")     opt.limit_s = std::max(1, std::atoi(next().c_str()));
        else if (a == "--line")      opt.lines.push_back(next());
        else if (a == "--value")     opt.values.push_back(next());
        else if (a == "--pairs")     only_pairs = true;
        else if (a == "--ring")      only_ring = true;
        else if (a == "--no-replay") opt.replay  = false;
        else if (a == "--share-network") { opt.share_network = true; opt.jobs = 1; }
        else if (a == "--replay")    only_replay = true;
        else what.push_back(a);
    }
    if (only_ring) return walk_ring();
    if (what.empty()) { help(argv[0]); return 2; }
    if (only_pairs) return check_pairs(what);
    if (run_child({ "/bin/true" }, scratch() / "network", false).code == kNoNetwork)
    {
        std::cerr << "this system gives a process no private network, so tries would meet on ports and could reach\n"
                     "other machines. --share-network runs them that way, one at a time.\n";
        return 2;
    }

    if (only_replay)
    {
        std::vector<fs::path> files;
        for (const std::string& p : what)
            if (fs::is_directory(p))
            {
                for (const auto& e : fs::recursive_directory_iterator(p))
                    if (e.path().extension() == ".etcs") files.push_back(e.path());
            }
            else files.push_back(p);
        std::sort(files.begin(), files.end());
        return replay_all(files, false, std::cout);
    }

    std::vector<Walk> walks;
    int code = 0;
    ETCS::set_log_to_file(true);
    for (const std::string& m : what)
    {
        const size_t c = m.find("::");
        if (!catalog(m.substr(0, c), c == std::string::npos ? "" : m.substr(c + 2), walks))
        { std::cerr << m << ": not loaded, or it makes nothing\n"; code = 1; }
    }
    ETCS::PendingUnloadRegistry::getInstance().join_all();

    fs::create_directories(opt.out);
    std::ofstream summary(opt.out / "walk.txt");
    std::vector<fs::path> files;
    for (Walk& w : walks) walk_type(w);
    for (Walk& w : walks) walk_consumers(w);
    for (Walk& w : walks)
    {
        in_parallel(w.failures.size(), [&w](size_t i)
        {
            Failure& f = w.failures[i];
            for (f.asked = 0; f.asked < kAskAgain; ++f.asked)
            {
                const Outcome o = try_lines(f.path);
                std::string now = wrong(o, f.path.size());
                if (now.empty()) for (const std::string& b : o.steps.back().broken) if (b == f.what) now = b;
                f.again += now == f.what;
            }
        });
        describe(w, summary);
        describe(w, std::cout);
        for (const Written& x : write_walk(w)) if (!x.failing) files.push_back(x.file);
    }
    if (opt.replay)
    {
        std::ostringstream r;
        code |= replay_all(files, true, r);
        summary << r.str();
        std::cout << r.str();
    }
    let_modules_go();
    return code;
}
