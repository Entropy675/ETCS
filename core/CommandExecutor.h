#ifndef COMMAND_EXECUTOR_H__
#define COMMAND_EXECUTOR_H__
#if defined(__EMSCRIPTEN__) && defined(ETCS_LOADER)
#include <dirent.h>
#include <memory>
#endif
// CommandExecutor.h - execution and its browse surface, no terminal I/O
// Consumes Command values produced by parse_line() and fires ETCS events.
//
// TWO HALVES. Above:
// the executor -- what an ETCS line MEANS. Below, after the namespace closes:
// the NAVIGATOR -- a browse surface that builds Command values directly and
// hands them to execute_command, which is the only thing it is a client of.
// The terminal is a provider
// (modules/ShellProvider), and it is reached the way every other capability in
// the system is reached: a named action on a named entity. See THE NAVIGATOR banner at the bottom of this file.
//
// This file is deliberately not partial to terminal output -- it drives
// script execution and detached background threads just as often as an
// interactive terminal, and ANSI color codes would be garbage in any of those
// non-terminal contexts. Every log/warning here carries plain identity tokens
// ("CommandExecutor") with no coloring. A caller that DOES want colored output
// for the execution portion specifically wraps its own call into
// execute_command with an ANSI code before and a reset after.
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <optional>
#include <mutex>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <iomanip>
#include <cstdio>
#include <algorithm>
#include <unordered_set>
#include <functional>
#include <filesystem>
#include <csignal>

#ifdef __linux__
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <cerrno>
#include <cctype>
#include <cstring>
#endif

#include "ETCS_API.h"
#include "Command.h"
#include "SandboxGuard.h"   // the handles command reads its registry; core_defs includes it after Entity.h, too late for here

