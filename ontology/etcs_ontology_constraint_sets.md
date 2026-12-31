# ETCS Ontology: Constraint Sets, Families, and Incidental Exclusivity

*A description of the structural principles underlying `ontology.h`'s `xxx.h` /
`xxxBase.h` convention — as design intent, not as a record of what is
currently mechanically enforced in code.*

## 0. Rules that hold before anything else

- **No time in core or the ontology.** No clock is causal structure: an
  entity's time is the count of its crossings. The one place a clock is read
  is the OS boundary (an I/O deadline the kernel asks for), and it never
  feeds a tag, a hash or an ordering.
- **No polling.** A waiter blocks on the thing it waits for and is woken by
  the crossing that changes it. A loop that sleeps and re-checks is a clock
  in disguise.
- **No timeouts.** A body that does not answer is ended by a signal it is
  given, never by a deadline that decides for it.
- **No module names in ontology comments.** An ontology header describes a
  shape; naming a module that happens to use it ties the shape to one
  provider's story and goes stale with it.
- **No ontology change without the author's read.** A family is a claim about
  what things are; it changes only when he has read the change.

---

## 1. The two-file convention as a constraint declaration

Per `shape.txt`:

```
xxx.h     = definition of an interface
xxxBase.h = definition of a concrete type (leaf CRTP)
```

An `xxx.h` interface (e.g. `Gate_`, `Observable_`, `Ephemeral_`) declares
a set of pure virtual methods. An `xxxBase.h` CRTP template (e.g.
`ObservableBase<Derived>`, `EphemeralBase<Derived>`) is a proxy layer: it
declares the corresponding `*Concrete` methods a leaf type must implement, and
dispatches the interface's virtual calls to them via `static_cast<Derived*>`.

This is not merely a code-organization pattern. Each `xxx.h` interface is a
**constraint** — a named requirement that a type must satisfy a specific set
of behaviors to legitimately claim that identity. The `Base` template is the
mechanism by which a concrete leaf *proves* it satisfies that constraint, at
compile time, via the CRTP dispatch.

Every type in the ontology, at its root, virtually inherits `ETCS::Entity`.
This universal shared root is what makes combining constraints from
*different* families safe: because the inheritance is virtual, every path
back to `Entity` collapses into a single shared subobject, regardless of how
many families a leaf type draws from.

---

## 2. Families as constraint sets, and structural exclusivity

An inheritance lineage in the ontology —`Entity → X → {Y, Z}`, for
example — defines a **family**. Membership in a family is *cumulative* down
the lineage and *exclusive* across siblings at the same branch point:

- **Cumulative**: if `Y` inherits from `X` and adds further virtual methods,
  `Y`'s constraint set is the union of `X`'s methods and `Y`'s own additions.
  `Y`'s `Base<Derived>` CRTP proxy must therefore satisfy the *entire*
  accumulated set walking back to `Entity`, not merely the increment `Y`
  itself introduces. Refinement adds obligation; it never subtracts it.

- **Exclusive across siblings**: `Y` and `Z`, both descending from the same
  `X`, are two different specializations of the *same* constraint. A leaf
  cannot legitimately claim to be both — not because of a C++ diamond
  problem (virtual inheritance from the shared `Entity` root already
  prevents that class of issue), but because holding both simultaneously
  would be an incoherent claim about what the entity *is*. This is a
  semantic rule about family membership, not merely a technical one about
  ambiguous method resolution.

### Where a lineage is declared — two spellings, one meaning

A refinement can be stated in either of two places, and both are load-bearing:

```
class LocalDatabase_ : public Database_          on the INTERFACE
DrawableBase : public ViewBase<Derived>          on the BASE
```

The second is not a shorthand for the first; for most of the ontology it is
the only spelling available. `ETCS_SUPERTYPE_BASE` inherits its interface
**non-virtually**, so an interface that also inherited its parent interface
would be reached twice — once through the interface, once through the composed
Base — and every inherited call would be ambiguous. The rule the ontology
settled on is therefore:

> an interface declares only its own **increment**,
> a Base carries the **lineage**.

