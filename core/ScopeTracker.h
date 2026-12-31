#ifndef SCOPETRACKER_H__
#define SCOPETRACKER_H__

#include "Buffer.h"
#include "Log.h"

/*
 * WHICH GUARD LEFT BEFORE ITS TWIN. Built in with -DETCS_TRACK_SCOPES, in the
 * loader and in every module: the two have other layouts, so one built with it
 * refuses one built without (the manifest, ETCS.h). Without the flag every
 * macro at the end of this file is empty.
 *
 * A guard's twin is what has to be over before the guard may close:
 *
 *   the trampoline       the body, and what the body set off (below)
 *   ScopeTag             opened in a call: the call. On its entity: a Delete
 *                        waits for it, so the entity is there when it closes
 *   EdgeFrame            the pair: both bodies, then its teardown
 *   teardownPair         every raise of producerEnter
 *   LifetimeHold         itself, on the thread that took it
 *   CausalScope,         whatever was opened after it on this thread
 *   PairScope
 *
 * WHAT A CALL SET OFF is on another stack, and the crossing the call made is
 * what ties the two together:
 *
 *   - Cross() inside a call is noted on that call, by its number.
 *   - Who follows the word reads it (Crossings), looks at what there is, and
 *     reads it again or sleeps on it (WaitCrossing). A frame it writes in
 *     between is written for the crossings from the look before up to the next
 *     one, since what a crossing says is there a moment before the word moves.
 *   - Who reads that frame is done with it when it asks for the next one, when
 *     it makes a crossing of its own, or when its call ends.
 *
 * So a call is over before its twin when it closes while such a frame is not
 * done with, or when one is written for its crossing after it closed.
 *
 * ONLY A CALL THAT ANSWERED IS REPORTED: one that left something in its data,
 * so whoever asked goes on as if it were done. A call that answers nothing and
 * leaves work behind has told nobody anything: it is counted. So is a ScopeTag
 * that stays open after the call it was opened in, since it holds its entity
 * by itself from there on (a server's accept chain). And so is a call that
 * looked at the word again after its crossing: it waits for its twin in its own
 * terms, and what it waits for is set before the crossing that says so.
 *
 * A MESSAGE OR AN ERROR. ETCS_TRACK_SCOPES=1, the plain flag, says each finding
 * once in full and then counts it, and the totals come at the exit. =2 says it
 * and aborts, as ETCS_ASSERT_NO_LIFETIME_HOLD does.
 */
