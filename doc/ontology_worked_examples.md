# The ontology, by worked example

Each entry is a piece of history that used to be told in a comment in `ontology/` or `ontology.h`. The header now says only what the family is and the reason that still holds. The entry here keeps what the comment said about where a family came from or what was measured, in its own words.

The first part is the families that were folded into another one. It is the list to read when a type written against an older surface names a family or a verb that is no longer here. The second part is the chases.

## Families that were folded

### Record is a frame
- **Where:** `ontology/Causal.h`, the frame paragraph; `ontology.h` above `EnvironmentalBase.h`
- **The ontology now:** a record's head is `FrameHead` plus `FrameChain`, and appending to it is a crossing. No line is kept.
- **What it was:** "A separate family once held Append / Head / Line: 'what happened, in the order it happened, as one authority decided it', numbered lines chained by hash, where 'two copies that report the same head hold the same history'. That is a frame." The witness's skin decides the order "as the one authority did".

### Switchable is Gate with no config
- **Where:** `ontology/Gate.h`; `ontology.h` above `GateBase.h`
- **The ontology now:** on is `Open("")`, off is `Close`, and which is `IsOpen`.
- **What it was:** "A separate family once held Start / Stop / IsStarted, 'anything that can be turned on, turned off, and asked which it currently is'." Start is Open(""), Stop is Close, IsStarted is IsOpen. "Two families with one causal shape meant a leaf could be 'started' and 'closed' at once, and nothing crossing it could tell which answer counted. A leaf that claimed it now claims Gate and answers the same three verbs here."

### Filter is Gate's Accepts
- **Where:** `ontology/Gate.h`
- **The ontology now:** `Accepts` is the skin judging one crossing, and it returns a key.
- **What it was:** "A separate family once held Accepts, described as 'the predicate on a crossing' that 'a gate evaluates'."

### Deletable is Lifecycle's Delete
- **Where:** `ontology/Lifecycle.h`; `LifecycleBase::Delete` and `DeleteConcrete` in `ontology/LifecycleBase.h`; `ontology.h` above `LifecycleBase.h`
- **The ontology now:** Lifecycle holds Delete, the request, and Release, the notification.
- **What it was:** "A separate family once held Delete alone, kept apart on the grounds that the two are different questions." Delete is "DeletableBase::Delete, moved here unchanged but for the refusal". `DeleteConcrete` is virtual "so a leaf written against the old family (`override`) still fits". The comment compared the pair to "the same request / destination pair Halt and Stop are on a thread's skin -- and those were never two families"; that family is gone too (see Threaded in `etcs_ontology_constraint_sets.md`).

### Database is a type claiming Foreign and Gate
- **Where:** `ontology/Foreign.h`; `ontology.h` above `DeviceBase.h`
- **The ontology now:** a connection is the type's skin, a statement is an Exchange, and Speaks is its language.
- **What it was:** "A separate family once held CreateConnection, CloseConnection, ExecuteRaw, InitializeSchema and a bound-statement surface (Prepare/Bind/Step/Column/Finalize)."

### Thread
- **Where:** `ontology.h`, between `ObservableBase.h` and `EphemeralBase.h`
- **The ontology now:** no family. A type that runs scripts claims Gate.
- **What it was:** "The Thread family is gone: a control thread is a script's execution, and its signals, its detached members and its closure are core's (core/SignalContext.h, core/CommandExecutor.h). What a type that runs scripts still says of itself is a skin that closes one way: Gate."

### Parser
- **Where:** `ontology.h`, between `EphemeralBase.h` and `WrapperBase.h`
- **The ontology now:** no family. A parse state that goes back to its first state is Ephemeral.
- **What it was:** "The Parser family is gone: it held one verb nothing reached by family, and what it refined is still here."

### Device's DeviceReady and DeviceKey
- **Where:** `ontology/Device.h`
- **The ontology now:** a device not yet backed is a skin not yet open, and the device's RID is the key.
- **What it was:** DeviceReady was "zero until the backing device exists, so declared and usable are never the same answer"; "IsOpen is the old answer". DeviceKey was "the value anything living on this device answers with too: equality is what says the thing is somewhere this entity can already reach".