`Database` can use the interface spelling because it has no `DatabaseBase.h`
at all — nothing composes it, so nothing reaches it twice. Every family that
*does* have a Base uses the second spelling. A lineage `X → Y → {Z, W}` is
declared this way, and a reader (or a tool) that inspects only interface
inheritance sees four unrelated families sitting flat beside each other.

That second spelling is also where the **exclusivity** lives, and where it is
mechanically enforced. Because `ZBase` and `WBase` both compose `YBase`
non-virtually, a leaf inheriting both acquires two `Y_` subobjects and every
call through them is ambiguous — the
incoherent claim is a compile error rather than something a reviewer has to
catch. `ace ontology` reads both spellings and prints the resulting forest,
with the exclusive sets named and every module's leaves audited against them.

Using bracket notation for illustration: given families rooted at `X`, `A`,
`C`, and `D` respectively, a leaf type may draw **at most one member from
each family**:

```
[X, Y, Z]   [A, B]   [C]   [D]
```

A valid leaf might compose one pick from each bracket — e.g. `Y + B + C + D`
— but never two picks from the same bracket (`Y + Z` is invalid).

---

### A lineage that was not one: `Threaded → Thread`, and neither was a family

The concurrency axis was once written as a lineage, and it is kept here as
the worked example of a family that turned out to be no claim at all.

`Threaded` was *"I own a body that runs and can be asked to stop"* — Shape,
Halt, Halted, Stop, Stopped, and no more. Its own header drew the boundary
explicitly:

> No priority, no affinity — those are policy, and policy belongs to whatever
> schedules.

`Thread` was written as whatever schedules: *"I AM a control thread"*, an
actor holding its own signal authority, carrying a closure of bound inputs,
able to detach children. Each of those three was already held by core before
the family existed, and was not a statement about a type:

- **Signal authority** is a `SignalContext`: a level of flags and a link to
  its parent. A raise is a store into a flag, and it reaches a running body
  because every call is handed a context whose chain walks up to that flag.
- **A detached child** is a row of the executor's registry with its own
  context, parented to the closure it was detached inside, and its own Root
  for as long as it runs.
- **"A body is running"** is the scope every stream call registers on its
  entity for the length of the call, shown as a flag on the state surface.

So the family restated core, and where it restated it differently the two
disagreed: a member whose signals were the family's could only be told to
stop through the family, by a crossing that could be refused. A control
thread described in a script is the executor's; what a type that runs scripts
still says of itself is the one thing left over, a skin that closes one way,
and that is `Gate`.

The test this leaves for any proposed family: **does it say something of the
type that core does not already hold for every type?** A family that only
routes to a core mechanism is a second name for it.

`Parser` went by the same test. It held one verb, `Parse`, that nothing
reached by family, over a lineage (`Ephemeral`) that already said what a
parse state is: something that can be put back to where it began.

`Threaded` went by it too. A body that runs is a stream function, and the
third bullet above already holds everything the family said of it: the
scope's flag is the request to stop, the context the body was handed is what
it polls, and the scope leaving its entity is the body saying it has gone.

---

## 3. Orthogonal composition via fold-in at the `Base` layer

Distinct from sibling exclusivity within one family is **deliberate
composition across independent families**. When a leaf's `Base<Derived>`
template inherits from more than one family's `Base`, that is a single,
coherent choice: "one pick from the domain-role family, bundled with one pick
from the lifecycle family." This is not exclusivity being violated — it's
exclusivity being correctly scoped.

Note the tension with the previous section: composition at the `Base` layer is
how refinement is declared **and** how orthogonal axes are folded in, so the
spelling alone does not distinguish them. What distinguishes them is whether
the composing family's own header claims the relationship as an *is-a*.
`Device.h` does — a device is a causal body with a skin — and a
family whose Base composes two parents with that claim made in its header
refines both. A family may therefore refine more than one parent; `ace
ontology` renders it under the first and cross-references it under the rest.