namespace ETCS {

// ---------------------------------------------------------------------------
// ExecuteStatus
//
//   Ok        the line did what it said, or reported its own refusal and the
//             trace continues. A FAILED ACTION IS NOT A STOP -- a work
//             function rejecting its payload (SetPort against an already
//             listening server) is a recorded outcome, not a broken
//             transcript, and run_tls_website.etcs depends on exactly that.
//   Exit      deliberate early stop. Not a failure.
//   Error     the line could not be carried out at all -- a parse error, an
//             unresolvable receiver. Reported; the script stops.
//   Unmet     a demand was not satisfied: a `requires` with no binding, a
//             `requires` whose tags the bound entity does not carry, a stream
//             whose two ends do not go together, or a strict `attach` with
//             nothing to attach to. The script does not start, or stops at the
//             attach.
//   Vanished  an entity in this script's own closure stopped resolving, and
//             this line named it. Stops AT that line.
//   Fatal     an action threw something the runtime could not attribute.
// ---------------------------------------------------------------------------
enum class ExecuteStatus { Ok, Exit, Error, Unmet, Vanished, Fatal };

inline const char* execute_status_name(ExecuteStatus s)
{
    switch (s)
    {
        case ExecuteStatus::Ok:       return "ok";
        case ExecuteStatus::Exit:     return "exit";
        case ExecuteStatus::Error:    return "error";
        case ExecuteStatus::Unmet:    return "unmet";
        case ExecuteStatus::Vanished: return "vanished";
        case ExecuteStatus::Fatal:    return "fatal";
    }
    return "?";
}

struct ExecuteResult
{
    ExecuteStatus status = ExecuteStatus::Ok;
    ::std::string   message;
};

struct ExecSource { ::std::string origin; size_t line_number; };

inline void exec_log(const ExecSource& src, const ::std::string& msg)
{
    if (src.line_number > 0)
        { ETCS_LOG("CommandExecutor", "[" << src.origin << ":" << src.line_number << "] " << msg); }
    else
        { ETCS_LOG("CommandExecutor", msg); }
}

// Follows the active ETCS_LOG sink when there is one, exactly as ETCS_LOG_2
// does, rather than always taking ::std::cerr. Without this a redirected
// session sees its successes and none of its failures.
inline void exec_warn(const ExecSource& src, const ::std::string& msg)
{
    ::std::ostream& out = log_sink ? *log_sink : ::std::cerr;
    if (src.line_number > 0)
        out << "[" << src.origin << ":" << src.line_number << "] " << msg << "\n";
    else
        out << msg << "\n";
}

/*
 * WHO COMPILES THE EXECUTOR.
 *
 * A Shell is a provider type
 * (ShellProvider), and a type that runs scripts needs the engine compiled where
 * it lives, so the gate is on being an executor HOST rather than on being the
 * loader.
 *
 * Not opened to every module: a DSO that compiles this gets its own copies of
 * GlobalNames and DetachedRegistry (inline function-local statics, -Bsymbolic),
 * which is right for the one module hosting a shell and pure footgun for the
 * rest. ShellProvider declares itself a host; nothing else does.
 *
 * A HOST ASKS THE LOADER, whichever image it is in. Making an entity, making one
 * under another and resolving a module are events the loader orders, and a
 * module raises them as the loader does.
 */
#if defined(ETCS_LOADER) || defined(ETCS_SHELL_HOST)
    #define ETCS_EXECUTOR_HOST 1
#endif

#ifdef ETCS_EXECUTOR_HOST

inline ETCS::FoundList get_handle(const ::std::string& module, const ::std::string& tag)
{
    // ONE lookup. The bare tag and "Module:Tag" reduce to the same key
    // (etcs_bare_family_key), so trying both was two calls with one possible
    // answer; the module half is now matched against the mirror ROW instead,
    // which is what etcs_ridmap_named does with it. The loader's node, since that
    // is where every module's lists are: a host that is a module has its own
    // lists only.
    ETCS::EventNode* owner = ETCS::etcs_loader_event_node();
    ETCS::Buffer qualified;
    qualified.writeString((module + ":" + tag).c_str());
    if (ETCS::FoundList h = ETCS::etcs_ridmap_named(owner, qualified))
        return h;
    return ETCS::etcs_ridmap_named(owner, ETCS::Buffer(tag.c_str()));
}

// resolve_module — takes LifetimeOwner. A Root holds ONE module_ at a time,
// so a script naming a second module would hit attachModule's already-bound
// guard and get DROPPED, surfacing much later as "no ridlist for X::Y".
// changeModule is the operation meant for this. Roots only -- an Entity's
// module is its type's origin, not a navigable slot.
//
// The loader is asked only when `entity` stands somewhere else. Where it
// stands is the loader's own answer, read off the entity and kept nowhere.
inline bool resolve_module(const ::std::string& module_name,
                           const ExecSource& src, ETCS::LifetimeOwner entity)
{
    const auto there = [&]
    {
        const ETCS::Module* at = entity.module().parent;
        return at && at->name == module_name;
    };
    if (there()) return true;
    try
    {
        bool ok;
        if (entity.kind == ETCS::LifetimeOwner::Kind::Root)
        {
            entity.asRoot().changeModule(module_name);
            ok = there();
        }
        else ok = ETCS::ResolveEvent{module_name.c_str(), entity}();

        if (!ok)
        {
            exec_warn(src, ::std::string("Module '") + module_name + "' not available.");
            return false;
        }
    }
    catch (const ::std::exception& ex)
    {
        exec_warn(src, ::std::string("Failed to load module '") + module_name + "': " + ex.what());
        return false;
    }
    return true;
}

inline bool verify_tag(ETCS::LifetimeOwner entity, const ::std::string& module_name,
                       const ::std::string& tag_name, const ExecSource& src)
{
    const auto& tags = entity.module().getTags();
    for (const auto& t : tags)
        if (t.toString() == tag_name) return true;
    exec_warn(src, ::std::string("Tag '") + tag_name + "' not found in module '"
              + module_name + "'.");
    return false;
}

inline ETCS::Entity* get_entity_by_rid(const ::std::string& module,
                                       const ::std::string& tag,
                                       ETCS::RID rid,
                                       const ExecSource& src)
{
    const ETCS::FoundList handle = get_handle(module, tag);
    if (!handle)
    {
        exec_warn(src, ::std::string("No ridlist for '") + module + "::" + tag + "'.");
        return nullptr;
    }
    return handle->invoke_get(rid);
}

// resolve_entity_anywhere — Entity* from a bare RID. Sound because RIDs are
// runtime-unique, so the first hit is the only hit.
//
// USE ONLY WHEN THE Module::Tag IS UNKNOWN. This walks every absorbed handle
// in the loader's ridMirror, and a handle wraps a RIDList in its module's
// image. unmapLibrary purges a module's rows by module, but a targeted
// get_handle touches one row instead of all of them -- prefer
// resolve_bound_entity below.
inline ETCS::Entity* resolve_entity_anywhere(ETCS::RID rid)
{
    // One walk, defined once (Entity.h): own lists then the mirror, which is
    // where every module's lists actually are.
    return ETCS::etcs_resolve_rid_anywhere(ETCS::etcs_loader_event_node(), rid);
}

// resolve_bound_entity — targeted; the one to reach for.
inline ETCS::Entity* resolve_bound_entity(const NameBinding& b)
{
    if (b.rid == 0) return nullptr;
    if (!b.module.empty() && !b.tag.empty())
    {
        const ETCS::FoundList handle = get_handle(b.module, b.tag);
        return handle ? handle->invoke_get(b.rid) : nullptr;
    }
    return resolve_entity_anywhere(b.rid);
}

// The same, held: whoever reads the entity needs it to stay while it does. No
// event is emitted from inside one (LifetimeHold, Entity.h).
inline ETCS::LifetimeHold hold_bound_entity(const NameBinding& b)
{
    if (b.rid == 0) return {};
    if (b.module.empty() || b.tag.empty())
        return ETCS::etcs_hold_rid_anywhere(ETCS::etcs_loader_event_node(), b.rid);
    const ETCS::FoundList handle = get_handle(b.module, b.tag);
    return ETCS::LifetimeHold::adopt(handle ? handle->invoke_hold(b.rid) : nullptr);
}

/*
 * THE BOOTSTRAP HOST IS NOT ALWAYS THE EXECUTION ROOT.
 *
 * loadImpl's vacant branch bootstraps a module against whatever `root` names,
 * and attachModule enforces one module per entity for that entity's whole life
 * (DynamicLoader.h): asking an already-bound entity for a DIFFERENT module is
 * dropped, deliberately, because rebinding would orphan what it pointed at.
 *
 * A Root has a vacant slot and gets reconstructed on the stack whenever one is
 * needed -- which is exactly why attachModule's own comment names "a fresh
 * entity/Root" as the correct way to target a different module. But an
 * execution root that is a real ENTITY (a Shell running a script) already has
 * its own module bound, so it can never host a second one. Every `spawn` of a
 * foreign module's type from such a root would therefore be refused before it
 * began. A line that acts on an entity needs no host: the entity is found in its
 * module's own list, and that list goes when the module does.
 *
 * So the bootstrap goes on a Root, which CAN migrate in place --
 * Root::changeModule, the path attachModule's own comment names. One per
 * execution and reused (ExecutionContext::spawn_host), not one per spawn: a
 * stack Root destroyed right after the load runs ~Root and vacates the module
 * if it still holds the token.
 *
 * The created entity takes ownership itself via
 * loadImpl's second attachModule call, so what the script gets back is
 * identical either way, and a Root-rooted execution never allocates a host at
 * all.
 */
inline ETCS::LifetimeOwner module_host(const ::std::string& module, ExecutionContext& ctx)
{
    ETCS::LifetimeOwner host = ctx.root_entity;
    if (host.kind == ETCS::LifetimeOwner::Kind::Entity)
    {
        const ETCS::Module& m = host.module();
        if (m.parent != nullptr && m.parent->name != module)
        {
            if (!ctx.spawn_host)
                ctx.spawn_host = ::std::make_shared<ETCS::Root>(
                    ctx.sig ? *ctx.sig : ETCS::SignalContext{});
            host = ctx.spawn_host.get();            // resolve_module moves it
        }
    }
    return host;
}

// Below: the making of a child, by the catalog of the module it is from.
inline ETCS::Entity* make_typed_child(ETCS::Module& from, const ::std::string& tag,
                                      ETCS::Entity* parent, const ExecSource& src);

// spawn_entity — always creates. No name table consulted, no retarget.
// A script that wants the closure's entity says attach or ensure.
inline ETCS::Entity* spawn_entity(const ::std::string& module, const ::std::string& tag,
                                  ExecutionContext& ctx, const ExecSource& src)
{
    if (!ctx.root_entity)
    {
        exec_warn(src, "spawn: current execution context has no root_entity set -- "
                       "a top-level entry point failed to wire one in before this ran.");
        return nullptr;
    }
    ETCS::LifetimeOwner host = module_host(module, ctx);

    if (!resolve_module(module, src, host)) return nullptr;
    if (!verify_tag(host, module, tag, src)) return nullptr;

    if (ctx.parent)
    {
        ETCS::Entity* parent = resolve_entity_anywhere(ctx.parent);
        if (parent) return make_typed_child(host.module(), tag, parent, src);
        exec_warn(src, "spawn: the Shell this script was given is gone, and what it spawns is that Shell's.");
        return nullptr;
    }

    try
    {
        ETCS::LoadEvent evt{(module + ":" + tag).c_str()};
        // Lets loadImpl's vacant branch bootstrap the module against the host
        // before Make()'ing the real entity and transferring ownership to IT
        // via a second attachModule call.
        evt.root = host;
        return evt();
    }
    catch (const ::std::exception& ex)
    {
        exec_warn(src, ::std::string("spawn: ") + ex.what());
        return nullptr;
    }
}

// make_typed_child — the receiver-scoped counterpart.
//
// Deliberately NOT addTag<T>(): that template needs the concrete type's
// header compiled into THIS binary, which would give it its own
// independently-initialized TAG_MASK/CONTRACT_TAG, disjoint from the one the
// provider module's own ETCS_TAG_DECLARE populated. The module's own
// "<Tag>_MakeChild" export is called instead -- no second compiled copy of the
// type, because there IS no compiled copy here at all.
//
// FROM THE CATALOG, NOT A dlsym HERE, and that is a correctness requirement in
// the browser rather than a saved lookup. emscripten's dlsym, when the symbol
// is not yet in the calling thread's table, blocks that thread until EVERY other
// live pthread has replayed the new entry -- and a thread replays it only on
// coming out of a futex wait (_emscripten_yield -> _emscripten_process_dlopen_
// queue). A thread that waits by spinning never does, so one spinning thread
// anywhere in the process hangs the spawn forever. The module's catalog already
// resolves every other symbol it needs at load time, on the thread that loaded
// it; this one goes with them (ModuleBundle::makeChildFunc).
//
// `from` is the module as whoever asks holds it: resolved on a Root or an
// entity of theirs (module_host), which keeps it loaded across this call. So a
// module asks the way the loader does, and the making is the loader's in both:
// the AddTagEvent the export raises is ordered on its thread.
//
// Called on THIS thread, never the ordering thread: the export blocks on that
// AddTagEvent, which the ordering thread would have to service.
inline ETCS::Entity* make_typed_child(ETCS::Module& from, const ::std::string& tag,
                                      ETCS::Entity* parent, const ExecSource& src)
{
    const ::std::string module = from.parent ? from.parent->name : from.name;
    if (!from.parent && !from.type_catalog)
    {
        exec_warn(src, "spawn/ensure child: module '" + module + "' is not anchored.");
        return nullptr;
    }
    auto& catalog = from.catalog();
    auto  entry   = catalog.find(tag);
    if (entry == catalog.end())
    {
        exec_warn(src, "spawn/ensure child: '" + tag + "' is not in " + module
                     + "'s catalog.");
        return nullptr;
    }
    ETCS::MakeChildFunc make_child = entry->second.makeChildFunc;
    if (!make_child)
    {
        exec_warn(src, "spawn/ensure child: '" + tag + "' in " + module
                     + " exports no _MakeChild -- rebuild the module.");
        return nullptr;
    }
    try { return make_child(parent); }
    catch (const ::std::exception& ex)
    {
        exec_warn(src, ::std::string("spawn/ensure child: ") + ex.what());
        return nullptr;
    }
}

#ifdef ETCS_LOADER
// The same by the module's name, off the loader's own registry, for a loader
// that wires entities with no script and so no host to have resolved it on.
inline ETCS::Entity* make_typed_child(const ::std::string& module, const ::std::string& tag,
                                      ETCS::Entity* parent, const ExecSource& src)
{
    auto& registry = ETCS::EventNode::getInstance().stream.module_registry;
    auto it = registry.find(module);
    if (it == registry.end() || !it->second)
    {
        exec_warn(src, "spawn/ensure child: module '" + module + "' is not anchored.");
        return nullptr;
    }
    return make_typed_child(*it->second, tag, parent, src);
}
#endif  // ETCS_LOADER

// resolve_receiver — the ONE place a name becomes an entity, and so the one
// liveness check site.
//
// Vanished only for a RID in this script's own closure. A RID it never owned
// is an ordinary unresolvable reference.
struct ResolvedName
{
    ETCS::Entity* entity = nullptr;
    NameBinding   binding;
};

inline ::std::optional<ResolvedName> resolve_receiver(const ::std::string& name,
                                                    ExecutionContext& ctx,
                                                    const ExecSource& src)
{
    auto b = ctx.lookup(name);
    if (!b)
    {
        exec_warn(src, "'" + name + "' was never introduced in this script. A name "
                       "comes from requires, spawn, attach or ensure.");
        return ::std::nullopt;
    }

    const ETCS::LifetimeHold held = hold_bound_entity(*b);
    ETCS::Entity* e = held.get();
    // Retract a dead global here too, so the next line sees the name as free
    // rather than as something that resolves to nothing.
    if (!e && !ctx.introduced(name)) GlobalNames::getInstance().forget(name);
    if (!e)
    {
        if (ctx.owns(b->rid))
        {
            ctx.note_lost(b->rid);
            exec_warn(src, "'" + name + "' (RID:" + ::std::to_string(b->rid)
                         + ") no longer resolves -- this script depends on it, so it "
                           "stops here.");
        }
        else
        {
            exec_warn(src, "'" + name + "' (RID:" + ::std::to_string(b->rid)
                         + ") no longer resolves.");
        }
        return ::std::nullopt;
    }

    ResolvedName out;
    out.entity  = e;
    out.binding = *b;
    // A binding injected across a detach/run boundary may carry no module/tag
    // (see resolve_run_bindings); recover them from the entity itself, which
    // is the authority anyway.
    if (out.binding.tag.empty())
    {
        out.binding.module = e->getSourceModule().toString();
        out.binding.tag    = e->getSourceTag().toString();
    }
    return out;
}

// lookup_live — resolve a name through the closure, evicting a dead GLOBAL.
//
// A global whose entity is gone is a false claim, and the first lookup that
// discovers it is the right place to retract it: otherwise the name stays
// permanently spoken-for and a fresh spawn under it reads as clobbering
// something that does not exist.
//
// Locals are left alone. A dead local is this script's own closure vanishing,
// which is the Vanished rule's business, not a stale-row problem -- and if a
// name is both local and global they are different entities, so the local
// dying says nothing about the global.
inline ::std::optional<NameBinding> live_global(const ::std::string& name)
{
    auto g = GlobalNames::getInstance().find(name);
    if (!g) return ::std::nullopt;
    if (resolve_bound_entity(*g)) return g;

    GlobalNames::getInstance().forget(name);
    ETCS_LOG("CommandExecutor", "global '" << name << "' (RID:" << g->rid
             << ") no longer resolves -- forgetting it.");
    return ::std::nullopt;
}

inline ::std::optional<NameBinding> lookup_live(ExecutionContext& ctx,
                                              const ::std::string& name)
{
    auto local = ctx.names.find(name);
    if (local != ctx.names.end())
        return resolve_bound_entity(local->second)
             ? ::std::optional<NameBinding>(local->second) : ::std::nullopt;
    return live_global(name);
}

// Defined below, beside get_ace_root and the #IMPORT machinery.
// Declared here because substitute_name_tokens answers the same
// question for an ordinary statement -- see its ACE_ROOT block.
inline ::std::string resolve_ace_root_placeholder(const ::std::string& raw_target);

// substitute_name_tokens — @name becomes its RID; everything else is
// byte-identical. The sigil is required because payloads carry paths and free
// text that could collide with a name. An unresolved @name is left as written.
// Quoted spans are skipped: 'a @b c' is a string.
//
// The name ends at the first character that cannot be part of one, rather
// than at whitespace. A role name is an identifier, and the payload it sits
// in is an ARGUMENT LIST -- so `f(@gpu, path)` is as ordinary as
// `f(800, 600, 'title')`. Ending only at space/tab
// would make the name "gpu," there, which resolves to nothing and is passed
// through verbatim, so the callee reads a 0 RID and reports a missing
// argument -- a comma silently changing what a call means, with the error
// surfacing one layer away from the cause.
inline ::std::string substitute_name_tokens(const ::std::string& payload,
                                          ExecutionContext& ctx)
{
    ::std::string out;
    out.reserve(payload.size());
    bool in_single = false, in_double = false;
    size_t i = 0;
    while (i < payload.size())
    {
        char ch = payload[i];
        // Escape-aware, matching find_closing_bracket and TBuffer: `\'` inside
        // a quote is a literal apostrophe, not a boundary.
        if ((in_single || in_double) && ch == '\\' && i + 1 < payload.size())
        {
            out += ch;
            out += payload[i + 1];
            i += 2;
            continue;
        }
        if (ch == '\'' && !in_double) { in_single = !in_single; out += ch; ++i; continue; }
        if (ch == '"'  && !in_single) { in_double = !in_double; out += ch; ++i; continue; }

        /*
 * ACE_ROOT IN AN ORDINARY STATEMENT, not only in an #IMPORT directive.
 *
 * A relative path in an argument is resolved by the process's WORKING
 * DIRECTORY, which is not a property of the script and not one the script can
 * see. `tree.MountFile(x ../../RenderProvider/scripts/x.etcs)` is correct from
 * one directory and silently wrong from every other -- and silently is the
 * word: MountFile refuses cleanly, the page still answers 200 from whatever
 * else is at that URL, and the failure surfaces as a script thread dying with
 * nothing pointing back here. `run` and `detach` do not have this problem
 * because resolve_script_path already resolves them against the SCRIPT, which
 * is the same fix one layer down.
 *
 * ANCHORED AT A TOKEN START, and that is what keeps it from eating prose.
 * Only an ACE_ROOT that begins an argument -- start of payload, or straight
 * after a separator -- and is followed by '/' or ends the token is a path;
 * 'my ACE_ROOT notes' and ACE_ROOTED are left exactly as written. Quoted spans
 * are skipped like every other substitution here. There is no sigil because
 * this one is a word rather than a name, and a word in a path position that
 * happens to be spelled ACE_ROOT is a path.
 *
 * Unresolvable ('ace' not on PATH) is left verbatim rather than blanked: the
 * callee then reports a path it cannot open, which names the problem, where an
 * empty string would name nothing.
 */
        if (ch == 'A' && !in_single && !in_double
            && payload.compare(i, 8, "ACE_ROOT") == 0
            && (i == 0 || payload[i - 1] == ' ' || payload[i - 1] == '\t'
                || payload[i - 1] == '(' || payload[i - 1] == ',')
            && (i + 8 == payload.size() || payload[i + 8] == '/'))
        {
            size_t end = payload.find_first_of(" \t,)", i);
            if (end == ::std::string::npos) end = payload.size();
            const ::std::string token = payload.substr(i, end - i);
            const ::std::string abs = resolve_ace_root_placeholder(token);
            out += abs.empty() ? token : abs;
            i = end;
            continue;
        }

        if (ch != '@' || in_single || in_double) { out += ch; ++i; continue; }

        size_t start = i + 1;
        size_t end   = start;
        while (end < payload.size()
               && (::std::isalnum(static_cast<unsigned char>(payload[end])) || payload[end] == '_'))
            ++end;

        ::std::string name = payload.substr(start, end - start);
        ETCS::RID rid = name.empty() ? 0 : ctx.resolve_name(name);
        // Unresolved: emit the sigil and the name exactly as written and
        // carry on from the delimiter, which the loop copies like any other
        // byte. No npos case to special-case -- end is always a
        // real index or the payload length.
        if (rid == 0) out += payload.substr(i, end - i);
        else          out += ::std::to_string(rid);
        i = end;
    }
    return out;
}

#endif // ETCS_EXECUTOR_HOST

// ---------------------------------------------------------------------------
// Script path resolution — #IMPORT / #EXPORT.
//
// Both directives are the SAME as far as the runtime is concerned: the
// interpreter doesn't care whether a tool treats the file as a stack
// (#EXPORT) or an ordinary leaf (#IMPORT), only whether a domain folder was
// declared for this file's own run/detach resolution to fall back to.
//
// A file's domain folder is a SINGLE folder, consulted only for THAT file's
// own resolution. It does not propagate to scripts it runs or detaches. Every
// file's reference space is exactly "local directory + this one domain
// folder", knowable from that file alone.
// ---------------------------------------------------------------------------
inline ::std::string peek_import_directive(const ::std::string& script_path)
{
    ::std::ifstream in(script_path);
    if (!in.is_open()) return "";
    ::std::string line;
    if (!::std::getline(in, line)) return "";   // line 1: shebang
    if (!::std::getline(in, line)) return "";
    if (!line.empty() && line.back() == '\r') line.pop_back();

    static const ::std::string kImportPrefix = "#IMPORT";
    static const ::std::string kExportPrefix = "#EXPORT";
    ::std::string prefix;
    if (line.compare(0, kImportPrefix.size(), kImportPrefix) == 0)      prefix = kImportPrefix;
    else if (line.compare(0, kExportPrefix.size(), kExportPrefix) == 0) prefix = kExportPrefix;
    else return "";

    ::std::string rest = line.substr(prefix.size());
    size_t s = rest.find_first_not_of(" \t");
    if (s == ::std::string::npos) return "";
    size_t e = rest.find_last_not_of(" \t");
    return rest.substr(s, e - s + 1);
}

/*
 * WHERE THE TREE IS -- TOLD, THEN ASKED, AND ONLY THEN GUESSED.
 *
 * ETCS_ACE_ROOT is baked in at build time by the thing that actually knows:
 * ACE generates every Makefile in the tree and is already standing in it
 * (dev_tools/ace/ace_manifest.py, ACE_ROOT_DEFINE). That is the answer, and it
 * costs nothing to read.
 *
 * A popen("ace root") ALONE IS THE WRONG SHAPE. A running
 * server would spawn a python CLI to ask the build system a question the build
 * system has already answered at compile time -- and it answers NOTHING
 * wherever `ace` is not on that process's PATH, which is every environment a
 * server actually runs in: a unit file, a stripped shell, a container. The
 * failure is silent, because an unresolvable root leaves the token verbatim
 * and the path it lands in fails to open for what reads as an unrelated reason.
 *
 * The env var sits between them for the one case a build-time constant cannot
 * cover: a tree that was MOVED after it was built, where the compiled-in path
 * is confidently wrong. Overriding is deliberate, and stating it is the only
 * way to do it. The subprocess stays last, for a binary built without the
 * define; when it goes, this reduces to two reads.
 *
 * Cached for the process's lifetime -- every run/detach resolution asks.
 */
inline ::std::string get_ace_root()
{
    static ::std::string cached;
    static ::std::once_flag once;
    ::std::call_once(once, []()
    {
        if (const char* env = ::std::getenv("ACE_ROOT"); env && *env)
        { cached = env; return; }
#ifdef ETCS_ACE_ROOT
        cached = ETCS_ACE_ROOT;
        if (!cached.empty()) return;
#endif
        FILE* pipe = popen("ace root 2>/dev/null", "r");
        if (!pipe) return;
        char buf[4096];
        ::std::string out;
        while (fgets(buf, sizeof(buf), pipe) != nullptr) out += buf;
        pclose(pipe);
        size_t end = out.find_last_not_of(" \t\r\n");
        cached = (end == ::std::string::npos) ? "" : out.substr(0, end + 1);
    });
    return cached;
}

inline ::std::string resolve_ace_root_placeholder(const ::std::string& raw_target)
{
    static const ::std::string kPlaceholder = "ACE_ROOT";
    const bool is_ace_root_path =
        raw_target == kPlaceholder
        || raw_target.compare(0, kPlaceholder.size() + 1, kPlaceholder + "/") == 0;
    if (!is_ace_root_path) return raw_target;

    ::std::string root = get_ace_root();
    if (root.empty())
    {
        ::std::cerr << "ACE_ROOT-relative import could not be resolved -- "
                     "'ace root' is unavailable.\n";
        return "";
    }
    ::std::string remainder = (raw_target.size() > kPlaceholder.size())
        ? raw_target.substr(kPlaceholder.size() + 1)
        : "";
    if (!root.empty() && root.back() != '/') root += '/';
    return root + remainder;
}

inline ::std::string resolve_script_path(const ::std::string& origin,
                                       const ::std::string& script_name)
{
    size_t slash = origin.find_last_of("/\\");
    ::std::string script_dir = (slash != ::std::string::npos)
        ? origin.substr(0, slash + 1) : "./";

    ::std::string local_candidate = script_dir + script_name;
    { ::std::ifstream probe(local_candidate); if (probe.is_open()) return local_candidate; }

    ::std::string raw_target = peek_import_directive(origin);
    if (raw_target.empty()) return local_candidate;

    ::std::string import_target = resolve_ace_root_placeholder(raw_target);
    if (import_target.empty()) return local_candidate;

    ::std::string import_dir = (::std::filesystem::path(script_dir) / import_target).string();   // an absolute one stands alone
    if (!import_dir.empty() && import_dir.back() != '/') import_dir += '/';
    return import_dir + script_name;
}

inline ::std::string format_duration_ns(long long ns)
{
    ::std::ostringstream oss;
    oss << ::std::fixed;
    if (ns < 1'000)             { oss << ns << "ns"; }
    else if (ns < 1'000'000)    { oss << ::std::setprecision(2) << (ns / 1'000.0) << "µs"; }
    else if (ns < 1'000'000'000){ oss << ::std::setprecision(2) << (ns / 1'000'000.0) << "ms"; }
    else                        { oss << ::std::setprecision(3) << (ns / 1e9) << "s"; }
    return oss.str();
}

// Read the whole file before executing any of it: `requires` is collected
// across the WHOLE file, so the last line can stop the first from running.
// Affordable because there is no branching -- the file IS the execution plan.
struct ScriptLine
{
    size_t  number = 0;
    Command cmd;
};

inline bool read_script(::std::istream& in, ::std::vector<ScriptLine>& out)
{
    ::std::string line;
    size_t line_number = 0;
    while (::std::getline(in, line))
    {
        ++line_number;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t s = line.find_first_not_of(" \t");
        if (s == ::std::string::npos) continue;   // blank
        if (line[s] == '#')         continue;   // comment / directive
        out.push_back(ScriptLine{line_number, parse_line(line)});
    }
    return true;
}

// ===========================================================================
// WHOLE-TREE PREFLIGHT
//
// Invoking a script resolves its entire tree -- every detach and run target,
// recursively -- reads all of it, and checks it. Nothing executes until that
// passes.
//
// Rejects nothing that would otherwise have worked -- a consequence, not a
// hope: with no branching, "reachable" means "will execute", so a check sound
// for the file is sound for the run. It only moves failure earlier.
//
// WHAT IS CHECKED HERE (static, no module loading required -- every fact
// below is stated on the line itself):
//
//   - parse errors, anywhere in the tree
//   - a name introduced twice in one script
//   - a receiver used before anything introduced it
//   - a strict `attach` with nothing in scope to attach to
//   - type disagreement on a shared name (root spawns web as one type, a leaf
//     attaches it as another -- that attach could never resolve)
//   - a `requires` no caller satisfies, anywhere in the tree
//   - a detach/run binding naming something the launching script does not have
//   - a missing script file
//   - cycles
//
// WHAT IS DELIBERATELY NOT CHECKED HERE:
//
//   `requires` TAG LISTS -- a bare is-a marker needs a per-type query the
//   module ABI does not export, and an origin-affixed one is a fact about an
//   entity's own history, unknowable before that history happens. Both are
//   checked live in check_requirements, at a point the runtime already stops
//   at for the binding itself.
//
//   WHETHER A STREAM'S TWO ENDS GO TOGETHER -- their modules state it, and
//   none is loaded yet. check_pairs asks, when each file starts.
//
//   PAYLOAD CONTENTS -- free text, handed to the work function untouched. The
//   strictness here is about the entity graph, not what is in the brackets.
// ===========================================================================
struct PreflightName
{
    ::std::string module;
    ::std::string tag;
    bool        typed = false;   // false for a `requires` name: no type in the address slot
};

using PreflightScope = ::std::unordered_map<::std::string, PreflightName>;

struct PreflightReport
{
    ::std::vector<::std::string> problems;   // refuse
    ::std::vector<::std::string> notes;      // annotate, but run
    bool ok() const { return problems.empty(); }
};

namespace detail {

inline ::std::string where(const ::std::string& path, size_t line)
{
    return path + ":" + ::std::to_string(line);
}

inline ::std::string type_of(const PreflightName& n)
{
    return n.typed ? (n.module + "::" + n.tag) : ::std::string("(untyped)");
}

// One script's own contribution, plus recursion into whatever it launches.
//
//   provided  names handed to this script on its launch line, with whatever
//             type the launching script knew for them
//   globals   the ROOT script's own names. Visible to every script in the
//             tree, at any depth, with no ancestor chain in between.
inline void preflight_one(const ::std::string& path,
                          const PreflightScope& provided,
                          const PreflightScope& globals,
                          ::std::vector<::std::string> stack,
                          PreflightReport& rep,
                          bool is_root)
{
    for (const auto& seen : stack)
        if (seen == path)
        {
            ::std::string chain;
            for (const auto& s : stack) chain += s + " -> ";
            rep.problems.push_back("cycle: " + chain + path
                + " -- with no branching there is no base case, so a cycle is "
                  "never anything but a bug.");
            return;
        }
    stack.push_back(path);

    ::std::ifstream in(path);
    if (!in.is_open())
    {
        rep.problems.push_back("cannot open '" + path + "'");
        return;
    }
    ::std::vector<ScriptLine> lines;
    read_script(in, lines);

    // Names visible to this script. Locals shadow globals; there is nothing
    // in between.
    PreflightScope local = provided;

    // The ROOT script is not checked against the globals, because the globals
    // ARE its own names -- every line it writes would otherwise be reported as
    // shadowing itself. Children still receive the real table below; this only
    // governs what THIS script compares against.
    static const PreflightScope kNoGlobals;
    const PreflightScope& scope_globals = is_root ? kNoGlobals : globals;

    // Names this script introduces ITSELF, which is what "introduced twice"
    // means. A name handed in on the launch line, or reached as a global, was
    // not introduced here -- a `requires` naming it is the script accepting
    // it, not declaring it a second time.
    ::std::unordered_set<::std::string> introduced_here;

    auto visible = [&](const ::std::string& n) -> const PreflightName*
    {
        auto it = local.find(n);
        if (it != local.end()) return &it->second;
        auto g = scope_globals.find(n);
        if (g != scope_globals.end()) return &g->second;
        return nullptr;
    };

    // mismatch_reported -- attach/ensure state a type mismatch themselves;
    //   only the duplicate PROBLEM is suppressed, the same-type shadow NOTE
    //   still fires, since a leaf reusing the root's `web` is worth saying.
    // shadow_is_the_problem -- spawn, where any clash is already refused; the
    //   note would repeat it.
    auto introduce = [&](const ::std::string& n, const PreflightName& pn, size_t line,
                         bool mismatch_reported = false,
                         bool shadow_is_the_problem = false)
    {
        if (!introduced_here.insert(n).second)
        {
            rep.problems.push_back(where(path, line) + ": '" + n
                + "' is introduced twice in this script.");
            return;
        }
        // A local shadowing a global of a DIFFERENT type could never have
        // meant the same entity; a same-type shadow is ordinary composition
        // (two scripts reaching for an obvious name for an obvious thing) and
        // is annotated rather than refused.
        auto g = scope_globals.find(n);
        if (!shadow_is_the_problem
            && g != scope_globals.end() && pn.typed && g->second.typed)
        {
            const bool differs = (g->second.module != pn.module || g->second.tag != pn.tag);
            if (differs && !mismatch_reported)
                rep.problems.push_back(where(path, line) + ": '" + n + "' is "
                    + type_of(pn) + " here but " + type_of(g->second)
                    + " in the root script.");
            else if (!differs)
                rep.notes.push_back(where(path, line) + ": '" + n
                    + "' shadows the root's " + type_of(g->second) + ".");
        }
        local[n] = pn;
    };

    // --- pass 1: `requires` is whole-file ---------------------------------
    // Collected before line one regardless of where it sits, so a receiver on
    // line 2 may legitimately name something `requires`'d on line 40.
    for (const auto& sl : lines)
    {
        if (const CmdRequires* r = ::std::get_if<CmdRequires>(&sl.cmd))
        {
            const PreflightName* have = visible(r->name);
            if (!have)
                rep.problems.push_back(where(path, sl.number) + ": requires '" + r->name
                    + "' -- nothing passed on the launch line, and the root script "
                      "introduces no such name.");
            introduce(r->name, have ? *have : PreflightName{}, sl.number);
        }
    }

    // --- pass 2: everything else, in order --------------------------------
    for (const auto& sl : lines)
    {
        if (const CmdError* e = ::std::get_if<CmdError>(&sl.cmd))
        {
            rep.problems.push_back(where(path, sl.number) + ": " + e->message);
            continue;
        }
        if (::std::holds_alternative<CmdRequires>(sl.cmd)) continue;   // pass 1

        auto need_receiver = [&](const ::std::string& n)
        {
            if (!visible(n))
                rep.problems.push_back(where(path, sl.number) + ": '" + n
                    + "' was never introduced in this script.");
        };

        if (const CmdAcquire* a = ::std::get_if<CmdAcquire>(&sl.cmd))
        {
            PreflightName pn{a->module, a->tag, true};
            if (a->verb == AcquireVerb::Spawn)
            {
                // The static half of the runtime refusal below -- caught for
                // the whole tree before anything runs, rather than at the line.
                if (const PreflightName* clash = visible(a->name))
                    rep.problems.push_back(where(path, sl.number) + ": spawn '"
                        + a->name + "' clobbers " + type_of(*clash)
                        + " already in scope. Did you mean attach/ensure instead?");
            }
            else if (a->verb == AcquireVerb::Attach)
            {
                const PreflightName* have = visible(a->name);
                if (!have)
                    rep.problems.push_back(where(path, sl.number) + ": attach '"
                        + a->name + "' -- nothing in scope. Did you mean ensure?");
                else if (have->typed && (have->module != a->module || have->tag != a->tag))
                    rep.problems.push_back(where(path, sl.number) + ": attach '"
                        + a->name + "' as " + a->module + "::" + a->tag
                        + " but it is " + type_of(*have) + " -- that attach could "
                          "never resolve.");
            }
            else if (a->verb == AcquireVerb::Ensure)
            {
                const PreflightName* have = visible(a->name);
                if (have && have->typed && (have->module != a->module || have->tag != a->tag))
                    rep.problems.push_back(where(path, sl.number) + ": ensure '"
                        + a->name + "' as " + a->module + "::" + a->tag
                        + " but it is already " + type_of(*have) + ".");
            }
            introduce(a->name, pn, sl.number, a->verb != AcquireVerb::Spawn,
                      a->verb == AcquireVerb::Spawn);
        }
        else if (const CmdChildAcquire* ca = ::std::get_if<CmdChildAcquire>(&sl.cmd))
        {
            need_receiver(ca->parent_name);
            if (ca->verb == AcquireVerb::Spawn)
            {
                if (const PreflightName* clash = visible(ca->name))
                    rep.problems.push_back(where(path, sl.number) + ": "
                        + ca->parent_name + ".spawn '" + ca->name + "' clobbers "
                        + type_of(*clash) + " already in scope. Did you mean "
                        + ca->parent_name + ".attach/.ensure instead?");
            }
            if (ca->verb == AcquireVerb::Attach && !visible(ca->name))
                rep.problems.push_back(where(path, sl.number) + ": " + ca->parent_name
                    + ".attach '" + ca->name + "' -- nothing in scope to attach to.");
            introduce(ca->name, PreflightName{ca->module, ca->tag, true},
                      sl.number, ca->verb != AcquireVerb::Spawn,
                      ca->verb == AcquireVerb::Spawn);
        }
        else if (const CmdAction* act = ::std::get_if<CmdAction>(&sl.cmd))
        {
            need_receiver(act->receiver);
            if (act->is_stream) need_receiver(act->consumer_receiver);
        }
        else if (const CmdKill* k = ::std::get_if<CmdKill>(&sl.cmd))
        {
            need_receiver(k->receiver);
        }
        else if (const CmdUnflag* u = ::std::get_if<CmdUnflag>(&sl.cmd))
        {
            need_receiver(u->receiver);
        }
        else if (::std::holds_alternative<CmdDetach>(sl.cmd)
              || ::std::holds_alternative<CmdRun>(sl.cmd))
        {
            const ::std::string& script =
                ::std::holds_alternative<CmdDetach>(sl.cmd)
                    ? ::std::get<CmdDetach>(sl.cmd).script
                    : ::std::get<CmdRun>(sl.cmd).script;
            const auto& bindings =
                ::std::holds_alternative<CmdDetach>(sl.cmd)
                    ? ::std::get<CmdDetach>(sl.cmd).bindings
                    : ::std::get<CmdRun>(sl.cmd).bindings;

            PreflightScope child_provided;
            for (const auto& [child_key, parent_key] : bindings)
            {
                const PreflightName* have = visible(parent_key);
                if (!have)
                {
                    rep.problems.push_back(where(path, sl.number) + ": binding '"
                        + child_key + "=" + parent_key + "' -- '" + parent_key
                        + "' is not a name this script has.");
                    continue;
                }
                child_provided[child_key] = *have;
            }

            ::std::string child_path = resolve_script_path(path, script);
            // The root's own names are the globals for the WHOLE tree, so
            // they are threaded down unchanged rather than accumulated as we
            // descend -- a script's parent's locals are deliberately not
            // visible to it.
            preflight_one(child_path, child_provided, globals, stack, rep, false);
        }
        // CmdExit: nothing to check.
    }


}

} // namespace detail

// preflight_script_tree — the entry point. Call once, before executing the
// root script; refuse to start if it does not pass.
inline PreflightReport preflight_script_tree(const ::std::string& root_path,
                                             const PreflightScope& launch_bindings = {})
{
    PreflightReport rep;

    // The root's own names become the globals every script below it can see.
    // Computed by reading the root once, up front, so the recursion below can
    // resolve any leaf's `attach`/`requires` against them regardless of depth.
    PreflightScope globals = launch_bindings;
    {
        ::std::ifstream in(root_path);
        if (!in.is_open())
        {
            rep.problems.push_back("cannot open root script '" + root_path + "'");
            return rep;
        }
        ::std::vector<ScriptLine> lines;
        read_script(in, lines);
        for (const auto& sl : lines)
        {
            if (const CmdAcquire* a = ::std::get_if<CmdAcquire>(&sl.cmd))
                globals[a->name] = PreflightName{a->module, a->tag, true};
            else if (const CmdChildAcquire* ca = ::std::get_if<CmdChildAcquire>(&sl.cmd))
                globals[ca->name] = PreflightName{ca->module, ca->tag, true};
            else if (const CmdRequires* r = ::std::get_if<CmdRequires>(&sl.cmd))
                if (!globals.count(r->name)) globals[r->name] = PreflightName{};
        }
    }

    detail::preflight_one(root_path, launch_bindings, globals, {}, rep, true);
    return rep;
}

// The root script and every script it runs or detaches, each once, in the order
// they are reached (EventNode::start_scripts). One that cannot be read is
// passed over: the preflight is what refuses it.
inline ::std::vector<EventNode::StartScript> start_scripts_of(const ::std::string& root_path)
{
    ::std::vector<EventNode::StartScript> all;
    ::std::unordered_set<::std::string>   seen;
    // The full path, links followed. The start script may be named from the
    // directory the process stands in and one it reaches from ACE_ROOT, and the
    // way from the one to the other is the same however either was named.
    auto whole = [](const ::std::string& path)
    {
        ::std::error_code             ec;
        const ::std::filesystem::path full = ::std::filesystem::weakly_canonical(path, ec);
        return ec ? ::std::filesystem::path(path).lexically_normal() : full;
    };
    const ::std::filesystem::path home = whole(root_path).parent_path();
    auto walk = [&](auto&& self, const ::std::string& path) -> void
    {
        const ::std::filesystem::path full = whole(path);
        if (!seen.insert(full.string()).second) return;
        ::std::ifstream file(path, ::std::ios::binary);
        if (!file.is_open()) return;
        ::std::stringstream body;
        body << file.rdbuf();
        all.push_back({ full.lexically_proximate(home).generic_string(), body.str() });
        ::std::vector<ScriptLine> lines;
        read_script(body, lines);
        for (const auto& sl : lines)
        {
            if (const CmdDetach* d = ::std::get_if<CmdDetach>(&sl.cmd)) self(self, resolve_script_path(path, d->script));
            if (const CmdRun* r = ::std::get_if<CmdRun>(&sl.cmd))       self(self, resolve_script_path(path, r->script));
        }
    };
    walk(walk, root_path);
    return all;
}

inline void report_preflight(const PreflightReport& rep, const ::std::string& root_path)
{
    for (const auto& n : rep.notes)
        ETCS_LOG("CommandExecutor", "preflight note: " << n);

    if (rep.ok())
    {
        ETCS_LOG("CommandExecutor", "preflight: " << root_path
                 << " and everything it launches resolve -- starting.");
        return;
    }
    ::std::ostream& out = log_sink ? *log_sink : ::std::cerr;
    out << "preflight: refusing to run '" << root_path << "' -- "
        << rep.problems.size() << " problem(s):\n";
    for (const auto& p : rep.problems) out << "  " << p << "\n";
}

// ---------------------------------------------------------------------------
// Detached executor registry
//
// Each detached script gets its OWN local SignalContext, parented to the
// nearest closure root, or to the process root when there is none (create).
// This is what makes a script individually stoppable: a
// targeted terminate sets only that job's local flag, which
// isInterrupted()/isTerminated() check FIRST before consulting parent
// authority -- so siblings and the root are untouched. Global signals
// (Ctrl+C, process shutdown) still reach every job via the same parent chain.
//
// DetachedExecutor is heap-owned via unique_ptr specifically so its address
// (and therefore local_sig's, and the atomics it points at) stays stable
// across executors_ vector growth.
// ---------------------------------------------------------------------------
struct DetachedExecutor
{
    uint64_t        id = 0;
    ::std::string     script;
    SignalContext   local_sig;
    SignalFlag      local_interrupt{0};
    SignalFlag      local_terminate{0};
    SignalFlag      local_user1{0};
    ::std::thread     thread;
    ::std::atomic<bool> finished{false};
    // WHO STARTED IT: the detached executor whose thread created this one, or null when the main
    // script did. A closure's MEMBERS are the executors that descend from it; a socket session is a detached
    // executor too, so "everything in the registry" is every session in the daemon, not this script's members.
    DetachedExecutor* creator = nullptr;
    // The Shell of a script started at a prompt, the parent of what it spawns: it goes when the script and all it
    // detached are over and its closure was told to end, or when nothing is in it [finish].
    ETCS::RID shell = 0;
    ::std::atomic<bool> is_session{false};   // a control-socket session: never a member of the main script's closure

    DetachedExecutor()                                   = default;
    DetachedExecutor(const DetachedExecutor&)            = delete;
    DetachedExecutor& operator=(const DetachedExecutor&) = delete;
};

// The detached executor this thread is running, or null on the main thread [set first thing in every detached
// thread: a `detach` job and a control-socket session].
inline thread_local DetachedExecutor* tl_detached_self = nullptr;

struct DetachedRegistry
{
    ::std::mutex                                     mutex_;
    ::std::vector<::std::unique_ptr<DetachedExecutor>> executors_;
    // Members of a closure that is over [join_members]. Off the list, and not freed: what one of them started
    // reads the signal through its flags until its last task returns.
    ::std::vector<::std::unique_ptr<DetachedExecutor>> joined_;
    ::std::atomic<uint64_t>                          next_id_{1};

    // `session`: a control-socket session, marked under the lock that adds it,
    // so no closure ever counts it as one of its members, even for a moment.
    DetachedExecutor* create(const ::std::string& script, SignalContext* parent_sig, bool session = false)
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        auto exec = ::std::make_unique<DetachedExecutor>();
        exec->id     = next_id_.fetch_add(1, ::std::memory_order_relaxed);
        exec->script = script;
        exec->is_session.store(session, ::std::memory_order_relaxed);
        exec->local_sig.tag       = ETCS::Buffer(("detach:" + script).c_str());
        exec->local_sig.interrupt = &exec->local_interrupt;
        exec->local_sig.terminate = &exec->local_terminate;
        exec->local_sig.user1     = &exec->local_user1;
        exec->creator             = tl_detached_self;

        /*
 * ACTIVE edge: the nearest CLOSURE ROOT, or the process root when there is
 * none. Never parent_sig itself.
 *
 * Never parent_sig, because a detached job's lifetime is dictated by its own
 * state machine rather than by the frame that launched it -- and because that
 * frame may be gone. parent_sig is whatever ctx.sig was at the detach site,
 * and for a detach issued from inside a `run` that is a STACK local
 * (RunSignalScope::local_sig): `run` is synchronous, so the frame returns as
 * soon as the child's lines are exhausted while anything it detached keeps
 * running, and every isInterrupted() from that thread afterward would walk
 * into a freed frame.
 *
 * But the process root alone is too far. A job detached by a script a SHELL is
 * running belongs to that Shell's closure -- it is one of the things "drop
 * what this script started" has to be able to reach -- and parenting past the
 * boundary puts it structurally outside. closureRoot() finds the boundary if
 * the detach site is inside one. The lifetime argument then rests on whoever
 * marked that context closure_root: a member parents to its ADDRESS, so the
 * context and the flags it names have to outlive every member (see
 * SignalContext::closure_root).
 */
        const ETCS::SignalContext* closure =
            parent_sig ? parent_sig->closureRoot() : nullptr;
        exec->local_sig.setParent(closure ? closure : &ETCS::RootSignalContext());

        // PASSIVE edge: the detaching parent, but ONLY when its lifetime is
        // structurally guaranteed -- which here means "it is one of THIS
        // registry's own executors", since those are unique_ptr-owned and
        // live until join_all() at shutdown. That is exactly the
        // detach->detach case, and preserving it means a targeted terminate
        // still cascades to nested detached children rather than stopping one
        // hop in. Runs before push_back, so exec cannot match its own address.
        for (const auto& e : executors_)
            if (&e->local_sig == parent_sig) { exec->local_sig.setProvider(parent_sig); break; }

        DetachedExecutor* raw = exec.get();
        executors_.push_back(::std::move(exec));
        return raw;
    }

    void set_thread(DetachedExecutor* exec, ::std::thread t)
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        exec->thread = ::std::move(t);
    }

    // What carries the main script, once a detach has taken it off the thread it began on.
    ::std::thread main_thread_;

    // `body` on a thread of its own, which is `exec`'s from the start: the body may hand it on (hand_on) at once,
    // under this same lock. False when the platform gives none.
    template <typename F>
    bool start(DetachedExecutor* exec, F&& body, ::std::string& why)
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        try { exec->thread = ::std::thread(::std::forward<F>(body)); return true; }
        catch (const ::std::exception& e) { why = e.what(); return false; }
    }

    /*
 * THE THREAD THAT REACHES A DETACH GOES ON WITH THE DETACHED SCRIPT, `to`, and `rest` -- what was left of the one
 * that called it, `from`, or the main script where that is null -- goes on on a new one. So the two change threads,
 * and a join finds each where it is. The thread the process began on is nobody's to join, and has no handle here.
 */
    template <typename F>
    bool hand_on(DetachedExecutor* from, DetachedExecutor* to, F&& rest, ::std::string& why)
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        ::std::thread& mine = from ? from->thread : main_thread_;
        to->thread = ::std::move(mine);
        try { mine = ::std::thread(::std::forward<F>(rest)); return true; }
        catch (const ::std::exception& e) { mine = ::std::move(to->thread); why = e.what(); return false; }
    }

    // For the thread the main script began on: returns once that script, and what comes after it, is through.
    void join_main()
    {
        for (;;)
        {
            ::std::thread taken;
            {
                ::std::lock_guard<::std::mutex> lock(mutex_);
                taken = ::std::move(main_thread_);
            }
            if (!taken.joinable()) return;
            taken.join();
        }
    }

    bool terminate(uint64_t id)
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        for (auto& e : executors_) if (e->id == id) { e->local_terminate = 1; return true; }
        return false;
    }

