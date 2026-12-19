#ifndef SUPERTYPE_ENVIRONMENTAL_H__
#define SUPERTYPE_ENVIRONMENTAL_H__

#include "../core_defs.h"

#include <cstdint>
#include <cstring>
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
 * say) is captured beside the script at one sequence N and handed back after
 * the script has run, each value keyed by (RID, value name). RIDs are
 * deterministic, so a replayed entity is the same RID and its values find it.
 *
 * WHAT A CAPTURE CARRIES, so a replay can tell when it is not the same world:
 *   - the sequence N it was taken at;
 *   - the hash of the start script -- if the script was edited, that is a new
 *     history, and the replay reports it before any value is restored;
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
 * Capture and restore read and write the value surface, which is core's; they
 * arrive with the core diff that separates it. This family is what a type
 * claims and answers.
 *
 * Constraints and checks: ontology/etcs_ontology_constraint_sets.md §8.
 */
namespace ETCS
{
// One value of one entity, as a capture keeps it.
struct EnvironmentValue
{
    RID    rid = 0;
    Buffer type;    // the entity's type tag, so a migration finds its values
    Buffer name;    // the value's name on that type
    Buffer value;   // its bytes, raw up to written. A value bigger than a
                    // Buffer is several named values: a capture is many small
                    // values, never one large one
};

// A type as it was when the capture was taken.
struct EnvironmentType
{
    Buffer   type;
    uint64_t tag_hash = 0;
};

struct EnvironmentState
{
    uint64_t                      seq = 0;          // the sequence N captured at
    uint64_t                      script_hash = 0;  // the start script's hash
    ::std::vector<EnvironmentType>  types;
    ::std::vector<EnvironmentValue> values;

    // The value named `name` on `rid`, or null.
    const Buffer* get(RID rid, const Buffer& name) const
    {
        for (const auto& v : values)
            if (v.rid == rid && v.name == name) return &v.value;
        return nullptr;
    }

    // Apply one MigrateTo map ("old=new" per line, oldest first) to the value
    // names of `type`. Returns how many names moved, so the caller can record
    // the re-key; a line with no '=' or an empty side is skipped.
    size_t migrate(const Buffer& type, const char* map)
    {
        size_t moved = 0;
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
                        { v.name = Buffer(to); ++moved; }
                }
            }
            if (!nl) break;
            at = nl + 1;
        }
        return moved;
    }
};
} // namespace ETCS

class Environmental_ : virtual public ETCS::Entity
{
public:
    virtual ~Environmental_() = default;

    // After this entity's script has run and its values are back on its
    // surface, in either frame: what the type does with them (most: nothing).
    // `state` is the whole capture; this entity's values are those with its
    // RID. False refuses the rebuild.
    virtual bool Restored(const ETCS::EnvironmentState& state) = 0;

    // How earlier builds' value names map to this build's: "old=new" per line,
    // oldest first. The ETCS surface only grows, so an old script still
    // replays; only named values can have moved.
    virtual ETCS::Buffer MigrateTo() const = 0;
};

#endif // SUPERTYPE_ENVIRONMENTAL_H__