#ifdef ETCS_TRACK_SCOPES

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ETCS
{
struct ScopeEdge;

// Who: "Type.Action", which entity, on which thread.
struct ScopeWho
{
    char     name[96] = "nobody";
    uint64_t rid      = 0;
    uint64_t thread   = 0;

    void set(const char* n, uint64_t r)
    {
        ::std::strncpy(name, n, sizeof name - 1);
        rid = r;
#if defined(__linux__)
        thread = static_cast<uint64_t>(::syscall(SYS_gettid));
#else
        thread = ::std::hash<::std::thread::id>{}(::std::this_thread::get_id());
#endif
    }
    ::std::string said() const
    {
        ::std::ostringstream s;
        s << name << " (RID:" << rid << ", thread " << thread << ")";
        return s.str();
    }
};

// One open call, in its trampoline's frame.
struct ScopeCall
{
    static constexpr uint32_t CROSSINGS = 16;   // the newest ones are kept

    ScopeWho   who;
    bool       plain    = false;    // a work function: no ScopeTag stands for it
    bool       answered = false;
    uint64_t   serial   = 0;        // no two calls have the same
    uint32_t   tags     = 0;        // ScopeTags opened in it and still open
    ::std::string tag;              // the last of them
    ScopeCall* outer    = nullptr;  // the call it was made in, on this thread
    ScopeCall* next     = nullptr;  // of all open calls
    ScopeCall* prev     = nullptr;
    uint32_t   crossed[CROSSINGS] = {};
    uint32_t   crossings = 0;
    uint32_t   waited   = 0;        // of them, how many it had made when it last looked at the word
    bool       follows  = false;    // it has slept on the crossing word
    uint32_t   looked   = 0;        // and this is what it was when last looked at
    uint32_t   settled  = 0;        // the look before that: it is done with all up to here
    ScopeEdge* reads    = nullptr;  // the pair it takes frames from
    ScopeEdge* wrote    = nullptr;  // the pair it wrote to since it last looked

    void note(uint32_t at) { crossed[crossings++ % CROSSINGS] = at; }
    // The crossings still kept, oldest first.
    uint32_t oldest() const { return crossings > CROSSINGS ? crossings - CROSSINGS : 0; }
    uint32_t at(uint32_t i) const { return crossed[i % CROSSINGS]; }
    // Whether one of its crossings from the `from`th on is after `lo` and not
    // after `hi`. By difference, since the word wraps around.
    bool within(uint32_t lo, uint32_t hi, uint32_t from) const
    {
        for (uint32_t i = from > oldest() ? from : oldest(); i < crossings; ++i)
            if (static_cast<int32_t>(at(i) - lo) > 0 && static_cast<int32_t>(at(i) - hi) <= 0) return true;
        return false;
    }
};

// What a stream pair's page says about the frames that went over it.
struct ScopeEdge
{
    // Frames up to `last`, for the crossings (lo, hi], or for all since `lo`
    // while whoever wrote them hasn't looked again.
    struct Mark { uint64_t last; uint32_t lo, hi; bool open; };

    ::std::atomic<uint64_t> written{0};   // frames
    ::std::atomic<uint64_t> asked{0};     // reads begun: the reader has the frame of the last one in hand
    ::std::atomic<uint64_t> done{0};      // frames the reader is done with
    // Under the tracker's mutex, all of it:
    ::std::vector<Mark> marks;
    ScopeWho   writer, reader;
    ScopeEdge* next = nullptr;            // of all pairs with a mark
    bool       listed = false;

    bool owes(const ScopeCall& c, uint32_t from) const
    {
        const uint64_t over = done.load(::std::memory_order_acquire);
        for (const Mark& m : marks) if (m.last > over && c.within(m.lo, m.open ? c.at(c.crossings - 1) : m.hi, from)) return true;
        return false;
    }
};

// One in the process, the loader's. A module is handed its address
// (RegisterDynamicLoader). Its mutex is taken last and nothing is called under it.
struct ScopeTracker
{
    ScopeCall*& (*top)() = nullptr;       // the innermost open call of this thread, whichever image it is in
    ::std::mutex mu;
    ScopeCall*   open   = nullptr;
    ScopeEdge*   edges  = nullptr;
    uint64_t     serial = 0;
    // Calls that answered and closed with a crossing somebody still has to go round for.
    ::std::vector<ScopeCall> closed;
    ::std::map<::std::string, uint64_t> reported, counted;

    static ::std::atomic<ScopeTracker*>& slot() { static ::std::atomic<ScopeTracker*> s{nullptr}; return s; }
    static ScopeTracker* get() { return slot().load(::std::memory_order_acquire); }
    static ScopeCall*    here() { ScopeTracker* t = get(); return t ? t->top() : nullptr; }

#ifdef ETCS_LOADER
    // Never freed: threads are still closing guards when the statics go.
    static ScopeTracker* make()
    {
        static ScopeTracker* t = []
        {
            ScopeTracker* made = new ScopeTracker;
            made->top = []() -> ScopeCall*& { thread_local ScopeCall* c = nullptr; return c; };
            slot().store(made, ::std::memory_order_release);
            ::std::atexit([] { get()->totals(); });
            return made;
        }();
        return t;
    }
#endif

    // In the log, where the lines around it are, and where it is seen.
    static void say(const ::std::string& what)
    {
        ETCS_LOG("Scope", what);
        if (get_log_to_file()) ::std::cerr << "[Scope] " + what + "\n";
    }
    // `what` in full the first time it is said of this pair of names.
    void report(const ::std::string& pair, const ::std::string& what)
    {
        uint64_t n;
        { ::std::lock_guard<::std::mutex> lk(mu); n = ++reported[pair]; }
        if (n == 1) say(what);
#if ETCS_TRACK_SCOPES + 0 > 1
        ::std::abort();
#endif
    }
    void totals()
    {
        ::std::lock_guard<::std::mutex> lk(mu);
        // Not the log: this thread's is closed by now.
        for (const auto& r : reported) ::std::cerr << "[Scope] left early, " << r.second << " times: " << r.first << "\n";
        for (const auto& c : counted)  ::std::cerr << "[Scope] left open, "  << c.second << " times: " << c.first << "\n";
    }

    static ::std::string pair_of(const ScopeCall& c, const ScopeEdge& e)
    { return ::std::string(c.who.name) + " before " + e.reader.name + " (by way of " + e.writer.name + ")"; }
    static ::std::string left(const ScopeCall& c, const ScopeEdge& e)
    {
        return c.who.said() + " answered and closed before its twin: " + e.reader.said()
             + " still has what it set off, by way of " + e.writer.said() + ".";
    }

    void opens(ScopeCall& c)
    {
        ScopeCall*& t = top();
        c.outer = t;
        t = &c;
        ::std::lock_guard<::std::mutex> lk(mu);
        c.serial = ++serial;
        c.next   = open;
        if (open) open->prev = &c;
        open = &c;
    }
    void closes(ScopeCall& c)
    {
        ScopeCall*& t = top();
        const bool  in_order = t == &c;
        ::std::string pair, what;
        {
            ::std::lock_guard<::std::mutex> lk(mu);
            if (c.prev) c.prev->next = c.next; else open = c.next;
            if (c.next) c.next->prev = c.prev;
            if (c.reads) c.reads->done = UINT64_MAX;
            if (c.wrote) for (ScopeEdge::Mark& m : c.wrote->marks) m.open = false;
            if (c.tags) ++counted[::std::string("ScopeTag ") + c.tag + " after " + c.who.name];
            if (c.crossings)
            {
                for (ScopeEdge* e = edges; e && pair.empty(); e = e->next)
                    if (e->owes(c, c.waited)) { pair = pair_of(c, *e); what = left(c, *e); }
                if (pair.empty())
                    for (ScopeEdge* e = edges; e; e = e->next)
                        if (e->owes(c, 0)) { ++counted[pair_of(c, *e) + ", having waited itself"]; break; }
                if (pair.empty() && awaited(c)) keep(c);
                if (!c.answered && !pair.empty()) { ++counted[pair]; pair.clear(); }
                // A call that answered nothing leaves it to the one it was made in.
                if (!c.answered && c.outer)
                    for (uint32_t i = c.waited > c.oldest() ? c.waited : c.oldest(); i < c.crossings; ++i) c.outer->note(c.at(i));
            }
        }
        t = c.outer;
        if (!in_order) report(::std::string(c.who.name) + " out of order", c.who.said() + " closed while a call made inside it is open.");
        if (!pair.empty()) report(pair, what);
    }

    // Somebody who follows the word has not been round for its crossings yet.
    bool awaited(const ScopeCall& c) const
    {
        for (const ScopeCall* o = open; o; o = o->next)
            if (o->follows && c.within(o->settled, c.at(c.crossings - 1), c.waited)) return true;
        return false;
    }
    void keep(const ScopeCall& c)
    {
        closed.push_back(c);
        closed.back().outer = closed.back().next = closed.back().prev = nullptr;
    }

    // Cross(), before the word moves and after. Before, because whoever waits
    // for what this thread's call read may go on the moment it does.
    static void lands()
    {
        ScopeCall* c = here();
        if (c && c->reads) c->reads->done.store(c->reads->asked.load(::std::memory_order_acquire), ::std::memory_order_release);
    }
    static void crosses(uint32_t at) { if (ScopeCall* c = here()) c->note(at); }

    // Under the mutex: what `c` wrote so far is for the crossings up to `now`.
    static void shuts(ScopeCall& c, uint32_t now)
    {
        if (c.wrote)
            for (ScopeEdge::Mark& m : c.wrote->marks) if (m.open) { m.open = false; m.hi = now; }
        c.wrote = nullptr;
    }
    static void looks(uint32_t now)
    {
        ScopeTracker* t = get();
        ScopeCall*    c = t ? t->top() : nullptr;
        if (!c) return;
        c->waited = c->crossings;
        if (!c->follows) return;
        ::std::lock_guard<::std::mutex> lk(t->mu);
        shuts(*c, now);
        c->settled = c->looked;
        c->looked  = now;
    }
    // This thread's call has dealt with everything up to `seen`.
    static void sleeps(uint32_t seen, uint32_t now)
    {
        ScopeTracker* t = get();
        ScopeCall*    c = t ? t->top() : nullptr;
        if (!c) return;
        ::std::lock_guard<::std::mutex> lk(t->mu);
        shuts(*c, now);
        c->follows = true;
        c->waited  = c->crossings;
        c->settled = c->looked = seen;
        for (size_t i = t->closed.size(); i-- > 0; )
            if (!t->awaited(t->closed[i])) t->closed.erase(t->closed.begin() + static_cast<::std::ptrdiff_t>(i));
    }

    // One more frame onto `e`, and for which crossings.
    static void writes(ScopeEdge& e, uint32_t now)
    {
        const uint64_t frame = e.written.fetch_add(1, ::std::memory_order_acq_rel) + 1;
        ScopeTracker*  t = get();
        ScopeCall*     c = t ? t->top() : nullptr;
        if (!c || !c->follows) return;
        ::std::vector<::std::pair<::std::string, ::std::string>> late;
        {
            ::std::lock_guard<::std::mutex> lk(t->mu);
            e.writer = c->who;
            if (!e.listed) { e.listed = true; e.next = t->edges; t->edges = &e; }
            const uint64_t over = e.done.load(::std::memory_order_acquire);
            while (!e.marks.empty() && e.marks.front().last <= over) e.marks.erase(e.marks.begin());
            if (c->wrote == &e && !e.marks.empty() && e.marks.back().open) { e.marks.back().last = frame; e.marks.back().hi = now; }
            else
            {
                shuts(*c, now);
                e.marks.push_back({ frame, c->settled, now, true });
                c->wrote = &e;
            }
            for (size_t i = t->closed.size(); i-- > 0; )
            {
                if (!t->closed[i].within(c->settled, now, t->closed[i].waited)) continue;
                const ScopeCall& gone = t->closed[i];
                if (gone.answered) late.emplace_back(pair_of(gone, e), left(gone, e));
                else               ++t->counted[pair_of(gone, e)];
                t->closed.erase(t->closed.begin() + static_cast<::std::ptrdiff_t>(i));
            }
        }
        for (const auto& l : late) t->report(l.first, l.second);
    }
    // The reader is back for another frame, so it is done with the ones before.
    static void asks(ScopeEdge& e)
    {
        const uint64_t before = e.asked.fetch_add(1, ::std::memory_order_acq_rel);
        e.done.store(before, ::std::memory_order_release);
        ScopeTracker* t = before ? nullptr : get();
        ScopeCall*    c = t ? t->top() : nullptr;
        if (!c) return;
        ::std::lock_guard<::std::mutex> lk(t->mu);
        e.reader = c->who;
        c->reads = &e;
    }
    static void gone(ScopeEdge& e, bool busy)
    {
        ScopeTracker* t = get();
        if (!t) return;
        ::std::string who;
        {
            ::std::lock_guard<::std::mutex> lk(t->mu);
            for (ScopeEdge** at = &t->edges; *at; at = &(*at)->next) if (*at == &e) { *at = e.next; break; }
            for (ScopeCall* c = t->open; c; c = c->next)
            {
                if (c->reads == &e) c->reads = nullptr;
                if (c->wrote == &e) c->wrote = nullptr;
            }
            who = e.writer.said();
            e.listed = false;
            ::std::vector<ScopeEdge::Mark>().swap(e.marks);
        }
        if (busy) t->report("a pair's teardown before its producer", "a pair is torn down before its twin: a produce body on it is still live. Last writer: " + who);
    }

    // A Delete of `rid` is asked for on this thread.
    static void deletes(uint64_t rid)
    {
        ScopeTracker* t = get();
        if (!t) return;
        ::std::vector<ScopeWho> on;
        {
            ::std::lock_guard<::std::mutex> lk(t->mu);
            ScopeWho me;
            me.set("", 0);
            for (const ScopeCall* c = t->open; c; c = c->next)
                if (c->plain && c->who.rid == rid && c->who.thread != me.thread) on.push_back(c->who);
        }
        for (const ScopeWho& w : on)
            t->report(::std::string("a Delete before ") + w.name, "the Delete of RID:" + ::std::to_string(rid) + " goes on before its twin: "
                      + w.said() + " is still running on it, and a plain call has no scope a Delete waits for.");
    }

    // A ScopeTag opened (returns the call it is in) and closed.
    static uint64_t tag_opens(const ::std::string& name)
    {
        ScopeTracker* t = get();
        ScopeCall*    c = t ? t->top() : nullptr;
        if (!c) return 0;
        ::std::lock_guard<::std::mutex> lk(t->mu);
        ++c->tags;
        c->tag = name;
        return c->serial;
    }
    static void tag_closes(uint64_t in)
    {
        ScopeTracker* t = in ? get() : nullptr;
        if (!t) return;
        ::std::lock_guard<::std::mutex> lk(t->mu);
        for (ScopeCall* c = t->open; c; c = c->next) if (c->serial == in) { --c->tags; return; }
    }

    static void wrong(const char* guard, const ::std::string& of, const char* why)
    {
        ScopeTracker* t = get();
        if (!t) return;
        ScopeCall* c = t->top();
        t->report(::std::string(guard) + " " + why, ::std::string(guard) + (of.empty() ? "" : " ") + of + " " + why
                  + (c ? ", in " + c->who.said() : ::std::string(", outside of any call")) + ".");
    }
};

// Stands in a trampoline, outside of the body and of every other guard.
struct ScopeCallGuard
{
    ScopeTracker* t;
    ScopeCall     call;
    const Buffer* data;      // what the call hands back, null when it hands back nothing
    Buffer        before;

    ScopeCallGuard(const char* name, uint64_t rid, const Buffer* d, bool plain) : t(ScopeTracker::get()), data(d)
    {
        if (!t) return;
        call.who.set(name, rid);
        call.plain = plain;
        if (data) before = *data;
        t->opens(call);
    }
    ~ScopeCallGuard()
    {
        if (!t) return;
        call.answered = data && data->written && (data->written != before.written
                                                  || ::std::memcmp(data->buf, before.buf, data->written) != 0);
        t->closes(call);
    }
    ScopeCallGuard(const ScopeCallGuard&)            = delete;
    ScopeCallGuard& operator=(const ScopeCallGuard&) = delete;
};
} // namespace ETCS

#define ETCS_TRACK(...) __VA_ARGS__
#else
#define ETCS_TRACK(...)
#endif

// The outer closure of an action. `Data` is the Buffer it answers in, or nullptr.
#define ETCS_TRACK_WORK(Type, Name, Rid, Data) \
    ETCS_TRACK(ETCS::ScopeCallGuard _scope_call(#Type "." #Name, Rid, Data, true);)
#define ETCS_TRACK_STREAM(Type, Name, Rid) \
    ETCS_TRACK(ETCS::ScopeCallGuard _scope_call(#Type "." #Name, Rid, nullptr, false);)

#endif
