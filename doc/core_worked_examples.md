# Core, by worked example

Each entry is a chase that used to be told in a comment in `core/`. The header now says only what the code does and the reason that still holds. The entry here keeps what was found, in the words of the comment it came from.

Entries are grouped by header and follow the order of the code in it. They name functions, not lines.

## core/Entity.h

### A composed member's arena is redirected at construction, never reclaimed from the outer destructor's body
- **Where:** `Entity::setPendingParentArena` in `core/Entity.h`
- **The code now:** A derived class's constructor can point a composed Entity-derived member's local_arena_ at an arena of its choosing, so the member is not left with an orphan off the global singleton that somebody has to reclaim early.
- **What was chased:** "an explicit early reclaim of that orphan, attempted from inside the outer type's own destructor BODY, is unsafe: C++ guarantees a destructor's own body always finishes before any member's own implicit destruction begins, so tearing down a member's own backing arena from the body always runs too early, before that member's own Entity-inherited fields (tags/flags_/interface_pointers_, all living in that same arena) have safely destructed themselves -- a real, reproduced SIGSEGV traced to exactly that ordering." The motivating case named in the header is SocketConnectionState's parser_ member.

### A real bundle is assigned over a bare family marker, and every dispatch checks for a null bundle at the call site
- **Where:** `Entity::addTag(bundle, child)` and `Entity::safeBundleFor` in `core/Entity.h`
- **The code now:** addTag assigns `tags[source_tag] = TagEntry{...}` rather than emplacing, so the dispatch-capable bundle replaces a bare marker addTypeTag put under the same key; every call() overload goes through safeBundleFor before it dereferences a bundle.
- **What was chased:** "emplace() silently no-ops on a duplicate key, meaning the bare marker -- inserted first, during construction -- would permanently win, leaving tags[tag].bundle null forever: a real, reproduced SIGSEGV traced to exactly that (a stream dispatch call reading a null bundle pointer with no guard)." The case was a type whose family name equals its contract tag (GLFWWindow, `typedef GLFWWindow Window;`). And at the call site: "a stream call() overload calling (*tags[tag_type].bundle)(...) directly, with NO check at all, unlike this plain overload."

### A resolve grants a hold, and a delete waits for the holds out
- **Where:** the delete gate (`Entity::tryHold`, `beginRetire`, `awaitQuiesced`) in `core/Entity.h`
- **The code now:** live, retiring, quiesced: retiring grants no new hold, and the memory goes only when the holds outstanding at that moment are dropped.
- **What was chased:** "Surface::RecomposeBound resolved its compose root, and destroyImpl freed the tree while the walk was still in it." Re-resolving every frame was safe against a delete that had already happened and not against one happening during the walk.

### The producer count is raised before the produce task is enqueued
- **Where:** the untyped stream `Entity::call` (the `dispatch_token`) in `core/Entity.h`
- **The code now:** producerEnter() runs before the enqueue and the trampoline raises its own before this one is released, so the pair's frame sees one continuous busy from enqueue to the last line of the produce body.
- **What was chased:** "This lambda captures producer_entity raw and may not be picked up by a worker for a while; the consumer can finish, the pair can tear down, the script can Delete that entity, and only then does a worker start this and call safeBundleFor on freed tags. Reproduced exactly that way, in ETCS::Entity::safeBundleFor, off closure_probe."

### A stream call returns only after its produce body has left
- **Where:** the untyped stream `Entity::call` (`wait_for_producer`) in `core/Entity.h`
- **The code now:** After the consumer returns and before teardownPair, the call waits on the page's producer count (SharedPage::producers_live), woken by the last body to leave; there is no deadline.
- **What was chased:** "the closure drain (run_script) joins the detached script the moment the consumer returns, the next line Deletes the entity, and the produce body is still calling into it -- reproduced as a SIGSEGV inside ProduceFrames on scripts/closure_probe.etcs." The enqueue's future was not the thing to wait on: it is ready as soon as the trampoline has handed the body to the module's pool.

### A bare is-a marker cannot be removed
- **Where:** `tagModifyBody` (removal branch) in `core/Entity.h`
- **The code now:** A tags entry with a null bundle and a null child is what addTypeTag inserts, and removeTag refuses it.
- **What was chased:** "Measured: removeTag returned true, hasTag went false, getInterfacePointer stayed non-null." Removing the marker did not remove the family; it only made hasTag disagree with what the entity is.