    bool interrupt(uint64_t id)
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        for (auto& e : executors_) if (e->id == id) { e->local_interrupt = 1; return true; }
        return false;
    }

    ::std::vector<::std::pair<uint64_t, ::std::string>> list()
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        ::std::vector<::std::pair<uint64_t, ::std::string>> out;
        for (auto& e : executors_) out.emplace_back(e->id, e->script);
        return out;
    }

    // Joined outside the lock, as join_members joins: a member's last act is
    // finish() and a member may still be creating, and both take this lock.
    // In rounds, because a member being joined can have started another.
    // Joined, not erased: a body a script started may still be closing, and it
    // reads the signal through the script's flags [reap_finished_sessions].
    // One that runs on the thread the process began on has no thread to join:
    // its finish() is waited for.
    void join_all()
    {
        for (;;)
        {
            ::std::vector<::std::thread> taken;
            {
                ::std::unique_lock<::std::mutex> lock(mutex_);
                done_cv_.wait(lock, [&] {
                    for (auto& e : executors_)
                        if (e->thread.joinable()) taken.push_back(::std::move(e->thread));
                    return !taken.empty() || finished_locked();
                });
                if (taken.empty()) return;
            }
            for (auto& t : taken) t.join();
        }
    }

    bool finished_locked()
    {
        for (auto& e : executors_)
            if (!e->finished.load(::std::memory_order_acquire)) return false;
        return true;
    }
    bool all_finished()
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        return finished_locked();
    }

    /*
 * A MEMBER ENDING IS A WAKE. Every detached thread says so here as its last
 * act, and a closure waiting on its members wakes on that and nothing else:
 * no deadline, no sleep. A member that never ends is one that ignores its
 * interrupt; the watchdog and causal exhaustion are what answer that, never
 * a timer here.
 */
    ::std::condition_variable done_cv_;
    void finish(DetachedExecutor* e)
    {
        ETCS::RID over = 0;
        bool      told = false;
        {
            ::std::lock_guard<::std::mutex> lock(mutex_);
            e->finished.store(true, ::std::memory_order_release);
            // The last of a prompt's script to end, itself or one it detached, is who sees to its Shell.
            DetachedExecutor* s = e;
            while (s && !s->shell) s = s->creator;
            if (s && s->finished.load(::std::memory_order_acquire) && members_finished_locked(s))
            {
                over = ::std::exchange(s->shell, 0);
                told = SignalContext::raised(&s->local_interrupt) || SignalContext::raised(&s->local_terminate);
            }
        }
        done_cv_.notify_all();
        ETCS::Entity* shell = over ? etcs_resolve_rid_anywhere(etcs_loader_event_node(), over) : nullptr;
        if (!shell) return;
        ::std::vector<::std::pair<ETCS::Buffer, ETCS::RID>> made;
        shell->getTypedChildren(made);
        if (told || made.empty()) shell->getOwningArena().deleteEntity(shell, true);
    }

    // The main script's detached members: those whose chain of creators starts
    // on the main thread. A control session and what it detached are its own
    // closure, not the main script's. Caller holds mutex_.
    static bool main_member(const DetachedExecutor* e)
    {
        const DetachedExecutor* top = e;
        while (top->creator) top = top->creator;
        return !top->is_session.load(::std::memory_order_acquire);
    }
    bool main_members_finished_locked()
    {
        for (auto& e : executors_)
            if (main_member(e.get()) && !e->finished.load(::std::memory_order_acquire)) return false;
        return true;
    }
    bool main_members_finished()
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        return main_members_finished_locked();
    }
    void await_main_members()
    {
        ::std::unique_lock<::std::mutex> lock(mutex_);
        done_cv_.wait(lock, [&] { return main_members_finished_locked(); });
    }
    void join_main_members()
    {
        ::std::vector<::std::unique_ptr<DetachedExecutor>> taken;
        {
            ::std::lock_guard<::std::mutex> lock(mutex_);
            for (auto it = executors_.begin(); it != executors_.end();)
                if (main_member(it->get())) { taken.push_back(::std::move(*it)); it = executors_.erase(it); }
                else ++it;
        }
        for (auto& e : taken) if (e->thread.joinable()) e->thread.join();
        ::std::lock_guard<::std::mutex> lock(mutex_);
        for (auto& e : taken) joined_.push_back(::std::move(e));
    }

    /*
 * A CLOSURE'S OWN MEMBERS. A script running in a detached thread -- a `detach` job or a control-
 * socket session -- owns only what it detached, and what those detached in turn. Winding its closure up with the
 * whole-registry calls above would reach every OTHER session and, through the process root, the control listener.
 * These ask and act
 * on the descendants of `root` only. Caller holds no lock; joins happen outside it, since a member being joined
 * may itself be creating.
 */
    static bool descends(const DetachedExecutor* e, const DetachedExecutor* root)
    {
        for (const DetachedExecutor* c = e->creator; c; c = c->creator) if (c == root) return true;
        return false;
    }
    bool members_finished_locked(const DetachedExecutor* root)
    {
        for (auto& e : executors_)
            if (descends(e.get(), root) && !e->finished.load(::std::memory_order_acquire)) return false;
        return true;
    }
    bool members_finished(const DetachedExecutor* root)
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        return members_finished_locked(root);
    }
    void await_members(const DetachedExecutor* root)
    {
        ::std::unique_lock<::std::mutex> lock(mutex_);
        done_cv_.wait(lock, [&] { return members_finished_locked(root); });
    }
    /*
     * A MEMBER IS TOLD BY ITS OWN FLAG. Every detached script runs on its executor's local_sig, so that flag is
     * what its body reads: each call the script makes is handed a context whose chain walks up to it. Raising
     * it is the whole telling: one store, which is also a crossing [SignalFlag], so a member parked on the
     * crossing word wakes. Nothing is asked of any entity, and nothing can refuse.
     */
    size_t interrupt_members(const DetachedExecutor* root)
    {
        ::std::lock_guard<::std::mutex> lock(mutex_);
        size_t n = 0;
        for (auto& e : executors_)
            if (descends(e.get(), root)) { e->local_interrupt.tell(); ++n; }
        return n;
    }
    void join_members(const DetachedExecutor* root)
    {
        // Every member's own members are members too, so the set taken out is closed under `creator`: nothing
        // left on the list points at an executor taken off it here.
        ::std::vector<::std::unique_ptr<DetachedExecutor>> taken;
        {
            ::std::lock_guard<::std::mutex> lock(mutex_);
            for (auto it = executors_.begin(); it != executors_.end();)
                if (descends(it->get(), root)) { taken.push_back(::std::move(*it)); it = executors_.erase(it); }
                else ++it;
        }
        for (auto& e : taken) if (e->thread.joinable()) e->thread.join();
        ::std::lock_guard<::std::mutex> lock(mutex_);
        for (auto& e : taken) joined_.push_back(::std::move(e));
    }

    /*
 * FINISHED SESSIONS ARE JOINED AND FREED. Every attach is a
 * session with its own thread, and a returned session that nobody joins keeps its thread's stack until shutdown.
 * The listener reaps them as it loops.
 *
 * JOINED, NOT ERASED. The cost is the thread's stack, and join() alone frees
 * it. The executor stays: a SignalContext is copied by value everywhere and is a bundle of pointers into the
 * executor's own flags (local_interrupt/terminate/user1), so an entity, a stream pair or an edge a session started
 * may hold them long after it returned -- erasing it would leave them pointing at freed memory. A kept executor
 * is a few hundred bytes; the flags stay valid for the life of the process.
 *
 * Guards: only a FINISHED session, and only one whose thread was handed over (set_thread, under this same lock --
 * a session that finishes before set_thread runs is not taken). A taken thread is no longer joinable, so it is
 * never taken twice. Joins happen outside the lock, as in join_members.
 */
    size_t reap_finished_sessions()
    {
        ::std::vector<::std::thread> taken;
        {
            ::std::lock_guard<::std::mutex> lock(mutex_);
            for (auto& e : executors_)
                if (e->is_session.load(::std::memory_order_acquire)
                    && e->finished.load(::std::memory_order_acquire)
                    && e->thread.joinable())
                    taken.push_back(::std::move(e->thread));
        }
        for (auto& t : taken) t.join();
        return taken.size();
    }

    static DetachedRegistry& getInstance()
    {
        static DetachedRegistry instance;
        return instance;
    }
};

// ---------------------------------------------------------------------------
// RunSignalScope — the synchronous counterpart to DetachedExecutor's
// local_sig, minus the thread and the registry bookkeeping. A `run` is over by
// the time control returns to the parent line, so there is nothing to list or
// signal after the fact.
//
// ITS FLAGS STAY WHILE ANYTHING READS THEM. What the script made belongs to the
// caller from here on, and a server among it carries a copy of this context,
// which points at the flags. So they are an open call's record (ScopeHold), and
// it goes with the last copy of the context: here when the script left nothing
// running, with the server otherwise.
//
// THE CONTEXT ABOVE IS COPIED ONLY WHEN IT IS A CALL'S. One that is a call's
// ends with it, so the record keeps a copy, which holds the caller's record in
// turn. Any other (main's, an executor's, a closure's boundary) outlives all
// that is under it, and a boundary is parented to by its ADDRESS
// (DetachedRegistry::create), so a copy must not stand in for it.
// ---------------------------------------------------------------------------
struct RunSignalScope
{
    SignalContext local_sig;

    RunSignalScope(const ::std::string& script, SignalContext* parent)
    {
        local_sig.tag       = ETCS::Buffer(("run:" + script).c_str());
        local_sig.scope     = ScopeHold(new ScopeRecord);
        ScopeRecord& record = *local_sig.scope.of;
        local_sig.interrupt = &record.flag;
        local_sig.terminate = &record.terminate;
        local_sig.user1     = &record.user1;
        if (parent && parent->scope.of)
        {
            record.called_with = *parent;
            parent = &record.called_with;
        }
        local_sig.setParent(parent);
    }
    RunSignalScope(const RunSignalScope&)            = delete;
    RunSignalScope& operator=(const RunSignalScope&) = delete;
};

// Defined below execute_command, which has a run of its own (CmdRun).
inline bool run_script(::std::istream& in,
                       const ::std::string& origin,
                       ExecutionContext& ctx,
                       ExecuteStatus* out_status = nullptr);

#ifdef ETCS_EXECUTOR_HOST
// ---------------------------------------------------------------------------
// resolve_run_bindings — resolves every binding against the CURRENT ctx and
// returns child_names ready to hand to a fresh ExecutionContext.
//
// Carries the whole NameBinding across, not just the RID: the launching
// script already knows what Module::Tag each name means, and the child would
// otherwise have to rediscover it. A binding whose entity is already dead is
// reported here rather than handed over as a name that resolves to nothing.
//
// Deliberately does NOT inject "root" itself. Both callers construct their
// own fresh Root, scoped to that child execution's own stack lifetime, AFTER
// this returns -- so the correct RID does not exist yet at this point. Each
// sets out["root"] immediately after constructing its Root. This is what
// makes "root" as a name always mean "whichever Root is anchoring THIS
// execution" rather than one entity threaded unchanged through every level.
// ---------------------------------------------------------------------------
inline bool resolve_run_bindings(const ::std::vector<::std::pair<::std::string,::std::string>>& bindings,
                                 ExecutionContext& ctx,
                                 const ExecSource& src,
                                 ::std::unordered_map<::std::string, NameBinding>& out)
{
    if (!ctx.root_entity)
    {
        exec_warn(src, "run/detach: current execution context has no root_entity set.");
        return false;
    }
    for (const auto& [child_key, parent_key] : bindings)
    {
        if (child_key == "root")
        {
            exec_warn(src, "run/detach: 'root' is reserved and cannot be rebound.");
            return false;
        }
        auto b = ETCS::lookup_live(ctx, parent_key);
        if (!b)
        {
            exec_warn(src, "run/detach: '" + parent_key + "' is not a name this script has.");
            return false;
        }
        NameBinding nb = *b;
        ETCS::Entity* e = resolve_bound_entity(nb);
        if (!e)
        {
            exec_warn(src, "run/detach: '" + parent_key + "' (RID:"
                         + ::std::to_string(nb.rid) + ") no longer resolves.");
            return false;
        }
        if (nb.tag.empty())
        {
            nb.module = e->getSourceModule().toString();
            nb.tag    = e->getSourceTag().toString();
        }
        out[child_key] = nb;
    }
    return true;
}

// ---------------------------------------------------------------------------
// check_pairs — every `a.X() -> b.Y()` in a file, before the first line runs.
// Whether two ends go together is the loader's to say (etcs_pair_refusal,
// DynamicLoader.h); this finds the two types and asks.
//
// What an action states is known once its module is loaded. So the modules the
// file names are loaded here, in the order its lines would, as far as the pairs
// need, and `held` keeps them until the file is done: a module's first entity
// may be many lines away. One that will not load is left for its own line to
// report, and so is a name nothing is bound to yet. Those pairs are asked about
// at the wiring (Entity::call).
// ---------------------------------------------------------------------------
using HeldModules = ::std::vector<::std::pair<::std::string, ::std::unique_ptr<ETCS::Root>>>;

inline void check_pairs(const ::std::vector<ScriptLine>& lines, ExecutionContext& ctx,
                        const ::std::string& origin, HeldModules& held,
                        ::std::vector<::std::string>& unmet)
{
    struct Type { ::std::string module, tag; };
    ::std::unordered_map<::std::string, Type> type_of;
    ::std::vector<::std::string>              modules;
    auto introduce = [&](const auto& c)
    {
        type_of[c.name] = Type{c.module, c.tag};
        modules.push_back(c.module);
    };
    for (const auto& sl : lines)
        if (const CmdAcquire* a = ::std::get_if<CmdAcquire>(&sl.cmd))                introduce(*a);
        else if (const CmdChildAcquire* c = ::std::get_if<CmdChildAcquire>(&sl.cmd)) introduce(*c);

    auto load = [&](const ::std::string& module, const ExecSource& src) -> ETCS::Root*
    {
        for (const auto& h : held) if (h.first == module) return h.second.get();
        auto root = ::std::make_unique<ETCS::Root>(ctx.sig ? *ctx.sig : ETCS::SignalContext{});
        if (!resolve_module(module, src, root.get())) root.reset();
        held.emplace_back(module, ::std::move(root));
        return held.back().second.get();
    };
    auto holds = [&](const ::std::string& module)
    {
        for (const auto& h : held) if (h.first == module) return true;
        return false;
    };
    size_t loaded = 0;
    auto bundle = [&](const ::std::string& name, const ExecSource& src) -> const ETCS::ModuleBundle*
    {
        Type t;
        if (const auto it = type_of.find(name); it != type_of.end())
        {
            t = it->second;
            while (loaded < modules.size() && !holds(t.module)) load(modules[loaded++], src);
        }
        else if (const auto b = lookup_live(ctx, name))
            if (ETCS::Entity* e = resolve_bound_entity(*b))
                t = Type{e->getSourceModule().toString(), e->getSourceTag().toString()};
        ETCS::Root* root = t.tag.empty() ? nullptr : load(t.module, src);
        if (!root) return nullptr;
        auto& catalog = root->module_.catalog();
        const auto at = catalog.find(t.tag);
        return at == catalog.end() ? nullptr : &at->second;
    };

    for (const auto& sl : lines)
    {
        const CmdAction* a = ::std::get_if<CmdAction>(&sl.cmd);
        if (!a || !a->is_stream) continue;
        const ExecSource src{origin, sl.number};
        const ETCS::ModuleBundle* from = bundle(a->receiver, src);
        const ETCS::ModuleBundle* to   = bundle(a->consumer_receiver, src);
        const ::std::string why = etcs_pair_refusal(from, ETCS::Buffer(a->action), to, ETCS::Buffer(a->consumer_action));
        if (!why.empty())
            unmet.push_back("'" + a->receiver + " -> " + a->consumer_receiver + "' (line "
                + ::std::to_string(sl.number) + "): " + why);
    }
}

// ---------------------------------------------------------------------------
// check_requirements — every `requires` in a file, checked together, before
// the first line runs, and every pair of stream ends with them (check_pairs).
//
// Both halves of a requirement are settled here, at the one moment both are
// knowable: that the name resolves to something live, and that what it
// resolves to carries every tag the bracket listed.
//
// Entity::hasTag routes on the first character, which is exactly the split
// this needs: an upper-case name reaches the `tags` map, which holds BOTH the
// is-a markers ETCS_MAKE_INSTANCE's generated constructor writes via
// addTypeTag AND the origin-affixed entries a spawned or attached child adds.
// One call answers both kinds. Lowercase flags live in a different map
// entirely and are unreachable from here -- which is what makes a bracketed
// requirement a stable assertion rather than something `unflag` could quietly
// invalidate afterward.
//
// All failures are reported together rather than one at a time: a caller
// missing three bindings should learn that once.
// ---------------------------------------------------------------------------
inline bool check_requirements(const ::std::vector<ScriptLine>& lines,
                               ExecutionContext& ctx,
                               const ::std::string& origin,
                               HeldModules& held)
{
    ::std::vector<::std::string> unmet;

    for (const auto& sl : lines)
    {
        const CmdRequires* r = ::std::get_if<CmdRequires>(&sl.cmd);
        if (!r) continue;

        ExecSource src{origin, sl.number};
        auto b = ETCS::lookup_live(ctx, r->name);
        if (!b)
        {
            unmet.push_back("'" + r->name + "' (line " + ::std::to_string(sl.number)
                + ") was not passed in, and no root global provides it");
            continue;
        }
        // lookup_live already established this resolves; it only did not
        // hand back the Entity*.
        ETCS::Entity* e = resolve_bound_entity(*b);
        if (!e) continue;

        ::std::vector<::std::string> missing;
        for (const auto& tag : r->tags)
            if (!e->hasTag(ETCS::Buffer(tag.c_str()))) missing.push_back(tag);

        if (!missing.empty())
        {
            ::std::string list;
            for (size_t i = 0; i < missing.size(); ++i)
                list += (i ? ", " : "") + missing[i];

            ::std::vector<ETCS::Buffer> carried;
            e->getTags(carried);
            ::std::string has;
            for (size_t i = 0; i < carried.size(); ++i)
                has += (i ? ", " : "") + carried[i].toString();

            unmet.push_back("'" + r->name + "' (line " + ::std::to_string(sl.number)
                + ") does not carry [" + list + "] -- RID:" + ::std::to_string(b->rid)
                + " carries [" + has + "]");
            continue;
        }

        // A required name is part of this script's closure exactly as a
        // spawned or attached one is: if it vanishes later and this script
        // names it again, that is a Vanished, not an ordinary miss.
        ctx.bind(r->name, *b);
    }
    check_pairs(lines, ctx, origin, held, unmet);

    if (unmet.empty()) return true;

    ::std::ostream& out = log_sink ? *log_sink : ::std::cerr;
    out << "[" << origin << "] will not run -- " << unmet.size()
        << " unmet requirement(s):\n";
    for (const auto& u : unmet) out << "  " << u << "\n";
    return false;
}
#endif // ETCS_EXECUTOR_HOST

#ifdef ETCS_EXECUTOR_HOST
/*
 * AN EXECUTION IS WHAT A THREAD CARRIES THROUGH ITS SCRIPTS: the lines of one,
 * those of the scripts it stands in by `run`, and `then`, what comes after the
 * last of them. It is an object and not that thread's stack, because a detach
 * hands all of it to another thread (carry).
 *
 * WITH NO `then`, somebody asked for these lines from C++ (run_script: a Shell's
 * Run, a tester) and stands on this thread until they are through. What is left
 * there is that caller, and no other thread can go on with it, so there a
 * detached script is what gets the new thread.
 */
struct ScriptFrame
{
    ::std::string             origin;
    ::std::vector<ScriptLine> lines;
    ExecutionContext*         ctx = nullptr;
    size_t                    at  = 0;              // the next line
    bool                      started = false;      // its `requires` were asked for
    bool                      closure_ended = false; // a closure ends once -- see after_line
    HeldModules               held;

    // What the `run` line that started it made for it.
    struct Ran
    {
        ::std::string     script;
        ExecutionContext& caller;
        RunSignalScope    scope;
        ETCS::Root        root;
        ExecutionContext  ctx;
        ::std::chrono::steady_clock::time_point since;

        Ran(const ::std::string& s, ExecutionContext& by)
            : script(s), caller(by), scope(s, by.sig), root(scope.local_sig) {}
    };
    ::std::unique_ptr<Ran>    ran;
};

struct Execution
{
    ::std::vector<ScriptFrame> frames;                      // the innermost last
    ExecuteStatus              status = ExecuteStatus::Ok;  // of the first script, once it is over
    ExecuteResult              ran;                         // of a `run` that nothing here started
    ::std::function<void(ExecuteStatus)> then;

    // A detached script's: its record in the registry, and what it stands on.
    // The main script has neither.
    DetachedExecutor*             self = nullptr;
    ::std::unique_ptr<ETCS::Root> root;
    ExecutionContext              ctx;
};

inline void          carry(::std::unique_ptr<Execution> it);
inline Execution*    run_lines(Execution& it);
inline ExecuteResult open_run(Execution& it, const CmdRun& c, ExecutionContext& ctx, const ExecSource& src);

/*
 * THE ONE PLACE A FAILED DETACH CAN STILL BE ANSWERED TO THE CALLER.
 *
 * ::std::thread throws when the platform refuses. Unguarded, a detach that
 * could not get a thread would unwind out of the executor instead of
 * failing the statement. The launching script then has no result to read and
 * carries on as though the job were running, which for a frame pump means a
 * black page and a runtime that is otherwise working perfectly.
 *
 * WHAT THIS CANNOT CATCH, said here so the next reader does not trust it too
 * far: under emscripten the thread is a Worker, and a Worker that dies while
 * re-instantiating the open dynamic libraries does so ASYNCHRONOUSLY -- this
 * constructor has already returned by then. That failure surfaces in the page
 * as `worker sent an error!` and cannot be reached from C++ at all. What is
 * caught here is the synchronous refusal: no thread was created.
 */
inline ExecuteResult no_thread(DetachedExecutor* exec, const ::std::string& why)
{
    // Marked finished so nothing waits on a job that never began --
    // wait_for_environment_drain counts these, and a registry entry
    // with no thread behind it would hold the runtime open forever.
    DetachedRegistry::getInstance().finish(exec);
    return {ExecuteStatus::Error,
            "detach: no thread for '" + exec->script + "' -- "
            + why + ". Nothing was launched, so whatever this "
            "script was going to do is not happening: a frame pump "
            "detached this way is the difference between a drawn page "
            "and a black one. Under emscripten a thread is a Worker "
            "and each one re-instantiates every open dynamic library, "
            "so this is usually browser memory rather than the wasm "
            "heap -- see ThreadPool::start_workers on which numbers "
            "move it."};
}

// `detach`, as far as the thread that says it answers for it: `job` is the
// script, ready to be carried, and empty where the line was refused.
inline ExecuteResult open_detached(const CmdDetach& c, ExecutionContext& ctx, const ExecSource& src,
                                   ::std::unique_ptr<Execution>& job)
{
    ::std::unordered_map<::std::string, NameBinding> child_names;
    if (!ETCS::resolve_run_bindings(c.bindings, ctx, src, child_names))
        return {ExecuteStatus::Error, "detach: binding resolution failed."};

    ::std::string script_path = ETCS::resolve_script_path(src.origin, c.script);

    /*
 * READ AND PARSED WHERE THE LINE STANDS. "Could not open" and "is not a script"
 * are answers to whoever wrote the detach, and they come before anything is
 * launched: said later, on a thread nobody waits for, they have no audience, and
 * a page whose frame pump is a detached script is a black canvas with nothing
 * that says why.
 *
 * On the web there is a second reason. A file stream carries a ::std::locale, and
 * destroying one releases the locale's imp through the function table. A Worker's
 * table is brought up to date at entry (__emscripten_dlsync_self), and one
 * launched while modules are still loading can reach that destructor before the
 * slots it needs agree. This thread is already running.
 *
 * ONLY SYNTAX. Whether the script's `requires` are satisfiable is its own
 * question: it depends on what exists when it runs, not on what exists now.
 */
    ::std::vector<ScriptLine> lines;
    {
        ::std::ifstream in(script_path);
        if (!in.is_open())
            return {ExecuteStatus::Error,
                    "detach: could not open '" + script_path + "'."};
        read_script(in, lines);
    }
    ::std::string bad;
    size_t n = 0;
    for (const auto& sl : lines)
        if (::std::holds_alternative<CmdError>(sl.cmd))
        {
            if (++n <= 3)
                bad += "\n  line " + ::std::to_string(sl.number) + ": "
                     + ::std::get<CmdError>(sl.cmd).message;
        }
    if (n)
        return {ExecuteStatus::Error,
                "detach: '" + script_path + "' is not a script -- "
                + ::std::to_string(n) + " line(s) did not parse."
                + bad + (n > 3 ? "\n  ..." : "")
                + "\n  Nothing was launched. If this path is served rather "
                  "than local, what arrived is probably not the file."};

    /*
 * A DETACHED SCRIPT IS A CONTROL THREAD, AND THE REGISTRY IS ITS RECORD.
 *
 * One path, whatever is running us. The executor is the job's identity and its
 * signal authority [local_sig, parented at create to the closure it was
 * detached inside]; `creator` is the edge to the script that started it, so
 * "which jobs did this script start" is the registry's descendants of it; and
 * the job's own Root, its execution's, is what its entities hang off for as long
 * as it runs.
 *
 * Nothing is asked of the entity an execution is rooted on. A type that runs
 * scripts is a provider's; starting, signalling and joining a control thread
 * are the executor's, here.
 *
 * Made only now, with the script read and parsed: a row stands for a thread, and
 * whoever waits for every row to finish waits on this one.
 */
    DetachedExecutor* exec = DetachedRegistry::getInstance().create(c.script, ctx.sig);
    uint64_t exec_id = exec->id;
    ETCS_LOG("CommandExecutor", "detach: launching " << script_path
             << " [id:" << exec_id << "]");

    // Deliberately NOT capturing ctx.root_entity for the child.
    // Handing the parent's Root straight to the child would mean
    // every detached script sharing one parent fights over
    // that ONE Root's single module_ slot, and attachModule's
    // already-bound guard silently drops any second, DIFFERENT
    // module request: whichever detached sibling ran first wins the
    // shared root and the others get nothing. Each detached script
    // has its OWN fresh Root, and binds "root" to THAT Root's RID.
    job = ::std::make_unique<Execution>();
    job->self = exec;
    job->root = ::std::make_unique<ETCS::Root>(exec->local_sig);
    job->then = [exec](ExecuteStatus) { DetachedRegistry::getInstance().finish(exec); };

    ExecutionContext& child_ctx = job->ctx;
    child_names["root"]   = NameBinding{job->root->getRID(), "", ""};
    child_ctx.sig         = &exec->local_sig;
    child_ctx.root_entity = job->root.get();
    child_ctx.parent      = ctx.parent;
    child_ctx.names       = child_names;
    child_ctx.is_root     = false;   // never publishes globals

    // Injected RIDs count in the closure exactly as spawned ones
    // do -- tested for liveness AT CAPTURE, which is also what
    // keeps "root" out of it without special-casing the name.
    for (const auto& [n, b] : child_ctx.names)
        if (ETCS::resolve_bound_entity(b)) child_ctx.own(b.rid);

    ScriptFrame first;
    first.origin = script_path;
    first.lines  = ::std::move(lines);
    first.ctx    = &child_ctx;
    job->frames.push_back(::std::move(first));
    return {ExecuteStatus::Ok, ""};
}
#endif // ETCS_EXECUTOR_HOST

