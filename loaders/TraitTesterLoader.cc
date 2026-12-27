// TraitTesterLoader.cc
//
// DOES A TYPE KEEP THE PROMISES OF THE TRAITS IT CLAIMS?
//
// The compiler already proves a type ANSWERS every verb a trait owes: the Base
// dispatches to a Concrete half, and a leaf without one does not build. What
// it cannot prove is that the answers are the trait's. A skin that says it
// closed and still reads open, a Reset that leaves the thing active, a
// crossing that lands more than left, a Delete that says yes and leaves the
// body standing: each of those compiles. Causal exhaustion would find them
// later, on somebody else's machine. This finds them here.
//
// THE TYPES ARE IRRELEVANT TO THIS LOADER. It is handed a module, makes one of
// everything the module can make, asks each thing which families it
// registered, and runs the checks written for those families -- and for the
// SETS of families whose promises only exist together (a Causal body with a
// Gate is where the arrow is; a Lifecycle on a body with a skin is a skin that
// stays shut once released). A check names families and nothing else: it holds
// an Entity and the interface pointers it asked for by family name, so any
// type that fits a trait is run through that trait's checks, whoever wrote it.
// A module's and a type's NAME pass through here only as the key the runtime
// needs to make another one.
//
// EVERY SUBJECT IS IN ITS FIRST STATE. A check makes its own subjects and
// nothing here knows how a particular type is set up, so nothing is Created,
// configured or connected: what is asked is what a trait promises of ANY body
// that claims it, from the moment it exists. A skin is opened the way the
// family says a skin with no config is (Gate.h: Open("")); where a promise
// needs a skin that will not open that way, the check says so and stops
// rather than guessing a config.
//
// WHAT EACH CHECK RESTS ON is named beside it: the ontology header whose words
// it tests, or the numbered invariant in ontology/etcs_ontology_constraint_
// sets.md §7. A check with nothing to cite does not belong here.
//
//   ./Run_TraitTesterLoader <Module> [<Module> ...]
//
// One process per type, so a type that crashes in its first state is one
// failed line and not the end of the run. Exit status is the number of types
// with a failure.

#include "../ETCS.h"

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

// ── reporting ──────────────────────────────────────────────────────────────

int         g_ok = 0, g_fail = 0, g_note = 0;
const char* g_trait = "";
int         g_report_fd = -1;          // the parent's end, when there is one
char        g_doing[256] = "";         // what was being asked when a signal came

void line(const char* mark, const char* what)
{
    std::printf("  %s  [%s] %s\n", mark, g_trait, what);
    std::fflush(stdout);
#ifndef _WIN32
    if (g_report_fd >= 0)
    {
        std::string s = std::string(mark) + "\t" + g_trait + "\t" + what + "\n";
        ssize_t n = ::write(g_report_fd, s.data(), s.size());
        (void)n;
    }
#endif
}

void check(bool ok, const char* what) { line(ok ? "ok  " : "FAIL", what); ok ? ++g_ok : ++g_fail; }
void note(const char* what)           { line("note", what); ++g_note; }
void doing(const char* what)          { std::snprintf(g_doing, sizeof(g_doing), "[%s] %s", g_trait, what); }

#ifndef _WIN32
void on_fault(int sig)
{
    // write() only: this is a signal handler.
    const char* a = "  FAIL  crashed while: ";
    ssize_t n = ::write(1, a, std::strlen(a));
    n = ::write(1, g_doing, std::strlen(g_doing));
    n = ::write(1, "\n", 1);
    if (g_report_fd >= 0)
    {
        const char* b = "FAIL\t-\tcrashed while: ";
        n = ::write(g_report_fd, b, std::strlen(b));
        n = ::write(g_report_fd, g_doing, std::strlen(g_doing));
        n = ::write(g_report_fd, "\n", 1);
    }
    (void)n;
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}
#endif

// ── a subject ──────────────────────────────────────────────────────────────
//
// How to make another body of the kind under test. The two names are opaque:
// they are handed back to the runtime and never read.

struct Subject
{
    std::string             module, tag;
    ETCS::ExecutionContext* env = nullptr;
    ETCS::ExecSource        src{"(trait tester)", 0};
    ETCS::SignalContext     ctx;

    // A new body in its first state, held by nothing.
    ETCS::Entity* fresh() const { return ETCS::spawn_entity(module, tag, *env, src); }
    // A new body in its first state, as a typed child of `holder`.
    ETCS::Entity* freshUnder(ETCS::Entity* holder) const
    { return ETCS::make_typed_child(module, tag, holder, src); }
    std::string qualified() const { return module + ":" + tag; }

    // A body of some other kind, for the promises that are about what a
    // subject does NOT reach. The only other kinds this loader can make are
    // the rest of the module's catalog; the first one `fits` accepts is it.
    std::vector<std::string> kinds;
    template <typename Fits>
    ETCS::Entity* outsider(Fits fits) const
    {
        for (const std::string& k : kinds)
        {
            if (k == tag) continue;
            ETCS::Entity* e = ETCS::spawn_entity(module, k, *env, src);
            if (e && fits(*e)) return e;
        }
        return nullptr;
    }
};

template <typename I>
I* as(ETCS::Entity* e, const char* family)
{
    void* p = e ? e->getInterfacePointer(ETCS::Buffer(family)) : nullptr;
    return p ? static_cast<I*>(p) : nullptr;
}

bool claims(ETCS::Entity* e, const char* family)
{ return e && e->getInterfacePointer(ETCS::Buffer(family)) != nullptr; }

bool alive(ETCS::RID rid)
{ return ETCS::etcs_resolve_rid_anywhere(ETCS::etcs_loader_event_node(), rid) != nullptr; }

// A module emptied of its last body is unloaded by a recheck on another
// thread (core/DynamicLoader.h, PendingUnloadRegistry). Joined before an
// answer is read off the loader, and before main returns.
void settle() { ETCS::PendingUnloadRegistry::getInstance().join_all(); }

// What of a body anything else can read. Every body has a state surface: its
// tags, its flags and which children it holds are the entity's own
// (Observable.h: "type tags, tags, flags and which children exist"), read here
// straight off the entity so a body with no Observable is still seen. A Causal
// body has a value surface besides. "Nothing moved" is all of it reading as
// before.
struct Surfaces
{
    uint64_t own = 0;                          // tags, flags, typed children
    bool     state = false, value = false;
    uint64_t s = 0, v = 0, rows = 0, ticks = 0;
    bool operator==(const Surfaces& o) const
    {
        return own == o.own && state == o.state && value == o.value
            && s == o.s && v == o.v && rows == o.rows && ticks == o.ticks;
    }
};

uint64_t fold(uint64_t h, const std::string& text)
{
    for (unsigned char c : text) { h ^= c; h *= 0x100000001b3ull; }
    h ^= 0xff;
    return h * 0x100000001b3ull;
}

uint64_t own_state(ETCS::Entity* e)
{
    std::vector<ETCS::Buffer> tags, flags;
    std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
    e->getTags(tags);
    e->getFlags(flags);
    e->getTypedChildren(kids);
    std::vector<std::string> lines;
    for (const ETCS::Buffer& t : tags)  lines.push_back("t " + t.toString());
    for (const ETCS::Buffer& f : flags) lines.push_back("f " + f.toString());
    for (const auto& k : kids)          lines.push_back("c " + k.first.toString() + " " + std::to_string(k.second));
    std::sort(lines.begin(), lines.end());
    uint64_t h = 0xcbf29ce484222325ull;
    for (const std::string& l : lines) h = fold(h, l);
    return h;
}

