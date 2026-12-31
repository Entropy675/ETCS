#ifndef ONTOLOGY_H__
#define ONTOLOGY_H__


// Include all families available in this version of the ontology, and how they are loaded


#include "core/DynamicLoader.h"

// Not a family: the two-row spatial/energy primitive (Fixed rows; row 0's
// fourth slot is the RID). Causal states its rows in it, and any physical
// leaf of any family states its motion in it.
#include "ontology/OrderVector.h"

// !! ALERT, whenever you add a new Base, you must include it here for it to be visible to other types.
// If you do not, you will get an error: expected template-name before '<' token
//   10 |     public UnregisteredBase<UserInstance>
// Wherever your use of it is.

// standard ontology supertype bases:
// Lifecycle holds both ends of a body's death: Delete, a request from outside,
// and Release, the notification from the runtime that runs exactly once
// whichever way the entity dies. See ontology/Lifecycle.h.
#include "ontology/LifecycleBase.h"
// Observable is the one-bit relation: an edge between an observer and what it
// observes, and whether what crossed it last has expired. It refines Relational
// and View refines it. See ontology/Observable.h.
#include "ontology/ObservableBase.h"
#include "ontology/EphemeralBase.h"
#include "ontology/WrapperBase.h"
// Gate is the skin: its standing state (Open/Close/IsOpen) and its judgement
// of one crossing (Accepts). See ontology/Gate.h.
#include "ontology/GateBase.h"

// A Device is a body with a skin other things' views can be projected through.
#include "ontology/DeviceBase.h"

// The causal lineage. Observable, Orderable and Causal are the three roots
// View refines (a view is a projection: View.h);
// Drawable and Agent both refine View and are exclusive by the
// final-overrider rule (an agent owns a Drawable body as a child, it is not
// composed of one). Each header includes what it refines anyway, so this
// list is for visibility (see the ALERT above), not for ordering.
#include "ontology/OrderableBase.h"
#include "ontology/CausalBase.h"
#include "ontology/ViewBase.h"
#include "ontology/DrawableBase.h"
#include "ontology/AgentBase.h"

// The replay side: the state a runtime replays its identity from. An
// append-only, chained record is a Causal frame, a witness's history of a
// body: see ontology/Causal.h.
#include "ontology/EnvironmentalBase.h"

// The values of a tree, copied out and put back: what a replay can start from
// instead of the beginning. Requires Observable. See ontology/Record.h.
#include "ontology/RecordBase.h"
#include "ontology/RecordStream.h"

// Edges: out of the runtime (Remote), material kept and wiped (Private), and
// the relations between entities (Relational, Symmetric, Foreign). Relational
// is the root of three lines: Symmetric, Kinship, and Observable above.
// Kinship: a relation across the runtime's edge, by degree of familiarity --
// Remote (kin) and Foreign (a stranger). See ontology/Kinship.h.
#include "ontology/KinshipBase.h"
#include "ontology/RemoteBase.h"
#include "ontology/PrivateBase.h"
#include "ontology/RelationalBase.h"
#include "ontology/SymmetricBase.h"
#include "ontology/ForeignBase.h"

#define ONTOLOGY_H__VER_0 // maybe we will replace this with a hash of this file

#endif