// ===========================================================================
// execute_command
// ===========================================================================
inline ExecuteResult execute_command(const Command& cmd,
                                     ExecutionContext& ctx,
                                     const ExecSource& src)
{
    (void)ctx;   // every arm touching it is #ifdef ETCS_EXECUTOR_HOST; a module build reads none

    return ::std::visit([&](auto&& c) -> ExecuteResult
    {
        using T = ::std::decay_t<decltype(c)>;

        if constexpr (::std::is_same_v<T, CmdExit>)
            return {ExecuteStatus::Exit, ""};

        if constexpr (::std::is_same_v<T, CmdError>)
        {
            ETCS::exec_warn(src, c.message);
            return {ExecuteStatus::Error, c.message};
        }

        // Checked as a whole file before line one runs (check_requirements).
        // Reaching one during execution means it has already been satisfied.
        if constexpr (::std::is_same_v<T, CmdRequires>)
            return {ExecuteStatus::Ok, ""};

        if constexpr (::std::is_same_v<T, CmdAcquire>)
        {
#ifdef ETCS_EXECUTOR_HOST
            if (ctx.introduced(c.name))
                return {ExecuteStatus::Error,
                    "'" + c.name + "' is already introduced in this script."};

            if (c.verb == AcquireVerb::Spawn)
            {
                // Overwriting globals is a real mechanism (one runtime, one
                // table, later writes win). What is refused is doing it BY
                // ACCIDENT: `spawn` means "make a new one", so a word that
                // already answers to something was almost certainly meant to
                // reach it. The scope is named because the fix differs -- a
                // local clash is a contradiction, a global one is composition.
                if (auto clash = ETCS::lookup_live(ctx, c.name))
                {
                    const bool local = ctx.introduced(c.name);
                    ::std::string what = clash->tag.empty()
                        ? ::std::string("RID:") + ::std::to_string(clash->rid)
                        : clash->module + "::" + clash->tag
                          + " RID:" + ::std::to_string(clash->rid);
                    return {ExecuteStatus::Error,
                        "spawn '" + c.name + "': clobbering " + (local ? "local" : "global")
                        + " '" + c.name + "' (" + what + "). Did you mean attach/ensure instead?"};
                }

                ETCS::Entity* e = ETCS::spawn_entity(c.module, c.tag, ctx, src);
                if (!e) return {ExecuteStatus::Error, "spawn failed."};
                ctx.bind(c.name, e->getRID(), c.module, c.tag);
                ETCS_LOG("CommandExecutor", "spawn " << c.module << "::" << c.tag
                         << " " << c.name << " -> RID:" << e->getRID());
                return {ExecuteStatus::Ok, ""};
            }

            // attach / ensure both begin by asking the closure. The ONLY
            // difference between them is what happens when the answer is no.
            auto existing = ETCS::lookup_live(ctx, c.name);
            if (existing)
            {
                ETCS::Entity* e = ETCS::resolve_bound_entity(*existing);
                if (e)
                {
                    const ::std::string have_mod = existing->module.empty()
                        ? e->getSourceModule().toString() : existing->module;
                    const ::std::string have_tag = existing->tag.empty()
                        ? e->getSourceTag().toString() : existing->tag;

                    if (have_mod != c.module || have_tag != c.tag)
                        return {ExecuteStatus::Unmet,
                            "'" + c.name + "' is " + have_mod + "::" + have_tag
                            + ", not " + c.module + "::" + c.tag + "."};

                    ctx.bind(c.name, existing->rid, have_mod, have_tag);
                    ETCS_LOG("CommandExecutor", acquire_verb_name(c.verb) << " "
                             << c.module << "::" << c.tag << " " << c.name
                             << " -> RID:" << existing->rid << " (existing)");
                    return {ExecuteStatus::Ok, ""};
                }
            }

            if (c.verb == AcquireVerb::Attach)
                return {ExecuteStatus::Unmet,
                    "attach '" + c.name + "': nothing in scope. Did you mean ensure?"};

            ETCS::Entity* e = ETCS::spawn_entity(c.module, c.tag, ctx, src);
            if (!e) return {ExecuteStatus::Error, "ensure: spawn failed."};
            ctx.bind(c.name, e->getRID(), c.module, c.tag);
            ETCS_LOG("CommandExecutor", "ensure " << c.module << "::" << c.tag
                     << " " << c.name << " -> RID:" << e->getRID() << " (new)");
#endif
            return {ExecuteStatus::Ok, ""};
        }

        if constexpr (::std::is_same_v<T, CmdChildAcquire>)
        {
#ifdef ETCS_EXECUTOR_HOST
            // Same rule as top-level spawn -- a child spawn introduces a name
            // too, and the ambiguity is the same whoever's child it is.
            if (c.verb == AcquireVerb::Spawn)
            {
                if (auto clash = ETCS::lookup_live(ctx, c.name))
                {
                    const bool local = ctx.introduced(c.name);
                    return {ExecuteStatus::Error,
                        c.parent_name + ".spawn '" + c.name + "': clobbering "
                        + (local ? "local" : "global") + " '" + c.name + "' (RID:"
                        + ::std::to_string(clash->rid) + "). Did you mean "
                        + c.parent_name + ".attach/.ensure instead?"};
                }
            }
            else if (ctx.introduced(c.name))
                return {ExecuteStatus::Error,
                    "'" + c.name + "' is already introduced in this script."};

            auto parent = ETCS::resolve_receiver(c.parent_name, ctx, src);
            if (!parent)
                return {ctx.lost_rid ? ExecuteStatus::Vanished : ExecuteStatus::Error,
                        "parent '" + c.parent_name + "' unavailable."};

            // The parent is part of the MATCH, not the search order: a
            // same-named child of some OTHER parent never binds here.
            if (c.verb != AcquireVerb::Spawn)
            {
                auto existing = ETCS::lookup_live(ctx, c.name);
                if (existing)
                {
                    ETCS::Entity* prior = ETCS::resolve_bound_entity(*existing);
                    if (prior && prior->getParent() == parent->entity)
                    {
                        const ::std::string have_tag = prior->getSourceTag().toString();
                        if (have_tag != c.tag)
                            return {ExecuteStatus::Unmet,
                                "'" + c.name + "' is a " + have_tag + " child, not a "
                                + c.tag + "."};
                        ctx.bind(c.name, existing->rid, c.module, c.tag);
                        ETCS_LOG("CommandExecutor", c.parent_name << "."
                                 << acquire_verb_name(c.verb) << " " << c.name
                                 << " -> RID:" << existing->rid << " (existing child)");
                        return {ExecuteStatus::Ok, ""};
                    }
                }
                if (c.verb == AcquireVerb::Attach)
                    return {ExecuteStatus::Unmet,
                        c.parent_name + ".attach '" + c.name + "': no such child. Did you "
                        "mean " + c.parent_name + ".ensure?"};
            }

            const ETCS::LifetimeOwner host = ETCS::module_host(c.module, ctx);
            if (!ETCS::resolve_module(c.module, src, host))
                return {ExecuteStatus::Error, "module not found: " + c.module};

            ETCS::Entity* child = ETCS::make_typed_child(host.module(), c.tag,
                                                         parent->entity, src);
            if (!child) return {ExecuteStatus::Error, "child construction failed."};

            ctx.bind(c.name, child->getRID(), c.module, c.tag);
            ETCS_LOG("CommandExecutor", c.parent_name << "."
                     << acquire_verb_name(c.verb) << "(" << c.module << "::" << c.tag
                     << " " << c.name << ") -> RID:" << child->getRID());
#endif
            return {ExecuteStatus::Ok, ""};
        }

        if constexpr (::std::is_same_v<T, CmdUnflag>)
        {
#ifdef ETCS_EXECUTOR_HOST
            auto r = ETCS::resolve_receiver(c.receiver, ctx, src);
            if (!r)
                return {ctx.lost_rid ? ExecuteStatus::Vanished : ExecuteStatus::Error,
                        "unflag: receiver unavailable."};
            // removeTag routes through the SAME TagModifyEvent /
            // Scope::interruptLabel path any other removal does -- if c.flag
            // names an active_scope_* label this reaches in and interrupts
            // that stream call's own SignalContext, not merely bookkeeping.
            try { r->entity->removeTag(ETCS::Buffer(c.flag.c_str())); }
            catch (const ::std::exception& ex)
            {
                ETCS::exec_warn(src, ::std::string("unflag: ") + ex.what());
                return {ExecuteStatus::Error, ex.what()};
            }
            ETCS_LOG("CommandExecutor", "unflag: removed '" << c.flag << "' from "
                     << c.receiver << " RID:" << r->binding.rid);
#endif
            return {ExecuteStatus::Ok, ""};
        }

        if constexpr (::std::is_same_v<T, CmdKill>)
        {
#ifdef ETCS_EXECUTOR_HOST
            auto r = ETCS::resolve_receiver(c.receiver, ctx, src);
            if (!r)
                return {ctx.lost_rid ? ExecuteStatus::Vanished : ExecuteStatus::Error,
                        "kill: receiver unavailable."};

            // Both forms only REQUEST. The scope leaves the registry when its
            // body actually notices and returns, so neither branch waits, and
            // a script that needs the work to have genuinely stopped has to
            // observe that some other way. Making kill block would mean
            // blocking the executor on a body that may be mid-syscall.
            if (c.has_index)
            {
                if (!r->entity->interruptScopeAt(c.label, c.index))
                {
                    ETCS::exec_warn(src, "kill: no live '" + c.label + "' at index "
                                      + ::std::to_string(c.index) + ".");
                    return {ExecuteStatus::Ok, ""};
                }
                ETCS_LOG("CommandExecutor", "kill: interrupt requested for "
                         << c.label << " " << c.index << " on " << c.receiver);
            }
            else
            {
                size_t n = r->entity->interruptAllOfLabel(c.label);
                if (n == 0)
                {
                    ETCS::exec_warn(src, "kill: no live '" + c.label + "' on "
                                      + c.receiver + ".");
                    return {ExecuteStatus::Ok, ""};
                }
                ETCS_LOG("CommandExecutor", "kill: interrupt requested for all "
                         << n << " live '" << c.label << "' on " << c.receiver);
            }
#endif
            return {ExecuteStatus::Ok, ""};
        }

        if constexpr (::std::is_same_v<T, CmdAction>)
        {
#ifdef ETCS_EXECUTOR_HOST
            auto r = ETCS::resolve_receiver(c.receiver, ctx, src);
            if (!r)
                return {ctx.lost_rid ? ExecuteStatus::Vanished : ExecuteStatus::Error,
                        "receiver '" + c.receiver + "' unavailable."};

            // ---- stream: one line, both ends -----------------------------
            //
            // The CONSUMER owns the frame -- DEFINE_STREAM_FUNC_CONSUME runs
            // its body inline on this thread while PRODUCE enqueues -- so the
            // pair is built on the consumer and the producer is handed in.
            // That is also what lets the two ends live on different entities,
            // and therefore different modules.
            if (c.is_stream)
            {
                auto cons = ETCS::resolve_receiver(c.consumer_receiver, ctx, src);
                if (!cons)
                    return {ctx.lost_rid ? ExecuteStatus::Vanished : ExecuteStatus::Error,
                            "consumer '" + c.consumer_receiver + "' unavailable."};

                // A property of what a stream IS, not a limit here: the pair's
                // channel is the only route to the consumer, so a payload on
                // that side assumes it is reachable outside the channel. What
                // it needs travels in what the producer sends. Refused rather
                // than dropped.
                if (!c.consumer_payload.empty())
                    return {ExecuteStatus::Error,
                        "stream: the consuming end takes no payload -- '"
                        + c.consumer_payload + "' would have to arrive through what the "
                        "producer sends."};

                ETCS::Buffer prod_buf, cons_buf, config;
                ::std::string payload = ETCS::substitute_name_tokens(c.payload, ctx);
                // Buffer::write refuses an oversize string and leaves the buffer
                // as it was -- empty here -- so an unchecked write would run the
                // producer with NO config rather than the one written.
                if (!prod_buf.write((r->binding.tag + "." + c.action).c_str())
                    || !cons_buf.write((cons->binding.tag + "." + c.consumer_action).c_str())
                    || (!payload.empty() && !config.write(payload.c_str())))
                    return {ExecuteStatus::Error, "stream: '" + c.receiver + "." + c.action
                        + "' payload or action name exceeds a work buffer ("
                        + ::std::to_string(MAX_TAG_BUFFER_SIZE - 1) + " bytes) -- refused, not truncated."};

                ETCS_LOG("CommandExecutor", c.receiver << "." << c.action
                         << " -> " << c.consumer_receiver << "." << c.consumer_action
                         << (payload.empty() ? "" : " [" + payload + "]"));
                // Found again and held, since another script may have deleted
                // one of them in the meantime.
                ETCS::LifetimeHold from = ETCS::hold_bound_entity(r->binding);
                ETCS::LifetimeHold to   = ETCS::hold_bound_entity(cons->binding);
                if (!from || !to)
                    return {ExecuteStatus::Error, "stream: '" + (!from ? c.receiver : c.consumer_receiver)
                        + "' was deleted before the line could start."};
                try { ETCS::Entity::call(from, prod_buf, to, cons_buf, config, *ctx.sig); }
                catch (const ::std::exception& ex)
                {
                    ETCS::exec_warn(src, ::std::string("stream error: ") + ex.what());
                    return {ExecuteStatus::Error, ex.what()};
                }
                ETCS_PASS_CANCEL
                catch (...)
                {
                    ETCS::exec_warn(src, "stream crashed (unknown exception).");
                    return {ExecuteStatus::Fatal, "unknown stream exception."};
                }
                return {ExecuteStatus::Ok, ""};
            }

            // ---- ordinary action -----------------------------------------
            ETCS::Buffer act_buf;
            if (!act_buf.write((r->binding.tag + "." + c.action).c_str()))
                return {ExecuteStatus::Error, "action name '" + r->binding.tag + "." + c.action
                    + "' exceeds a work buffer -- refused."};

            try
            {
                // @name becomes a RID here, so a work function taking a <rid>
                // argument (every filter/route registration) can be written by
                // name rather than by a number copied out of a log.
                ::std::string payload = ETCS::substitute_name_tokens(c.payload, ctx);

                ETCS::Buffer payload_buf;
                // As the stream case: unchecked, an oversize payload would arrive EMPTY,
                // and the action would run with no arguments instead of failing.
                if (!payload.empty() && !payload_buf.write(payload.c_str()))
                    return {ExecuteStatus::Error, "action '" + c.action + "' on " + c.receiver
                        + ": payload is " + ::std::to_string(payload.size()) + " bytes, a work buffer holds "
                        + ::std::to_string(MAX_TAG_BUFFER_SIZE - 1) + " -- refused, not truncated."};

                ETCS_LOG("CommandExecutor", c.receiver << "." << c.action
                         << "(" << payload << ")  [" << r->binding.module
                         << "::" << r->binding.tag << " RID:" << r->binding.rid << "]");
                // A line somebody types is outside; a script's are its own.
                if (src.origin == "(interactive)") ETCS::Entity::callFromOutside(r->entity, act_buf, payload_buf, *ctx.sig);
                else                               r->entity->call(act_buf, payload_buf, *ctx.sig);
                ETCS_LOG("CommandExecutor", "[workFunc]: " << payload_buf);
            }
            catch (const ::std::exception& ex)
            {
                ETCS::exec_warn(src, "action '" + c.action + "' on " + c.receiver
                                  + " (" + r->binding.module + "::" + r->binding.tag
                                  + "): " + ex.what());
                return {ExecuteStatus::Error, ex.what()};
            }
            ETCS_PASS_CANCEL
            catch (...)
            {
                ETCS::exec_warn(src, "action crashed (unknown exception).");
                return {ExecuteStatus::Fatal, "unknown action exception."};
            }
#endif
            return {ExecuteStatus::Ok, ""};
        }

        // Said to a caller in C++, a prompt above all: what is left there is that
        // caller, so the new thread is the detached script's. A script with nobody
        // under it hands on what is left of itself instead (run_lines).
        if constexpr (::std::is_same_v<T, CmdDetach>)
        {
#ifdef ETCS_EXECUTOR_HOST
            ::std::unique_ptr<Execution> job;
            ExecuteResult opened = open_detached(c, ctx, src, job);
            if (!job) return opened;
            DetachedExecutor* const exec = job->self;
            // A thread's body has to be copyable, and an execution has one owner.
            auto body = ::std::make_shared<::std::unique_ptr<Execution>>(::std::move(job));
            ::std::string why;
            if (!DetachedRegistry::getInstance().start(exec, [body] { carry(::std::move(*body)); }, why))
                return no_thread(exec, why);
#endif
            return {ExecuteStatus::Ok, ""};
        }
 
        if constexpr (::std::is_same_v<T, CmdRun>)
        {
#ifdef ETCS_EXECUTOR_HOST
            Execution one;
            ExecuteResult opened = open_run(one, c, ctx, src);
            if (one.frames.empty()) return opened;
            run_lines(one);
            return one.ran;
#endif
            return {ExecuteStatus::Ok, ""};
        }
 
        return {ExecuteStatus::Error, "unhandled command type"};
    }, cmd);
}
 
#ifdef ETCS_EXECUTOR_HOST
/*
 * dissolve_closure -- delete everything this execution created.
 *
 * The teardown of ExecutionContext::owned_. That set is the record of what a
 * script brought into being, and its own comment calls it "provenance, not a
 * sweep". That holds for a script that finishes normally: it SHOULD leave its
 * entities standing -- that is what `etcs script.etcs` plus a drain is -- so
 * a sweep on completion would be wrong. A closure that is ENDED is the case
 * this is for.
 *
 * CASCADING, and that reaches past the set on purpose. deleteEntity(e, true)
 * takes the whole subtree, including children some other execution spawned
 * underneath one of ours -- because once the node they hang off is gone there
 * is nothing left that owns them, and leaving them is how the resident scene
 * graph in a closed window survives.
 *
 * Order does not matter, so the unordered set stays as it is: a parent deleted
 * first takes its children with it, and their RIDs then fail to resolve on
 * their own turn and are skipped. A miss is the ordinary case, not an error.
 *
 * EXCEPT THE THING IT RAN UNDER. root_entity is what GRANTED the closure, not
 * a member of it -- a Shell anchoring the execution is bound as `root` and
 * therefore sits in owned_ like anything else, and sweeping it would have the
 * shell delete itself the first time a script it ran was signalled. The
 * boundary that makes the raise stop at the shell and the guard that keeps the
 * shell out of its own sweep are the same statement from two sides.
 *
 * WHAT THE RECORD STILL MISSES, said here rather than left to be found. `run`
 * is blocking, so a nested script's owned_ is merged into its caller's when it
 * returns (CmdRun above) and the root's set is total for that whole branch.
 * `detach` is not: a detached member's owned_ lives on its own DetachedExecutor
 * and is gone by the time join_all returns, so anything it spawned that does
 * NOT hang off a RID handed out of the root's set is reachable from no record
 * at all. Cascading covers the ordinary case -- a detached job draws into an
 * anchor it was passed -- and a job that spawns from its own root is the case
 * that survives a sweep. The fix is a merge on join, which needs a parent link
 * DetachedExecutor does not carry; it is not in this patch.
 *
 * Clears owned_ afterwards, so a second call is a no-op rather than a second
 * pass over dead RIDs.
 */
inline size_t dissolve_closure(ExecutionContext& ctx, const ExecSource& src)
{
    const ETCS::RID anchor = ctx.root_entity ? ctx.root_entity.getRID() : 0;

    size_t gone = 0;
    for (ETCS::RID rid : ctx.owned_)
    {
        if (rid == anchor) continue;
        ETCS::Entity* e = ETCS::resolve_entity_anywhere(rid);
        if (!e) continue;
        try
        {
            e->getOwningArena().deleteEntity(e, true);
            ++gone;
        }
        catch (const ::std::exception& ex)
        {
            exec_warn(src, ::std::string("dissolve: RID ") + ::std::to_string(rid)
                         + " refused deletion -- " + ex.what());
        }
    }
    ctx.owned_.clear();
    return gone;
}
#endif // ETCS_EXECUTOR_HOST

#ifdef ETCS_EXECUTOR_HOST
// ===========================================================================
// run_script
// ===========================================================================
// One more script to go through, the innermost. False where some of it did not
// parse: those stop the file before any of it runs. Reported together -- a file
// with four typos should show four, not the first one four times.
inline bool open_script(Execution& it, ::std::istream& in, const ::std::string& origin,
                        ExecutionContext& ctx, ::std::unique_ptr<ScriptFrame::Ran> ran = nullptr)
{
    ScriptFrame f;
    f.origin = origin;
    f.ctx    = &ctx;
    f.ran    = ::std::move(ran);
    read_script(in, f.lines);

    ::std::vector<const ScriptLine*> bad;
    for (const auto& sl : f.lines)
        if (::std::holds_alternative<CmdError>(sl.cmd)) bad.push_back(&sl);
    if (!bad.empty())
    {
        ::std::ostream& out = log_sink ? *log_sink : ::std::cerr;
        out << "[" << origin << "] will not run -- " << bad.size()
            << " line(s) did not parse:\n";
        for (const auto* sl : bad)
            out << "  line " << sl->number << ": "
                << ::std::get<CmdError>(sl->cmd).message << "\n";
        return false;
    }
    it.frames.push_back(::std::move(f));
    return true;
}

// A `run` line: its script on top of the one it stands in, or why not.
inline ExecuteResult open_run(Execution& it, const CmdRun& c, ExecutionContext& ctx, const ExecSource& src)
{
    ::std::unordered_map<::std::string, NameBinding> child_names;
    if (!ETCS::resolve_run_bindings(c.bindings, ctx, src, child_names))
        return {ExecuteStatus::Error, "run: binding resolution failed."};

    ::std::string script_path = ETCS::resolve_script_path(src.origin, c.script);
    ::std::ifstream in(script_path);
    if (!in.is_open())
    {
        ETCS::exec_warn(src, "run: could not open '" + script_path + "'");
        return {ExecuteStatus::Error, "run: file not found."};
    }

    // Own local sig, and own local Root scoped to exactly this run's
    // lifetime -- same reasoning as detach's, in sequential form. A
    // nested run wanting a DIFFERENT module than the parent's
    // root already has bound would otherwise be silently dropped by
    // attachModule's already-bound guard.
    auto ran = ::std::make_unique<ScriptFrame::Ran>(c.script, ctx);
    child_names["root"] = NameBinding{ran->root.getRID(), "", ""};

    ExecutionContext& child_ctx = ran->ctx;
    child_ctx.sig         = &ran->scope.local_sig;
    child_ctx.names       = child_names;
    child_ctx.root_entity = &ran->root;
    child_ctx.parent      = ctx.parent;
    child_ctx.is_root     = false;
    for (const auto& [n, b] : child_ctx.names)
        if (ETCS::resolve_bound_entity(b)) child_ctx.own(b.rid);

    ETCS_LOG("CommandExecutor", "run: " << script_path << " (blocking)");
    ran->since = ::std::chrono::steady_clock::now();
    if (open_script(it, in, script_path, child_ctx, ::std::move(ran))) return {ExecuteStatus::Ok, ""};
    ::std::cerr << "  [run] " << c.script << " crashed\n";
    return {ExecuteStatus::Fatal, "run: child script hit a fatal error."};
}

// What the `run` line comes to, once its script is over.
inline ExecuteResult close_run(ScriptFrame::Ran& r, ExecuteStatus status)
{
    ::std::string elapsed = ETCS::format_duration_ns(
        ::std::chrono::duration_cast<::std::chrono::nanoseconds>(::std::chrono::steady_clock::now() - r.since).count());

    /*
 * THE CLOSURE IS THE ROOT'S, so what this run made joins the caller's record.
 *
 * Its context goes with its frame, here. Everything the child spawned that does
 * not hang off a name the caller passed in -- anything rooted on the child's own
 * `root` -- would leave the record entirely,
 * and dissolve_closure would then walk a set that no longer describes the
 * closure. The scene scripts are exactly that shape: they spawn under an
 * `anchor` they were handed, so cascading covers them, and a script that
 * spawns under its own root is the case that would go silently unrecorded.
 *
 * Safe because `run` is BLOCKING. The caller cannot be doing anything else
 * with these RIDs while the child holds them, and by here the child is done.
 *
 * TWO THINGS ARE FILTERED OUT, and neither is an optimisation.
 *
 * Its Root goes with it, and it entered owned_ through the "root" binding
 * (open_run) -- carrying it up would
 * seed the caller's set with a RID guaranteed to stop resolving, which the
 * liveness probe in after_line reads as "the closure dissolved". It is skipped
 * by identity rather than by the resolve test, because it is still very much
 * alive right here.
 *
 * Anything that no longer resolves is skipped too: a child that deleted its own
 * entity and moved on is not in error, for the reason Command.h already gives,
 * and a dead RID in the caller's set says the same false thing.
 */
    const ETCS::RID run_root_rid = r.root.getRID();
    for (ETCS::RID rid : r.ctx.owned_)
        if (rid != run_root_rid && ETCS::resolve_entity_anywhere(rid)) r.caller.own(rid);

    if (status == ExecuteStatus::Ok)
    {
        ETCS_LOG("CommandExecutor", "  [run] completed " << r.script
                 << " in " << elapsed);
    }
    else if (status == ExecuteStatus::Exit)
    {
        ETCS_LOG("CommandExecutor", "  [run] " << r.script
                 << " stopped via 'exit' after " << elapsed);
    }
    else if (status == ExecuteStatus::Unmet)
    {
        // The child declared a requirement this call did not satisfy.
        // Its own report already listed every one; the caller
        // continues, because a run that could not start is a recorded
        // outcome like any other refusal.
        ETCS_LOG("CommandExecutor", "  [run] " << r.script
                 << " did not start -- unmet requirements (" << elapsed << ")");
    }
    else if (status == ExecuteStatus::Vanished)
    {
        // Control returns to this caller at the next line. The caller
        // is not killed -- it may separately vanish on its own next
        // reference, and that is a different event.
        ETCS_LOG("CommandExecutor", "  [run] " << r.script
                 << " stopped: a dependency vanished (" << elapsed << ")");
    }
    else if (r.scope.local_sig.isInterrupted() || r.scope.local_sig.isTerminated())
    {
        ETCS_LOG("CommandExecutor", "  [run] " << r.script
                 << " interrupted after " << elapsed << " (parent unaffected)");
    }
    else
    {
        ::std::cerr << "  [run] " << r.script << " crashed after " << elapsed << "\n";
        return {ExecuteStatus::Fatal, "run: child script hit a fatal error."};
    }
    return {ExecuteStatus::Ok, ""};
}

inline void after_line(Execution& it, const ExecuteResult& result);