Surfaces surfaces(ETCS::Entity* e)
{
    Surfaces out;
    if (!e) return out;
    out.own = own_state(e);
    if (Observable_* o = as<Observable_>(e, "Observable")) { out.state = true; out.s = o->getHash(); }
    if (Causal_* c = as<Causal_>(e, "Causal"))
    { out.value = true; out.v = c->CausalHash(); out.rows = c->Order4().Hash(); out.ticks = c->CausalTicks(); }
    return out;
}

// ── Lifecycle ──────────────────────────────────────────────────────────────
// ontology/Lifecycle.h, LifecycleBase.h.

void trait_Lifecycle(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Lifecycle_*   l = as<Lifecycle_>(a, "Lifecycle");
    if (!l) { note("no subject could be made"); return; }
    const ETCS::RID rid = a->getRID();

    check(!l->Released(), "first state: not released");
    // "Marked by the type's own Create, on success and nowhere else."
    check(!l->Established(), "first state: not established, since no Create has run");

    // "a type whose Create failed halfway has nothing to let go of, and
    // touching half-built state is how a cleanup path becomes a second crash."
    doing("Release on a body no Create has touched");
    const bool first = l->Release();
    // "It must not delete itself -- that is Delete's job." Asked before the
    // body is touched again: if it went, there is nothing left to ask.
    settle();
    if (!alive(rid)) { check(false, "Release let go and did not delete: the body still resolves"); return; }
    check(true, "Release let go and did not delete: the body still resolves");
    check(first, "the first Release does the work, on a body no Create has touched");
    check(l->Released(), "Released says so afterwards");
    doing("a second Release");
    check(!l->Release(), "a second Release finds it done and does nothing");

    // "A type that can be deleted on demand writes DeleteConcrete; one that
    // cannot writes nothing and Delete refuses before anything is released."
    ETCS::Entity* b  = s.fresh();
    Lifecycle_*   lb = as<Lifecycle_>(b, "Lifecycle");
    if (!lb) { note("no second subject could be made"); return; }
    const ETCS::RID rid_b = b->getRID();
    doing("Delete on a body in its first state");
    const bool taken = lb->Delete();
    settle();
    if (taken)
        check(!alive(rid_b), "Delete said yes, and the body is gone");
    else
    {
        check(alive(rid_b), "Delete refused, and the body stays");
        check(!lb->Released(), "a refused Delete released nothing");
        doing("a second Delete after a refusal");
        check(!lb->Delete(), "asked again, it refuses again");
    }
}

// ── Gate ───────────────────────────────────────────────────────────────────
// ontology/Gate.h. Open, Close and IsOpen are one skin's standing state: a
// verb that says yes has moved it, one that says no has left it.

void trait_Gate(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Gate_*        g = as<Gate_>(a, "Gate");
    if (!g) { note("no subject could be made"); return; }

    const bool was = g->IsOpen();
    check(g->IsOpen() == was, "IsOpen is a standing state: asked twice, one answer");

    // "CONST, because a skin is asked speculatively about crossings it will
    // not receive; reserving or binding belongs to whatever receives the
    // crossing." And the key is the crossing's equivalence class, so one
    // descriptor has one.
    const Surfaces before = surfaces(a);
    ETCS::Buffer d1("trait-tester crossing"), d2("trait-tester crossing");
    doing("Accepts");
    const bool v1 = g->Accepts(d1);
    const bool v2 = g->Accepts(d2);
    check(v1 == v2, "Accepts gives one verdict for one descriptor");
    if (v1 && v2) check(d1 == d2, "and one key for it");
    check(g->IsOpen() == was && surfaces(a) == before, "asking Accepts moved nothing");

    // "Start is Open("")": the skin with no config.
    doing("Open with no config");
    const bool opened = g->Open(ETCS::Buffer(""));
    if (opened) check(g->IsOpen(), "Open said yes, and the skin reads open");
    else        check(g->IsOpen() == was, "Open refused, and the skin reads as it did");

    const bool mid = g->IsOpen();
    doing("Close");
    const bool closed = g->Close();
    if (closed) check(!g->IsOpen(), "Close said yes, and the skin reads closed");
    else        check(g->IsOpen() == mid, "Close refused, and the skin reads as it did");
}

// ── Ephemeral ──────────────────────────────────────────────────────────────
// ontology/Ephemeral.h: "state that can be put back to where it began".
// IsActive is "has it moved since then".

void trait_Ephemeral(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Ephemeral_*   e = as<Ephemeral_>(a, "Ephemeral");
    if (!e) { note("no subject could be made"); return; }

    check(!e->IsActive(), "first state: it has not moved, so it is not active");
    const Surfaces before = surfaces(a);
    doing("Reset from the first state");
    const bool did = e->Reset();
    check(!e->IsActive(), did ? "Reset from the first state leaves it there"
                              : "a refused Reset leaves the first state as it was");
    check(surfaces(a) == before, "and nothing else about it moved");
}

// ── Private (with Ephemeral, which it refines) ─────────────────────────────
// ontology/Private.h: material arrives only by Receive, leaves only by Reveal,
// never reaches the value surface, and is gone after Reset.

void trait_Private(const Subject& s)
{
    ETCS::Entity* a  = s.fresh();
    Private_*     p  = as<Private_>(a, "Private");
    Ephemeral_*   e  = as<Ephemeral_>(a, "Ephemeral");
    if (!p || !e) { note("no subject could be made"); return; }

    ETCS::Buffer out;
    doing("Reveal with nothing held");
    check(!p->Reveal(out) || out.written == 0, "first state: nothing to reveal");

    ETCS::Buffer material("trait-tester material 0123456789abcdef");
    doing("Receive");
    if (!p->Receive(material))
    {
        note("it does not take this material's form; the rest needs material it accepts");
        return;
    }
    check(e->IsActive(), "material received: there is material here");
    const Surfaces holding = surfaces(a);
    ETCS::Buffer back;
    doing("Reveal");
    check(p->Reveal(back) && back == material, "Reveal hands back what was received");
    doing("Reset with material held");
    check(e->Reset(), "Reset forgets it");
    check(!e->IsActive(), "and there is no material here afterwards");
    ETCS::Buffer gone;
    check(!p->Reveal(gone) || gone.written == 0, "nor anything to reveal");

    // "its material never reaches the value surface, so no hash, capture,
    // record or reflection carries it": then what the body shows while it
    // holds one material is what it shows while it holds another. The same
    // material is taken a second time first, so a body whose surfaces move on
    // every Receive, whatever arrives, is not misread as carrying it.
    doing("Receive of the same material again");
    if (!p->Receive(material)) { note("it took no material a second time; what its surfaces carry was not read"); return; }
    const bool repeats = surfaces(a) == holding;
    e->Reset();
    ETCS::Buffer other("trait-tester material fedcba9876543210");
    doing("Receive of another material");
    if (!p->Receive(other)) { note("it took no other material; what its surfaces carry was not read"); return; }
    if (repeats)
        check(surfaces(a) == holding, "holding another material, every surface reads the same: none of them carries it");
    else
        note("its surfaces move on every Receive; whether they carry the material was not read");
    e->Reset();
}

// ── Orderable ──────────────────────────────────────────────────────────────
// ontology/Orderable.h. The relation is the leaf's operator<; what can be
// asked of it from outside is the order a holding list reads and the range a
// search by exemplar answers.