### With no mirror bucket there is one image, and the own map answers a qualified lookup
- **Where:** the family list lookup above `etcs_resolve_rid_anywhere` (collapsed build branch) in `core/Entity.h`
- **The code now:** When ridMirror has no bucket for the name, the own ridMap is read whatever the qualifier says.
- **What was chased:** "Asking for \"WindowProvider:Window\" then looked for a mirror row tagged WindowProvider, found no mirror whatsoever, and refused -- with the list sitting in the very map it had just declined to read. Every QUALIFIED lookup in the browser failed that way, which is a whole class of them: a shell re-resolving the entity it is standing on, a global name being checked for liveness, a bound entity being reached by conjugate key."

### The mirror is read first and the own map only as a fallback
- **Where:** the family list lookup (mirror-first branch) in `core/Entity.h`
- **The code now:** One publisher in the mirror is the answer, several is refused as ambiguous, and the own map is asked only when nobody mirrored the name.
- **What was chased:** "Preferring the own map therefore shadowed the mirror with an empty list: a live-count for a family read 0 with entities in it, and this helper reported a multi-provider family as unambiguous. Caught by FamilyMirrorTesterLoader asserting the refusal below." In a loader build the loader's own ridMap has an empty row for every family in ontology.h.

### Resolving a bare RID is one accessor, not a loop a module writes
- **Where:** `etcs_resolve_rid_anywhere` in `core/Entity.h`
- **The code now:** Own lists first, then every image that published into the mirror; modules call it instead of iterating ridMap.
- **What was chased:** "This walk was hand-written in four modules (ConnectionManager, HttpServer, TarpitNode, ForumNode), each reading ETCS::getLoader().ridMap directly, because ridMap is a public member and the loop is three lines. When the absorbed lists moved from ridMap into ridMirror, all four silently stopped finding anything -- a subscriber that registered fine and then \"no longer resolved\" at dispatch, self-healed out of its own list, and a server that accepted connections and dropped every one. Four copies of a walk is four places a storage change has to be noticed, and it was noticed in none of them."

### Root does not derive from Entity
- **Where:** `class Root` in `core/Entity.h`
- **The code now:** Root is standalone and attachModule takes a LifetimeOwner that holds either an Entity* or a Root*.
- **What was chased:** "a Root that is an Entity pays for an entity-local sub-arena (local_arena_, allocated off the GLOBAL arena in Entity's own constructor) it never uses, and because ~Entity()'s own body never reclaims that arena early and a Root is never arena-resident for anything else to reclaim it via either, every Root constructed that way leaked exactly one 4KB MemoryArena until actual process exit."

### ~Root decides by whether the loader's ordering thread is alive, and nulls its module's parent when it is not
- **Where:** `Root::~Root` in `core/Entity.h`
- **The code now:** The vacate runs unless EventNode::alive() is false; in that case module_.parent is nulled so that ~Module() skips its own Root branch.
- **What was chased:** The test used to be a signal on the Root's chain. "Under that test a detached script's Root -- whose ctx_ IS that closure's chain -- took this branch and returned WITHOUT unregistering, leaving root_registry holding a pointer into a thread stack that the closure drain had already joined and unmapped. findRootCandidate handed that pointer to requestUnloadImpl 100ms later and it wrote through it: survivor->module_.parent = target; -- a reproduced SIGSEGV, 3 runs in 3, from scripts/render_script.etcs." And for the early return: "A reproduced second instance of the same SIGSEGV came from exactly that: the check above silenced ~Root()'s attempt and ~Module()'s fired anyway."

### Fan-in removes under the same keys fan-out inserted
- **Where:** `etcs_supertype_fanin` in `core/Entity.h`
- **The code now:** Removal walks getInterfaceFamilies(), the names fan-out inserted under, and removes once from this module's own list.
- **What was chased:** "A removal that walked getTags() instead -- a different map -- and built qualified \"Module:Tag\" keys from it never named the same key: a traced run of composited_scenes showed 78 insertions into the unqualified family lists and zero removals, with all 78 later resolves returning hits for entities already destructed."

### An entity leaves its parent's child list before its destructor runs
- **Where:** `etcs_retire_entity` in `core/Entity.h`
- **The code now:** detachFromParent() is called in the retire path, before unlinkRecord and ~T(); ~Entity() makes the same call and finds nothing left to do.
- **What was chased:** "Left to ~Entity() alone, a child is still answerable through getTypedChild while its own destructor runs: a concurrent frame edge resolved it, called through it, and read a vtable coming apart."