// The innermost script is over. Where a `run` started it, that line is over too.
inline void leave(Execution& it, ExecuteStatus status)
{
    ScriptFrame f = ::std::move(it.frames.back());
    it.frames.pop_back();
    f.held.clear();
    if (!f.ran) { it.status = status; return; }

    it.ran = close_run(*f.ran, status);
    f.ran.reset();
    if (!it.frames.empty()) after_line(it, it.ran);
}

// The line before `at` is over, with `result`: what that says of its script.
inline void after_line(Execution& it, const ExecuteResult& result)
{
    ScriptFrame&      f   = it.frames.back();
    ExecutionContext& ctx = *f.ctx;
    const ExecSource  src{f.origin, f.lines[f.at - 1].number};

    // A failed ACTION is not a stop -- see ExecuteStatus. These five are.
    if (result.status == ExecuteStatus::Exit
     || result.status == ExecuteStatus::Fatal
     || result.status == ExecuteStatus::Unmet
     || result.status == ExecuteStatus::Vanished
     || result.status == ExecuteStatus::Error)
    {
        if (result.status != ExecuteStatus::Exit)
        {
            exec_warn(src, ::std::string("stopping: ")
                + execute_status_name(result.status)
                + (result.message.empty() ? "" : " -- " + result.message));
        }
        return leave(it, result.status);
    }

    /*
 * TOTAL CLOSURE. The rule is on the closure, not on the lines.
 *
 * A closure is the set of RIDs one entry-point script granted, plus
 * everything the scripts it detached were handed out of that set. Validity
 * comes in exactly that grouping, so the set stops being valid TOGETHER --
 * and the members that were still using it have to be wound up HERE,
 * before the rest of this file runs, rather than at process shutdown after
 * this script has already dissolved the thing they were holding.
 *
 * TWO WAYS A CLOSURE ENDS, and both are it ending, not two policies:
 *
 *   signalled   the most-global authority on the active chain was raised --
 *               the cross on a window, an explicit Close, SIGINT at the
 *               command line, a terminate. SignalContext::raiseClosure is
 *               how a work function says this; raising *ctx.interrupt says
 *               something else entirely (it ends the CALL) and cannot
 *               reach past the frame: a cross that raised it would
 *               close a window while the frame edge drawing into it kept
 *               running.
 *
 *   dissolved   an RID this script owns stopped resolving. Deleting one is
 *               a script saying so deliberately, which is why the first
 *               Delete of a teardown sequence is the end of the closure and
 *               not merely a line: `overlay.Delete()` invalidates nothing
 *               a detached member holds, but it proves the script has
 *               moved on to unmaking what it made, and `main.Delete()`
 *               three lines later is the one that faults.
 *
 * A dissolved closure does not end THIS script -- the remaining lines are
 * its own teardown and must still run. Stopping is a separate question,
 * answered by lost_rid just below: winding up the closure is what a script
 * does, being unable to name a receiver it depends on is what stops it. A
 * signalled closure is swept and then stopped (SIGNALLED ONLY, below).
 *
 * Once, hence closure_ended. A closure that has been wound up is over; a
 * `detach` after it opens a new set rather than rejoining a dead one.
 *
 * The signal already reaches the members: DetachedRegistry::create parents
 * every detached local_sig to its closure root, or to the process root when
 * there is none, ACTIVE edge, precisely so a detached script sits inside the
 * closure of the entry-point script that started it. What is done here is
 * raising it where they can see it, and then waiting for them to notice.
 *
 * WHICH OF THE TWO IS ASKED DEPENDS ON THE DETACHED MEMBERS, and only that.
 * A raise is two atomic loads, so it is asked at every line whether or not
 * anything is detached -- a signalled closure with nothing detached is still
 * a closure that ended, and must not run on. The dissolved test is a resolve
 * per owned RID, so it is asked
 * only while the closure actually HAS live detached members: a script with
 * nothing detached can invalidate whatever it likes for free, which is also
 * the only case the "provenance, not a sweep" note (Command.h)
 * protects.
 *
 * Winding up is likewise conditional on there being members to wind up, and
 * waits on each member's end as a wake (DetachedRegistry::finish), with no
 * deadline: a detached member that ignores its interrupt is a bug in that
 * member, answered by the watchdog and by causal exhaustion, never by a timer
 * here that would let this script delete what the member still holds.
 */
    if (ctx.is_root && !f.closure_ended)
    {
        // Inside a detached thread [a socket session, a `detach` job] the closure is THIS thread's: only what it
        // detached counts, and only that is wound up [the whole registry includes every other
        // session, and the root interrupt reaches the control listener].
        DetachedExecutor* const self_exec = tl_detached_self;
        DetachedRegistry& reg = DetachedRegistry::getInstance();
        const bool detached = self_exec ? !reg.members_finished(self_exec) : !reg.main_members_finished();

        const char* why = nullptr;
        bool signalled = false;
        if (ctx.sig && (ctx.sig->isInterrupted() || ctx.sig->isTerminated()))
            { why = "signalled"; signalled = true; }

        ETCS::RID dissolved = 0;
        if (!why && detached)
            for (ETCS::RID rid : ctx.owned_)
                if (!ETCS::resolve_entity_anywhere(rid)) { dissolved = rid; why = "dissolved"; break; }

        if (why)
        {
            f.closure_ended = true;
            ETCS_LOG("CommandExecutor", "closure " << why
                     << (dissolved ? " (RID:" + ::std::to_string(dissolved) + " no longer resolves)"
                                   : ::std::string())
                     << " -- " << (detached ? "winding up detached members before"
                                            : "stopping")
                     << " the rest of " << f.origin << ".");

            // A dissolved closure has not signalled anyone yet -- say so
            // through the same authority a signalled one used, so the
            // members stop for the same reason and by the same means.
            if (detached && self_exec)
            {
                // Tell this closure's members directly, by their own flags: never the root, which every
                // other session and the listener answer to. A signalled session already reaches its members
                // through their own parent chains.
                if (dissolved) reg.interrupt_members(self_exec);
                reg.await_members(self_exec);
                reg.join_members(self_exec);
            }
            else if (detached)
            {
                if (dissolved && ctx.sig && !ctx.sig->raiseClosureInterrupt())
                    exec_warn(src, "closure has no interrupt authority on its active chain -- "
                                   "its detached members cannot be told to stop.");

                // The main script's own members only: a control session is
                // never one, so a live session cannot hold this wait open.
                reg.await_main_members();
                reg.join_main_members();
            }

            /*
 * AND THEN DELETE WHAT THE CLOSURE MADE.
 *
 * Winding up the detached members stops THREADS, and only threads. It leaves
 * every entity the script spawned standing, with nothing left that names them
 * -- the state a signalled script would otherwise end in: the window
 * gone, the jobs joined, and a scene graph still resident with no closure
 * around it. Unconditional, because entities are what a closure holds whether
 * or not it ever detached anything.
 *
 * SIGNALLED ONLY. A dissolved closure has already lost something it depended
 * on; the script keeps its remaining lines and its remaining entities, because
 * "a RID vanished" is a liveness fact, not an instruction to tear down what is
 * still working. A SIGNALLED closure is the instruction.
 */
            if (signalled)
            {
                const size_t gone = dissolve_closure(ctx, src);
                ETCS_LOG("CommandExecutor", "closure of " << f.origin
                         << " dissolved -- " << gone << " entit"
                         << (gone == 1 ? "y" : "ies") << " deleted.");
                /*
 * And stop. The members were told to stop, the entities are now
 * gone, and the next line would be executing against a closure that no longer
 * exists. Vanished is what that already means everywhere else in this file.
 */
                return leave(it, ExecuteStatus::Vanished);
            }
        }
    }

    // The lines of an execution that has no root above it to sweep what it
    // made (ExecutionContext::ends_on_signal). Whoever runs it sweeps.
    if (!ctx.is_root && ctx.ends_on_signal && ctx.sig
        && (ctx.sig->isInterrupted() || ctx.sig->isTerminated()))
    {
        exec_log(src, "signalled -- stopping.");
        return leave(it, ExecuteStatus::Vanished);
    }

    // Belt and braces: an arm that noticed a lost dependency without
    // returning Vanished still stops the script here rather than letting
    // the next line run against a closure it can no longer trust.
    if (ctx.lost_rid != 0) leave(it, ExecuteStatus::Vanished);
}

/*
 * THE THREAD THAT REACHES A DETACH GOES ON WITH THE DETACHED SCRIPT, and what is
 * left of this execution goes on on a new one: `job` here, or null where no
 * thread was to be had and the line is refused in `result`. After a hand-on `it`
 * is the other thread's and may be over already.
 */
inline Execution* hand_on(Execution& it, ::std::unique_ptr<Execution> job, ExecuteResult& result)
{
    DetachedExecutor* const exec = job->self;
    ::std::string why;
    if (DetachedRegistry::getInstance().hand_on(it.self, exec, [rest = &it]
        {
            tl_detached_self = rest->self;
            after_line(*rest, {ExecuteStatus::Ok, ""});
            carry(::std::unique_ptr<Execution>(rest));
        }, why))
        return job.release();
    job.reset();
    result = no_thread(exec, why);
    return nullptr;
}

// Until the last script of `it` is over, or a detach took this thread off it:
// then what it returns is the detached script's, for this thread to carry.
inline Execution* run_lines(Execution& it)
{
    while (!it.frames.empty())
    {
        ScriptFrame& f = it.frames.back();
        // Whole-file, before line one. Placement of a `requires` is a readability
        // choice, not a positional rule.
        if (!f.started)
        {
            f.started = true;
            if (!check_requirements(f.lines, *f.ctx, f.origin, f.held)) { leave(it, ExecuteStatus::Unmet); continue; }
        }
        // NOTE: detached child threads are intentionally NOT joined here.
        // A script's lines being exhausted means only that; anything it detached
        // continues independently, exactly as `detach` implies. They are joined at
        // real process shutdown -- shutdown_detached_executors().
        if (f.at == f.lines.size()) { leave(it, ExecuteStatus::Ok); continue; }

        const ScriptLine& sl = f.lines[f.at++];
        const ExecSource  src{f.origin, sl.number};
        ExecuteResult     result;
        if (const CmdRun* run = ::std::get_if<CmdRun>(&sl.cmd))
        {
            const size_t depth = it.frames.size();
            result = open_run(it, *run, *f.ctx, src);
            if (it.frames.size() > depth) continue;      // the line is over when its script is
        }
        else if (const CmdDetach* d = ::std::get_if<CmdDetach>(&sl.cmd); d && it.then)
        {
            ::std::unique_ptr<Execution> job;
            result = open_detached(*d, *f.ctx, src, job);
            if (job)
                if (Execution* mine = hand_on(it, ::std::move(job), result)) return mine;
        }
        else result = execute_command(sl.cmd, *f.ctx, src);
        after_line(it, result);
    }
    return nullptr;
}

// This thread goes through `it`, and through what a detach in it gives this
// thread instead, until it has nothing left to carry.
inline void carry(::std::unique_ptr<Execution> it)
{
    DetachedExecutor* const was = tl_detached_self;
    for (;;)
    {
        tl_detached_self = it->self;
        Execution* const mine = run_lines(*it);
        if (!mine) break;
        it.release();
        it.reset(mine);
    }
    const auto          then   = ::std::move(it->then);
    const ExecuteStatus status = it->status;
    it.reset();
    then(status);
    tl_detached_self = was;
}

// The main script and what comes after it, to be carried.
inline ::std::unique_ptr<Execution> main_script(::std::istream& in, const ::std::string& origin, ExecutionContext& ctx,
                                                ::std::function<void(ExecuteStatus)> then)
{
    auto it = ::std::make_unique<Execution>();
    it->then = ::std::move(then);
    if (!open_script(*it, in, origin, ctx)) it->status = ExecuteStatus::Error;
    return it;
}

// For a caller that waits on this thread until the script is through. False
// where it stopped before its last line.
inline bool run_script(::std::istream& in,
                       const ::std::string& origin,
                       ExecutionContext& ctx,
                       ExecuteStatus* out_status)
{
    Execution it;
    if (open_script(it, in, origin, ctx)) run_lines(it);
    else                                  it.status = ExecuteStatus::Error;
    if (out_status) *out_status = it.status;
    return it.status == ExecuteStatus::Ok;
}
#endif // ETCS_EXECUTOR_HOST
 
// run_root_script — the top-level entry point. Preflights the whole tree,
// refuses if it does not pass, and only then executes.
//
// Separate from run_script because the preflight is a property of an
// INVOCATION, not of a file: a script reached via detach/run has already been
// checked as part of its root's tree, and re-checking it at every hop would
// re-read the same files once per edge for no new information.
#if defined(__EMSCRIPTEN__)
// The loader's: a script and every script it reaches, here before it is read
// (loaders/WebStart.h). Null in a loader that has none.
inline void (*web_bring_script)(const ::std::string& path) = nullptr;
#endif
inline bool run_root_script(const ::std::string& path,
                            ExecutionContext& ctx,
                            ExecuteStatus* out_status = nullptr)
{
#if defined(__EMSCRIPTEN__)
    if (web_bring_script) web_bring_script(path);
#endif
    PreflightScope launch;
    for (const auto& [name, b] : ctx.names)
        launch[name] = PreflightName{b.module, b.tag, !b.tag.empty()};
 
    PreflightReport rep = preflight_script_tree(path, launch);
    report_preflight(rep, path);
    if (!rep.ok())
    {
        if (out_status) *out_status = ExecuteStatus::Unmet;
        return false;
    }
 
    ::std::ifstream in(path);
    if (!in.is_open())
    {
        ::std::cerr << "run_root_script: could not open '" << path << "'\n";
        if (out_status) *out_status = ExecuteStatus::Error;
        return false;
    }
    return run_script(in, path, ctx, out_status);
}
 
#ifdef __linux__
// ---------------------------------------------------------------------------
// The control socket.
//
// This channel executes against a live runtime, so its only authority
// boundary is filesystem permissions -- 0600 below. That is the same
// authority a terminal on this machine already carried, which is what makes
// this a relocation of an existing surface rather than a new hole. Reached by
// logging into the machine (ssh, or a local shell) and connecting to the
// socket. A TCP listener would be a different authority entirely and must
// never be added here.
//
// A session gets the NAVIGATOR, not a line interpreter. That is the
// browse/script split: someone at a prompt is exploring a live entity graph
// and invoking whole scripts, not hand-typing trace lines -- and the strict
// grammar, which refuses anything it cannot resolve statically, is exactly
// wrong for exploration. Keeping the two surfaces separate is what lets the
// script language be as strict as it is without making the interactive
// one painful.
//
// SO_RCVTIMEO on the LISTENING fd makes accept() return EAGAIN periodically
// so the loop re-checks signals -- what lets shutdown_detached_executors()
// actually reach this thread.
// ---------------------------------------------------------------------------
 
// Filled in by shell_startup() (bottom of this file); null in any build
// without the navigator compiled in.
inline void (*g_session_navigator)(int fd, SignalContext& sig) = nullptr;
 
inline void run_control_session(int fd, SignalContext& session_ctx)
{
    if (!g_session_navigator)
    {
        const char* msg = "No navigator in this build -- closing.\n";
        ::send(fd, msg, ::std::strlen(msg), MSG_NOSIGNAL);
        ::close(fd);
        return;
    }
    g_session_navigator(fd, session_ctx);
    ::close(fd);
}
 
inline void run_control_listener(const ::std::string& path, SignalContext& sig)
{
    // A socket file left by a previous run would make bind() fail with
    // EADDRINUSE even though nothing holds it.
    ::unlink(path.c_str());
 
    // The listener and its sessions are the executor's own [CoreOwned.h]:
    // made here, closed here and in run_control_session.
    int lfd = -1;
    { ETCS::CoreOwned mine; lfd = ::socket(AF_UNIX, SOCK_STREAM, 0); }
    if (lfd < 0)
    {
        ::std::cerr << "[CommandExecutor] control listener: socket() failed: "
                  << ::std::strerror(errno) << "\n";
        return;
    }
 
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path))
    {
        ::std::cerr << "[CommandExecutor] control listener: path too long ("
                  << path.size() << " >= " << sizeof(addr.sun_path) << ")\n";
        ::close(lfd);
        return;
    }
    ::std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
 
    if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0)
    {
        ::std::cerr << "[CommandExecutor] control listener: bind('" << path
                  << "') failed: " << ::std::strerror(errno) << "\n";
        ::close(lfd);
        return;
    }
    // Owner only. Set after bind, since the socket file does not exist before it.
    if (::chmod(path.c_str(), S_IRUSR | S_IWUSR) < 0)
    {
        ::std::cerr << "[CommandExecutor] control listener: chmod 0600 on '" << path
                  << "' failed: " << ::std::strerror(errno)
                  << " -- refusing to listen on a socket whose permissions are "
                     "unknown.\n";
        ::close(lfd);
        ::unlink(path.c_str());
        return;
    }
    if (::listen(lfd, 8) < 0)
    {
        ::std::cerr << "[CommandExecutor] control listener: listen() failed: "
                  << ::std::strerror(errno) << "\n";
        ::close(lfd);
        ::unlink(path.c_str());
        return;
    }
 
    struct timeval tv { 0, 300000 };   // 300ms -- see this function's comment
    ::setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
 
    ETCS_LOG("CommandExecutor", "control listener: accepting sessions on '"
             << path << "' (0600).");
 
    uint64_t session_no = 0;
    while (!(sig.isInterrupted() || sig.isTerminated()))
    {
        // finished sessions are joined here, once per pass [reap_finished_sessions says why]
        DetachedRegistry::getInstance().reap_finished_sessions();
        // Read before accept(), so a handle released between a failed accept
        // and the wait below still wakes it.
        const uint64_t released_seen = ETCS::SandboxRegistry::get().releases();
        int cfd = -1;
        { ETCS::CoreOwned mine; cfd = ::accept(lfd, nullptr, nullptr); }
        if (cfd < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            // OUT OF DESCRIPTORS IS A STATE, NOT AN END: breaking here would close and unlink the control socket
            // while the daemon lives on, unreachable. Keep the socket and wait for
            // a handle to come back: the next close anywhere in the process wakes this (SandboxRegistry), a
            // session's own close among them. Said once per run of failures.
            if (errno == EMFILE || errno == ENFILE)
            {
                ::std::cerr << "[CommandExecutor] control listener: accept() failed: " << ::std::strerror(errno)
                          << " -- holding the socket, waiting for a handle to be released\n";
                ETCS::SandboxRegistry::get().await_release_after(released_seen);
                continue;
            }
            ::std::cerr << "[CommandExecutor] control listener: accept() failed: "
                      << ::std::strerror(errno) << "\n";
            break;
        }
 
        const ::std::string label = "socket:" + path + "#" + ::std::to_string(++session_no);
        DetachedExecutor* exec = DetachedRegistry::getInstance().create(label, &sig, /*session=*/true);
        ETCS_LOG("CommandExecutor", "control listener: session opened ["
                 << exec->id << "] " << label);
 
        ::std::thread session_thread([cfd, exec]()
        {
            tl_detached_self = exec;
            run_control_session(cfd, exec->local_sig);
            DetachedRegistry::getInstance().finish(exec);
        });
        DetachedRegistry::getInstance().set_thread(exec, ::std::move(session_thread));
    }
 
    ETCS_LOG("CommandExecutor", "control listener: closing '" << path << "'.");
    ::close(lfd);
    ::unlink(path.c_str());
}
#endif // __linux__
 
// wait_for_environment_drain — blocks until every detached executor has
// finished on its own, or a signal arrives. An empty registry returns
// immediately: a drain build with no work queued has nothing to wait for.
inline void wait_for_environment_drain(SignalContext& sig)
{
    ETCS_LOG("CommandExecutor",
        "Environment established -- waiting for all detached executors to "
        "finish, or an interrupt/terminate signal.");
 
    while (!DetachedRegistry::getInstance().all_finished())
    {
        if (sig.isInterrupted() || sig.isTerminated())
        {
            ETCS_LOG("CommandExecutor",
                "wait_for_environment_drain: signal received -- unblocking.");
            return;
        }
        ::std::this_thread::sleep_for(::std::chrono::milliseconds(50));
    }
 
    ETCS_LOG("CommandExecutor",
        "wait_for_environment_drain: all detached executors finished.");
}
 
// shutdown_detached_executors — signals termination to every executor sharing
// the process's root signal authority and blocks until every detached thread
// has exited and been joined.
//
// Call exactly once, at real process shutdown, AFTER the root script's own
// lines are exhausted -- never from inside run_script. Calling it there
// would make a root script block on its own detached children
// before ever returning, defeating the entire point of `detach`.
//
// Raises g_sig_term directly rather than through any one ctx.sig --
// RootSignalContext()'s terminate slot is wired to this exact global, so
// every SignalContext whose parent chain traces back to the root observes it,
// the same path Ctrl+C already uses.
//
// GlobalNames is cleared HERE and nowhere earlier. A root script's names are
// the runtime's globals for as long as the ROOT IS RUNNING, and the root is
// still running while anything it detached is: clearing when run_script
// returns would pull the globals out from under every detached child still
// reaching for them, which is precisely the composition run_tls_website.etcs
// depends on.
inline void shutdown_detached_executors()
{
    g_sig_term.tell();   // after a kill it is up already, and this is no second one
    DetachedRegistry::getInstance().join_all();
    GlobalNames::getInstance().clear();
}

#ifdef ETCS_LOADER
// Every entity from `e` down with a body on it, the lowest first: what a child
// starts on its parent is there before the child's own body closes.
inline void collect_running(const ETCS::Entity& e, ::std::vector<ETCS::RID>& out)
{
    ::std::vector<::std::pair<ETCS::Buffer, ETCS::RID>> children;
    e.getTypedChildren(children);
    for (const auto& [tag, rid] : children)
    {
        const LifetimeHold child = e.holdTypedChild(tag, rid);
        if (child) collect_running(*child.get(), out);
    }
    if (e.anyScopeLeaving()) out.push_back(e.getRID());
}

/*
 * await_scopes_closed -- returns once no body runs under the root any more.
 *
 * The exit raises the root's signal (shutdown_detached_executors) and then
 * waits here, before main returns: a body that hears the signal still needs
 * the pool it runs on, the ordering thread, the module's lists its scope finds
 * its entity in and the context main holds, and static destruction takes all
 * of them down.
 *
 * It ends nothing itself. Each wait is on the entity's own scopes and is woken
 * by the last one closing (Entity::awaitScopesDrained). A body that ignores the
 * signal keeps this waiting, which is the watchdog's to answer.
 *
 * Unloads in flight are settled first, so which modules are here does not
 * change while this reads it.
 */
inline void await_scopes_closed()
{
    for (;;)
    {
        PendingUnloadRegistry::getInstance().settle();
        ::std::vector<ETCS::RID> running;
        auto& stream = ETCS::EventNode::getInstance().stream;
        for (const auto& [name, anchor] : stream.module_registry)
        {
            auto arena = stream.module_arena_registry.find(name);
            if (!anchor || arena == stream.module_arena_registry.end() || !arena->second) continue;
            ::std::vector<ETCS::RID> standing;
            arena->second->findNextCandidateScope([&](ETCS::Entity* e) {
                standing.push_back(e->getRID());
                return false;   // every one of them
            });
            for (const ETCS::RID rid : standing)
                if (const LifetimeHold e = etcs_hold_rid_anywhere(&ETCS::getLoader(), rid)) collect_running(*e.get(), running);
        }
        if (running.empty()) return;
        for (const ETCS::RID rid : running)
            if (const LifetimeHold e = etcs_hold_rid_anywhere(&ETCS::getLoader(), rid)) e.get()->awaitScopesDrained();
    }
}

/*
 * stay_while_running -- the root stands for as long as something started under
 * it runs: a detached script, or a body on any entity, such as the accept of a
 * server a script started and left.
 *
 * It ends when the last of them closes. A signal ends it the same way, because
 * the signal is what closes them, so there is nothing to watch for beside
 * that. With nothing running it returns at once.
 *
 * Asked again after a wait, since a body may have detached a script before it
 * closed.
 */
inline void stay_while_running(SignalContext& sig)
{
    do
    {
        wait_for_environment_drain(sig);
        await_scopes_closed();
    }
    while (!sig.isInterrupted() && !sig.isTerminated() && !DetachedRegistry::getInstance().all_finished());
}
#endif  // ETCS_LOADER
 
} // namespace ETCS
 
// ===========================================================================
// THE NAVIGATOR -- the browse surface over the executor.
//
// A client of this file and of nothing else: it builds Command values directly
// and hands them to execute_command. "No terminal I/O" at the top of this file
// still holds -- nothing below reads a keystroke, sets raw mode or knows what a
// terminal is. It renders through repl_out() and asks for lines.
//
// GATING. Navigation is ETCS_LOADER-only: it reads
// LoaderStream::module_registry and the live entity graph, neither of which a
// module has. The terminal driving it is not gated at all -- whether one exists
// is a runtime question, answered by whether a Shell spawned. A remote session
// gets the SAME navigator, rendered by the side holding the entity graph rather
// than proxied to it.
//
// THE BROWSE / SCRIPT SPLIT. This surface does not execute .etcs lines, and its
// absence is what makes the script grammar affordable. A script is read long
// after it ran and benefits from refusing anything it cannot resolve
// statically; someone at a prompt is finding out what exists, and every rule
// that makes a trace trustworthy makes exploration worse -- naming a receiver
// you are still looking for, bracketing arguments to an action you have not
// found yet. So the navigator keeps its own vocabulary: bare numbers select,
// `back`/`up` move, `c0` descends into a child, `s0` interrupts by position, a
// bare action name dispatches. The two surfaces share EXECUTION, not a parser.
// ===========================================================================

#ifdef ETCS_EXECUTOR_HOST

/*
 * ANSI OR NOT IS A RUNTIME FACT, NOT A BUILD ONE.
 *
 * An #ifdef ETCS_REPL_SHELL here would be wrong in both directions: a
 * drain build at a terminal prints no colour, an interactive build piped to a
 * file writes escape bytes into it. Whether stdout is a terminal is the only
 * question, and it is only answerable at runtime.
 *
 * One isatty() at first use, cached, overridable. Each DSO gets its own copy of
 * the static under -Bsymbolic; they cannot disagree, since they ask the same
 * descriptor the same question.
 *
 * Each macro stays usable inside the `<<` chains that already carry it: a
 * conditional expression of two const char*, not a literal.
 */
namespace ETCS {
inline bool& color_enabled()
{
#if defined(__EMSCRIPTEN__)
    /*
     * ON in the browser, and the HTML terminal renders the escapes.
     *
     * That a page is not a VT100 is true
     * of the ELEMENT and beside the point for the QUESTION. The alternative to
     * emitting ANSI is a second colouring mechanism for the web -- some other
     * channel carrying which span is a RID and which is a warning -- and then
     * two tables that have to agree about what COLOR_LIB means. Emitting the
     * same bytes the terminal gets makes them agree by construction: there is
     * one vocabulary, and the page is one more thing that reads it
     * (ShellProvider's page parses SGR into spans).
     */
    static bool v = true;
#elif defined(_WIN32) || defined(_WIN64)
    // A console takes the escapes where the loader has asked it to (loaders/etcs.cc).
    static bool v = []{
        DWORD mode = 0;
        return GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode) && (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }();
#else
    static bool v = (::isatty(STDOUT_FILENO) != 0);
#endif
    return v;
}
} // namespace ETCS

