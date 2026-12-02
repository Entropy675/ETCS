ETCS (Entity Tag Component System) is a C++ substrate for defining types, ABI contracts, capabilities, and causal relationships as one compile-time artifact. It uses ontology-compliant wrappers and MirrorBuffer boundaries to connect locally or across processes without requiring application code to duplicate the same contract in multiple systems. Functioning effectively like an operating system/virtual machine.

See https://anticurrententropy.com/whitepaper.html for details.

Currently building on linux, targeting ARM and x64, + emscripten WASM (see build instructions below), + Windows x64 through MinGW-w64 from a Linux host (`ace mingw make`, artifacts in `bin/mingw/`; in progress: the core loader and most modules build, NetworkProvider, RenderProvider and ShellProvider are being ported)

Tools & Modules
- https://github.com/Entropy675/ACE-Build-Tools 
- https://github.com/Entropy675/ETCS-Commons 

I do not recommend working on this substrate until the below todo's are complete, as they can change the active surface.

To write an ETCS provider, you effectively have to introduce yourself to the ETCS runtime via a thin ontology compliant wrapper. Every module has the same shape (`modules/readme.txt`: which file holds what, and why ace only attests headers in those places). See ChessProvider in ETCS-Commons repo (https://github.com/Entropy675/ETCS-Commons/tree/main/ChessProvider) for a bare bones example. Once your types speak over the ETCS scripting language, you can act across the arbitrary MirrorBuffer boundary, which is the function call boundary for stream functions or streams you negotiate yourself (less recommended unless you know what you are doing - I'll make tutorials). The stream work function contract is an explicit lifetime: the consume stream function holds open the lifetime of the connection and is blocking; the produce side is non-blocking and expected to output continuously over the MirrorBuffer they share, which wraps/unwraps via the Wrapper_ based types owned by either side. A connection drop or otherwise failure to set up a MirrorBuffer ends the connection, logging it as a failure on both sides. If one side cannot assemble the same Wrapper_ based types required to generate a valid MirrorBuffer to a target type, stream calls fail. Since all scripts are run locally remote connections have to be brokered via a name server equivalent domain (See ChessNode from ChessProvider). MirrorBuffer covers quite literally every physical boundary from LMAX within process local buffers to sockets, the local EventNode's EventStream negotiates the provenience of local memory with the most local loader separately from the identity of the code, all entities' origin is local in every way (RIDs are runtime deterministic sequences). It's maximized for decreasing arbitrary pattern replication via the ontology, the CRTP layer reduces that pattern match to static casts. An ontology compliant wrapper of existing code gains distribution over all platforms ETCS supports, including the ETCS kernel when it releases, unless platform specific types are declared in the modules type contract declaration (the auto generated header via ace tool's module setup, Contract_XXXXXProvider.h where you can typecast unify your types for every supported system).

To build, pull ACE-Build-Tools in one folder and ETCS in another. ETCS-Commons is the `modules/` submodule of ETCS, and the vendored sources (sqlite, mbedtls, glfw, stb, ...) are submodules of it, so one recursive init fetches everything, shallow:

```
git clone https://github.com/Entropy675/ETCS.git
git clone https://github.com/Entropy675/ACE-Build-Tools.git
cd ETCS && git submodule update --init --recursive

// from ACE-Build-Tools: probes the machine, installs what is missing
// (apt/dnf/pacman/zypper), links /usr/local/bin/ace. -y answers every prompt.
sudo python3 ace_install.py install
```

Every system package a module needs is declared in its ACE manifest (`requires.system`), and the first build on a machine checks them all and offers to install what is missing. That check runs once per machine, so when a pull adds a requirement (RenderProvider's `glslang-tools`, which compiles its shaders), run it yourself:

```
ace deps check
ace deps install
```

Then build everything, or a part:

```
ace make all                    # modules, then loaders
ace make modules
ace make module XxxProvider
ace make loaders                # etcs and the tester loaders
ace make loader etcs
```

Every loader build is the interactive one (the REPL shell); `ace make loader etcs -UETCS_REPL_SHELL` builds the daemon loader, which runs a script and drains. A module's runtime assets are built with it: RenderProvider's GLSL compiles to `bin/shaders/*.spv` beside the `.so` -- the tree holds sources only.

There are many example scripts in the /scripts/ folder, once you have compiled the modules, run etcs and enter the scripts repo, run them randomly... this side is in active development. You will likely want to use this most often for large modifications:
```
ace make modules && ace make loader

// these ones are helpful for visualizing:
ace abi
ace ontology
```

### Building for the browser

The same modules build to wasm with the emscripten toolchain on PATH (`source <emsdk>/emsdk_env.sh`):

```
ace wasm make all               # every module whose manifest declares Web
ace wasm make module PaintProvider
ace wasm make loader etcs
```

The wasm loader step clears the native `bin/Run_*` testers; `ace make loaders` puts them back.

Every web artifact -- `etcs.js`, `etcs.wasm` and one `<Provider>.wasm` per module -- lands in **`bin/wasm/`** (`WASM_DIR` in the Makefile, `ARTIFACT_DIR` in the generated `loaders/Makefile`). Native artifacts stay in `bin/`. The two are kept apart so that a script can serve the web directory whole without also publishing the native runtime, the `.so` modules and everything else in `bin/`.

`bin/wasm/` is the one copy of the browser runtime. The serve scripts mount it at the URL prefix `/wasm/` (`FileHtmlPage::MountTree`), and every web page resolves its modules and glue from `/wasm/` first, so there is no step that copies artifacts beside a page and nothing that can go stale beside one. These binaries move together in epochs -- one loader and one `.wasm` per provider, built together and refusing each other across a rebuild (the manifest check) -- which is what a single directory says and a per-page copy does not.

To serve a page locally:

```
etcs modules/PaintProvider/scripts/serve_paint.etcs      # https://localhost:8443/
etcs modules/ChessProvider/scripts/serve_chess.etcs      # https://localhost:8444/
etcs modules/RenderProvider/scripts/serve_scene3d.etcs   # https://localhost:8443/
etcs modules/GolfProvider/scripts/serve_golf.etcs        # https://localhost:8443/
etcs modules/KartProvider/scripts/serve_kart.etcs        # https://localhost:8445/
etcs modules/WindowProvider/scripts/serve_web.etcs       # https://localhost:8443/
etcs scripts/run_tls_website.etcs                        # the whole site: /paint/, /chess/, /golf/, /kart/
```

A page belongs to its module, in the module's `scripts/www/`; the site mounts it from there rather than keeping a copy (`scripts/site_pages.etcs` for a single page; `scripts/site_apps.etcs` for a wasm app, from its module's `*_mounts.etcs`).

A `-pthread` build needs cross-origin isolation for `SharedArrayBuffer`, so every serve script sets `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp`; a plain static server without those headers loads the page and then every Worker dies on `wasmMemory is undefined`.

On the web, every thread is a Worker and every Worker re-instantiates all open side modules, so thread count is the dominant boot cost. Web builds therefore share ONE thread pool across the loader and every module (`ETCS_SHARED_THREAD_POOL`, default on for wasm, off for native -- `core/ETCS_API.h` for why the two want opposite defaults) with the native worker count of 4. Measured on the paint page: 16 Workers and a first frame at 8.8s, against 34 and 12.1s with a pool per module.


Every entity carries two hashes (core/Entity.h). The IDENTITY hash
(`Entity::identityHash`) is what it is: its tags, flags and typed children,
recomputed lazily on pull and only along the path a transition touched. XXH3
under a parent; SHA-256 at every global-scope boundary -- a parentless entity's
hash is its digest, a module's root is SHA-256 over its parentless entities
(`etcs_module_root_hash`) and the process's over every module
(`etcs_global_root_hash`), so the chain reaches one root from any node and is
cryptographic from the first boundary up. `etcs_root_hash(top)` is the audit:
it recomputes a subtree and reports every cache that disagrees (a change that
never went through a funnel -- the deepest reported node is where it happened).

A tag can also carry a VALUE: what is so, behind the name of the state. State a
verb sets (a damping, a colour) is a stored value set through the funnel, so
the record keeps the verb and a replay sets it again; state that moves without
one (the Causal rows) is bound and read on demand. The STATE hash
(`Entity::getHash`) is the identity and every value under it, as one number:
what a resume, a reflection and a signature compare. The Persistence tag
(DatabaseProvider) keeps a scene as its compacted script plus its values, and
`etcs --resume` brings it back and checks it by that number.
`bin/Run_HashTesterLoader`, `Run_ProvenanceTesterLoader`,
`Run_CausalTesterLoader` and `Run_SolidTesterLoader` (fields, solids, planes)
are the proofs.

TODO:
- Identity system (over the state hash). Binary signatures are built
  (`core/Trust.h`, `Run_ModuleSignatureTesterLoader`), and so is loader-key
  registration through ACE identities, with accounts of them
  (`CryptProvider::Registrar`, served at `/pki` by `scripts/site_pki.etcs`);
  still to come: the ACE root's key (the ceremony
  and its place are built: `root_ceremony.etcs`, `ace identity`), entitlement.