A leaf-level fold-in of two unrelated axes is a different act from a
family-level refinement even though both are written `public XBase<Derived>`,
and the difference is in the interface header's own claim, not in the syntax.
Exclusivity applies *within* a family (siblings), never *across* independent
families (orthogonal axes). Folding two orthogonal families together at the
`Base` declaration is the intended mechanism for building a leaf's full,
specific constraint set from multiple independent axes at once.

---

## 4. Incidental exclusivity: constraint sets discovered, not designed

Families as described above are **structural** — the exclusivity exists
because of an explicit, authored ancestor relationship in the type hierarchy,
fixed before any leaf type is ever written.

A second, different kind of exclusivity can arise **nominally**, purely by
accident of naming, between families that share no ancestor and were never
considered relative to one another:

- Suppose family `C` and family `D` are entirely unrelated — no common
  ancestor, no intentional relationship.
- Suppose both happen to declare a method with the same name and signature
  (e.g. both declare `Reset()`), each for its own, conceptually distinct
  reason — `C`'s `Reset()` might describe resetting a data-flow position,
  `D`'s might describe resetting persistent state. The two meanings are
  genuinely different; the shared word is coincidence, not evidence of a
  shared constraint.
- The moment a leaf attempts to fold **both** `CBase<Derived>` and
  `DBase<Derived>` into its own `Base` declaration, an unqualified call to
  `Reset()` becomes **ambiguous** — a hard compile error.

This is the critical distinction from ordinary sibling exclusivity: `C` and
`D` were *not* exclusive as families in the abstract. They only became
mutually exclusive **at the specific moment someone tried to combine them**,
and only because of an incidental name collision neither family's author
necessarily anticipated. In effect, the type system discovers a previously
unconsidered relationship between two axes of the ontology, purely as a side
effect of vocabulary overlap:

```
[X, Y, Z]   [A, B]   [C, D]   ← C and D were never designed as a pair;
                                 the pairing is discovered lazily, only
                                 when someone actually tries C + D together
```

This is meaningfully different from a true structural family:

- It is **pairwise and incidental**, not partition-wide. `C` may combine
  freely with some unrelated family `E`; `D` may also combine freely with
  `E`. Only `C + D` specifically collides. If a third family `F` later also
  happens to declare `Reset()`, there is no guarantee `C`, `D`, and `F` form
  one coherent triple-exclusive group — the actual conflicts among them are
  whatever pairs have genuinely been attempted, not a designed set.
- It is **discovered lazily**, one attempted combination at a time. Whether
  `C` collides with some distant, as-yet-uncombined family is unknown until
  someone actually tries to fold both into the same leaf.
- It is **escapable**, unlike true sibling exclusivity, via explicit
  disambiguation (see §5) — it defaults to a compile error, not a permanent
  prohibition.

### Naming as a constraint-authoring act

Because incidental exclusivity is triggered purely by name (and signature)
overlap, the choice of method names across independent families is not
cosmetic. Reusing a common word (`Reset`, `Close`, `Init`) across two
unrelated interfaces implicitly opts those two families into "must reconcile
if a leaf ever tries to combine them." Deliberately varying the name
(`Reset` vs. `ResetFlow` vs. `Rewind`) is how an author keeps two axes freely
and silently combinable forever. This makes the ontology's vocabulary itself
part of its constraint surface — a fact worth documenting alongside the
`xxx.h` / `xxxBase.h` convention, since it is not visible from reading either
family's interface in isolation.

---

## 5. Resolving a genuine collision: disambiguation, not defaults

When two orthogonal families collide on a name, the compiler forces a choice
at the point of combination — it will not silently pick one family's
implementation over the other's, nor will it silently let one leaf method
satisfy both unrelated pure virtual slots, *unless* the leaf author
explicitly writes one function that does so. This is itself a property of
the ontology worth naming directly: **the moment of disambiguation is
mandatory, and doing that disambiguation explicitly and correctly is an
exclusive property of this design** — the model does not merely tolerate the
collision, it requires the author to resolve it, on the spot, before the
type can exist at all.

There are two legitimate resolutions:

1. **Explicit merge.** If both constraints are genuinely meant to hold
   simultaneously for this leaf, the author writes a single combining
   function that calls each family's original implementation by qualified
   name and combines their results under an explicit, authored policy (e.g.
   "both must succeed," "either succeeding is sufficient," "run both in
   order, report the second's result"). This keeps each family's own
   `*Concrete` method distinctly named and uncontaminated — the collision
   and its resolution live entirely at the one point where two public names
   coincide, not smeared across the leaf's internals.

2. **Composition instead of inheritance.** If the two constraints are not
   actually meant to co-exist on one entity — if combining them would in
   truth produce a conflated, "mutated" type rather than a coherent one —
   the correct fix is to **not** inherit both families onto the same leaf at
   all. Instead, the leaf holds a reference (RID) to a separate entity of
   the other family, spawned via `addTag<OtherType>()`, and delegates to it
   externally through the ordinary entity-call surface. The ontology's
   answer to "these two things don't actually belong on the same object" is
   composition via addressable reference, not a forced merge.

Which of these two paths is correct is a judgment call for the leaf's
author, made explicit by the compiler error rather than silently defaulted
by the language.

---

## 6. Summary of the constraint model

| Relationship | Discovered when | Exclusivity source | Escape hatch |
|---|---|---|---|
| Lineage (`X → Y`) | Authored, up front | N/A — cumulative, not exclusive | N/A |
| Siblings (`Y`, `Z` under `X`) | Authored, up front | Same constraint, different specialization | None — genuinely exclusive |
| Orthogonal families (`Ephemeral_` + `Observable_`) | Authored, at fold-in | N/A — independent axes | N/A — always combinable |
| Incidental name collision (`C`, `D`) | Lazily, at first attempted combination | Coincidental name/signature overlap | Explicit merge, or composition via `addTag` |

The overall effect is an ontology whose full constraint surface is not
entirely legible from any single interface file in isolation: two families
with no authored relationship can become mutually exclusive purely because
their independently-chosen vocabularies happened to overlap, and that fact
only becomes visible — and must be resolved — at the moment someone actually
attempts to combine them.

---

## 7. The causal invariants, each with its check

What the causal families (`Causal`, `Gate`, `OrderVector`, `Fixed`) promise, stated
once here so a header can point to it. Each line names what checks it; a
promise without a check is a comment, and comments drift.

1. **The ledger is exact.** Every crossing moves energy from one side to the
   other and the two sides change by the same amount, to the bit.
   *Check:* `OrderVectorTesterLoader` sums E across both sides before and
   after every Emit, CrossOut, CommitShare and Absorb in a fuzzed sequence.
2. **The arrow.** Σ|K| never rises except by work done from outside
   (`Impulse`). Dissipate, CrossOut and Keep lower it, Emit and Advance hold
   it.
   *Check:* the same fuzz, |K| before and after every operation but Impulse.
3. **The rows hold.** E ≥ 0, reach ≥ 0, |O| ≤ 1, row 3 a unit quaternion,
   within the slack of the arithmetic.
   *Check:* `OrderVector::Holds()` after every fuzzed operation.
4. **A body's clock counts its crossings.** An entity's time is how many
   times it has crossed, and nothing else; one with nothing left to shed has
   no time to keep.
   *Check:* each crossing a body emits adds one to its clock and one to the
   head of its frame of the receiver, and the receiver's clock does not move.
5. **Crossings only between adjacent entities.** Nothing crosses to an entity
   it is not adjacent to; reach is gained by adjacency, never by address.
   Nothing is adjacent to itself but an `Agent` (9).
   *Check:* a crossing to a non-adjacent entity is refused, and the tester
   asserts the refusal.
6. **The arrow is at the gate.** A boundary is a `Gate` claimed on the type
   it encloses. A crossing passes every skin that encloses one side and not
   the other; with no Gate there is no boundary and nothing is adjacent, and
   a closed Gate refuses before anything leaves. Rows alone are reversible;
   only a passed gate ticks a clock or adds to an account. The one crossing
   with no gate in it is an `Agent`'s with itself, where the tick is the
   boundary (9).
   *Check:* with a skin closed, a crossing returns false and both sides' rows,
   ticks, frame heads and chains are unchanged; reopened, the same crossing
   lands.
7. **The account is kept, the line is not.** A frame and a witness are each a
   head, how many crossings, and a chain over their lines in order. A run's
   lines are what its start script says again when it is replayed, so the
   same crossings give the same heads and chains, and a replay is checked by
   them. Whoever keeps an account pays for each line in motion, one raw unit a
   bit (Landauer's limit, at the least a row can say): 192 for the head, the
   chain and the digest it writes over, 64 for each RID the first line names,
   and 64 for the emitter's clock. A crossing that one of its accounts cannot
   be paid for is refused whole.
   *Check:* the trait tester gives the same two crossings to two pairs of one
   type and finds the same heads and chains on both sides, and gives a third
   pair the same lines in the other order and finds another chain.
8. **What matters causally is what an environment witnessed.** An environment
   is the boundary of a type's surface, the edge of the causal structure that
   type can read; it is not a thing around everything. A crossing between two
   members has three accounts, the emitter's frame, the receiver's frame and
   their environment's witness of the pair, and a replay is checked against
   what was witnessed. What a body does that crosses no witnessed edge is
   outside the account by design. The witness is the environment's own value,
   so whoever watches the environment is told of it, as whoever watches either
   side is told of the crossing, by the RID that caused it.
   *Check:* after the first crossing between two members of one container,
   both frames and the container's witness hold the same head and chain; a
   crossing the container is itself a party to adds nothing to its witness.
   In a container at rest no two members cross, and nothing moves; with motion
   it pays for its witness, and E is the same for all three together. A
   watcher of each of the three hears of the crossing, and the emitter's own
   edges on the others do not, since it is the cause.
9. **An Agent crosses with itself, one tick apart.** The two sides are the
   agent now and the agent one tick back, so they are never one moment and
   neither waits for the other. The words cross, and the agent pays for their
   bits as it pays for the tick and the line in its frame (7), so motion turns
   to its own heat, and with less motion than that the thought is refused. It
   takes one tick and adds one line to the agent's frame of itself. The heat can be read
   from outside, so the environment witnesses the thought, as the pair of the
   agent with itself. A thought about another is one of these, and
   does not touch the other. The frame's chain holds the chain before it, so
   each level of a thought about a thought is further back, and the depth ends
   at the first. Every other Causal thing refuses itself.
   *Check:* the trait tester has an Agent think, cross with itself and model
   another, and finds one tick and one line for each, E as it was and |K|
   lower, by more for a longer thought, and the other as it was; in an
   environment, the witness holds the same head and chain as the self frame and
   whoever watches the agent or the environment is told, and in one at rest the
   thought is refused; an agent with one raw unit less than the price is
   refused and with that unit it thinks, once; the same thoughts give two agents the same
   head, chain and rows, another order another chain; a plain Causal body
   refuses itself and nothing moves.

---

## 8. Replay across type changes (`Environmental`)

The value surface (positions, rows) is not in the state hash: `getHash` is
over state, and the state is what a thing is. A `Record` (§9) holds the values,
keyed by (local RID, value name), so a replay can start from them.

- A type whose tag hash moved between the capture and the replay runs its
  `MigrateTo` chain: `old=new` lines that re-key **value names only**. The
  re-key is logged when it happens; the Record that is kept stays as it was.
- **Renaming a type is a destructive operation.** RIDs and tag-types both
  derive from the name, so a renamed type is a new type; `MigrateTo` does not
  carry it, and nothing pretends to.
- A start script whose hash differs from the capture's is reported before
  anything is restored: replaying onto a different start is intercepting the
  replay.
- **What enters is kept by who takes it.** Input from outside the runtime is
  said by no script. It has one way in (`Enter`), which hands it to the type
  and keeps it whole as one step; a type never takes an input that was not
  kept, and a shut skin takes none.
- **Part of an input can lie beside it.** A type can keep an input with that
  part's hash in its place and the part loose (`KeepConcrete`), so that a later
  input can let go of it (`LetGo`). The chain is over what is kept and is the
  same either way. The type also takes the input without the part, and its data
  hash does not depend on the part being there.
- **Large bytes lie beside an input by name.** `Enter` takes them with it
  (`Content`), and what is kept says their hash and the type that stores them,
  never a path. A replay finds them wherever that type has them open now. A
  Record names its large values the same way. Bytes that no open store has end
  the resume, by their name.
- **Equal bytes are one body.** The tree's order holds a body once for all that
  name its hash, and lets go of it with the last. Equal means the same SHA-256,
  not the same chain, state or data hash.
- **A call from outside is an input.** A guest's, or a typed line's, into a tree
  that keeps what enters is made in its place among the inputs and kept with its
  action, unless it entered something: then that is the input. A replay makes it
  again. The Delete of the tree itself is none, and what a script calls is none.
- **Nothing addressed to a `Private` is kept,** by an input or by a call: not to
  one, not below one, and not with one named in the argument.
- **The tree replays, not the entity.** The topmost `Environmental` gives each
  input its place and holds it, so a tree has one order, and an input outlives
  the member that took it. A replay makes the tree again from its start script
  and hands each input to the member that took it, in that order.
- **The tree is the frame a replay is in.** A RID counts a type's instances from
  the start of the runtime, whoever made them. The topmost `Environmental` counts
  from its own zero: itself, then each entity as it comes under it. That count,
  said the way a RID is, is the entity's local RID. What is kept, the chain and
  both hashes say a member by it, so what the outside of the tree makes changes
  none of them. A count is never given twice.
- **A resume stops at the first thing that is not what was kept:** an input, by
  the chain kept with it and before it is handed over; a Record's values, before
  one is put back; the state or the data hash at a Record. What was kept stays as
  it is, and what enters from then on is a run of its own.
- **An input that a store has not written yet holds the call that took it in.**
  A crash can still take such an input back, so the work function answers once
  the store has it, or says that it has not. A store stands on its tree from
  before anything can enter. A tree that nobody stores holds no call.
- `Private` and `Environmental` are never both claimed: one says its material
  reaches no record, the other is the record. It does not compile.
  *Check:* the trait tester reads each input back whole and in order, finds
  the same head and chain at a second entity given the same inputs and at one
  given them without what lay beside, a different chain when the order
  differs, a shut skin refusing, a parent and child's inputs in one order
  across the two, and a child at the same local RID in two trees. The Shell
  tester keeps a call from outside and the bytes beside an input, finds one body
  for equal ones, and finds nothing kept of a call that names a `Private`.

---

## 9. A tree's values, kept and put back (`Record`)

A `Record` is what an entity and everything under it holds, said as values. It
is on top of `Observable`: the same tree, walked in the same order, over the
data surface instead of the state surface.

1. **Two surfaces, two hashes.** `getHash` is over state: types, tags, flags,
   which children there are. `DataHash` is over the values behind them. That a
   thing has a time is state; the time is data.
2. **One list says the values.** A type names each value once
   (`ValuesConcrete`), and the one list is copied out, hashed, checked and
   written back. It holds what an input can change, and nothing the start
   script says again or that is made from the rest.
3. **Every child is in.** The walk reaches each child; a type never states its
   children's values. `Private` is left out and named nowhere. An `Ephemeral`
   that has not moved has nothing to state. Any other child that is not a
   `Record` is a gap, and so is an entity a member changes that is not in the
   tree (`Values::reaches`).
4. **Only a whole one stands in for inputs.** With a gap, its hashes check a
   replay for what they cover, and its values are not used.
5. **A restore is all or nothing, and values only.** It fits when the state
   hash the start script gives is the one it was taken over. Every value is
   looked for before the first is written.
6. **A Record can be dropped.** The start script and the inputs give the same
   tree without it, only later. A replay that passes the place it was taken at
   compares both hashes there.
7. **`Record` requires `Observable` and does not refine it.** `View` refines it
   already, and a second `ObservableBase` in one type does not compile (§2).
   `Private` and `Record` are never both claimed: it does not compile.

   *Check:* the trait tester takes a snapshot of each claimant, puts it back
   and to a second one of its kind, refuses one with a value missing or over
   another state with nothing changed, finds each child in it or named as a
   gap, and puts back the account of what entered and the rows.