#define COLOR_RESET   (ETCS::color_enabled() ? "\033[0m"    : "")
#define COLOR_DIR     (ETCS::color_enabled() ? "\033[1;36m" : "")
#define COLOR_LIB     (ETCS::color_enabled() ? "\033[1;32m" : "")
#define COLOR_WARN    (ETCS::color_enabled() ? "\033[1;33m" : "")
#define COLOR_RID     (ETCS::color_enabled() ? "\033[1;35m" : "")
#define COLOR_ACT     (ETCS::color_enabled() ? "\033[1;34m" : "")
#define COLOR_EXEC    (ETCS::color_enabled() ? "\033[0;35m" : "")

// NOTE on ETCS_LOG: the macro expands to a bare `if`, so an unbraced
// ETCS_LOG as an if/else branch body swallows the following `else`. Every
// use in a branch position below is braced for that reason.

// prompt in, line out. Returns false when the source is finished (peer
// closed, signal raised, stdin gone) -- every loop treats that as "leave".
using ReplLineSource = ::std::function<bool(const ::std::string& prompt, ::std::string& out)>;

/*
 * ═══ THE MENU, AS DATA ═══════════════════════════════════════════════════
 *
 * Every prompt the navigator puts up is a choice from a list it just printed:
 * modules, tags, instances, actions, and a few words (back, spawn, kill). The
 * text is for a terminal; a finger wants the same choice as buttons, and a
 * button has to know what to send. So each loop hands over what it printed, as
 * the menu it is about to take an answer to, to whoever draws one: the loader's
 * web half does (loaders/etcs.cc). Nobody else takes it.
 *
 * BESIDE THE TEXT, NOT INSTEAD OF IT, and the answer comes back down the one
 * line path there is, so a button and a typed line are the same thing to every
 * loop below.
 */
struct ReplMenuItem
{
    ::std::string send;    // the line this entry stands for, as the prompt would take it
    ::std::string label;   // what to show
    ::std::string kind;    // module dir script tag instance action child scope command
    bool          args = false;   // wants words after `send`: a payload, a name
    ::std::string hint;    // what those words are, when it does
};

inline void (*repl_menu_drawer)(const ::std::vector<ReplMenuItem>& items) = nullptr;

inline void repl_menu_publish(const ::std::vector<ReplMenuItem>& items)
{
    if (repl_menu_drawer) repl_menu_drawer(items);
}

// Output helpers. ETCS_LOG already follows ETCS::log_sink; these are for the
// handful of places that write directly: cout/cerr under a session
// would go to the SERVER's console rather than to whoever typed the
// command. thread_local sink, so a local terminal is unaffected and two
// concurrent sessions never cross-talk.
inline ::std::ostream& repl_out() { return ETCS::log_sink ? *ETCS::log_sink : ::std::cout; }
inline ::std::ostream& repl_err() { return ETCS::log_sink ? *ETCS::log_sink : ::std::cerr; }

/*
 * A REPLY IS NOT A LOG LINE.
 *
 * The log's destination is switchable (`log file`), and a reply sent as a log
 * line would follow it: the shell would answer `jobs` into logs/etcs.log and
 * leave the person who typed it looking at a bare prompt. The output they
 * asked to move is the PROVIDERS' chatter, and their own command's answer is
 * the one thing that must never follow it.
 *
 * So the shell's replies go to repl_out() unconditionally -- which still
 * honours log_sink, because a session that borrowed this shell is the one
 * caller that genuinely is somewhere else. Same formatting as ETCS_LOG, on
 * purpose: it is the same shell, not a new voice.
 */
// Never stamped: this is a prompt, not a record -- see ETCS_LOG_LINE (Log.h).
#define ETCS_SHELL(type, msg) ETCS_LOG_LINE(type, msg, repl_out(), false)

inline bool repl_is_module(const ::std::filesystem::directory_entry& entry)
{
    auto ext = entry.path().extension().string();
    return (ext == ".so" || ext == ".dll" || ext == ".dylib");
}

inline bool repl_iequals_prefix(const ::std::string& full, const ::std::string& partial)
{
    if (partial.size() > full.size()) return false;
    return ::std::equal(partial.begin(), partial.end(), full.begin(),
                      [](char a, char b) {
                          return ::std::tolower((unsigned char)a)
                              == ::std::tolower((unsigned char)b);
                      });
}

namespace fs = ::std::filesystem;

/*
 * PROCESS SIGNAL MACHINERY, WHICH IS NOT TERMINAL MACHINERY.
 *
 * Neither of these has anything to do with a terminal: they read and
 * write g_sig_int/g_sig_term/g_sig_usr1, which are core/SignalContext.h
 * globals set by the process signal handler. They sit outside any tty guard,
 * where a drain build can reach them, because the navigator's action loop
 * calls both.
 *
 * They exist to name an ordering once. These are ETCS::SignalFlag
 * (::std::atomic), so `g_sig_int = 0` compiles as a seq_cst store and
 * `if (g_sig_int)` as a seq_cst load -- correct but stronger than needed, and
 * silently so.
 */
inline void repl_clear_signal_flags()
{
    g_sig_int .store(0, ::std::memory_order_release);
    g_sig_term.store(0, ::std::memory_order_release);
    g_sig_usr1.store(0, ::std::memory_order_release);
}

inline bool repl_sigint_raised()
{
    return g_sig_int.load(::std::memory_order_acquire) != 0;
}

/*
 * WHO OWNS THE CONSOLE, per thread.
 *
 * The action loop clears g_sig_int around a dispatch so a Ctrl+C aimed at a
 * long action does not also drop the operator out of the shell. That is right
 * for the console and wrong for a socket session: g_sig_int is the PROCESS's
 * interrupt, and a session thread clearing it is swallowing somebody else's.
 *
 * A runtime fact, not #ifdef ETCS_REPL_SHELL: behind the build flag an
 * interactive build serving a remote session would have the bug and a drain
 * build serving the same session would not -- the same surface behaving
 * differently by build flag, which is exactly what this whole split is for
 * removing. thread_local because the question is per-driver: the console loop
 * runs on main, every session gets its own thread.
 */
inline thread_local bool repl_owns_console = false;

// The Shell whose console this thread is driving, if it is driving one. Set
// beside repl_owns_console and for the same reason: `attach` borrows the
// process's line editor, so it is answerable only by the shell that holds it,
// and a socket session holds none.
inline thread_local ETCS::RID repl_console_shell = 0;

namespace ETCS {

/*
 * THE SHELL SEAM -- and there is no seam, which is the design.
 *
 * A terminal is a thing a Shell DOES, so it is four ordinary actions on the
 * Shell tag -- ReadLine, Attach, OpenConsole, CloseConsole -- reached by
 * ordinary dispatch. No export, no dlsym, no registry:
 *
 *     ETCS::Buffer data("Root> ");
 *     shell->call(ETCS::Buffer("Shell.ReadLine"), data, sig);
 *
 * WorkFunc is already `void(Entity*, Buffer& data, SignalContext)` -- buffer
 * in/out, context by value -- which is what every action in the system has
 * always taken, and Entity::call names the Buffer& overload as THE return path.
 * No wire either: `Shell` is the contract tag every OS backend unifies under
 * (Contract_ShellProvider.h), so the name is the compile-time handle.
 *
 * SYNCHRONOUS, ON THE CALLING THREAD. Entity::call -> ModuleBundle::operator()
 * -> WorkBundle::operator() -> the work function, with no queue and no ordering
 * thread in it. A ReadLine that parks for as long as the operator takes to type
 * parks main, which is the thread that should be waiting; nothing is behind it.
 *
 * THE LINE PROTOCOL. Buffer is 256 bytes, so the reply is one status byte and
 * up to 254 characters:
 *
 *     in    the prompt
 *     out   '+' <line>   a line was read; the line may legitimately be empty
 *           '-'          the source is finished (signal, stdin gone, no console)
 *           <nothing>    the action never dispatched -- also finished
 *
 * The status byte exists because pressing enter is a legitimate no-op the loop
 * must continue on, so "wrote nothing" cannot mean "empty line" -- Entity::call
 * returns void and drops the bool that would otherwise carry it.
 */
inline constexpr char SHELL_LINE_OK   = '+';
inline constexpr char SHELL_LINE_DONE = '-';

#ifdef ETCS_LOADER
/*
 * The session's Shell: spawned once, held for as long as the process runs.
 *
 * ALWAYS, IF ONE IS FOUND, and in every mode -- interactive, drain, or control
 * socket. Root is the entry point for the ontology; Shell is the entry point
 * for lifetimes and signals, so a runtime that has one has somewhere for the
 * lifetimes to hang. Only the interactive path goes on to ask it for a
 * console; the others simply keep it.
 *
 * Absence is silent and returns null. A loader with no ShellProvider beside it
 * still boots, wires entities in C++, and runs a script -- so a missing shell
 * is a fact for the caller to interpret, not an error here.
 *
 * `host` anchors the module and must outlive the returned entity, which is why
 * the caller owns it.
 */
inline ETCS::Entity* ensure_session_shell(ETCS::Root& host, ETCS::SignalContext& sig,
                                          const ::std::string& provider = "ShellProvider",
                                          const ::std::string& tag      = "Shell")
{
    ETCS_LOG("ETCS", "[trace] ensure_session_shell enter provider=" << provider
             << " tag=" << tag);
    ETCS::ExecutionContext env(&host, &sig);
    env.is_root = false;                  // its names are not a script's globals
    const ExecSource src{"(session shell)", 0};
    try
    {
        ETCS_LOG("ETCS", "[trace] ensure_session_shell before spawn_entity");
        ETCS::Entity* shell = ETCS::spawn_entity(provider, tag, env, src);
        ETCS_LOG("ETCS", "[trace] ensure_session_shell after spawn_entity shell="
                 << (void*)shell);
        if (!shell) return nullptr;
        ETCS_LOG("ETCS", "[trace] ensure_session_shell before Shell.Create");
        shell->call("Shell.Create", "", sig);
        ETCS_LOG("ETCS", "[trace] ensure_session_shell after Shell.Create");
        return shell;
    }
    catch (const ::std::exception& ex) {
        ETCS_LOG("ETCS", "[trace] ensure_session_shell exception: " << ex.what());
        return nullptr;
    }
}

#if defined(__EMSCRIPTEN__)
/*
 * Web/emscripten: eager module load + Root lifetime anchors.
 *
 * Native ETCS loads modules on first spawn (attachModule at need). Under
 * MAIN_MODULE + pthreads that is too late: workers are already running and
 * side-module dlopen/static-init races wasmMemory. Preload every discoverable
 * *.wasm (DL_EXTENSION) on the MAIN thread before the REPL/drain loops, and
 * keep one Root per successful attach so lifetime_owner stays claimed for the
 * process lifetime (same token model as a long-lived script host Root).
 *
 * What is there is what WebStart fetched (loaders/WebStart.h), in "./".
 */
inline ::std::vector<::std::unique_ptr<ETCS::Root>>& web_module_lifetime_roots()
{
    static ::std::vector<::std::unique_ptr<ETCS::Root>> roots;
    return roots;
}

inline ::std::vector<::std::string> discover_web_module_names()
{
    ::std::vector<::std::string> names;
    auto add = [&](const ::std::string& n) {
        if (n.empty() || n == "etcs") return;
        if (n.find("worker") != ::std::string::npos) return;
        for (const auto& e : names)
            if (e == n) return;
        names.push_back(n);
    };

    const ::std::string ext = DL_EXTENSION; // ".wasm" under emscripten
#if defined(_WIN32)
    // not used on this path
#else
    DIR* dir = ::opendir(".");
    if (dir)
    {
        while (dirent* ent = ::readdir(dir))
        {
            if (ent->d_name[0] == '\0') continue;
            ::std::string f = ent->d_name;
            if (f.size() <= ext.size()) continue;
            if (f.compare(f.size() - ext.size(), ext.size(), ext) != 0) continue;
            add(f.substr(0, f.size() - ext.size()));
        }
        ::closedir(dir);
    }
#endif
    return names;
}

/* Module bind: ETCS::etcs_web_root_attach_module (DynamicLoader.h) — main-thread attachModule. */
inline void preload_web_modules(ETCS::SignalContext& ctx)
{
    auto& roots = web_module_lifetime_roots();
    const auto names = discover_web_module_names();
    for (const auto& name : names)
    {
        auto root = ::std::make_unique<ETCS::Root>(ctx);
        try
        {
            const bool ok = ETCS::etcs_web_root_attach_module(*root, name);
            if (ok && root->module_.parent)
            {
                ETCS_LOG("ETCS", "web preload: held Root for " << name
                         << " (lifetime_owner="
                         << (root->module_.is_lifetime_owner ? "yes" : "no")
                         << ")");
                roots.push_back(::std::move(root));
            }
            else
            {
                ETCS_LOG("ETCS", "web preload: skip " << name
                         << " (attach did not bind)");
            }
        }
        catch (const ::std::exception& ex)
        {
            ETCS_LOG("ETCS", "web preload: " << name << " failed: " << ex.what());
        }
    }
    ETCS_LOG("ETCS", "web preload: " << roots.size()
             << " module Root(s) held for process lifetime");
}
#endif // __EMSCRIPTEN__ (loader web preload)

#endif // ETCS_LOADER

} // namespace ETCS

/*
 * A Shell, as a ReplLineSource -- the mirror of repl_session_navigator's socket
 * source. Ends the loop it drives when a signal lands.
 *
 * Caches nothing beyond the entity: a Shell deleted underneath this stops
 * answering, and an unanswered call leaves the buffer untouched, which reads as
 * finished.
 */
inline ReplLineSource repl_shell_line_source(ETCS::Entity* shell, ETCS::SignalContext& sig)
{
    // A line can delete the shell, so each read asks for it by RID.
    return [rid = shell ? shell->getRID() : ETCS::RID{0}, &sig](const ::std::string& asked, ::std::string& out) -> bool
    {
        ETCS::Entity* shell = ETCS::resolve_entity_anywhere(rid);
        if (!shell) return false;
        if (sig.isInterrupted() || sig.isTerminated()) return false;
#if defined(ETCS_UNTRUSTED)
        // An untrusted build says so at every prompt it puts up (core/Trust.h).
        const ::std::string prompt = asked.empty() ? asked : "[UNTRUSTED] " + asked;
#else
        const ::std::string& prompt = asked;
#endif

        ETCS::Buffer data;
        data.writeString(prompt.c_str());
        shell->call(ETCS::Buffer("Shell.ReadLine"), data, sig);

        const ::std::string reply = data.toString();
        if (reply.empty() || reply[0] != ETCS::SHELL_LINE_OK) return false;
        out.assign(reply, 1, ::std::string::npos);
        return !(sig.isInterrupted() || sig.isTerminated());
    };
}


// ---------------------------------------------------------------------------
// Navigation. ETCS_LOADER only -- it reads LoaderStream::module_registry and
// the live entity graph, neither of which a module host has. The terminal it
// is driven by is not part of this question.
// ---------------------------------------------------------------------------
#ifdef ETCS_LOADER


// Names published by the ROOT SCRIPT, filtered to one module.
//
// GlobalNames holds only the names the root script itself introduced, which
// is the only set a navigator can meaningfully offer: they are exactly the
// names any script in the tree can reach by `attach` or `ensure`.
//
// Liveness is verified here rather than trusted -- nothing prunes an entry
// when its entity dies, so a name whose target is gone is skipped instead of
// shown as reachable.
inline ::std::vector<::std::pair<::std::string, ETCS::NameBinding>>
repl_live_globals_for_module(const ::std::string& mod_name)
{
    ::std::vector<::std::pair<::std::string, ETCS::NameBinding>> out;
    /*
 * THROUGH THE ACCESSOR, and here a miss costs more than a failed read: the
 * else branch does not merely skip the entry, it FORGETS the binding. A raw
 * ridMap.find() on a hand-built "<module>:<tag>" key asserts the storage
 * layout; etcs_ridmap_row asks the question this code means, which is "does
 * that list still hold this RID".
 */
    ETCS::EventNode* node = &ETCS::EventNode::getInstance();
    for (auto& [name, b] : ETCS::GlobalNames::getInstance().snapshot())
    {
        if (b.module != mod_name) continue;
        ETCS::Buffer key;
        key.writeString((b.module + ":" + b.tag).c_str());
        if (ETCS::etcs_ridmap_row(node, key, b.rid))
            out.emplace_back(name, b);
        else
            ETCS::GlobalNames::getInstance().forget(name);   // dead: retract it
    }
    ::std::sort(out.begin(), out.end(),
              [](const auto& a, const auto& c) { return a.first < c.first; });
    return out;
}

// An ExecutionContext for one navigator dispatch.
//
// is_root is FALSE, always. The navigator must never publish into
// GlobalNames: those are the root script's names, and a name invented here to
// address a selected entity is a fixture of this menu, not part of any
// script's closure. Defaulting to true (which ExecutionContext does, for
// scripts) would leak `self` into every tree launched afterward.
//
// The selected entity is bound under a fixed name so the Command values below
// have a receiver to carry -- every command names one, and the navigator
// is not exempt just because a menu makes the target obvious.
inline ETCS::ExecutionContext repl_nav_context(const ::std::string& mod_name,
                                               const ::std::string& tag_name,
                                               ETCS::RID rid,
                                               ETCS::Root& nav_root,
                                               ETCS::SignalContext& sig)
{
    ETCS::ExecutionContext ctx;
    ctx.sig         = &sig;
    ctx.root_entity = &nav_root;
    ctx.is_root     = false;
    ctx.bind("self", ETCS::NameBinding{rid, mod_name, tag_name});
    return ctx;
}

inline void repl_shell_print_dir(::std::vector<::std::string>& mods,
                                 ::std::vector<ReplMenuItem>* menu = nullptr)
{
    mods.clear();
    ETCS_SHELL("Navigator", "\n" << COLOR_DIR << "[ " << fs::current_path().string()
             << " ]" << COLOR_RESET);
    for (const auto& entry : fs::directory_iterator("."))
    {
        if (entry.is_directory())
        {
            ETCS_SHELL("Navigator", COLOR_DIR << "  [DIR] "
                     << entry.path().filename().string() << COLOR_RESET);
            if (menu) menu->push_back({"cd " + entry.path().filename().string(),
                                       entry.path().filename().string() + "/", "dir", false, ""});
        }
        else if (repl_is_module(entry))
        {
            ETCS_SHELL("Navigator", COLOR_LIB << "  [" << mods.size() << "] "
                     << entry.path().stem().string() << COLOR_RESET);
            if (menu) menu->push_back({::std::to_string(mods.size()), entry.path().stem().string(),
                                       "module", false, ""});
            mods.push_back(entry.path().stem().string());
        }
        else if (entry.path().extension() == ".etcs")
        {
            ETCS_SHELL("Navigator", COLOR_EXEC << "  [ETCS] "
                     << entry.path().filename().string() << COLOR_RESET);
            if (menu) menu->push_back({entry.path().filename().string(),
                                       entry.path().filename().string(), "script", false, ""});
        }
        else
        {
            ETCS_SHELL("Navigator", "        " << entry.path().filename().string());
        }
    }
}

// Every module loaded anywhere in the process, whether or not its .so is in
// the current directory -- a module started by a detached script is
// otherwise reachable only by typing its name blind. Root level only: a
// module you can jump to belongs above any single entity.
//
// Reads LoaderStream::module_registry directly, hence the ETCS_LOADER gate.
// Skips null values: vacancy is a null VALUE there, never row erasure, and a
// vacant entry re-bootstraps exactly like a never-seen name would.
//
// Appends onto the same all_mods vector repl_shell_print_dir filled, so
// numeric selection keeps working unchanged.
inline void repl_shell_print_live_modules(::std::vector<::std::string>& all_mods,
                                          ::std::vector<ReplMenuItem>* menu = nullptr)
{
    ::std::unordered_set<::std::string> already(all_mods.begin(), all_mods.end());
    ::std::vector<::std::string> live_only;

    auto& registry = ETCS::EventNode::getInstance().stream.module_registry;
    for (const auto& [name, mod_ptr] : registry)
    {
        if (!mod_ptr) continue;
        if (already.count(name)) continue;
        live_only.push_back(name);
    }
    ::std::sort(live_only.begin(), live_only.end());
    if (live_only.empty()) return;

    ETCS_SHELL("Navigator", COLOR_LIB
             << "  --- Live modules (loaded, not in this directory) ---" << COLOR_RESET);
    for (size_t i = 0; i < live_only.size(); ++i)
    {
        ETCS_SHELL("Navigator", COLOR_LIB << "  [" << all_mods.size() + i << "] "
                 << live_only[i] << COLOR_RESET);
        if (menu) menu->push_back({::std::to_string(all_mods.size() + i), live_only[i] + " (live)",
                                   "module", false, ""});
    }
    for (auto& m : live_only) all_mods.push_back(::std::move(m));
}

// `cd` in the navigator, for hands that type it in every other terminal.
// Below Root, `cd ..` (or `cd..`) is `back`, and `cd <name>` is choosing
// <name>, exactly as typing it bare does; `back` itself still works. Root's
// own `cd` moves the working directory and is handled where Root reads.
inline void repl_nav_cd(::std::string& input)
{
    if (input == "cd .." || input == "cd..") { input = "back"; return; }
    if (input.rfind("cd ", 0) == 0)
    {
        size_t a = input.find_first_not_of(" \t", 3);
        size_t b = input.find_last_not_of(" \t");
        if (a != ::std::string::npos) input = input.substr(a, b - a + 1);
    }
}

// ── Action loop ─────────────────────────────────────────────────────────────
// nav_root is the navigation scope's own Root (repl_shell_loop_with), threaded
// down purely as a bootstrap anchor for whatever a dispatched action needs to
// resolve -- never as "the module e belongs to".
//
// `e` is valid only until the next blocking read. This loop waits on input, so
// another thread (a detached script deleting this entity) can destroy it
// mid-wait. resolve_self() is the single re-resolution point; nothing touches
// `e` past a read without it. That was true of a human at a keyboard and is no
// less true of a remote session -- the wait is what matters, not what is being
// waited on.
/*
 * WHERE THE LOG GOES, changed while it is running, FOR THE THING YOU ARE
 * STANDING IN.
 *
 * It matters most exactly at a prompt: a prompt sharing stdout with a frame
 * loop's logging is a prompt you cannot read. Moving EVERY loaded module's
 * lines at once is the wrong default, because the thing drowning
 * the prompt is one module and silencing all of them to be rid of it takes
 * away the output you were actually reading.
 *
 * The flag is per-binary (ETCS::log_to_file, Log.h), and `here` is what
 * makes the verb per-binary too: empty at the Root prompt, which
 * means the LOADER's own flag, and the module's name inside a module, which is
 * the navigator's own position doing the addressing rather than the operator
 * retyping it.
 *
 *   log                  what every binary is doing right now
 *   log file | term      the one you are in
 *   log all file | term  every one of them
 *   log <module> file    one by name, from anywhere
 *
 * Returns true if the line WAS a log command, so each loop can `continue`.
 */
inline bool repl_handle_log(const ::std::string& line, const ::std::string& here)
{
    if (line != "log" && line.rfind("log ", 0) != 0) return false;

    ::std::string rest = (line.size() > 4) ? line.substr(4) : "";
    {
        size_t b0 = rest.find_first_not_of(" \t");
        size_t b1 = rest.find_last_not_of(" \t");
        rest = (b0 == ::std::string::npos) ? "" : rest.substr(b0, b1 - b0 + 1);
    }

    // "<target> <where>" or just one word. A lone "file"/"term" targets `here`.
    ::std::string target, where;
    {
        size_t sp = rest.find_first_of(" \t");
        if (sp == ::std::string::npos) where = rest;
        else { target = rest.substr(0, sp);
               size_t b0 = rest.find_first_not_of(" \t", sp);
               where = (b0 == ::std::string::npos) ? "" : rest.substr(b0); }
    }
    auto is_dest = [](const ::std::string& s)
        { return s == "file" || s == "term" || s == "terminal"; };
    // "log RenderProvider" with no destination is a status query, not a typo.
    if (target.empty() && !where.empty() && !is_dest(where) && where != "status" && where != "all")
        { target = where; where.clear(); }

    if (where.empty() || where == "status")
    {
        if (!target.empty() && target != "all")
        {
            bool found = false;
            const bool f = ETCS::module_log_destination_is_file(target, found);
            if (!found)
                repl_err() << COLOR_WARN << "log: '" << target
                           << "' is not a loaded module" << COLOR_RESET << "\n";
            else
                ETCS_SHELL("Navigator", COLOR_DIR << "log " << target << ": "
                         << (f ? "logs/" + target + ".log" : ::std::string("terminal"))
                         << COLOR_RESET);
            return true;
        }

        // ENUMERATED, not generalised. Each binary's destination moves on its
        // own, so no one answer describes them all.
        //
        // The COLOR_* macros are ternaries rather than string literals (they
        // ask isatty), so they cannot be juxtaposed into one -- this is built
        // once instead of pasted at each row.
        const ::std::string mark = ::std::string(COLOR_RID) + "   (you are here)" + COLOR_RESET;
        const ::std::string none;

        ETCS_SHELL("Navigator", COLOR_DIR << "log destinations:" << COLOR_RESET);
        ETCS_SHELL("Navigator", COLOR_LIB << "  loader" << COLOR_RESET << "  -> "
                 << (ETCS::log_destination_is_file() ? "logs/<loader>.log"
                                                     : ::std::string("terminal"))
                 << (here.empty() ? mark : none));
        for (const ::std::string& s : ETCS::module_log_scopes())
        {
            bool found = false;
            const bool f = ETCS::module_log_destination_is_file(s, found);
            ETCS_SHELL("Navigator", COLOR_LIB << "  " << s << COLOR_RESET << "  -> "
                     << (f ? "logs/" + s + ".log" : ::std::string("terminal"))
                     << (s == here ? mark : none));
        }
        ETCS_SHELL("Navigator", COLOR_DIR
                 << "  (log file | log term | log all file | log <module> file)" << COLOR_RESET);
        return true;
    }

    if (!is_dest(where))
    {
        repl_err() << COLOR_WARN << "log: expected 'file', 'term', a module name, or nothing"
                   << COLOR_RESET << "\n";
        return true;
    }

    const bool to_file = (where == "file");

    if (target == "all")
    {
        ETCS::set_log_destination(to_file);
        ETCS_SHELL("Navigator", COLOR_LIB << "log (everything) -> "
                 << (to_file ? "logs/<Module>.log (one file per binary)" : "this terminal")
                 << COLOR_RESET);
        return true;
    }

    // No target named: the one you are standing in.
    const ::std::string scope = target.empty() ? here : target;

    if (scope.empty())
    {
        // The Root prompt IS the loader, so this is not a fallback.
        ETCS::set_log_to_file(to_file);
        ETCS_SHELL("Navigator", COLOR_LIB << "log (loader) -> "
                 << (to_file ? "logs/<loader>.log" : "this terminal") << COLOR_RESET
                 << COLOR_DIR << "   (log all " << where << " for every module too)"
                 << COLOR_RESET);
        return true;
    }

    if (!ETCS::set_module_log_destination(scope, to_file))
    {
        repl_err() << COLOR_WARN << "log: '" << scope
                   << "' is not a loaded module -- nothing to redirect"
                   << COLOR_RESET << "\n";
        return true;
    }
    ETCS_SHELL("Navigator", COLOR_LIB << "log " << scope << " -> "
             << (to_file ? "logs/" + scope + ".log" : ::std::string("this terminal"))
             << COLOR_RESET);
    return true;
}