void trait_Orderable(const Subject& s)
{
    ETCS::Entity* top = s.fresh();
    Orderable_*   o   = as<Orderable_>(top, "Orderable");
    if (!o) { note("no subject could be made"); return; }

    const int32_t key = o->Order();
    check(o->Order() == key, "Order answers the same twice");

    std::vector<ETCS::RID> out;
    if (!top->getParent())
    {
        // "A root-level entity is in no parent's list and this is a no-op for
        // it -- not an error."
        check(o->Neighbourhood(2, 2, out) == static_cast<size_t>(-1) && out.empty(),
              "held by nothing, it has no neighbourhood");
        check(!o->Resident(), "and is not resident");
        doing("Reorder with no holder");
        o->Reorder();
    }

    ETCS::Entity* kid[3] = { nullptr, nullptr, nullptr };
    Orderable_*   ko[3]  = { nullptr, nullptr, nullptr };
    for (int i = 0; i < 3; ++i)
    {
        doing("making a sibling under one holder");
        kid[i] = s.freshUnder(top);
        ko[i]  = as<Orderable_>(kid[i], "Orderable");
        if (!ko[i]) { note("it cannot be made as a held child; the order of siblings was not read"); return; }
    }

    std::vector<ETCS::RID> ref;
    ko[0]->Neighbourhood(3, 3, ref);
    check(ref.size() == 3, "three siblings of one kind: three in the neighbourhood");
    bool same = true, found = true, resident = true;
    for (int i = 0; i < 3; ++i)
    {
        std::vector<ETCS::RID> v;
        const size_t at = ko[i]->Neighbourhood(3, 3, v);
        same     = same && v == ref;
        found    = found && at < v.size() && v[at] == kid[i]->getRID();
        resident = resident && ko[i]->Resident();
    }
    check(same, "every sibling reads the one order");
    check(found, "and finds itself where it says it stands");
    check(resident, "each is resident");

    // "it marks stale, it does not sort": with no key moved, the order a
    // rebuild reads is the order that was there.
    doing("Reorder with no key moved");
    ko[1]->Reorder();
    ko[1]->Reorder();
    std::vector<ETCS::RID> again;
    ko[0]->Neighbourhood(3, 3, again);
    check(again == ref, "Reorder with no key moved changes no order");

    // "a == b means neither precedes the other": so a thing is equivalent to
    // itself, and equivalence runs both ways.
    const std::string q = s.qualified();
    std::vector<ETCS::RID> eq[3];
    bool self_in = true;
    for (int i = 0; i < 3; ++i)
    {
        doing("Search by exemplar");
        Orderable_::Search(q.c_str(), kid[i]->getRID(), eq[i]);
        self_in = self_in && std::find(eq[i].begin(), eq[i].end(), kid[i]->getRID()) != eq[i].end();
    }
    check(self_in, "a search by an exemplar finds the exemplar: nothing precedes itself");
    bool symmetric = true;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
        {
            const bool ij = std::find(eq[i].begin(), eq[i].end(), kid[j]->getRID()) != eq[i].end();
            const bool ji = std::find(eq[j].begin(), eq[j].end(), kid[i]->getRID()) != eq[j].end();
            symmetric = symmetric && ij == ji;
        }
    check(symmetric, "standing together runs both ways");
}

// ── View ───────────────────────────────────────────────────────────────────
// ontology/View.h, ViewBase.h.

void trait_View(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    View_*        v = as<View_>(a, "View");
    Causal_*      c = as<Causal_>(a, "Causal");
    if (!v) { note("no subject could be made"); return; }

    // "The RID of this view itself when it is its own subject, which is the
    // honest answer for most of them."
    check(v->Subject() == a->getRID(), "first state: it is its own subject");
    // "the pose IS the Causal rows, so there is one position per view and no
    // second copy kept in step."
    check(c != nullptr, "a view is a causal body");
    if (c) check(&v->Pose() == &c->Order4(), "its pose is its causal rows: one position, not a second copy");
    // ViewBase.h: "this is where a View becomes an Observable (and through it
    // a Relational)".
    check(as<Observable_>(a, "Observable") != nullptr && as<Relational_>(a, "Relational") != nullptr,
          "a view is observable: whoever looks through it has somewhere to hold an edge");
    // "It defaults to yes, so attaching a Device is the whole of switching."
    check(v->DeviceProjectionRequested(), "first state: it would project through a device if it had one");
    std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
    a->getTypedChildren(kids);
    if (kids.empty())
    {
        check(v->DeviceSource() == nullptr, "with nothing under it, it reaches no device");
        check(!v->DeviceProjection(), "so it does not project through one");
    }
}

// ── Drawable ───────────────────────────────────────────────────────────────
// ontology/Drawable.h, DrawableBase.h.

void trait_Drawable(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Drawable_*    d = as<Drawable_>(a, "Drawable");
    if (!d) { note("no subject could be made"); return; }

    check(!d->Hidden(), "first state: shown");

    ETCS::Entity* kid[3] = { nullptr, nullptr, nullptr };
    for (int i = 0; i < 3; ++i)
    {
        doing("making a child of the same kind");
        kid[i] = s.freshUnder(a);
        if (!kid[i]) { note("it cannot be made as a child; the picture's order was not read"); return; }
    }
    std::vector<Drawable_::ChildRef> refs;
    doing("collectDrawableChildren");
    d->collectDrawableChildren(refs);
    check(refs.size() == 3, "three drawable children: three in the picture");
    bool rising = true, resolved = true, keyed = true;
    for (size_t i = 0; i < refs.size(); ++i)
    {
        if (i && refs[i].order < refs[i - 1].order) rising = false;
        Drawable_* r = d->resolveChild(refs[i]);
        resolved = resolved && r != nullptr;
        ETCS::Entity* e = a->getTypedChild(refs[i].tag, refs[i].rid);
        Orderable_*   o = as<Orderable_>(e, "Orderable");
        keyed = keyed && o && o->Order() == refs[i].order;
    }
    check(rising, "painter's order: lower draws first");
    check(resolved, "each resolves at the point of use");
    check(keyed, "each is listed under the order it states");
}

// ── Observable ─────────────────────────────────────────────────────────────
// ontology/Observable.h, ObservableBase.h: the dirty bit belongs to the edge.

void trait_Observable(const Subject& s)
{
    ETCS::Entity* a  = s.fresh();
    Observable_*  ob = as<Observable_>(a, "Observable");
    if (!ob) { note("no subject could be made"); return; }

    // Observers are named by RID and nothing resolves them, so two that name
    // nothing serve.
    const uint64_t w1 = 0x7261697400000001ull, w2 = 0x7261697400000002ull, other = 0x7261697400000003ull;

    // "an unregistered observer is told true: it has no edge to have been told
    // along, so it cannot claim to be current."
    check(ob->TakeObserved(w1) && ob->TakeObserved(w1), "an observer with no edge is told yes, every time");

    const ETCS::ObserverEdge e1 = ob->Observe(w1);
    const ETCS::ObserverEdge e2 = ob->Observe(w2);
    check(e1.valid() && e2.valid(), "an edge is given to each observer that asks");
    // "SET IS THE DEFAULT STATE OF AN EDGE. A fresh edge has never been read."
    check(ob->TakeObserved(e1), "a fresh edge has read nothing: yes");
    check(!ob->TakeObserved(e1), "read once, it is current: no");
    ob->TakeObserved(e2);

    // "two observers of one thing each have their own edge, so neither can
    // consume the other's invalidation."
    doing("MarkObserved");
    ob->MarkObserved(other);
    check(ob->TakeObserved(e1), "a change is news to an edge");
    check(ob->TakeObserved(e2), "and still news to the other: one read did not consume it for both");
    check(!ob->TakeObserved(e1) && !ob->TakeObserved(e2), "each is current once it has read");

    // "A change is news to every edge except the one that caused it."
    ob->MarkObserved(w1);
    check(!ob->TakeObserved(e1), "a change is not news to the edge that caused it");
    check(ob->TakeObserved(e2), "and is to every other");

    ob->Unobserve(w1);
    check(ob->TakeObserved(w1), "an edge taken away is no edge: told yes again");
    ob->Unobserve(w2);

    // "THE HASH. This entity's state and everything under it, as one number:
    // type tags, tags, flags and which children exist."
    doing("getHash");
    const uint64_t h0 = ob->getHash();
    check(ob->getHash() == h0, "the hash reads the same twice");
    doing("addTag on the subject");
    if (a->addTag(ETCS::Buffer("traitprobe")))
    {
        check(ob->getHash() != h0, "a tag is on the state surface");
        a->removeTag(ETCS::Buffer("traitprobe"));
        check(ob->getHash() == h0, "taken off, the surface reads as before");
    }
    else note("the subject took no tag; the tag half of the state surface was not read");

    // "upward MarkObserved: what I contain changed ... Bubbles to the nearest
    // Observable ancestor." And a batch says it once, at its end.
    doing("making a child of the same kind");
    ETCS::Entity* kid = s.freshUnder(a);
    Observable_*  ko  = as<Observable_>(kid, "Observable");
    if (!ko) { note("it cannot be made as a child; the climb and the batch were not read"); return; }
    check(ob->getHash() != h0, "a child is on the state surface");
    const ETCS::ObserverEdge up = ob->Observe(w1);
    ob->TakeObserved(up);
    ko->MarkObserved(kid->getRID());
    check(ob->TakeObserved(up), "a child's change reaches an edge on its holder");
    ko->BeginBatch();
    ko->MarkObserved(kid->getRID());
    ko->MarkObserved(kid->getRID());
    check(!ob->TakeObserved(up), "inside a batch nothing climbs");
    ko->EndBatch();
    check(ob->TakeObserved(up), "the batch's end says it");
    check(!ob->TakeObserved(up), "once");
    ob->Unobserve(w1);
}

