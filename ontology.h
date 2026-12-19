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
// Lifecycle holds both ends of a body's death: Delete, a request from outside
// (what the Deletable family once held alone), and Release, the notification
// from the runtime that runs exactly once whichever way the entity dies. See
// ontology/Lifecycle.h.
#include "ontology/LifecycleBase.h"
// Threaded claims IWireThread, the wire core/InterfaceWire.h declared and left
// unclaimed. Beside Lifecycle because they are used together: retiring an
// entity asks its bodies to stop before it tells the type to let go.
#include "ontology/ThreadedBase.h"
// Observable is the general observer/dirty structure. See ontology/Observable.h.
#include "ontology/ObservableBase.h"
// Thread refines Threaded: an entity that IS a control thread, owning signal
// authority and a closure, rather than one that merely has a body to stop.
#include "ontology/ThreadBase.h"
#include "ontology/EphemeralBase.h"
#include "ontology/ParserBase.h"
#include "ontology/WrapperBase.h"
// Gate is the skin. It also holds what the Switchable family (Start/Stop/
// IsStarted = Open/Close/IsOpen) and the Filter family (Accepts, the skin's
// judgement of one crossing) once held apart. See ontology/Gate.h.
#include "ontology/GateBase.h"

// (The Database family is gone: a database is a type claiming Foreign and
// Gate. See ontology/Foreign.h.)
// A Device is a body with a skin other things' views can be projected through.
#include "ontology/DeviceBase.h"

// The causal lineage. Orderable and Causal are the two roots View refines;
// Drawable and Agent both refine View and are exclusive by the
// final-overrider rule (an agent owns a Drawable body as a child, it is not
// composed of one). Each header includes what it refines anyway, so this
// list is for visibility (see the ALERT above), not for ordering.
#include "ontology/OrderableBase.h"
#include "ontology/CausalBase.h"
#include "ontology/ViewBase.h"
#include "ontology/DrawableBase.h"
#include "ontology/AgentBase.h"

// The replay side: the state a runtime replays its identity from. (What the
// Record family held -- an append-only, chained line -- is a Causal frame now:
// a witness's history of a body. See ontology/Causal.h.)
#include "ontology/EnvironmentalBase.h"

// Edges: out of the runtime (Remote), material kept and wiped (Private), and
// the relations between entities (Relational, Symmetric, Foreign).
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