inline void repl_shell_action_loop(ETCS::Entity* e, ETCS::Root& nav_root,
                                   ETCS::SignalContext& sig, ReplLineSource& in)
{
    ETCS::ExecSource src{"(interactive)", 0};

    // Derived from the entity, never passed in -- getSourceModule/Tag are
    // already the authoritative identity (setModuleSource at attach time).
    const ::std::string mod_name = e->getSourceModule().toString();
    const ::std::string tag_name = e->getSourceTag().toString();

    // e->module_.catalog(), not nav_root's: every live entity carries its own
    // attached module_ token from construction.
    auto& catalog = e->module_.catalog();
    auto cat_it = catalog.find(tag_name);
    if (cat_it == catalog.end())
    {
        ETCS_SHELL("Navigator", COLOR_WARN << "Type '" << tag_name
            << "' has no catalog entry in " << mod_name << COLOR_RESET);
        return;
    }
    const ETCS::ModuleBundle& bundle = cat_it->second;

    ::std::vector<::std::pair<ETCS::Buffer, ETCS::WorkBundle>> action_list;
    for (const auto& pair : bundle.actions)
        action_list.emplace_back(pair.first, pair.second);

    // RID is the stable identity; the pointer is not.
    const ETCS::RID target_rid = e->getRID();

    // A pointer, not a bool -- returning the pointer means a
    // caller can't keep using the stale one after a successful check.
    /*
 * THE SINGLE RE-RESOLUTION POINT. A raw ridMap.find() on "<module>:<tag>"
 * here would assert a storage layout instead of asking a question, and a
 * miss reports a live entity as destroyed.
 */
    auto resolve_self = [&]() -> ETCS::Entity*
    {
        ETCS::Buffer key;
        key.writeString((mod_name + ":" + tag_name).c_str());
        const ETCS::FoundList h =
            ETCS::etcs_ridmap_row(&ETCS::EventNode::getInstance(), key, target_rid);
        return h ? h->invoke_get(target_rid) : nullptr;
    };

    // Same fix as resolve_self above, for the cross-module case.
    auto resolve_other = [](const ::std::string& m, const ::std::string& t,
                            ETCS::RID rid) -> ETCS::Entity*
    {
        ETCS::Buffer key;
        key.writeString((m + ":" + t).c_str());
        const ETCS::FoundList h =
            ETCS::etcs_ridmap_row(&ETCS::EventNode::getInstance(), key, rid);
        return h ? h->invoke_get(rid) : nullptr;
    };

    while (true)
    {
        ETCS_SHELL("Navigator", "\n--- Actions for " << COLOR_DIR << tag_name
            << COLOR_RESET << " [RID:" << COLOR_RID << target_rid << COLOR_RESET << "] ---");
        for (size_t i = 0; i < action_list.size(); ++i)
        {
            const auto& [action_name, work] = action_list[i];
            ETCS_SHELL("Navigator", COLOR_ACT << "  [" << i << "] "
                << tag_name << "." << action_name.toString()
                << (work.isStream ? "  [stream]" : "") << COLOR_RESET);
        }

        // Identity, not pointer -- `parent` goes stale across the read below
        // exactly like `e` does, and the `up` branch dereferences it after.
        ::std::string  parent_mod, parent_tag;
        ETCS::RID    parent_rid = 0;
        if (ETCS::Entity* parent = e->getParent())
        {
            parent_mod = parent->getSourceModule().toString();
            parent_tag = parent->getSourceTag().toString();
            parent_rid = parent->getRID();
            ETCS_SHELL("Navigator", COLOR_DIR << "  [up] " << COLOR_RESET
                << parent_mod << "::" << parent_tag
                << " [RID:" << COLOR_RID << parent_rid << COLOR_RESET << "]");
        }

        ::std::vector<::std::pair<ETCS::Buffer, ETCS::RID>> children;
        e->getTypedChildren(children);
        if (!children.empty())
        {
            ETCS_SHELL("Navigator", COLOR_DIR << "  --- Children ---" << COLOR_RESET);
            for (size_t i = 0; i < children.size(); ++i)
            {
                ETCS_SHELL("Navigator", COLOR_DIR << "  [c" << i << "] " << COLOR_RESET
                    << children[i].first.toString() << " [RID:" << COLOR_RID
                    << children[i].second << COLOR_RESET << "]");
            }
        }

        // Live in-flight work functions, in creation order -- the only
        // explicit record of the causal sequence that produced them (see
        // Scope, Bundles.h). Two ways to act on what's listed:
        //
        //   s<n>                 -- flat, positional against THIS listing.
        //                           Addresses a display nothing else prints,
        //                           so it is a navigator affordance. Fast for
        //                           a handful.
        //   kill <label> [index] -- by name, without reading the list, which
        //                           is what matters once an entity carries
        //                           enough concurrent work that scanning stops
        //                           being how you find anything.
        //
        // Both build a CmdKill and go through execute_command, so the
        // navigator and scripts cannot drift in behavior. Neither is script
        // syntax -- a script writes `<name>.kill(Listen)`, because a script
        // has a name for its entity and this menu has a selection.
        ::std::vector<ETCS::Scope::View> scopes;
        e->collectScopes(scopes);
        if (!scopes.empty())
        {
            ETCS_SHELL("Navigator", COLOR_WARN << "  --- Active work ---" << COLOR_RESET);
            for (size_t i = 0; i < scopes.size(); ++i)
            {
                ETCS_SHELL("Navigator", COLOR_WARN << "  [s" << i << "] " << COLOR_RESET
                    << scopes[i].label << " " << COLOR_RID << scopes[i].index << COLOR_RESET
                    << (scopes[i].interrupted ? "  (stopping)" : ""));
            }
            ETCS_SHELL("Navigator",
                "  [s<n>] Interrupt by position   [kill <label> [index]] Interrupt directly");
        }

        {
            ::std::vector<ReplMenuItem> menu;
            for (size_t i = 0; i < action_list.size(); ++i)
            {
                const auto& [action_name, work] = action_list[i];
                // A payload is optional, so the page asks for one and takes
                // none: every action here is a work function, and which ones
                // read their data is not written anywhere a menu could read.
                menu.push_back({::std::to_string(i), action_name.toString() + (work.isStream ? "  [stream]" : ""),
                                "action", true, "payload"});
            }
            if (parent_rid)
                menu.push_back({"up", "up: " + parent_mod + "::" + parent_tag, "command", false, ""});
            for (size_t i = 0; i < children.size(); ++i)
                menu.push_back({"c" + ::std::to_string(i), children[i].first.toString()
                                + " RID:" + ::std::to_string(children[i].second), "child", false, ""});
            for (size_t i = 0; i < scopes.size(); ++i)
                menu.push_back({"s" + ::std::to_string(i), "stop " + scopes[i].label + " "
                                + ::std::to_string(scopes[i].index), "scope", false, ""});
            menu.push_back({"kill", "kill", "command", true, "label [index]"});
            menu.push_back({"back", "back", "command", false, ""});
            repl_menu_publish(menu);
        }

        ::std::string a_in;
        if (!in(tag_name + " Act> ", a_in)) break;
        repl_nav_cd(a_in);
        if (a_in == "back")                   { break; }
        if (a_in == "exit" || a_in == "quit") { return; }
        if (sig.isInterrupted() || sig.isTerminated()) break;

        // Re-resolve before touching `e` again.
        e = resolve_self();
        if (!e)
        {
            ETCS_SHELL("Navigator", COLOR_WARN << "Entity RID:" << target_rid
                << " was destroyed while awaiting input -- returning to the "
                   "instance list." << COLOR_RESET);
            return;
        }

        if (a_in == "up")
        {
            ETCS::Entity* parent = parent_rid
                ? resolve_other(parent_mod, parent_tag, parent_rid) : nullptr;
            if (parent)
            {
                repl_shell_action_loop(parent, nav_root, sig, in);
            }
            else if (parent_rid)
            {
                ETCS_SHELL("Navigator", COLOR_WARN << "Parent RID:" << parent_rid
                    << " is no longer alive." << COLOR_RESET);
            }
            else
            {
                ETCS_SHELL("Navigator", COLOR_WARN << "This entity has no parent." << COLOR_RESET);
            }
            e = resolve_self();
            if (!e)
            {
                ETCS_SHELL("Navigator", COLOR_WARN << "Entity RID:" << target_rid
                    << " no longer exists -- returning to the instance list." << COLOR_RESET);
                return;
            }
            continue;
        }

        if (a_in.size() > 1 && a_in[0] == 'c' && ::std::isdigit((unsigned char)a_in[1]))
        {
            try {
                size_t idx = ::std::stoul(a_in.substr(1));
                if (idx < children.size())
                {
                    // getTypedChild is a RID lookup -- re-resolved already.
                    ETCS::Entity* child = e->getTypedChild(children[idx].first,
                                                           children[idx].second);
                    if (child)
                    {
                        repl_shell_action_loop(child, nav_root, sig, in);
                    }
                    else
                    {
                        ETCS_SHELL("Navigator", COLOR_WARN << "Child no longer alive." << COLOR_RESET);
                    }
                }
                else
                {
                    ETCS_SHELL("Navigator", COLOR_WARN << "Invalid child index." << COLOR_RESET);
                }
            } catch (...) {
                ETCS_SHELL("Navigator", COLOR_WARN << "Invalid child selector." << COLOR_RESET);
            }
            e = resolve_self();
            if (!e)
            {
                ETCS_SHELL("Navigator", COLOR_WARN << "Entity RID:" << target_rid
                    << " no longer exists -- returning to the instance list." << COLOR_RESET);
                return;
            }
            continue;
        }

        // s<n> -- translated back to (label, index) from the SAME snapshot
        // that was displayed, so what gets interrupted is what was shown on
        // that line, not whatever now occupies that position. `scopes` was
        // collected before the blocking read, so an entry may have finished
        // since; execute_command reports that rather than failing silently.
        //
        // Unambiguous by ABI, not by convention: action names are TitleCase as
        // a structural rule of this runtime (enforced at the marketplace
        // boundary the same way the type structure is), so no action can ever
        // be spelled s0 -- exactly why back/up/kill are safe too. No
        // disambiguation check here on purpose; adding one would imply the
        // runtime permits something it actually forbids.
        if (a_in.size() > 1 && a_in[0] == 's' && ::std::isdigit((unsigned char)a_in[1]))
        {
            try {
                size_t idx = ::std::stoul(a_in.substr(1));
                if (idx < scopes.size())
                {
                    ETCS::ExecutionContext kctx =
                        repl_nav_context(mod_name, tag_name, target_rid, nav_root, sig);
                    ETCS::CmdKill kcmd;
                    kcmd.receiver  = "self";
                    kcmd.label     = scopes[idx].label;
                    kcmd.index     = scopes[idx].index;
                    kcmd.has_index = true;
                    repl_out() << COLOR_EXEC;
                    ETCS::execute_command(ETCS::Command{kcmd}, kctx, src);
                    repl_out() << COLOR_RESET;
                }
                else
                {
                    ETCS_SHELL("Navigator", COLOR_WARN << "Invalid scope index." << COLOR_RESET);
                }
            } catch (...) {
                ETCS_SHELL("Navigator", COLOR_WARN << "Invalid scope selector." << COLOR_RESET);
            }
            continue;
        }

        // kill <label> [index] -- built here rather than routed through
        // parse_line. The navigator's input is not the script
        // grammar: `kill Listen` is a menu command against the
        // current selection, while a script writes `<name>.kill(Listen)`
        // because a script has a name and this menu has a selection. What is
        // shared is execute_command -- the behavior -- not the syntax.
        if (a_in.rfind("kill", 0) == 0
            && (a_in.size() == 4 || a_in[4] == ' ' || a_in[4] == '\t'))
        {
            ::std::string rest = (a_in.size() > 4) ? a_in.substr(5) : "";
            size_t rb = rest.find_first_not_of(" \t");
            rest = (rb == ::std::string::npos) ? "" : rest.substr(rb);
            if (rest.empty())
            {
                repl_err() << COLOR_WARN
                           << "kill: expected a work-function label, e.g. 'kill Listen'"
                           << COLOR_RESET << "\n";
                continue;
            }
            ETCS::CmdKill kcmd;
            kcmd.receiver = "self";
            size_t sp2 = rest.find_first_of(" \t");
            kcmd.label = (sp2 == ::std::string::npos) ? rest : rest.substr(0, sp2);
            if (sp2 != ::std::string::npos)
            {
                ::std::string idx_str = rest.substr(sp2 + 1);
                size_t ib = idx_str.find_first_not_of(" \t");
                idx_str = (ib == ::std::string::npos) ? "" : idx_str.substr(ib);
                if (!idx_str.empty())
                {
                    try {
                        size_t end;
                        kcmd.index = static_cast<size_t>(::std::stoull(idx_str, &end));
                        if (end != idx_str.size()) throw ::std::invalid_argument("trailing");
                        kcmd.has_index = true;
                    } catch (...) {
                        repl_err() << COLOR_WARN << "kill: invalid index '" << idx_str
                                   << "'" << COLOR_RESET << "\n";
                        continue;
                    }
                }
            }
            ETCS::ExecutionContext kctx =
                repl_nav_context(mod_name, tag_name, target_rid, nav_root, sig);
            repl_out() << COLOR_EXEC;
            ETCS::execute_command(ETCS::Command{kcmd}, kctx, src);
            repl_out() << COLOR_RESET;
            continue;
        }

        // An action: a name or an index, then everything after the first
        // space as the payload. Unbracketed, deliberately -- this is the
        // browse surface, where you are picking an action off a menu you are
        // looking at, not writing a line someone reads back later. The
        // brackets exist in the script grammar to remove an ambiguity about
        // where a payload starts; here there is no selector to confuse it
        // with, because the selection is the menu.
        ::std::string action_str = a_in;
        ::std::string payload_str;
        size_t sp = a_in.find(' ');
        if (sp != ::std::string::npos)
        {
            action_str  = a_in.substr(0, sp);
            payload_str = a_in.substr(sp + 1);
        }
        if (!action_str.empty() && ::std::isdigit((unsigned char)action_str[0]))
        {
            try {
                size_t idx = ::std::stoul(action_str);
                if (idx < action_list.size())
                    action_str = action_list[idx].first.toString();
            } catch (...) {}
        }

        ETCS::ExecutionContext ctx =
            repl_nav_context(mod_name, tag_name, target_rid, nav_root, sig);

        ETCS::CmdAction cmd;
        cmd.receiver = "self";
        cmd.action   = action_str;
        cmd.payload  = payload_str;

        // Console only: g_sig_int is the PROCESS's interrupt, and a session
        // thread clearing it would be swallowing the local operator's.
        if (repl_owns_console) repl_clear_signal_flags();
        repl_out() << COLOR_EXEC;
        ETCS::ExecuteResult result = ETCS::execute_command(ETCS::Command{cmd}, ctx, src);
        repl_out() << COLOR_RESET;
        if (result.status == ETCS::ExecuteStatus::Fatal) return;

        if (repl_owns_console && repl_sigint_raised())
        {
            ETCS_SHELL("Navigator", COLOR_WARN << "\n[SIGNAL] Action interrupted." << COLOR_RESET);
            g_sig_int.store(0, ::std::memory_order_release);
        }
        e = resolve_self();
        if (!e)
        {
            ETCS_SHELL("Navigator", COLOR_WARN << "Entity RID:" << target_rid
                << " no longer exists (destroyed by the action just run) "
                   "-- returning to the instance list." << COLOR_RESET);
            return;
        }
    }
}

// ── Instance loop ───────────────────────────────────────────────────────────
inline void repl_shell_instance_loop(const ::std::string& mod_name, const ::std::string& tag_name,
                                     ETCS::Root& nav_root, ETCS::SignalContext& sig,
                                     ReplLineSource& in)
{
    ETCS::ExecSource src{"(interactive)", 0};

    while (true)
    {
        if (sig.isInterrupted() || sig.isTerminated()) break;

        ::std::vector<ETCS::RID> live_rids;
        if (const ETCS::FoundList handle = ETCS::get_handle(mod_name, tag_name))
            handle->invoke_collect_rids(live_rids);
        else
        {
            ETCS_SHELL("Navigator", COLOR_WARN << " Tag is invalid!" << COLOR_RESET);
            return;
        }

        ETCS_SHELL("Navigator", "\n--- Live instances of " << COLOR_LIB << tag_name
            << COLOR_RESET << " in " << COLOR_DIR << mod_name << COLOR_RESET
            << " [" << COLOR_RID << live_rids.size() << COLOR_RESET << " active] ---");

        if (live_rids.empty())
        {
            ETCS_SHELL("Navigator",
                COLOR_WARN << "  (none — spawn one from the tag menu first)" << COLOR_RESET);
        }
        else
        {
            // Once, not per-instance.
            auto named_here = repl_live_globals_for_module(mod_name);
            for (size_t i = 0; i < live_rids.size(); ++i)
            {
                ::std::string alias;
                for (auto& [name, b] : named_here)
                    if (b.tag == tag_name && b.rid == live_rids[i])
                        { alias = " (" + name + ")"; break; }
                ETCS_SHELL("Navigator", COLOR_RID << "  [" << i
                    << "] RID:" << live_rids[i] << COLOR_RESET << alias);
            }
        }
        ETCS_SHELL("Navigator",
            "  [n] Select   [spawn <name>] Create and name   [log file|term] This module"
            "   [back] Return");
        {
            ::std::vector<ReplMenuItem> menu;
            auto named_here = repl_live_globals_for_module(mod_name);
            for (size_t i = 0; i < live_rids.size(); ++i)
            {
                ::std::string label = "RID:" + ::std::to_string(live_rids[i]);
                for (auto& [name, b] : named_here)
                    if (b.tag == tag_name && b.rid == live_rids[i]) { label = name + "  " + label; break; }
                menu.push_back({::std::to_string(i), label, "instance", false, ""});
            }
            menu.push_back({"spawn", "spawn", "command", true, "name"});
            menu.push_back({"log", "log", "command", true, "file | term"});
            menu.push_back({"back", "back", "command", false, ""});
            repl_menu_publish(menu);
        }

        ::std::string i_in;
        if (!in(tag_name + " Inst> ", i_in)) break;
        repl_nav_cd(i_in);
        if (i_in == "back")                   { break; }
        if (i_in == "exit" || i_in == "quit") { return; }

        // Still inside mod_name, so `log` still addresses it -- the position
        // is the navigator's, not the depth's.
        if (repl_handle_log(i_in, mod_name)) continue;

        // spawn <name> -- the name is REQUIRED, and goes into GlobalNames.
        //
        // An unnamed entity can only be passed by reading its RID out of a log
        // and retyping it, which is what "no RIDs in the script itself" exists
        // to prevent; the prompt does not get to be where that leaks.
        //
        // GlobalNames, not a table of the navigator's own -- there is no third
        // scope. When no root script is running the prompt is what populates
        // the runtime, so the prompt publishes its names, and a script reaches
        // them by attach/ensure/requires with no binding threaded down.
        if (i_in == "spawn" || i_in.rfind("spawn ", 0) == 0)
        {
            ::std::string sname = (i_in.size() > 5) ? i_in.substr(6) : "";
            size_t nb = sname.find_first_not_of(" \t");
            size_t ne = sname.find_last_not_of(" \t");
            sname = (nb == ::std::string::npos) ? "" : sname.substr(nb, ne - nb + 1);

            if (sname.empty())
            {
                repl_err() << COLOR_WARN
                           << "spawn: expected a name -- 'spawn <name>'. The name is how "
                              "anything else reaches it: @name in a payload, or a script's "
                              "own attach/ensure/requires."
                           << COLOR_RESET << "\n";
                continue;
            }
            // Same rules a script's names obey. `self` is reserved because
            // every navigator dispatch binds the selection under it.
            bool valid = (sname != "root" && sname != "self");
            for (char c : sname)
                if (!::std::isalnum((unsigned char)c) && c != '_') { valid = false; break; }
            if (!valid)
            {
                repl_err() << COLOR_WARN << "spawn: '" << sname
                           << "' is not a usable name." << COLOR_RESET << "\n";
                continue;
            }
            // Same refusal a script's `spawn` gets. No `attach` to suggest
            // here -- the equivalent is selecting the existing instance.
            // live_global, not find: a global whose entity was deleted is
            // retracted on this first miss, so the name frees up instead of
            // staying spoken-for by something that no longer exists.
            if (auto prior = ETCS::live_global(sname))
            {
                repl_err() << COLOR_WARN << "spawn: clobbering global '" << sname
                           << "' (" << prior->module << "::" << prior->tag
                           << " RID:" << prior->rid << "). Select that instance instead, "
                              "or pick another name."
                           << COLOR_RESET << "\n";
                continue;
            }

            ETCS::ExecutionContext ctx;
            ctx.sig     = &sig;
            ctx.is_root = false;
            // Module is already anchored, so loadImpl's vacant branch never
            // runs here -- this satisfies spawn_entity's non-null guard and
            // gives resolve_module/verify_tag something to work against.
            ctx.root_entity = &nav_root;
            ETCS::Entity* e = ETCS::spawn_entity(mod_name, tag_name, ctx, src);
            if (e)
            {
                ETCS::GlobalNames::getInstance().record(
                    sname, ETCS::NameBinding{e->getRID(), mod_name, tag_name});
                ETCS_SHELL("Navigator", COLOR_LIB << "spawned '" << sname << "' -> RID:"
                         << e->getRID() << COLOR_RESET
                         << " -- reachable as a global by any script from here.");
                repl_shell_action_loop(e, nav_root, sig, in);
            }
            continue;
        }

        if (!i_in.empty() && ::std::isdigit((unsigned char)i_in[0]))
        {
            try {
                size_t idx = ::std::stoul(i_in);
                if (idx < live_rids.size())
                {
                    ETCS::Entity* e = ETCS::get_entity_by_rid(mod_name, tag_name, live_rids[idx], src);
                    if (e)
                    {
                        repl_shell_action_loop(e, nav_root, sig, in);
                    }
                    else
                    {
                        ETCS_SHELL("Navigator", COLOR_WARN << "Entity dead." << COLOR_RESET);
                    }
                }
            } catch (...) {
                ETCS_SHELL("Navigator", COLOR_WARN << "Invalid index." << COLOR_RESET);
            }
            continue;
        }
    }
}

// ── Tag loop ────────────────────────────────────────────────────────────────
// nav_root's module_ is already bound by repl_shell_loop_with before this runs.
inline void repl_shell_tag_loop(const ::std::string& mod_name, ETCS::Root& nav_root,
                                ETCS::SignalContext& sig, ReplLineSource& in)
{
    bool detach_module = false;
    const ::std::vector<ETCS::Buffer>& tags = nav_root.module_.getTags();

    while (true)
    {
        if (sig.isInterrupted() || sig.isTerminated()) break;

        ETCS_SHELL("Navigator", "\n--- Tags in " << COLOR_LIB << mod_name << COLOR_RESET << " ---");
        for (size_t i = 0; i < tags.size(); ++i)
        {
            /*
             * Keys are the bare contract tag ("Shell") everywhere; which
             * PROVIDER published it is the mirror row, not the key.
             */
            const size_t live_count = [&]() -> size_t
            {
                const ETCS::FoundList handle = ETCS::get_handle(mod_name, tags[i].toString());
                return handle ? handle->invoke_count() : 0;
            }();
            ETCS_SHELL("Navigator", COLOR_LIB << "  [" << i << "] " << tags[i].toString()
                << COLOR_RESET << "  (" << COLOR_RID << live_count << " live" << COLOR_RESET << ")");
        }

        // The root script's own names -- the globals every script in its tree
        // can reach by attach or ensure. Empty when no root script is running,
        // which is correct rather than a gap: with nothing composing, there is
        // no shared vocabulary to show.
        {
            auto alive_named = repl_live_globals_for_module(mod_name);
            if (!alive_named.empty())
            {
                ETCS_SHELL("Navigator", COLOR_DIR
                    << "  --- Root script names (reachable by attach/ensure) ---"
                    << COLOR_RESET);
                for (auto& [name, b] : alive_named)
                {
                    ETCS_SHELL("Navigator", COLOR_RID << "  " << name << COLOR_RESET
                        << " -> " << b.tag << " RID:" << COLOR_RID << b.rid << COLOR_RESET);
                }
            }
        }

        ETCS_SHELL("Navigator",
            "  [back] Return   [detach] Detach   [log file|term] This module   [exit] Quit");
        {
            ::std::vector<ReplMenuItem> menu;
            for (size_t i = 0; i < tags.size(); ++i)
                menu.push_back({::std::to_string(i), tags[i].toString(), "tag", false, ""});
            menu.push_back({"back", "back", "command", false, ""});
            menu.push_back({"detach", "detach", "command", false, ""});
            menu.push_back({"log", "log", "command", true, "file | term"});
            menu.push_back({"exit", "exit", "command", false, ""});
            repl_menu_publish(menu);
        }

        ::std::string t_in;
        if (!in(mod_name + " Tag> ", t_in)) break;
        repl_nav_cd(t_in);
        if (t_in.empty()) continue;

        // Standing in a module, `log file` means THIS module -- which is the
        // whole reason the flag is per-binary. See repl_handle_log.
        if (repl_handle_log(t_in, mod_name)) continue;

        if (t_in == "back")   { break; }
        if (t_in == "detach") { detach_module = true; break; }
        if (t_in == "exit" || t_in == "quit") { return; }

        ::std::string tag_name = t_in;
        try {
            if (!t_in.empty() && ::std::isdigit((unsigned char)t_in[0]))
            {
                size_t idx = ::std::stoul(t_in);
                if (idx < tags.size()) tag_name = tags[idx].toString();
            }
        } catch (...) {}

        repl_shell_instance_loop(mod_name, tag_name, nav_root, sig, in);
    }

    if (detach_module)
    {
        ETCS_SHELL("Navigator",
            "Detaching module: " << mod_name << " (leaving live entities running).");
    }
}