### A family lookup asks the loader after the caller's own node
- **Where:** `resolve_in_family` in `core/Entity.h`
- **The code now:** The caller's own map answers for a family its module publishes; anything composed is asked of the loader, by qualified key where one is given.
- **What was chased:** "STOPPING AT THE CALLER'S OWN NODE implements only the first of the two questions and silently answers null to the second ... A PaintProvider brush painting onto a RenderProvider surface looked exactly like a working program that drew nothing."

## core/MemoryArena.h

### The byte formatter holds no destructible static
- **Where:** `formatBytesToString` in `core/MemoryArena.h`
- **The code now:** The unit names are a constexpr array of string literals, which have no destructor, because the function is called from memoryTeardown() during static destruction.
- **What was chased:** "It used to hold `static const ::std::vector<::std::string> units` ... `units` was registered when something first logged a byte count, which is strictly LATER than the arena's own construction, and therefore destroyed strictly EARLIER than the arena. Every teardown log after that point read a freed vector and streamed a freed ::std::string. Reproduced under ASAN on both exit paths: heap-use-after-free ... READ of size 8, formatBytesToString <- MemoryArena::memoryTeardown <- ~MemoryArena <- __cxa_finalize (module unloaded mid-run); heap-use-after-free ... READ of size 2, same three frames, <- __run_exit_handlers (ordinary process exit)." It presented as an intermittent segfault at the end of a run, decided by the order in which arenas tore down relative to the first byte-count log.

### The destructor chain keeps both ends and both links
- **Where:** `MemoryArena::dtorTail_` and `DestructorRecord::next` in `core/MemoryArena.h`
- **The code now:** The cascade reads the oldest record from the tail and unlinks with one splice.
- **What was chased:** "reached by walking to the tail, that was a walk of every live sibling per delete, and reclaiming the oldest (unlinkRecord, from the head) was another -- twenty thousand children under one node took 84 s to cascade, where a chain of twenty thousand took 0.4."

### The destructor record is built in one place
- **Where:** `MemoryArena::allocate<T>` and `registerDtor<T>` in `core/MemoryArena.h`
- **The code now:** allocate<T> constructs the object and calls registerDtor<T>, which alone builds the DestructorRecord.
- **What was chased:** An inline copy of the record in allocate<T> fell out of step: "it only ever set ptr/dtor/prev/as_entity, never run_entity_delete, so deleteEntity's own callback lookup silently found nothing to call for every entity that ever existed: no promoteOrVacate, no reparenting, no actual C++ destructor invocation -- the entity just sat inert in the arena until memoryTeardown()'s own unconditional, whole-chain walk eventually reached it (often not until process exit)."

### Every destructor this arena runs goes through the retire first
- **Where:** `MemoryArena::runRecordDtor` in `core/MemoryArena.h`
- **The code now:** reset(), cleanupTypedEntities() and memoryTeardown() all call runRecordDtor, which retires the entity and then runs rec->dtor.
- **What was chased:** "Measured, with the whole-chain walks in reset(), cleanupTypedEntities() and memoryTeardown() running rec->dtor themselves: a traced composited_scenes created 13 entities, destructed 13 and retired 3. The other ten were addTag<T> children reclaimed by memoryTeardown's raw walk, so none of the lifecycle machinery ran for the entities that make up a scene graph."

### Destructors run with the allocation lock released
- **Where:** `MemoryArena::reset` (and `memoryTeardown`) in `core/MemoryArena.h`
- **The code now:** The chain walk that runs destructors holds no allocationMutex_, since a destructor may call back into this arena's allocator.
- **What was chased:** Holding the lock across the loop re-locked a non-recursive mutex from the same thread: "exactly what a real, reproduced SIGFPE inside ::std::unordered_map's own operator[] traced back to (free_blocks_'s own bucket state corrupted by two logically-concurrent, unsynchronized mutations of the same map)."

## core/Buffer.h

### An image's log file is one per image, never a thread_local stream
- **Where:** `getModuleLog` and `AppendLog` in `core/Buffer.h`
- **The code now:** One stream per image over an unbuffered FILE opened to append, shared by the image's threads. It is never destroyed; its file is closed with the image's statics.
- **What was chased:** It was a thread_local ofstream. glibc keeps a library mapped while a thread still has a destructor of its to run, and the loader's ordering thread logs through every module it unloads. dlclose returned and unmapped nothing. The next load of that module got its old statics back with their lists already emptied: "Mirrored 0 RIDList(s) from module 'LayoutProvider'", and its new entities no longer resolved. Measured with LayoutProvider, ProbeProvider and RenderProvider: still mapped after 4 unloads of 4.