// ── Causal ─────────────────────────────────────────────────────────────────
// ontology/Causal.h, CausalBase.h, constraint sets §7.

const ETCS::Buffer& crossing_line() { static const ETCS::Buffer l("trait-tester crossing"); return l; }

void trait_Causal(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Causal_*      c = as<Causal_>(a, "Causal");
    if (!c) { note("no subject could be made"); return; }

    // §7.4 "A body's clock counts its crossings."
    check(c->CausalTicks() == 0, "first state: no crossings, so no ticks");
    check(c->FrameHead(0x7261697400000003ull) == 0 && c->FrameChain(0x7261697400000003ull) == 0,
          "first state: no frame of anything");
    check(c->WitnessHead(0x7261697400000003ull, 0x7261697400000004ull) == 0
          && c->WitnessChain(0x7261697400000003ull, 0x7261697400000004ull) == 0,
          "first state: no witness of any pair");
    const uint64_t h = c->CausalHash();
    check(c->CausalHash() == h, "the value surface reads the same twice");
    // §7.3 "The rows hold."
    check(c->Order4().Holds(), "first state: the rows hold");

    // "Work done on it from outside -- the only way |K| rises": E grows by
    // exactly the work.
    const Fixed e0 = c->Order4().energy;
    const Fixed j  = Fixed::FromInt(8);
    doing("Impulse");
    c->Impulse(Fixed::One(), Fixed::Zero(), Fixed::Zero(), j);
    check(c->Order4().energy == e0 + j, "an impulse adds exactly its work");
    check(c->Order4().Holds(), "and the rows still hold");
    check(c->CausalTicks() == 0, "work from outside is not a crossing: no tick");
    check(c->CausalHash() != h, "and it shows on the value surface");

    // "Nothing crosses from an entity to itself."  §7.5 "Crossings only
    // between adjacent entities."
    const Surfaces before = surfaces(a);
    doing("Cross to itself, and to nothing");
    check(!c->Cross(c, Fixed::Zero(), Fixed::One(), crossing_line()), "it does not cross to itself");
    check(!c->Cross(nullptr, Fixed::Zero(), Fixed::One(), crossing_line()), "nor to nothing");
    check(!c->AdjacentTo(c), "it is not adjacent to itself");

    ETCS::Entity* far = s.fresh();
    Causal_*      cf  = as<Causal_>(far, "Causal");
    if (cf && !a->getParent() && !far->getParent())
    {
        const Surfaces far_before = surfaces(far);
        check(!c->AdjacentTo(cf), "two bodies in no shared container are not adjacent");
        doing("Cross to a body that is not adjacent");
        check(!c->Cross(cf, Fixed::Zero(), Fixed::One(), crossing_line()), "and nothing crosses between them");
        check(surfaces(a) == before && surfaces(far) == far_before, "a refused crossing moved nothing on either side");
    }
}

// ── Causal with Gate: the arrow ────────────────────────────────────────────
// "The arrow is at the gate" (§7.6). A member and its container, the member's
// skin between them.

void trait_Causal_Gate(const Subject& s)
{
    ETCS::Entity* box    = s.fresh();
    ETCS::Entity* member = box ? s.freshUnder(box) : nullptr;
    Causal_*      cb     = as<Causal_>(box, "Causal");
    Causal_*      cm     = as<Causal_>(member, "Causal");
    Gate_*        gm     = as<Gate_>(member, "Gate");
    if (!cb || !cm || !gm) { note("it cannot be made as a member of its own kind; the arrow was not read"); return; }

    check(cm->Environment() == cb, "a member's environment is its container");

    const Fixed j = Fixed::FromInt(8);
    cm->Impulse(Fixed::One(), Fixed::Zero(), Fixed::Zero(), j);
    cb->Impulse(Fixed::One(), Fixed::Zero(), Fixed::Zero(), j);
    const ETCS::RID rm = member->getRID(), rb = box->getRID();

    doing("opening the member's skin with no config");
    if (!gm->IsOpen() && !gm->Open(ETCS::Buffer("")))
    {
        // A closed skin is still a boundary, and what it owes can be asked.
        const Surfaces m0 = surfaces(member), b0 = surfaces(box);
        doing("Cross through a skin that will not open");
        check(!cm->Cross(cb, Fixed::Zero(), Fixed::One(), crossing_line()), "a closed skin refuses the crossing out");
        check(!cb->Cross(cm, Fixed::Zero(), Fixed::One(), crossing_line()), "and the crossing in");
        check(surfaces(member) == m0 && surfaces(box) == b0, "and nothing moved on either side");
        note("its skin does not open with no config; an open crossing was not read");
        return;
    }

    ETCS::Buffer io = crossing_line();
    const bool accepts = gm->Accepts(io);
    check(cm->AdjacentTo(cb) && cb->AdjacentTo(cm), "member and container are adjacent, each to the other");

    const Fixed    e_m = cm->Order4().energy, e_b = cb->Order4().energy;
    const uint64_t t_m = cm->CausalTicks(),   t_b = cb->CausalTicks();
    const uint64_t f_m = cm->FrameHead(rb),   f_b = cb->FrameHead(rm);
    const uint64_t c_m = cm->FrameChain(rb),  c_b = cb->FrameChain(rm);
    const Surfaces m0 = surfaces(member), b0 = surfaces(box);

    doing("Cross from a member to its container");
    const bool crossed = cm->Cross(cb, Fixed::Zero(), Fixed::FromInt(2), crossing_line());
    if (!accepts)
    {
        check(!crossed, "the skin declines this crossing, so it does not happen");
        check(surfaces(member) == m0 && surfaces(box) == b0, "and nothing moved on either side");
        note("its skin accepts no crossing of the tester's; an open crossing was not read");
        return;
    }
    check(crossed, "a member crosses to its container through its open skin");
    // §7.1 "The ledger is exact."
    check(cm->Order4().energy + cb->Order4().energy == e_m + e_b, "what left is exactly what landed");
    check(cm->Order4().energy < e_m, "and something left");
    check(cm->Order4().Holds() && cb->Order4().Holds(), "both rows hold");
    // "this clock ticks once"
    check(cm->CausalTicks() == t_m + 1, "the emitter's clock ticked once");
    check(cb->CausalTicks() == t_b, "the receiver's did not");
    // "line is folded into both frames"
    check(cm->FrameHead(rb) == f_m + 1 && cb->FrameHead(rm) == f_b + 1, "each side's frame of the other grew by one line");
    check(cm->FrameChain(rb) != c_m && cb->FrameChain(rm) != c_b, "and each frame's chain moved with it");
    // "two copies with the same FrameHead and FrameChain hold the same history"
    if (f_m == 0 && f_b == 0)
        check(cm->FrameChain(rb) == cb->FrameChain(rm) && cm->FrameChain(rb) != 0, "the two frames chain to the same head");
    // Across a standing edge the container is a party, not a witness.
    check(cb->WitnessHead(rm, rb) == 0, "the container did not witness a crossing it was a party to");

    // §7.6 "with a skin closed, a crossing returns false and both sides' rows,
    // ticks, frame heads and chains are unchanged; reopened, the same crossing
    // lands."
    doing("Close on the member's skin");
    if (!gm->Close() || gm->IsOpen()) { note("its skin does not close; a closed crossing was not read"); return; }
    const Surfaces m1 = surfaces(member), b1 = surfaces(box);
    const uint64_t fm1 = cm->FrameHead(rb),  fb1 = cb->FrameHead(rm);
    const uint64_t cm1 = cm->FrameChain(rb), cb1 = cb->FrameChain(rm);
    doing("Cross through a closed skin");
    check(!cm->Cross(cb, Fixed::Zero(), Fixed::FromInt(2), crossing_line()), "a closed skin refuses the crossing out");
    check(!cb->Cross(cm, Fixed::Zero(), Fixed::FromInt(2), crossing_line()), "and the crossing in");
    check(surfaces(member) == m1 && surfaces(box) == b1 && cm->FrameHead(rb) == fm1 && cb->FrameHead(rm) == fb1
          && cm->FrameChain(rb) == cm1 && cb->FrameChain(rm) == cb1,
          "rows, ticks, frame heads and chains are unchanged on both sides");
    doing("reopening the member's skin");
    if (gm->Open(ETCS::Buffer("")) && gm->IsOpen())
    {
        check(cm->Cross(cb, Fixed::Zero(), Fixed::FromInt(2), crossing_line()), "reopened, the same crossing lands");
        // The chain folds the line's place with the line.
        check(cm->FrameHead(rb) == fm1 + 1 && cm->FrameChain(rb) != cm1, "and the same line again is a new place in the chain");
    }
    else
        note("its skin closes one way; the reopened crossing was not read");
}