### Private's Holds and Wipe
- **Where:** `ontology/Private.h`, `ontology/PrivateBase.h`
- **The ontology now:** `IsActive` and `Reset`, both Ephemeral's.
- **What it was:** IsActive "was Holds" and Reset "was Wipe".

### The stand-in
- **Where:** `ontology/KinshipBase.h`
- **The ontology now:** held once for every degree of kinship.
- **What it was:** "moved here from ForeignBase".

## Chases

### Observed and ObserverRids are not declared on the family
- **Where:** `Observable_` in `ontology/Observable.h`
- **The ontology now:** both live on `ObservableBase`.
- **What was chased:** "They were briefly declared here, which made the tool flag this family as not proving its lineage, and it was right to: a pure virtual no leaf implements is a lineage claim with nothing behind it."

### One call marks every holder above
- **Where:** `etcs_mark_observed` in `ontology/Observable.h`
- **The ontology now:** it marks the nearest Observable at or above `from`, and `MarkObserved` carries it on.
- **What was chased:** it "replaces a hand-written walk to the root that marked every holder of a merged copy it passed. It does not need to ... The old walk was that recursion written out by hand."

### An edge is a bit
- **Where:** the edge registry in `ontology/ObservableBase.h`
- **The ontology now:** "a change is news to every edge except the one that caused it" is one shift and one OR.
- **What was chased:** "the vector this replaces had to compare every entry's RID."

### The hops are one loop
- **Where:** `ObservableBase::MarkObserved` in `ontology/ObservableBase.h`
- **The ontology now:** the walk stays in the entity that changed.
- **What was chased:** "a chain of N Observable ancestors was N nested calls, and a tree is as deep as somebody made it."

### A sequence of writes is one change
- **Where:** `ObservableBase::BeginBatch` and `EndBatch` in `ontology/ObservableBase.h`; `etcs_observed_batch` in `ontology/Observable.h`
- **The ontology now:** one mark upward for a batched sequence.
- **What was chased:** "Measured, before this existed: one body rebuilding its subtree marked the body above it 23,746 times during one input gesture of 40 points -- one mark per write -- and that parent, correctly believing a descendant had changed, rebuilt its whole tree on every pull." A target that never claimed Observable is not batched, "which is the behaviour that existed before batching did".

### A value change stays at the body
- **Where:** `CausalBase::valueChanged` in `ontology/CausalBase.h`
- **The ontology now:** a write to rows, clock or records marks the body's own observer edges and climbs nowhere.
- **What was chased:** it "was Entity::markStateChange, which climbed to every Observable ancestor on every impulse and crossing -- every value change pushed up the state surface."

### Two spellings of the fixed-point multiply and divide
- **Where:** `fixed_detail` in `ontology/Fixed.h`
- **The ontology now:** `__int128` where the machine has it, 64-bit halves on WASM.
- **What was chased:** "Measured in the browser, the same scene for 200,000 ticks with each spelling built in: 90 ms with __int128, 47 ms in halves, the same hash from both."

### Row 3 of the order vector
- **Where:** `ontology/OrderVector.h`
- **The ontology now:** a unit quaternion in all four slots.
- **What was chased:** "Axis-angle was the reading; a unit quaternion is the representation."

### Mat's element is a parameter
- **Where:** `Mat` in `ontology/Mat.h`
- **The ontology now:** the float semiring is the default element.
- **What was chased:** "every Mat<R, C> that existed before this parameter is still exactly what it was, bit for bit. The data channel is the case that needed it."

### Two ways to die
- **Where:** `ontology/Lifecycle.h`
- **The ontology now:** Release runs exactly once, whichever path gets there first.
- **What was chased:** "until now only the first one ran any of the type's own letting-go. So a surface reclaimed by a closure kept a compose root bound, an input consumer kept a reference to an entity that no longer existed, and a frame edge kept walking a tree being torn down underneath it." And in the base: a double release "is exactly the failure this family was added to prevent".

### Established was a bool beside the flags
- **Where:** `Establish` and `Established` in `ontology/LifecycleBase.h`
- **The ontology now:** Establish raises the flag "established", and Established reads it.
- **What was chased:** the family's bit was "separate and not atomic", in no hash and seen by no observer. So 22 types raised a flag "active" by hand to say the same, while others only set the bit.