// ── Root loop ───────────────────────────────────────────────────────────────
// A FRESH nav_root per module navigation, popped when repl_shell_tag_loop
// returns. That is what keeps attachModule's "one module per entity/Root"
// guard from biting: nav_root is never reused across two resolutions, so
// there's no stale binding to collide with. If nothing was spawned, its
// destruction unloads the module (sibling-Root search first, see
// changeModuleImpl); if something was, ownership already transferred to that
// entity and the destruction is a no-op.
//
// Takes its input source rather than reading stdin, so the same loop serves a
// local terminal and a socket session. Nothing below knows which it is.
//
// The directory listing and `cd` are the SERVER's filesystem when this runs
// under a session, which is correct: that is where its scripts and modules
// live, and a remote operator wanting to run one wants to see them.
//
// `jobs` and `signal` live HERE and nowhere else. They are not
// script verbs: a script launches work with
// detach/run, it does not administer it afterward. Administration is what a
// prompt is for.
// True when it was left by `exit`, false when there was no next line.
inline bool repl_shell_loop_with(ETCS::SignalContext& sig, ReplLineSource& in)
{
    while (!(sig.isInterrupted() || sig.isTerminated()))
    {
        ::std::vector<::std::string> available_mods;
        ::std::vector<ReplMenuItem> menu;
        repl_shell_print_dir(available_mods, &menu);
        repl_shell_print_live_modules(available_mods, &menu);
        ETCS_SHELL("Navigator", "--------------------------------------------------------");
        menu.push_back({"jobs", "jobs", "command", false, ""});
        menu.push_back({"handles", "handles", "command", false, ""});
        menu.push_back({"cd", "cd", "command", true, "path"});
        menu.push_back({"exit", "exit", "command", false, ""});
        repl_menu_publish(menu);

        ::std::string mod_input;
        if (!in("Root> ", mod_input)) return false;
        if (mod_input == "exit" || mod_input == "quit") return true;
        if (mod_input.empty()) continue;

        // Bare `cd` and `cd ~` go home; `cd ~/x` is under it, as in a shell.
        if (mod_input == "cd" || mod_input == "cd ~" || mod_input.rfind("cd ~/", 0) == 0)
        {
            const char* home = ::std::getenv("HOME");
            ::std::string dest = home ? home : "/";
            if (mod_input.size() > 5) dest += mod_input.substr(4);
            mod_input = "cd " + dest;
        }
        if (mod_input.substr(0, 3) == "cd ")
        {
            try { fs::current_path(mod_input.substr(3)); }
            catch (const ::std::exception& e)
                { repl_err() << COLOR_WARN << "CD Error: " << e.what() << COLOR_RESET << "\n"; }
            continue;
        }

        if (repl_handle_log(mod_input, "")) continue;

        // handles: the runtime's own open handles, grouped by kind and origin. A control operation, like
        // jobs -- not a script line.
        if (mod_input == "handles")
        {
            const ::std::string snap = ETCS::SandboxRegistry::get().snapshot();
            ETCS_SHELL("Navigator", COLOR_DIR << "--- Open handles ---" << COLOR_RESET);
            size_t a = 0;
            while (a < snap.size())
            {
                size_t b = snap.find('\n', a); if (b == ::std::string::npos) b = snap.size();
                ETCS_SHELL("Navigator", snap.substr(a, b - a));
                a = b + 1;
            }
            continue;
        }

        if (mod_input == "jobs")
        {
            auto jobs = ETCS::DetachedRegistry::getInstance().list();
            if (jobs.empty())
            {
                ETCS_SHELL("Navigator", COLOR_WARN << "  (no detached scripts running)" << COLOR_RESET);
            }
            else
            {
                ETCS_SHELL("Navigator", COLOR_DIR << "--- Detached scripts ---" << COLOR_RESET);
                for (const auto& [id, script] : jobs)
                {
                    ETCS_SHELL("Navigator", COLOR_RID << "  [" << id << "] " << COLOR_RESET << script);
                }
            }
            continue;
        }

        if (mod_input.rfind("signal ", 0) == 0)
        {
            ::std::string rest = mod_input.substr(7);
            size_t sp = rest.find_first_of(" \t");
            ::std::string id_str = (sp == ::std::string::npos) ? rest : rest.substr(0, sp);
            ::std::string mode   = (sp == ::std::string::npos) ? "" : rest.substr(sp + 1);
            uint64_t id = 0;
            bool ok = true;
            try {
                size_t end;
                id = ::std::stoull(id_str, &end);
                if (end != id_str.size()) ok = false;
            } catch (...) { ok = false; }
            if (!ok)
            {
                repl_err() << COLOR_WARN << "signal: invalid id '" << id_str << "'"
                           << COLOR_RESET << "\n";
                continue;
            }
            bool term  = (mode != "interrupt" && mode != "int");
            bool found = term ? ETCS::DetachedRegistry::getInstance().terminate(id)
                              : ETCS::DetachedRegistry::getInstance().interrupt(id);
            if (found)
            {
                ETCS_SHELL("Navigator", COLOR_LIB << (term ? "Terminating" : "Interrupting")
                         << " job [" << id << "]..." << COLOR_RESET);
            }
            else
            {
                repl_err() << COLOR_WARN << "signal: no job with id " << id
                           << COLOR_RESET << "\n";
            }
            continue;
        }

        // Terminal-only, and decided at RUNTIME: the attach relay borrows this
        // process's own line editor, which a session driving us does not have
        // to lend. It lives in the Shell provider for exactly that reason, so
        // the verb exists when a terminal is bound and not otherwise -- which
        // is a better answer than an #ifdef gives, because an interactive
        // build serving a socket session would offer it and then relay the
        // console it was not holding.
        if (mod_input.rfind("attach ", 0) == 0)
        {
            ::std::string apath = mod_input.substr(7);
            size_t as = apath.find_first_not_of(" \t");
            size_t ae = apath.find_last_not_of(" \t");
            if (as == ::std::string::npos)
            {
                repl_err() << COLOR_WARN << "attach: expected a socket path"
                           << COLOR_RESET << "\n";
                continue;
            }
            ETCS::Entity* shell = repl_owns_console ? ETCS::resolve_entity_anywhere(repl_console_shell) : nullptr;
            if (!shell)
            {
                repl_err() << COLOR_WARN << "attach: no terminal on this session."
                           << COLOR_RESET << "\n";
                continue;
            }
            shell->call("Shell.Attach", apath.substr(as, ae - as + 1).c_str(), sig);
            // Clear so a Ctrl+C aimed at the remote session doesn't also exit
            // this shell -- same reason the script path clears it.
            g_sig_int.store(0, ::std::memory_order_release);
            continue;
        }

        // Separate the module/script target from any injection arguments.
        ::std::istringstream iss(mod_input);
        ::std::string target_str;
        iss >> target_str;

        // A line of nothing but whitespace is not a target. mod_input.empty()
        // above does not catch it, and everything below this point treats what it
        // has as a name to resolve.
        if (target_str.empty()) continue;

        ::std::string mod_name = target_str;
        try {
            if (!target_str.empty() && ::std::isdigit((unsigned char)target_str[0]))
            {
                size_t idx = ::std::stoul(target_str);
                if (idx < available_mods.size()) mod_name = available_mods[idx];
            }
        } catch (...) {}

        // ── Script execution mode ──────────────────────────────────────────
        //
        // Goes through run_root_script, which PREFLIGHTS the whole tree --
        // every detach and run target, recursively -- and refuses to start
        // anything if the graph does not resolve. That is the one place the
        // check belongs: preflight is a property of an invocation, and this is
        // where invocations begin.
        if (mod_name.length() >= 5 && mod_name.substr(mod_name.length() - 5) == ".etcs")
        {
            // Fresh Root scoped to this script execution.
            ETCS::Root script_root(sig);
            ETCS::ExecutionContext script_ctx;
            script_ctx.sig         = &sig;
            script_ctx.root_entity = &script_root;
            script_ctx.is_root     = true;   // its names become the globals

            ::std::string arg;
            bool args_valid = true;
            while (iss >> arg)
            {
                if (sig.isInterrupted() || sig.isTerminated()) break;
                auto eq = arg.find('=');
                if (eq == ::std::string::npos || eq == 0 || eq == arg.size() - 1)
                {
                    repl_err() << COLOR_WARN << "Navigator: invalid injection argument '"
                               << arg << "' -- expected name=globalname or name=RID" << COLOR_RESET << "\n";
                    args_valid = false;
                    break;
                }
                ::std::string name    = arg.substr(0, eq);
                ::std::string rid_str = arg.substr(eq + 1);

                bool valid_name = !name.empty() && name != "root";
                for (char c : name)
                    if (!::std::isalnum((unsigned char)c) && c != '_') { valid_name = false; break; }
                if (!valid_name)
                {
                    repl_err() << COLOR_WARN << "Navigator: invalid name '" << name
                               << "' in injection argument '" << arg << "'"
                               << COLOR_RESET << "\n";
                    args_valid = false;
                    break;
                }
                // A global NAME first, a raw RID only as fallback --
                // `script.etcs game=node` is what a detach line already looks
                // like, so the prompt is not where that becomes a number.
                //
                // Needed ONLY to RENAME: if the script says `requires node`, a
                // global `node` satisfies it with no argument at all.
                ETCS::NameBinding nb{};
                if (auto g = ETCS::live_global(rid_str))
                {
                    nb = *g;
                }
                else
                {
                    try {
                        size_t end;
                        unsigned long long rid_v = ::std::stoull(rid_str, &end);
                        if (end != rid_str.size()) throw ::std::invalid_argument("trailing");
                        nb.rid = static_cast<ETCS::RID>(rid_v);
                    } catch (...) {
                        repl_err() << COLOR_WARN << "Navigator: '" << rid_str
                                   << "' (in '" << arg << "') is neither a global name "
                                      "nor a RID." << COLOR_RESET << "\n";
                        args_valid = false;
                        break;
                    }
                }

                // Resolved HERE, not deferred. A binding carries its
                // Module::Tag (action lines do not state one), and a
                // bare RID is the one place that pair is not already known --
                // so it is recovered from the entity itself, which also
                // settles liveness at capture time.
                ETCS::Entity* e = ETCS::resolve_bound_entity(nb);
                if (!e)
                {
                    repl_err() << COLOR_WARN << "Navigator: '" << rid_str
                               << "' (for '" << name << "') does not resolve to a live "
                                  "entity." << COLOR_RESET << "\n";
                    args_valid = false;
                    break;
                }
                if (nb.tag.empty())
                {
                    nb.module = e->getSourceModule().toString();
                    nb.tag    = e->getSourceTag().toString();
                }
                script_ctx.bind(name, nb);
                ETCS_SHELL("Navigator", "Injected: " << name << " -> RID:" << nb.rid
                         << " (" << nb.module << "::" << nb.tag << ")");
            }
            if (!args_valid) continue;

            // A closure and a parent of its own: it runs on the signals of a record
            // in the registry, and what it spawns is its Shell's. So a window's cross
            // ends the script and what it left going, and takes down what they made
            // (DetachedRegistry::finish), and the prompt stays.
            ETCS::DetachedRegistry&       reg = ETCS::DetachedRegistry::getInstance();
            ETCS::DetachedExecutor* const own = reg.create(mod_name, &sig);
            own->local_sig.closure_root = true;
            script_ctx.sig              = &own->local_sig;
            if (ETCS::Entity* shell = ETCS::ensure_session_shell(script_root, sig))
                own->shell = script_ctx.parent = shell->getRID();

            ETCS::DetachedExecutor* const was = ::std::exchange(ETCS::tl_detached_self, own);
            ETCS::run_root_script(mod_name, script_ctx);
            ETCS::tl_detached_self = was;
            reg.finish(own);

            // Clear so a Ctrl+C aimed at the script doesn't also exit the REPL.
            g_sig_int.store(0, ::std::memory_order_release);
            continue;
        }

        try {
#if defined(__EMSCRIPTEN__)
            /*
             * ALREADY-LOADED MODULES ONLY, in the browser.
             *
             * The web runtime's module set is fixed at the start: WebStart
             * (loaders/WebStart.h) fetches the modules the start script takes types
             * from, and preload_web_modules opens all of them before any thread
             * exists. A name that is not live therefore cannot be found, and
             * letting it reach ResolveEvent means dlopen failing inside the
             * navigator -- "could not load dynamic lib: 1.wasm", then a RangeError
             * out of emscripten's own failure path. Refusing by name says the same
             * thing without the wreckage.
             */
            {
                auto& live = ETCS::EventNode::getInstance().stream.module_registry;
                auto it = live.find(mod_name);
                if (it == live.end() || !it->second)
                {
                    ETCS_SHELL("Navigator", COLOR_WARN
                        << "'" << mod_name << "' is not a loaded module. The browser "
                           "runtime loads what its start script names, at the start."
                        << COLOR_RESET);
                    continue;
                }
            }
#endif
            ETCS::Root nav_root(sig);
            if (!ETCS::ResolveEvent{mod_name.c_str(), &nav_root}())
            {
                ETCS_SHELL("Navigator", COLOR_WARN << "Failed to load module: "
                    << mod_name << COLOR_RESET);
                continue;
            }
            repl_shell_tag_loop(mod_name, nav_root, sig, in);
            // nav_root pops here.
        }
        catch (const ::std::exception& ex)
        {
            repl_err() << COLOR_WARN << "Error: " << ex.what() << COLOR_RESET << "\n";
        }
    }
    return false;
}



#ifdef __linux__
// ---------------------------------------------------------------------------
// repl_session_navigator — the navigator, driven by a socket instead of a tty.
// Installed into ETCS::g_session_navigator by shell_startup() and handed EVERY
// accepted control session, immediately.
//
// The strict grammar is for files, and a prompt is for navigating. So
// there is no mode to select -- connect and you are in the navigator.
//
// Output accumulates into a LogSinkGuard-backed buffer and is flushed at
// exactly the moment input is requested, which is what a terminal does
// implicitly: render, then wait. That also keeps the flush points aligned with
// the prompts, so a client reading until "> " sees whole screens.
//
// Deliberately does NOT capture asynchronous output. log_sink is thread_local
// (Log.h), so work that hops to a ThreadPool worker logs wherever that thread
// points -- the server's own console. A navigator session shows you what your
// own commands produced, not the runtime's background traffic; that stays on
// the service's stdout, which is the right place for it to be tailed.
// ---------------------------------------------------------------------------
inline void repl_session_navigator(int fd, ETCS::SignalContext& sig)
{
    ::std::ostringstream sink_buf;
    ::std::string accum;

    // MSG_NOSIGNAL, because there is no process-wide SIGPIPE policy (see
    // shell_startup): it keeps the guarantee local to the call rather than
    // dependent on startup order.
    auto send_all = [fd](const ::std::string& s) -> bool
    {
        size_t off = 0;
        while (off < s.size())
        {
            ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
            if (n <= 0) return false;
            off += static_cast<size_t>(n);
        }
        return true;
    };

    ReplLineSource in = [&](const ::std::string& prompt, ::std::string& out) -> bool
    {
        // Flush whatever the last render produced, then the prompt.
        ::std::string pending = sink_buf.str();
        sink_buf.str(::std::string());
        sink_buf.clear();
        if (!pending.empty() && !send_all(pending)) return false;
        if (!prompt.empty() && !send_all(prompt))   return false;

        // One line, possibly spanning several reads, possibly already buffered
        // from a previous one.
        while (true)
        {
            size_t nl = accum.find('\n');
            if (nl != ::std::string::npos)
            {
                out = accum.substr(0, nl);
                accum.erase(0, nl + 1);
                if (!out.empty() && out.back() == '\r') out.pop_back();
                return true;
            }
            if (sig.isInterrupted() || sig.isTerminated()) return false;

            char buf[4096];
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n == 0) return false;                       // peer closed
            if (n < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                    continue;                               // timeout -- re-check signals
                return false;
            }
            accum.append(buf, static_cast<size_t>(n));
        }
    };

    ETCS::LogSinkGuard sink_guard(&sink_buf);
    repl_shell_loop_with(sig, in);

    // Whatever the last screen produced has no prompt following it to trigger
    // a flush, so it goes out here.
    ::std::string tail = sink_buf.str();
    if (!tail.empty()) send_all(tail);
}
#endif // __linux__



// ---------------------------------------------------------------------------
// PROCESS ENTRY POINTS.
//
// shell_startup / drive_main_loop_then_exit are declared unconditionally and
// branch internally, so main() needs no #ifdef of its own. Global namespace,
// matching every other repl_* symbol here.
// ---------------------------------------------------------------------------
inline void shell_startup()
{
#ifdef __linux__
    // No process-wide SIGPIPE policy. A write to a peer that has gone is an
    // ERROR at the write itself, never a death: every MirrorBuffer pair writes
    // through fdio::write (SIGPIPE blocked for that write only), the control
    // session and the ThreadPool sends use MSG_NOSIGNAL, and io_uring sends
    // report -EPIPE. The host keeps whatever disposition it set.

    // Installed here rather than at static-init: main() calls this before
    // anything can accept a session, and an explicit assignment beats ordering
    // games between translation units.
    ETCS::g_session_navigator = &repl_session_navigator;
#endif
    // The terminal is NOT opened here. Vterm mode and .etcs_history belong to
    // the moment a console actually starts (Shell.OpenConsole), not to process
    // start in a binary that may never show a prompt.
}

/*
 * unload_modules -- lets go of every module still mapped, last attached first,
 * so a module goes after everything attached on top of it.
 *
 * Called by main once its last Root is gone (after join_all, so what those Roots
 * ask for is dropped and the ordering thread unloads nothing meanwhile). It has to be
 * inside main: a library a module opened, a GPU driver say, registers its exit
 * handler while the process runs, so at exit it is torn down before the
 * loader's statics, and its own threads and devices with it still in use.
 */
inline void unload_modules()
{
    auto& stream = ETCS::EventNode::getInstance().stream;
    ::std::vector<ETCS::Module*> mods;
    for (auto& [name, mod] : stream.module_registry)
        if (mod && mod->hasLibrary()) mods.push_back(mod);
    ::std::sort(mods.begin(), mods.end(), [](const ETCS::Module* a, const ETCS::Module* b)
        { return a->attached_at > b->attached_at; });
    for (ETCS::Module* mod : mods)
    {
        const ::std::string name = mod->name;
        stream.module_registry.erase(name);
        ETCS::module_log_nodes().erase(name);
        stream.module_arena_registry.erase(name);
        stream.type_catalog_registry.erase(name);
        mod->unmapLibrary(&ETCS::EventNode::getInstance());
    }
}

/*
 * WHAT -DETCS_REPL_SHELL MEANS.
 *
 * A LOADER flag and nothing else: "this binary should give the operator a
 * terminal". It selects no code -- the terminal is a provider either way -- so
 * the interactive and the drain binary differ in what they DO, not in what is
 * in them. With it: ask the session's Shell for a console and drive the
 * navigator from it. Without it: run the target script and drain, or accept
 * control sessions on a socket. The Shell is spawned either way.
 *
 * An interactive runtime that cannot find one has lost the thing it was built
 * to be, and falls back to drain with that stated rather than silently.
 *
 * control_socket, when non-empty, replaces the drain wait with a control
 * listener -- the headless build's substitute for stdin.
 *
 * Either branch runs shutdown_detached_executors(), await_scopes_closed() and
 * PendingUnloadRegistry::join_all() exactly once before returning. Without the
 * join, main() returning lets process exit race a module's still-in-flight
 * RequestUnload recheck, and its dlclose, against that module's own running
 * workers.
 */
#if defined(ETCS_LOADER)
// What the trust layer says (core/Trust.h), on the channel this session has.
namespace ETCS { namespace trust {
inline void resync_notice(const ::std::string& text)
{
    repl_err() << COLOR_WARN << "etcs: " << text << COLOR_RESET << "\n";
}

// Its warnings (an untrusted build's): red, every time.
inline void trust_warn(const ::std::string& text)
{
    repl_err() << (ETCS::color_enabled() ? "\033[1;31m" : "") << "etcs: " << text << COLOR_RESET << "\n";
}
} }
#endif
#if defined(__EMSCRIPTEN__) && defined(ETCS_REPL_SHELL)
// The prompt's thread, held so that the end of the run can wait for it.
inline ::std::thread& web_repl_thread() { static ::std::thread it; return it; }
#endif

inline int drive_main_loop_then_exit(ETCS::SignalContext& ctx, int code,
                                     const ::std::string& control_socket = "")
{
    ETCS_LOG("ETCS", "[trace] drive_main_loop_then_exit enter");

#if defined(__EMSCRIPTEN__) && defined(ETCS_REPL_SHELL)
    /*
     * THE REPL RUNS ON A WORKER; THE MAIN THREAD STAYS ON THE EVENT LOOP.
     *
     * The REPL has to wait for a line, and the browser's main thread cannot wait
     * (etcs_cooperative_pause_ms, ETCS_API.h). A Worker can. So the whole session
     * -- Root, Shell, console and loop -- is built on that Worker and this returns
     * immediately, which is also what the canvas needs: GLFW delivers through the
     * main thread, and the page cannot paint while a REPL sits on it.
     *
     * Safe here because this runs after preload_web_modules and
     * etcs_boot_runtime_threads: every module is open and the pool is armed. ctx
     * is static in the emscripten build of main() (loaders/etcs.cc) so that this
     * thread may outlive it.
     */
    {
        static bool web_repl_started = false;
        if (!web_repl_started)
        {
            web_repl_started = true;
            (void)control_socket;
            web_repl_thread() = ::std::thread([&ctx]() {
              /*
               * CATCH AT THE THREAD BOUNDARY. An exception escaping a pthread is
               * std::terminate, and in a Worker that surfaces on the page as
               * "[object WebAssembly.Exception]" with no message, file or line --
               * the thrown object never reached a handler that could describe it.
               * This is the outermost frame on this thread, so it is the only
               * place that can.
               */
              try {
                ETCS::Root    shell_host(ctx);
                ETCS::Entity* shell = ETCS::ensure_session_shell(shell_host, ctx);
                ETCS_LOG("ETCS", "[trace] web repl thread: shell=" << (void*)shell);
                if (!shell)
                {
                    repl_err() << COLOR_WARN
                               << "etcs: no Shell could be spawned; no prompt."
                               << COLOR_RESET << "\n";
                    return;
                }
                ETCS::Buffer none;
                shell->call(ETCS::Buffer("Shell.OpenConsole"), none, ctx);
                repl_owns_console  = true;
                repl_console_shell = shell->getRID();

                ReplLineSource in = repl_shell_line_source(shell, ctx);
                // `exit` goes back to the first prompt: there is nothing here to exit to.
                while (repl_shell_loop_with(ctx, in)) {}

                shell = ETCS::resolve_entity_anywhere(repl_console_shell);
                repl_console_shell = 0;
                repl_owns_console  = false;
                if (shell) shell->call(ETCS::Buffer("Shell.CloseConsole"), none, ctx);
                ETCS_LOG("ETCS", "[trace] web repl thread: left the loop");
              }
              catch (const ::std::exception& ex)
              {
                repl_err() << COLOR_WARN << "etcs: REPL thread died: " << ex.what()
                           << COLOR_RESET << "\n";
                ETCS_LOG("ETCS", "web repl thread: uncaught std::exception -- " << ex.what());
              }
              catch (...)
              {
                repl_err() << COLOR_WARN
                           << "etcs: REPL thread died on a non-std exception."
                           << COLOR_RESET << "\n";
                ETCS_LOG("ETCS", "web repl thread: uncaught non-std exception");
              }
            });
        }
    }
    ETCS_LOG("ETCS", "[trace] drive_main_loop_then_exit: REPL detached to a worker, "
                     "returning the main thread to the event loop");
    return code;
#endif

    // The session's Shell, spawned in EVERY mode and held until this returns.
    // Interactive asks it for a console; drain and --listen simply keep it, so
    // the runtime has its lifetime anchor whether or not anyone is typing.
    ETCS::Root    shell_host(ctx);
    ETCS_LOG("ETCS", "[trace] drive_main before ensure_session_shell");
    ETCS::Entity* shell = ETCS::ensure_session_shell(shell_host, ctx);
    ETCS_LOG("ETCS", "[trace] drive_main after ensure_session_shell shell="
             << (void*)shell);

#ifdef ETCS_REPL_SHELL
    // ONE LOADER, BOTH FLAGS: the interactive build honours --listen too. With a socket,
    // the control listener serves on its own thread beside the prompt, as the daemon build serves it alone.
  #ifdef __linux__
    if (!control_socket.empty())
        ::std::thread([path = control_socket, &ctx]() { ETCS::run_control_listener(path, ctx); }).detach();
  #else
    (void)control_socket;
  #endif
    if (shell)
    {
        ETCS::Buffer none;
        ETCS_LOG("ETCS", "[trace] before Shell.OpenConsole");
        shell->call(ETCS::Buffer("Shell.OpenConsole"), none, ctx);
        ETCS_LOG("ETCS", "[trace] after Shell.OpenConsole");
        repl_owns_console = true;
        repl_console_shell = shell->getRID();

        ETCS_LOG("ETCS", "[trace] before repl_shell_line_source");
        ReplLineSource in = repl_shell_line_source(shell, ctx);
        ETCS_LOG("ETCS", "[trace] before repl_shell_loop_with");
        repl_shell_loop_with(ctx, in);
        ETCS_LOG("ETCS", "[trace] after repl_shell_loop_with");

        shell = ETCS::resolve_entity_anywhere(repl_console_shell);
        repl_console_shell = 0;
        repl_owns_console = false;
        if (shell) shell->call(ETCS::Buffer("Shell.CloseConsole"), none, ctx);
    }
    else
    {
        repl_err() << COLOR_WARN
                   << "etcs: built for an interactive terminal, but no Shell could "
                      "be spawned (ShellProvider" << DL_EXTENSION
                   << " next to the binary?). Draining instead of prompting."
                   << COLOR_RESET << "\n";
        ETCS::stay_while_running(ctx);
    }
#else
    // Held, not driven: nobody is typing, but the runtime still has its
    // lifetime anchor and anything that wants a Shell can find one.
    (void)shell;
  #ifdef __linux__
    if (!control_socket.empty())
        ETCS::run_control_listener(control_socket, ctx);
    else
        ETCS::stay_while_running(ctx);
  #else
    (void)control_socket;
    ETCS::stay_while_running(ctx);
  #endif
#endif
    ETCS::shutdown_detached_executors();
    ETCS::await_scopes_closed();
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    return code;
}



#endif // ETCS_LOADER

#endif // ETCS_EXECUTOR_HOST

#endif // COMMAND_EXECUTOR_H__
 