// ── Causal with Gate: the same crossings, the same accounts ────────────────
// Causal.h: "Two accounts with the same head and chain hold the same history,
// and that is what a replay is checked by." Two pairs of one kind are given
// the same crossings; a third is given the same lines in the other order.

void trait_Causal_Gate_replay(const Subject& s)
{
    struct Pair
    {
        ETCS::Entity* box = nullptr;
        ETCS::Entity* member = nullptr;
        Causal_* cb = nullptr;
        Causal_* cm = nullptr;
    };
    static const ETCS::Buffer second("trait-tester second crossing");
    auto made = [&s](Pair& p)
    {
        p.box    = s.fresh();
        p.member = p.box ? s.freshUnder(p.box) : nullptr;
        p.cb = as<Causal_>(p.box, "Causal");
        p.cm = as<Causal_>(p.member, "Causal");
        Gate_* g = as<Gate_>(p.member, "Gate");
        if (!p.cb || !p.cm || !g) return false;
        if (!g->IsOpen() && !g->Open(ETCS::Buffer(""))) return false;
        ETCS::Buffer a = crossing_line(), b = second;
        if (!g->Accepts(a) || !g->Accepts(b)) return false;
        p.cm->Impulse(Fixed::One(), Fixed::Zero(), Fixed::Zero(), Fixed::FromInt(8));
        return true;
    };
    auto run = [](Pair& p, const ETCS::Buffer& l1, const ETCS::Buffer& l2)
    {
        return p.cm->Cross(p.cb, Fixed::Zero(), Fixed::FromInt(2), l1)
            && p.cm->Cross(p.cb, Fixed::Zero(), Fixed::FromInt(2), l2);
    };

    Pair one, two, other;
    doing("making three open pairs of its own kind");
    if (!made(one) || !made(two) || !made(other)) { note("three open pairs of its own kind could not be made; the replay was not read"); return; }
    doing("the same two crossings on two pairs, and the other order on a third");
    if (!run(one, crossing_line(), second) || !run(two, crossing_line(), second) || !run(other, second, crossing_line()))
    { note("its skin did not take two crossings; the replay was not read"); return; }

    const uint64_t b1 = one.box->getRID(),    b2 = two.box->getRID(),    b3 = other.box->getRID();
    const uint64_t m1 = one.member->getRID(), m2 = two.member->getRID();
    check(one.cm->FrameHead(b1) == 2 && two.cm->FrameHead(b2) == 2, "the same crossings give the same head");
    check(one.cm->FrameChain(b1) == two.cm->FrameChain(b2), "and the same chain");
    check(one.cb->FrameHead(m1) == two.cb->FrameHead(m2) && one.cb->FrameChain(m1) == two.cb->FrameChain(m2),
          "on the receiving side too");
    check(one.cm->Order4().Hash() == two.cm->Order4().Hash() && one.cm->CausalTicks() == two.cm->CausalTicks(),
          "and the same rows and clock");
    check(other.cm->FrameHead(b3) == 2 && other.cm->FrameChain(b3) != one.cm->FrameChain(b1),
          "the same lines in the other order give another chain");
}

// ── Causal with Gate: siblings and their witness ───────────────────────────
// "between siblings" a crossing passes both members' skins, and "when both
// share an environment, that environment's witness of the pair" folds the line.

void trait_Causal_Gate_siblings(const Subject& s)
{
    ETCS::Entity* box = s.fresh();
    ETCS::Entity* x   = box ? s.freshUnder(box) : nullptr;
    ETCS::Entity* y   = box ? s.freshUnder(box) : nullptr;
    Causal_* cb = as<Causal_>(box, "Causal");
    Causal_* cx = as<Causal_>(x, "Causal");
    Causal_* cy = as<Causal_>(y, "Causal");
    Gate_*   gx = as<Gate_>(x, "Gate");
    Gate_*   gy = as<Gate_>(y, "Gate");
    if (!cb || !cx || !cy || !gx || !gy) { note("two members of one container could not be made; the witness was not read"); return; }

    doing("opening both members' skins with no config");
    const bool open = (gx->IsOpen() || gx->Open(ETCS::Buffer(""))) && (gy->IsOpen() || gy->Open(ETCS::Buffer("")));
    ETCS::Buffer io = crossing_line();
    if (!open || !gx->Accepts(io) || !gy->Accepts(io)) { note("both skins did not open to the tester's crossing; the witness was not read"); return; }
    if (!cx->Order4().MayInteractWith(cy->Order4())) { note("the two members' reaches do not touch in their first state; the witness was not read"); return; }

    cx->Impulse(Fixed::One(), Fixed::Zero(), Fixed::Zero(), Fixed::FromInt(8));
    const ETCS::RID rx = x->getRID(), ry = y->getRID();
    const uint64_t w0 = cb->WitnessHead(rx, ry), wc0 = cb->WitnessChain(rx, ry);
    const bool     first = (w0 == 0 && cx->FrameHead(ry) == 0 && cy->FrameHead(rx) == 0);
    const Fixed    e  = cx->Order4().energy + cy->Order4().energy;
    const Surfaces b0 = surfaces(box);
    doing("Cross between two members of one container");
    check(cx->Cross(cy, Fixed::Zero(), Fixed::FromInt(2), crossing_line()), "two members whose reaches touch cross through both open skins");
    check(cx->Order4().energy + cy->Order4().energy == e, "what left one is exactly what landed in the other");
    check(cb->WitnessHead(rx, ry) == w0 + 1 && cb->WitnessHead(ry, rx) == w0 + 1, "their environment witnessed the pair, whichever way it is asked");
    check(cb->WitnessChain(rx, ry) != wc0 && cb->WitnessChain(rx, ry) == cb->WitnessChain(ry, rx),
          "and the witness's chain moved with it, the same whichever way it is asked");
    // The three accounts of one crossing: the emitter's frame, the receiver's
    // frame, and what their environment saw.
    if (first)
        check(cb->WitnessChain(rx, ry) == cx->FrameChain(ry) && cb->WitnessChain(rx, ry) == cy->FrameChain(rx),
              "both frames and the witness chain to the same head");
    check(cb->Order4().Hash() == b0.rows && cb->CausalTicks() == b0.ticks, "and the container's own rows and clock did not move: it was not crossed");
}