## core/DynamicLoader.h

### An unload is decided by order, and no clock is asked
- **Where:** `requestUnloadImpl` and `ModuleCall` in `core/DynamicLoader.h`
- **The code now:** The request is handled at its turn on the loader's ordering thread. A module that is claimed again stays, one with a call still in its code waits for the last call out to ask again, and any other goes.
- **What was chased:** The request used to sleep 100 ms on a thread of its own and then look again. That hid a call still returning through the module: a script's a.Delete() destroys the module's last entity from inside it. Measured in ProbeProvider with a PixelProbe Delete that takes 300 ms to return after self.Delete(): with the sleep and the library really unmapped, a SIGSEGV at an address in no mapping, 3 runs in 3. It also made a script's next spawn find a kept module or a new one by how long the script had taken.

### A module stays until the delete of its last root is through
- **Where:** `leaving_` in `core/MemoryArena.h` (`registerDtor`, `cascade`)
- **The code now:** A module root's arena holds a ModuleCall from the root's election at Enter until its Leave has returned. cascade lets it go in its own frame, which is the deleter's code and not the module's.
- **What was chased:** The election asks for the unload before the root's children have gone. A delete made on another thread than the loader's (a script's thread that deletes its Shell with a window in it) then lost ShellProvider under it: SIGSEGV in removeTypedChild on the Shell, WindowRunTesterLoader, 4 runs in 4. With the 100 ms sleep it only had to be faster than that.

### A module's sealed copy is closed with its library, once the linker has let go of the name
- **Where:** `Module::unmapLibrary` in `core/DynamicLoader.h`, `Opened::kept` in `core/Trust.h`
- **The code now:** The Module holds the descriptor it was mapped from. After dlclose it asks the linker for that name (RTLD_NOLOAD) and closes the descriptor when there is none; a library something else still holds keeps its copy.
- **What was chased:** The number in /proc/self/fd/N is the name glibc knows the library by. Closed and reused while the old library was still resident, it was answered with that one: NetworkProvider's dlopen returned CryptProvider. So every descriptor was kept for the life of the process, which cost the module's bytes per load. Measured with LayoutProvider: 23 copies of about 1 MB after 23 loads.

### An unload in progress is waited for before the process exits
- **Where:** `PendingUnloadRegistry::join_all` in `core/DynamicLoader.h`
- **The code now:** drive_main_loop_then_exit asks the loader's ordering thread, behind every request ahead of it, and returns when none is left. A main that never comes there waits the same way once its own Root is gone (UnloadsSettled, WIRE_CONTEXT).
- **What was chased:** "A real, reproduced SIGSEGV traced to exactly that gap: SIGINT during interactive module navigation causes ~Root() to fire a SYNCHRONOUS vacate (ChangeModuleEvent), which itself fires a non-blocking RequestUnloadEvent; ~Root() returns the instant the vacate alone is acknowledged, with no idea the asynchronous 100ms recheck it just triggered hasn't even started yet. The REPL loop then exits (interrupt flag still set), main() returns, and the process's own exit sequence proceeds concurrently with -- and can easily outrun -- that still-pending recheck's own eventual dlclose() on a module whose worker threads may still be mid-flight."

### An unload asked for after the last wait is dropped
- **Where:** `requestUnloadImpl` (`unloads_closed_`) in `core/DynamicLoader.h`
- **The code now:** join_all closes the unloads on the ordering thread itself. A request that comes later is dropped there, and the mapping goes with the process.
- **What was chased:** "Reproduced, on pristine main, with any loader that owns a module outliving its last entity: main() deletes its entities, calls join_all(), prints, returns -- and THEN static destruction vacates the module's lifetime_owner, firing one last RequestUnloadEvent. The thread that fired for it was tracked into a registry nobody would ever join again, so ~vector<::std::thread> destroyed a joinable thread and the process aborted with \"terminate called without an active exception\" AFTER a completely successful run. Loaders were papering over it by calling join_all() at exactly the right moment, which is a convention, not a guarantee."

### Waiting for the unloads holds no lock
- **Where:** `PendingUnloadRegistry::ask` in `core/DynamicLoader.h`
- **The code now:** The wait is an event in the loader's order with its answer on the caller's stack. There is no thread to join and no lock to hold.
- **What was chased:** "Joining under the lock was a three-way deadlock: main holding the lock and joining a recheck, the recheck spinning on an event queued behind the ordering thread, the ordering thread waiting for the lock. Reproduced at the end of PaintRouterKeysTesterLoader, rarely: DatabaseProvider's initial fire still in flight when main reached here, RenderProvider's recheck pending."

### No handler releases its caller; the completion store is in on_emit
- **Where:** `LoaderStream::on_event` in `core/DynamicLoader.h`
- **The code now:** Every completion flag is stored when the event's slot commits (EventNode.h, on_emit), after the handler has returned.
- **What was chased:** "A completion store in a handler is a bug class: the store wakes the caller, the caller returns, its stack frame (where evt lives) is reused, and anything read from evt afterwards -- sendAckIfNeeded's evt.reply_to, most famously -- is garbage. One reproduced SIGSEGV, latent in every other case."

### A module that fails to load is caught on the ordering thread
- **Where:** `attachModule` (the bootstrap's try/catch) in `core/DynamicLoader.h`
- **The code now:** dlopen, registerLoader/discoverTags and catalogTypes/discoverActions run inside a catch on the loader's ordering thread, and attachModule returns false.
- **What was chased:** "An escaping exception unwinds to the top of THAT thread, finds no handler, and calls ::std::terminate -- killing every future Load/Resolve/Destroy/AddTag/ChangeModule. A caller's try/catch around its blocking evt() cannot help ... That is exactly what crashed the navigator on `Root> exot`."

### The loader does not wait for a module's ack
- **Where:** `sendAckIfNeeded` in `core/DynamicLoader.h`
- **The code now:** The ack event is heap-allocated and enqueued; on_event returns without waiting for it.
- **What was chased:** "this ordering thread sits here waiting for an Ack the module's own ModuleProxy cannot reach, because ModuleProxy is itself parked waiting for an earlier sequence that this very in-flight event is still holding open -- two ordering threads each waiting on the other, with the originating caller spinning on its own completion flag behind them (a real, reproduced hang: 1.5M progressiveYield spins into the watchdog)."

### Destroy removes the entity from every family list it was fanned out to
- **Where:** `destroyImpl` (the fan-in call) in `core/DynamicLoader.h`
- **The code now:** etcs_supertype_fanin(target) runs before awaitQuiesced, while the target still resolves.
- **What was chased:** Without the removal the family lists "grow without bound in the module's root arena (measured at ~94MB over six hours of one polling page), and every entry past the first is a dangling Entity*".

### The deferred module nodes are named with their namespace
- **Where:** `etcs_boot` (emscripten) in `core/DynamicLoader.h`
- **The code now:** The loop reads ETCS::emscripten_deferred_module_nodes(), qualified.
- **What was chased:** "a second, global-scope definition of the same name once shadowed it here and drained an always-empty list."

## core/EventNode.h

### The log switch pointer sits in the part of EventNode both builds lay out alike
- **Where:** `EventNode::set_log_to_file` in `core/EventNode.h`
- **The code now:** The pointer is declared above `stream`, in the prefix that a loader build and a module build agree on, because the loader reads it out of a module's EventNode.
- **What was chased:** "Declared below the fork it was read as garbage and called -- a jump to 0x400000000, found the first time this ran."

### Other images' lists are rows in a mirror, N per name, with no prefix in the key
- **Where:** `EventNode::ridMirror` in `core/EventNode.h`
- **The code now:** ridMap holds this image's own lists, one per name; ridMirror holds one row per publishing image under the bare name.
- **What was chased:** Two shapes failed first. A "Module:Tag" prefixed key: where the module's map is the loader's map "the prefixed row was a duplicate alias of a row already there and every bare-family collect counted its members twice." Then one bare row: "`st.ridMap[name] = handle` is an OVERWRITE, so with Deletable claimed by nine providers the loader's mirror held whichever loaded last and resolve_in_family answered null for the other eight. Measured: an ImageSurface that resolved as a Deletable stopped resolving the moment a LayoutProvider Layout existed."

### A tag past the mask's budget stops the load
- **Where:** `EventNode::RegisterTagBitIndex` in `core/EventNode.h`
- **The code now:** Overflow aborts; the static_assert on the Tags string in ETCS_MODULE_EXPORT_MAIN fails the build before that.
- **What was chased:** "A tag past the budget used to get no entry here at all, so GetTagBit returned an empty mask, so acquire() set no blocked_by_ bits for it -- meaning two operations on the SAME type stopped serializing against each other. That is precisely the guarantee the mask exists to provide, lost silently, at dispatch time, several layers away from the declaration that caused it."

### Module cleanup asks a liveness flag that outlives the EventNode
- **Where:** `EventNode::s_alive` in `core/EventNode.h`
- **The code now:** s_alive is constant-initialized and trivially destructible, so Name##_Cleanup() can read it after the EventNode itself has been destroyed.
- **What was chased:** "The exit-path ridMap.clear() therefore ran against a destroyed unordered_map: reproduced under ASan as a 104-byte heap-use-after-free in _Hashtable::clear(), writing into a bucket array already freed by __run_exit_handlers." At process exit the loader's MemoryArena is destroyed last and the module's EventNode first.

## core/EventStream.h

### Mask width is judged by a count of refused admissions, not by throughput
- **Where:** `EventStream::blocked_admissions_` in `core/EventStream.h`
- **The code now:** The ordering thread counts every event that arrived and could not start because its mask met a live slot's.
- **What was chased:** Throughput answers only through the scheduler: "the capability suite measured a 4x swing on a fixed control".

### A full window is reported once, then only when the stall is sustained
- **Where:** `EventStream` (the stall report in the enqueue loop) in `core/EventStream.h`
- **The code now:** One report on the first stall, then only on sustained spins (SUSTAINED), up to MAX_REPORTS.
- **What was chased:** "The old condition keyed off (retry & 0xFFFF) == 0, and retry is 0 on the first iteration of every episode, so it dumped 64 slots per episode -- thousands of times at 10M events, until the terminal was the bottleneck."

### A stream refuses to start while its ordering thread is still joinable
- **Where:** `EventStream::start` in `core/EventStream.h`
- **The code now:** start() throws when ordering_thread_ is joinable, and RegisterDynamicLoader's catch turns that into a failed load.
- **What was chased:** "SandboxGuard's own \"Initialized sandbox registry...\" log line failing to appear on exactly this same kind of load (confirmed independently, a SEPARATE magic static exhibiting the identical \"already looks constructed but isn't genuinely ready\" symptom) is direct evidence this isn't an EventStream-local problem -- the whole DSO instance may be sharing stale state with its predecessor. Proceeding anyway is exactly the \"weird zombie DLL\" that later surfaces as something else entirely (a segfault mid-dispatch, in the observed case)."

## core/Bundles.h

### A CORE header's hash counts as a contract in the load handshake
- **Where:** the manifest check (`is_contract`) in `core/Bundles.h`
- **The code now:** A module whose CORE:, ONTOLOGY: or HEADER: hash differs from the loader's is refused, so a partial rebuild after a core change does not run.
- **What was chased:** "Found exactly that way. Adding a slot to RIDListHandle and rebuilding only the loader left every module calling through the old layout. Nothing crashed; the renderer presented zero frames, the window stayed blank, and the handshake printed CORE:RIDList.h as [ OK ]."

### A work function's ordering mask is the edge it touched, not its type's whole closure
- **Where:** `CausalEdgeFrame` / `CausalScope` in `core/Bundles.h`
- **The code now:** The mask of one invocation is discovered as the function runs and used from its second invocation on.
- **What was chased:** TAG_CLOSURE is every type any member of a type ever reached: "That is measurable, and it measures badly: against a control picking one uniform bit in ten events, real module masks lose by ~8x (EventStream suite). A real mask losing to noise is not the price of the guarantee."

## core/InterfaceWire.h

### A mark carries who caused it, and that observer is skipped
- **Where:** `IWireObservable::MarkObserved(origin_rid)` in `core/InterfaceWire.h`
- **The code now:** The origin RID travels unchanged through every hop and the observer whose RID equals it is not marked.
- **What was chased:** With a bare flag a node that wrote its own cache "had to clear its own bit afterwards -- and that clear could not tell its own mark from one a concurrent writer had left during the write, so it swallowed it. Demonstrated in the ontology tester."

## core/MirrorBuffer.h

### A producer's write end is closed on every way out of its body, and an LMAX consumer tests the tombstone
- **Where:** `StreamWriteGuard` and `MirrorBuffer::lmaxAcquireBlocking` in `core/MirrorBuffer.h`
- **The code now:** The produce trampoline wraps the body in a StreamWriteGuard, whose destructor calls closeWrite(); closeWrite() tombstones an LMAX ring and the blocking read tests the tombstone after acquireRead.
- **What was chased:** "The gap this closes was real and reproduced: HTTPParser::Listen has three early returns (socket/bind/listen failure) and none of them closed the stream, so a bind() failure left ServeTree blocked forever on a producer that had already given up. ProduceResponse had the identical defect on its own interrupt branch." And on the read side: "That is exactly what wedged ServeTree when Listen returned early on a bind() failure: HTTPParser->HTTPParser resolves to StrategyLMAX, so the Pipe EOF path (which does work) was never involved."

## core/ThreadPool.h

### The pool constructs the arena singleton before itself
- **Where:** `ThreadPool::ThreadPool` (the bare `MemoryArena::getInstance()` call) in `core/ThreadPool.h`
- **The code now:** The constructor touches MemoryArena::getInstance() first, so the arena is always destructed after the pool has stopped and joined its workers.
- **What was chased:** "That's not a theoretical concern -- it's what a real, reproduced SIGSEGV traced back to: at process exit, if MemoryArena ever gets first-constructed AFTER ThreadPool ... MemoryArena is torn down FIRST at exit -- while ThreadPool's own worker threads are still alive ... The crash traced to exactly that: a worker thread's own do_recv/send callback still executing, concurrently, while ~MemoryArena()'s static destructor was already mid-walk through the same arena's dtor chain."

### In a browser the runtime has one pool, and more workers than edges that stand open
- **Where:** `ETCS_SHARED_THREAD_POOL` and `DEFAULT_THREAD_POOL_THREADS` in `core/ETCS_API.h`; `ThreadPool::adopt` and `leave` in `core/ThreadPool.h`
- **The code now:** A module takes the loader's pool as it registers. The pool has 8 workers there and 4 per image elsewhere.
- **What was chased:** The first frame of Paint's page, where every thread is a Worker that instantiates every module again. "one shared pool of 4 is 16 Workers and a first frame at 8.8s; a pool of 2 per image is 34 and 12.1s; a pool of 4 per image is 46 and 14.4s." The page had three edges open then, so 4 was enough. It has six now, and with 4 workers two of them never ran: the page drew nothing, or didn't hear the pointer, and nothing said so.

## core/SignalContext.h

### A closure has an outer edge, so ending it does not end the process
- **Where:** `SignalContext::closure_root` / `raiseClosure` in `core/SignalContext.h`
- **The code now:** raiseClosure walks up to the nearest context marked closure_root and stops there.
- **What was chased:** Without an outer edge every chain ends at RootSignalContext(), so "every closure raise from anywhere is a process-wide SIGINT. Closing a window ended the runtime."

## core/CommandExecutor.h

### A closure winds up only its own members
- **Where:** `DetachedRegistry` (`descends`, `join_members`) in `core/CommandExecutor.h`
- **The code now:** A detached script or a control-socket session asks and acts on the executors that descend from it, never on the whole registry.
- **What was chased:** "[2026-12-08] ... Winding its closure up with the whole-registry calls above reached every OTHER session and, through the process root, the control listener: one `x.Delete()` over Lugh's socket closed and unlinked it while the daemon lived on, deaf."

### Finished sessions are joined as the listener loops, and their executors are kept
- **Where:** `DetachedRegistry::reap_finished_sessions` in `core/CommandExecutor.h`
- **The code now:** A finished session's thread is joined, which frees its stack; the executor stays because SignalContexts copied from it point into its flags.
- **What was chased:** "[2026-12-09, measured by Lugh]. Every attach is a session with its own thread; once it returned, nothing joined it until shutdown, so each kept its stack: threads and fds stayed flat, but 60 sessions added 495 MB of address space and 2.2 MB resident [~8 MB reserved, ~36 kB touched each], and root Lugh stood at 3.8 GB VmSize after 105." Joined and not erased is from "[his review, Lugh]".

### The launcher reads the script; the detached thread parses from memory
- **Where:** `detach` (the launcher, where `source` is read) in `core/CommandExecutor.h`
- **The code now:** The file is opened and read on the launching thread, which also reports a file that cannot be opened to whoever typed `detach`.
- **What was chased:** Opening the ifstream in the child was "wrong on the web for a reason worth writing down, because the symptom names nothing: null function or function signature mismatch; locale::__imp::release() <- locale::~locale <- ~basic_streambuf <- ~basic_filebuf <- this lambda <- invokeEntryPoint ... It faulted on roughly three loads in five, always here, and never on the blocking `run` path -- which opens its stream on the thread that is already running."

### Running out of descriptors keeps the control socket, and the runtime can list its handles
- **Where:** the control listener's accept loop (EMFILE branch) and the `handles` control operation in `core/CommandExecutor.h`
- **The code now:** On EMFILE or ENFILE the listener keeps its socket and waits for a handle to come back (SandboxRegistry wakes it); `handles` prints the runtime's open handles by kind and origin.
- **What was chased:** "[2026-12-08: Lugh hit EMFILE, broke here, and closed and unlinked its control socket while the daemon lived on -- unreachable]" and, for the command, "[2026-12-08: Lugh ran out of descriptors and nothing could say which]".

### Liveness is asked through the accessor, never by a raw find on a composed key
- **Where:** the navigator's global-name sweep and `resolve_self` in `core/CommandExecutor.h`
- **The code now:** Both ask whether the list still holds the RID (etcs_ridmap_row) instead of finding a hand-built "<module>:<tag>" key in ridMap.
- **What was chased:** "That key has not existed since the origin prefix was collapsed, so the find missed every time -- and the else branch here does not merely skip the entry, it FORGETS the binding. Every global name in a module was retracted as dead on the first navigator visit, with the entity alive the whole time." And in the action menu: "every action menu reported \"destroyed while awaiting input\" and dropped back to an instance list that still showed the entity live one line later ... Seen exactly that way in the wasm shell: spawn a Window, press enter, get told it was destroyed, see it listed as active immediately below."

### One loader serves the prompt and the control socket together
- **Where:** `drive_main_loop_then_exit` (the listener thread beside the prompt) in `core/CommandExecutor.h`
- **The code now:** With a socket given, the control listener serves on its own thread beside the prompt.
- **What was chased:** "[batch item 10, 2026-12-10; failure mode 20: the interactive build ignored --listen, so a prompt-and-socket loader did not exist and testers could not run as deployed]"

## core/ETCS_API.h

### The header-sized buffer and the asset send buffer are separate constants
- **Where:** `ETCS_NETWORK_MAX_HEADER_SIZE` and the asset size beside it in `core/ETCS_API.h`
- **The code now:** Headers and everything sized like one get 64 KiB; a whole .wasm asset is sized by its own constant.
- **What was chased:** "IT WAS RAISED TO 2 MiB and that was one constant doing four jobs ... Measured: HttpServer.Start went from ~4 MiB to 160 MiB of committed RSS with zero clients connected (8 pooled connections x ~16 MiB, memset in the connection constructor so it is resident, not lazy), and sizeof(HtmlPage_) went from 192 KiB to 6 MiB -- per entity, with FileHtmlPage creating one per directory entry, in a bump arena that cannot reclaim them individually."

### Under emscripten a family list's publish is deferred, never skipped
- **Where:** `ETCS_SUPERTYPE_BASE` (the `_etcs_supertype_registered_` initializer) in `core/ETCS_API.h`
- **The code now:** A module's static init queues the family RIDList for RegisterDynamicLoader to publish.
- **What was chased:** "returning early without queueing meant the family RIDList was never published AT ALL ... Every family insert silently did nothing in the browser: per-TYPE lists worked (they already deferred, so a shell resolved), and every resolve_in_family / collect_in_family / search_in_family answered null. That is the entire cross-family seam -- a camera found by family name, a surface, a device -- so it fails exactly when the render path starts asking, not when the shell does."

### Macro names paste the type as its own token: ##Type##_##Name
- **Where:** every `DEFINE_*` and `ETCS_MODULE_EXPORT_*` macro in `core/ETCS_API.h`
- **The code now:** The underscore is pasted as a separate token so that Type is substituted.
- **What was chased:** `_implWork_##Type_##Name` "was silently emitting the literal four characters \"Type_\" regardless of what was actually passed. This was invisible for years because it only breaks when two DIFFERENT types in the same module share an action name (both would generate the identical symbol `_implWork_Type_ActionName`) — a collision the compiler only catches as \"redefinition\", not as \"wrong substitution\"."

## core/Log.h

### One log line is one insertion
- **Where:** `ETCS_LOG_LINE` in `core/Log.h`
- **The code now:** The whole line is built in a local stream and inserted once.
- **What was chased:** "It used to be inserted piecewise ... two threads logging at once produced lines spliced through each other: `[/path/ETCS[/path/ETCS/bin/WindowProvider.so::ConsumeEvents] MOTION: ...` which reads as corrupted data and is nothing of the kind -- the data was fine and the transcript of it was not."