- Every module's verb-set state on the value surface. Scene3D is done; the
  other Set* verbs (Paint, Render's 2D types, Network, Chess, Layout, Window)
  still keep some state in members that a resume does not see.

Example scripts/graphical_script.etcs (its comments left out):
```
#!/usr/bin/env etcs
#IMPORT ACE_ROOT/modules

spawn WindowProvider::Window main
detach WindowProvider/scripts/window_events.etcs window=main
main.Run(600, 600, 'GraphicalLoader Test GUI') 
main.Delete()
```

Where modules/WindowProvider/scripts/window_events.etcs:
```
#!/usr/bin/env etcs
#IMPORT ACE_ROOT/modules

requires window [Window]

detach window_pointer.etcs window=window

window.ProduceEvents() -> window.ConsumeEvents()
window.Close()
```

You can use 'ace script print xxx.etcs' to get an expanded script printed like:
```
#!/usr/bin/env etcs
#IMPORT ACE_ROOT/modules

spawn WindowProvider::Window main
detach WindowProvider/scripts/window_events.etcs window=main
{
	#!/usr/bin/env etcs
	#IMPORT ACE_ROOT/modules

	requires window [Window]

	detach window_pointer.etcs window=window
	{
		#!/usr/bin/env etcs
		#IMPORT ACE_ROOT/modules

		requires window [Window]

		window.ProducePointer() -> window.ConsumePointer()
	}

	window.ProduceEvents() -> window.ConsumeEvents()
	window.Close()
}
main.Run(600, 600, 'GraphicalLoader Test GUI') 
main.Delete()
```

Notice how the above script uses the detached window_events.etcs script targeting the same main window to create a stream, from the event producing pump to the window's own event consuming buffer, which others can subscribe to for an event stream. Keys and pointer are separate rings and separate streams, and a stream edge blocks the thread that states it, so the pointer half is detached onto its own thread (window_pointer.etcs). The instance in WindowProvider is currently implemented via GLFW, the first detached script is the first thread of the loader so it's a valid event pump - for programs that are windowed and want input you must detach window_events.etcs first so that the input pump captures the first thread, this is an OS requirement... will not be a limitation within future ETCS kernel. Useful place to learn about the thread affinity ordering though, in case it matters to you.

The best way to think about the ETCS scripting language is as a schema for the structure of your control threads. The actual work occurs within the work functions (hence the name), ETCS scripts are called on state transitions via work functions to trigger control flow changes in the event graph. Scripts are not general programs: they declare how work functions attach to entities and how control moves on the event graph—bindings, ordering, and streaming links such as Produce -> Consume.
ETCS scripts are a non-Turing-complete description of the nameable environment under the modules currently loadable on the substrate. They are not primarily meant to be written by hand as large control-flow programs. They are meant to be assembled by naming fragments, including fragments auto-generated in bulk by causal exhaustion on the ACE build server (Target — see the whitepaper). Human authorship sits mainly at the construction layer: which pieces to attach, under which names. Where to call them, how to order the execution of scripts. Boundaries are explicit (export horizon, MirrorBuffer, one content channel). The exhaustive resolver that generates the full fragment set is work in progress.

Example: window.ProduceEvents() → window.ConsumeEvents() is not a loop in the script; it is a standing control-thread edge between two work functions.

### Comparison to existing systems

| Aspect | ETCS | Classic ECS (EnTT, flecs, etc.) | Actor systems (Akka, Orleans) | Capability systems (Capsicum, seL4, E) | Plugin systems (COM, XPCOM, LLVM plugins) |
| --- | --- | --- | --- | --- | --- |
| Type identity | Compile-time ontology + TAG/MASK | Component type IDs | Actor type / behavior | Capability references | IID / versioned interfaces |
| Capability model | Structural (header presence) | Usually none or external | Message interface | Explicit unforgeable tokens | Interface contracts + versioning |
| Cross-boundary | Unified MirrorBuffer (LMAX/pipe/socket) | Rarely first-class | Mailboxes / remote actors | Explicit IPC / capability transfer | Marshalling layers |
| Causal / ordering | Tag-closure masks + streams + planned causal exhaustion | Systems run in declared order | Mailbox semantics | Rarely central | Rarely central |
| Script surface | Non-Turing-complete `.etcs` causal traces | Data-oriented queries | Message patterns / supervision | N/A | Often none |
| Determinism focus | RID sequences, replay of traces | Optional | Varies | Strong in some systems | Generally weak |
| Scale | OS/VM-like substrate + certification | Game / data-oriented runtime | Distributed concurrency | Security isolation | Extensibility / binary integration |

Replaces:
- Containers/Docker with capability-typed modules
- Kubernetes with causal trace orchestration
- REST/gRPC with MirrorBuffer streams over the ontology
- React/Vue with declarative scene graphs (the 3D scripts are essentially immediate-mode UI with persistence: a scene saved and resumed as it was)

Via one compile time artifact.

Copyright (C) 2026 Sibte Kazmi

This library is free software; you can redistribute it and/or
modify it under the terms of the GNU Lesser General Public
License as published by the Free Software Foundation.

This library is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
Lesser General Public License for more details.

https://www.gnu.org/licenses/lgpl-3.0.html#license-text
You should have received a copy of the GNU Lesser General Public
License along with this library; if not, write to the Free Software
Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