// ── Causal with Gate and Lifecycle: a released skin ────────────────────────
// Lifecycle.h: "A released body's skin is closed to every crossing."

void trait_Causal_Gate_Lifecycle(const Subject& s)
{
    ETCS::Entity* box    = s.fresh();
    ETCS::Entity* member = box ? s.freshUnder(box) : nullptr;
    Causal_*    cb = as<Causal_>(box, "Causal");
    Causal_*    cm = as<Causal_>(member, "Causal");
    Gate_*      gm = as<Gate_>(member, "Gate");
    Lifecycle_* lm = as<Lifecycle_>(member, "Lifecycle");
    if (!cb || !cm || !gm || !lm) { note("it cannot be made as a member of its own kind; the released skin was not read"); return; }

    cm->Impulse(Fixed::One(), Fixed::Zero(), Fixed::Zero(), Fixed::FromInt(8));
    cb->Impulse(Fixed::One(), Fixed::Zero(), Fixed::Zero(), Fixed::FromInt(8));
    doing("opening the member's skin with no config");
    if (!gm->IsOpen() && !gm->Open(ETCS::Buffer(""))) { note("its skin does not open with no config; the released skin was not read"); return; }
    doing("Release on a member with an open skin");
    lm->Release();
    const Surfaces m0 = surfaces(member), b0 = surfaces(box);
    doing("Cross through a released body's skin");
    check(!cm->Cross(cb, Fixed::Zero(), Fixed::FromInt(2), crossing_line()), "a released body lets nothing out");
    check(!cb->Cross(cm, Fixed::Zero(), Fixed::FromInt(2), crossing_line()), "and nothing in");
    check(surfaces(member) == m0 && surfaces(box) == b0, "and nothing moved on either side");
}

// ── Lifecycle with Observable ──────────────────────────────────────────────
// LifecycleBase.h: "RELEASING IS A STATE CHANGE ... anything observing this
// entity has just gone out of date."

void trait_Lifecycle_Observable(const Subject& s)
{
    ETCS::Entity* a  = s.fresh();
    Lifecycle_*   l  = as<Lifecycle_>(a, "Lifecycle");
    Observable_*  ob = as<Observable_>(a, "Observable");
    if (!l || !ob) { note("no subject could be made"); return; }
    const ETCS::ObserverEdge e = ob->Observe(0x7261697400000001ull);
    ob->TakeObserved(e);
    doing("Release on an observed body");
    l->Release();
    check(ob->TakeObserved(e), "releasing is news to whoever watches it");
}

// ── Relational ─────────────────────────────────────────────────────────────
// ontology/Relational.h, RelationalBase.h.

bool carries_every(const ETCS::Entity& target, const ETCS::Buffer& tags)
{
    size_t at = 0;
    bool   any = false;
    while (at < tags.written)
    {
        size_t end = at;
        while (end < tags.written && tags.buf[end] != ' ') ++end;
        if (end > at)
        {
            any = true;
            ETCS::Buffer tag;
            tag.writeString(tags.buf + at, end - at);
            if (!target.hasTag(tag)) return false;
        }
        at = end + 1;
    }
    return any;
}

void trait_Relational(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Relational_*  r = as<Relational_>(a, "Relational");
    ETCS::Entity* stranger = s.fresh();
    if (!r || !stranger) { note("no subject could be made"); return; }

    const ETCS::Buffer targets = r->Targets();
    check(r->Targets() == targets, "Targets reads the same twice");
    const bool lands = r->LandsOn(*stranger);
    if (claims(a, "Observable"))
    {
        // ObservableBase.h: "An observer is named by registering, not by what
        // it is, so Targets names no tag and LandsOn asks the registry."
        check(targets.written == 0, "an observation names no tag-set");
        check(!lands, "and lands on nothing that holds no edge");
    }
    else
    {
        // "it applies only to an entity carrying every tag in it"; "a relation
        // that names nothing lands on nothing".
        check(lands == carries_every(*stranger, targets), "LandsOn is exactly: the target carries every tag Targets names");
    }
    // The refusal needs a target the relation does not land on: a second body
    // of its own kind, or failing that a body of another.
    ETCS::Entity* off = !lands ? stranger
                               : s.outsider([r](const ETCS::Entity& e) { return !r->LandsOn(e); });
    if (!off) { note("it lands on every body the tester can make; the refusal was not read"); return; }
    const Surfaces before = surfaces(off);
    doing("Apply to a target it does not land on");
    check(!r->Apply(*off, s.ctx), "Apply refuses a target it does not land on");
    check(surfaces(off) == before, "and leaves it as it was");
}

// ── Observable with Relational: the one-bit relation ───────────────────────
// ontology/Observable.h, ObservableBase.h: "THE ONE-BIT RELATION, ANSWERED BY
// THE FAMILY."

void trait_Observable_Relational(const Subject& s)
{
    ETCS::Entity* a       = s.fresh();
    Observable_*  ob      = as<Observable_>(a, "Observable");
    Relational_*  r       = as<Relational_>(a, "Relational");
    ETCS::Entity* watcher = s.fresh();
    ETCS::Entity* other   = s.fresh();
    if (!ob || !r || !watcher || !other) { note("no subject could be made"); return; }

    // "lands on   whoever holds an edge here (Observe)."
    check(!r->LandsOn(*watcher), "before it registers, a body is not landed on");
    doing("Apply to a body holding no edge");
    check(!r->Apply(*watcher, s.ctx), "and Apply refuses it");

    const ETCS::ObserverEdge e  = ob->Observe(watcher->getRID());
    const ETCS::ObserverEdge e2 = ob->Observe(other->getRID());
    check(r->LandsOn(*watcher) && r->LandsOn(*other), "a body holding an edge is landed on");

    // "Apply      sets that one observer's bit: the push, to one edge."
    // The surfaces are read first and the two edges settled after: reading a
    // body's hash registers the hash's own edge, and Observe marks the edges
    // it passes on its way to a free slot.
    const Surfaces before = surfaces(watcher);
    const Surfaces mine   = surfaces(a);
    ob->TakeObserved(e);
    ob->TakeObserved(e2);
    doing("Apply to an observer");
    check(r->Apply(*watcher, s.ctx), "Apply lands on an observer");
    check(!ob->TakeObserved(e2), "the other observer's edge was not touched");
    check(ob->TakeObserved(e), "the observer's own edge is set");
    check(!ob->TakeObserved(e), "once");
    check(surfaces(watcher) == before && surfaces(a) == mine,
          "and moves nothing on either body: all it carries is the bit");

    ob->Unobserve(watcher->getRID());
    check(!r->LandsOn(*watcher), "an edge taken away is landed on no more");
    doing("Apply after Unobserve");
    check(!r->Apply(*watcher, s.ctx), "and Apply refuses it again");
    ob->Unobserve(other->getRID());
}

// ── Kinship (with Relational, which it refines) ────────────────────────────
// ontology/Kinship.h, KinshipBase.h.

void trait_Kinship(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Kinship_*     k = as<Kinship_>(a, "Kinship");
    Relational_*  r = as<Relational_>(a, "Relational");
    ETCS::Entity* stranger = s.fresh();
    if (!k || !r || !stranger) { note("no subject could be made"); return; }

    check(k->StandIn() == 0, "first state: no stand-in");
    doing("BindStandIn with nothing");
    check(!k->BindStandIn(0) && k->StandIn() == 0, "nothing cannot be bound as a stand-in");
    // "refused unless it LandsOn"
    const bool lands = r->LandsOn(*stranger);
    doing("BindStandIn");
    const bool bound = k->BindStandIn(stranger->getRID());
    check(bound == lands, "a stand-in binds exactly when the relation lands on it");
    check(k->StandIn() == (bound ? stranger->getRID() : 0), "and StandIn says which, or none");
    if (!bound)
    {
        // "Apply lands only on that entity"
        const Surfaces before = surfaces(stranger);
        doing("Apply with no stand-in bound");
        check(!r->Apply(*stranger, s.ctx), "with no stand-in, Apply lands on nothing");
        check(surfaces(stranger) == before, "and the target is as it was");
    }
}

// ── Foreign ────────────────────────────────────────────────────────────────
// ontology/Foreign.h.

void trait_Foreign(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Foreign_*     f = as<Foreign_>(a, "Foreign");
    if (!f) { note("no subject could be made"); return; }
    const ETCS::Buffer speaks = f->Speaks();
    // "the protocol the stranger reads"
    check(speaks.written != 0, "it names the language its stranger reads");
    check(f->Speaks() == speaks, "and names the same one when asked again");
}

// ── Foreign with Gate ──────────────────────────────────────────────────────
// Foreign.h: a stranger "spoken to in its own language, behind a skin": "a
// connection is its skin ... a statement is an Exchange".

void trait_Foreign_Gate(const Subject& s)
{
    ETCS::Entity* a = s.fresh();
    Foreign_*     f = as<Foreign_>(a, "Foreign");
    Gate_*        g = as<Gate_>(a, "Gate");
    if (!f || !g) { note("no subject could be made"); return; }
    if (g->IsOpen()) { note("its skin is open in its first state; the closed exchange was not read"); return; }
    ETCS::NBuffer* q = new ETCS::NBuffer();
    ETCS::NBuffer* r = new ETCS::NBuffer();
    q->writeString("trait-tester question");
    doing("Exchange through a closed skin");
    check(!f->Exchange(*q, *r, s.ctx), "behind a closed skin there is no answer");
    check(!g->IsOpen(), "and asking did not open it");
    delete q;
    delete r;
}

// ── Symmetric (with Relational, which it refines) ──────────────────────────
// ontology/Symmetric.h.

void trait_Symmetric(const Subject& s)
{
    ETCS::Entity* a  = s.fresh();
    Symmetric_*   sy = as<Symmetric_>(a, "Symmetric");
    Relational_*  r  = as<Relational_>(a, "Relational");
    ETCS::Entity* target = s.fresh();
    if (!sy || !r || !target) { note("no subject could be made"); return; }

    const ETCS::Buffer algebra = sy->Algebra();
    check(algebra.written != 0 && sy->Algebra() == algebra, "it names the algebra its exactness holds in, the same each time");
    // "InvertConcrete only ever sees a target Apply could have seen."
    ETCS::Entity* off = !r->LandsOn(*target) ? target
                                             : s.outsider([r](const ETCS::Entity& e) { return !r->LandsOn(e); });
    if (off)
    {
        const Surfaces off_before = surfaces(off);
        doing("Invert on a target it does not land on");
        check(!sy->Invert(*off, s.ctx), "Invert refuses a target Apply could not have seen");
        check(surfaces(off) == off_before, "and leaves it as it was");
    }
    if (!r->LandsOn(*target)) { note("it does not land on a second body of its own kind; the way back was not read"); return; }
    const Surfaces before = surfaces(target);
    // "Apply then Invert leaves the target's related state as it was",
    // exactly.
    doing("Apply then Invert");
    if (!r->Apply(*target, s.ctx)) { note("it refused to apply to a target it lands on; the way back was not read"); return; }
    check(sy->Invert(*target, s.ctx), "what was applied can be inverted");
    check(surfaces(target) == before, "and the target reads exactly as it did before");
}

// ── the table ──────────────────────────────────────────────────────────────
//
// A check runs on a subject that registers EVERY family it names. One name is
// a trait; more is a set whose promise exists only where they meet.

struct TraitCheck
{
    const char*              name;
    std::vector<const char*> needs;
    void (*run)(const Subject&);
};

const std::vector<TraitCheck>& table()
{
    static const std::vector<TraitCheck> t = {
        { "Lifecycle",               { "Lifecycle" },                    trait_Lifecycle },
        { "Gate",                    { "Gate" },                         trait_Gate },
        { "Ephemeral",               { "Ephemeral" },                    trait_Ephemeral },
        { "Private",                 { "Private", "Ephemeral" },         trait_Private },
        { "Orderable",               { "Orderable" },                    trait_Orderable },
        { "View",                    { "View" },                         trait_View },
        { "Drawable",                { "Drawable" },                     trait_Drawable },
        { "Observable",              { "Observable" },                   trait_Observable },
        { "Causal",                  { "Causal" },                       trait_Causal },
        { "Causal+Gate",             { "Causal", "Gate" },               trait_Causal_Gate },
        { "Causal+Gate siblings",    { "Causal", "Gate" },               trait_Causal_Gate_siblings },
        { "Causal+Gate replay",      { "Causal", "Gate" },               trait_Causal_Gate_replay },
        { "Causal+Gate+Lifecycle",   { "Causal", "Gate", "Lifecycle" },  trait_Causal_Gate_Lifecycle },
        { "Lifecycle+Observable",    { "Lifecycle", "Observable" },      trait_Lifecycle_Observable },
        { "Relational",              { "Relational" },                   trait_Relational },
        { "Observable+Relational",   { "Observable", "Relational" },     trait_Observable_Relational },
        { "Kinship",                 { "Kinship", "Relational" },        trait_Kinship },
        { "Foreign",                 { "Foreign" },                      trait_Foreign },
        { "Foreign+Gate",            { "Foreign", "Gate" },              trait_Foreign_Gate },
        { "Symmetric",               { "Symmetric", "Relational" },      trait_Symmetric },
    };
    return t;
}

// Every family the ontology has, for saying which a subject claims and which
// of those nothing here checks yet.
const char* const FAMILIES[] = {
    "Causal", "Device", "View", "Agent", "Drawable", "Ephemeral",
    "Private", "Gate", "Wrapper", "Orderable", "Relational", "Kinship", "Foreign", "Remote",
    "Symmetric", "Lifecycle", "Observable", "Environmental",
};

// ── one type, in this process ──────────────────────────────────────────────

int run_one(const std::string& module, const std::string& tag)
{
    WIRE_CONTEXT();

    Subject s;
    s.module = module;
    s.tag    = tag;
    s.env    = &env;
    s.ctx    = ctx;
    (void)loader;

    g_trait = "subject";
    doing("making the first subject");
    ETCS::Entity* probe = s.fresh();
    if (!probe)
    {
        check(false, "a body of this kind can be made with nothing but its name");
        return 1;
    }

    {
        auto& registry = ETCS::EventNode::getInstance().stream.module_registry;
        auto  it       = registry.find(module);
        if (it != registry.end() && it->second)
            for (const auto& entry : it->second->catalog()) s.kinds.push_back(entry.first);
        std::sort(s.kinds.begin(), s.kinds.end());
    }

    std::string claimed;
    std::vector<const char*> unchecked;
    for (const char* f : FAMILIES)
    {
        if (!claims(probe, f)) continue;
        claimed += claimed.empty() ? "" : " ";
        claimed += f;
        bool covered = false;
        for (const TraitCheck& t : table())
            if (std::find_if(t.needs.begin(), t.needs.end(),
                             [f](const char* n) { return std::strcmp(n, f) == 0; }) != t.needs.end())
                covered = true;
        // Device.h: "No verbs of its own: Causal and Gate say everything a
        // device is." Its promises are those two's, checked as theirs.
        if (std::strcmp(f, "Device") == 0) covered = true;
        if (!covered) unchecked.push_back(f);
    }
    line("claims", claimed.empty() ? "(no family)" : claimed.c_str());
    for (const char* f : unchecked)
    {
        g_trait = f;
        note("claimed, and nothing here checks it yet");
    }

    for (const TraitCheck& t : table())
    {
        bool fits = true;
        for (const char* n : t.needs) fits = fits && claims(probe, n);
        if (!fits) continue;
        g_trait = t.name;
        doing("starting");
        t.run(s);
    }

    g_trait = "subject";
    line("done", "every check that fits was asked");
    std::printf("  %d ok, %d FAIL, %d notes\n", g_ok, g_fail, g_note);
    std::fflush(stdout);
    return g_fail ? 1 : 0;
}

// ── every type of a module, one process each ───────────────────────────────

std::vector<std::string> tags_of(const std::string& module)
{
    WIRE_CONTEXT();
    std::vector<std::string> out;
    if (!ETCS::resolve_module(module, loader, env.root_entity)) return out;
    auto& registry = ETCS::EventNode::getInstance().stream.module_registry;
    auto  it       = registry.find(module);
    if (it == registry.end() || !it->second) return out;
    for (const auto& entry : it->second->catalog()) out.push_back(entry.first);
    std::sort(out.begin(), out.end());
    (void)ctx;
    return out;
}

struct TypeResult
{
    std::string module, tag, claims;
    int ok = 0, fail = 0, notes = 0;
    std::vector<std::string> failed, noted;
    bool finished = false;                 // it reached the end of its checks
};

#ifndef _WIN32
TypeResult run_in_child(const char* self, const std::string& module, const std::string& tag)
{
    TypeResult r;
    r.module = module;
    r.tag    = tag;
    int fds[2];
    if (::pipe(fds) != 0) { r.fail = 1; r.failed.push_back("could not make a pipe for the child"); return r; }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        ::close(fds[0]);
        const std::string fd = std::to_string(fds[1]);
        ::execl(self, self, "--one", module.c_str(), tag.c_str(), fd.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    ::close(fds[1]);
    std::string text;
    char        buf[4096];
    for (;;)
    {
        const ssize_t n = ::read(fds[0], buf, sizeof(buf));
        if (n <= 0) break;
        text.append(buf, static_cast<size_t>(n));
    }
    ::close(fds[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);

    size_t at = 0;
    while (at < text.size())
    {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string ln = text.substr(at, end - at);
        at = end + 1;
        const size_t t1 = ln.find('\t');
        const size_t t2 = t1 == std::string::npos ? t1 : ln.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;
        const std::string mark = ln.substr(0, t1), trait = ln.substr(t1 + 1, t2 - t1 - 1), what = ln.substr(t2 + 1);
        if (mark == "ok  ")        ++r.ok;
        else if (mark == "FAIL")   { ++r.fail; r.failed.push_back("[" + trait + "] " + what); }
        else if (mark == "note")   { ++r.notes; r.noted.push_back("[" + trait + "] " + what); }
        else if (mark == "claims") r.claims = what;
        else if (mark == "done")   r.finished = true;
    }
    if (WIFSIGNALED(status))
    {
        const std::string sig = "signal " + std::to_string(WTERMSIG(status));
        // A signal after the last check is the process leaving, not a promise
        // broken: said, and not counted against the type.
        if (r.finished) { ++r.notes; r.noted.push_back("[-] its process ended by " + sig + " after its checks were done"); }
        else if (r.failed.empty() || r.failed.back().find("crashed while") == std::string::npos)
        { ++r.fail; r.failed.push_back("[-] ended by " + sig + " before its checks were done"); }
    }
    else if (!r.finished) { ++r.fail; r.failed.push_back("[-] its process left before its checks were done"); }
    return r;
}
#endif

} // namespace

int main(int argc, char** argv)
{
#ifndef _WIN32
    if (argc >= 4 && std::strcmp(argv[1], "--one") == 0)
    {
        if (argc >= 5) g_report_fd = std::atoi(argv[4]);
        std::signal(SIGSEGV, on_fault);
        std::signal(SIGABRT, on_fault);
        std::signal(SIGBUS,  on_fault);
        std::signal(SIGFPE,  on_fault);
        std::printf("=== %s : %s ===\n", argv[2], argv[3]);
        const int failed = run_one(argv[2], argv[3]);
        settle();      // no unload still in flight when the statics go
        return failed;
    }
#endif
    if (argc < 2)
    {
        std::printf("usage: %s <Module> [<Module> ...]\n", argv[0]);
        return 2;
    }

    std::vector<TypeResult> results;
    for (int i = 1; i < argc; ++i)
    {
        const std::string module = argv[i];
        const std::vector<std::string> tags = tags_of(module);
        if (tags.empty())
        {
            std::printf("=== %s: not loaded, or it makes nothing ===\n", module.c_str());
            TypeResult r;
            r.module = module;
            r.fail   = 1;
            r.failed.push_back("the module did not load, or its catalog is empty");
            results.push_back(r);
            continue;
        }
        for (const std::string& tag : tags)
        {
#ifndef _WIN32
            results.push_back(run_in_child(argv[0], module, tag));
#else
            // No second process here, so a type that crashes ends the run.
            g_ok = g_fail = g_note = 0;
            TypeResult r;
            r.module = module;
            r.tag    = tag;
            run_one(module, tag);
            r.ok = g_ok; r.fail = g_fail; r.notes = g_note;
            results.push_back(r);
#endif
        }
    }

    settle();          // no unload still in flight when the statics go

    int types_failed = 0;
    std::printf("\n=== trait checks ===\n");
    for (const TypeResult& r : results)
    {
        std::printf("%s %s:%s  [%s]  %d ok, %d FAIL, %d notes\n", r.fail ? "FAIL" : "ok  ",
                    r.module.c_str(), r.tag.c_str(), r.claims.c_str(), r.ok, r.fail, r.notes);
        for (const std::string& f : r.failed) std::printf("        FAIL  %s\n", f.c_str());
        for (const std::string& n : r.noted)  std::printf("        note  %s\n", n.c_str());
        if (r.fail) ++types_failed;
    }
    std::printf("\n%s (%d of %zu types with a failure)\n", types_failed ? "FAILED" : "PASSED",
                types_failed, results.size());
    return types_failed > 125 ? 125 : types_failed;
}
