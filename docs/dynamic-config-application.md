# Configuration application and recovery contract

Status: contract with implemented local catalog and reconciliation sequencing;
local backend callbacks, stop claims and explicit startup cleanup are implemented.
Differing pending generations now recover through daemon startup when their
predecessor history is retained. The activated manager also applies newly learned
definitions live, including public definition commands on admitted full members.
Missing-history predecessor transfer remains unfinished. Mixed upgrades retain
INI authority and support wire 5–6; after every configured member supports wire 6
and advertises matching definitions, ordinary INI startup automatically initiates
durable locking. Explicit lock/drain/readiness proofs and majority agreement
precede JSON admission. Supported activated catalogs resume JSON authority through
the fenced startup path. Wire-6 bootstrap metadata alone does not enable edits.
See [the agreement core](dynamic-config-agreement.md) and
[implementation checklist](dynamic-config-plan.md).

## Resource identity and message admission

A resource name is its administrative identity. Its backend incarnation is the
pair `(name, birth_revision)` within the activated configuration history.
Bootstrap resources have birth revision zero. Creation and replacement of a
backend allocate the revision in which that incarnation first appears.
Deleting and recreating a name must allocate a new birth revision even when its
backend properties are identical. Changing a VIP address/interface, service
unit, or resource type is a backend replacement. Policy, priority, dependency,
group and hook edits preserve incarnation, subject to safe application below.

The committed dynamic snapshot must carry these identities, including during
full-snapshot catch-up. Inferring identity from just the old and new endpoint
definitions is insufficient: a node can miss deletion and recreation between
two identical definitions. The existing schema-1 shadow JSON has no incarnation
metadata. The implemented schema-2 library carries and validates these identities;
automatic activation assigns those identities to the unchanged frozen baseline;
generation-bound resource framing is implemented below.
The coordinator allocates identities; acceptors check them against the immediate
predecessor. Clients cannot supply or reuse birth revisions.

Resource array indices are local sorted-table offsets, not durable identities.
For active dynamic sessions, every resource message must be bound to the applied
configuration digest and incarnation through its generation envelope. This includes
lease requests/replies,
renewals, release, state sync, administrative controls and delayed worker results.
An index without a matching context cannot address a resource. Cancelling indexed
operations precedes remapping; queued frames retain their generation envelopes.
Wire-5 sessions may be used during legacy upgrade, but cannot vote or host under
dynamic authority. A reconnect must not downgrade the authority or feature gate.

Preserve runtime ownership/grants only for a matching incarnation and backend.
Configuration revision changes alone do not increment resource epochs. New
incarnations start without ownership or inherited grants, and old messages cannot
populate them. Dependencies are resolved again against the new sorted table.

## Implemented resource-generation framing

Wire 6 now reserves `RESOURCE_FRAME` (37), a format-1 envelope around resource
requests and replies, including lease/state-sync/move traffic and voting
heartbeats. The fixed 158-byte prefix carries inner type, both daemon instances,
applied revision, static membership digest and the complete applied value digest.
The value digest includes persisted incarnation metadata, so identical backend
properties after delete/recreate cannot reuse an old generation. The outer RPC
sequence is retained. Configuration readiness/agreement/checkpoint messages stay
outside this envelope and remain available between different resource generations.

Admission runs before resource dispatch, state import or RPC completion. It
requires negotiated wire 6, the admitted peer's instance, this daemon's instance,
a valid resource inner type and canonical digests. A socket may advance to a
higher generation of the same cluster membership identity; this resets resource
voting and synchronization until fresh matching-generation state arrives. Old generations
are ignored without rolling back observations. A malformed envelope, changed
membership or conflicting digest at the same revision closes the connection.
A well-formed generation mismatch drops resource traffic and clears peer
voting/recovery-sync eligibility while retaining configuration transport for
catch-up. Local remapping cancels old resource RPCs without discarding buffered
bytes or interrupting configuration RPCs; full TCP reconnects are unnecessary.
Unwrapped resource traffic cannot restore a
socket that has advertised a generation. An INI-authoritative receiver cannot
consume wrapped resource state. HELLO's voting-ready bit cannot enable a dynamic
peer; matching wrapped heartbeat/state traffic is required.

For explicitly installed dynamic authority, HELLO retains its released layout but
uses the frozen baseline's resource/group counts and fingerprints. Static identity,
roles, timing, source-address and secret checks remain in place. Peers with the
same baseline but different current resource definitions can therefore connect
for configuration synchronization. Legacy reload proofs cannot mutate dynamic
state, and wire-5 sessions are rejected under dynamic authority. Legacy INI
sessions otherwise retain their existing layouts and behavior.

`resource_generation.c` provides explicit install/admit entry points for the
future live reconciler adapter. Installation requires a durable pending/applied
snapshot and valid barrier, and refuses active or queued indexed backend/hook/
probe/handoff work in any slot, including removed resources. It fences generation
traffic and voting, cancels move/lease operations, and closes peer/handshake
sessions BEFORE the caller remaps indices. Old-owner cleanup and correct runtime
remapping remain the adapter's responsibility; this helper does not prove them.
Reinstalling the exact same context is idempotent; regression/conflict is rejected.
There is no API to silently revert an installed generation to legacy mode.

Admission requires the exact durable applied snapshot with no pending catalog,
no configuration writer in flight, and a complete matching installed resource/
group definition table. It enables generation traffic, then ordinary lease restart
recovery still controls local voting. Mismatched peers cannot contribute votes or
restart state-sync receipts. Resource RPCs are refused before registration until
a peer's generation matches. Initial wrapped heartbeats/state-sync may establish
that match; queued messages retain the existing bounded transport/backpressure
rules. The 64-KiB frame limit includes the prefix.

The daemon invokes these APIs for supported already-activated startup recovery.
The local runtime adapter below implements normal backend/remap callbacks, whose
running-daemon integration is now driven by the activated manager. Missing-history
predecessor transfer remains unfinished; ordinary INI automatic activation follows
the separate all-member freeze/readiness sequence. Tests cover
strict codecs, stale instances and generations, inner reply/sequence preservation,
legacy refusal with an intact config channel, worker/marker admission barriers,
and cancellation-before-remap ordering. They do not yet constitute a running
dynamic-cluster backend transition test.

## Decision, drain and application ordering

1. Validate the complete candidate and expected predecessor, including identities,
   dependencies and static membership. Serialize activation, INI reload and dynamic
   edits; only one may transition local resource definitions at a time.
2. Run durable prepare/accept agreement. Persist promises and accepted values
   before their replies. No backend changes occur merely because a proposal was
   received or an acceptor voted. Once a value is chosen it cannot be rolled back
   because application failed; finish learning and repair application instead.
3. Persist the learned decision before reporting it committed. Publish
   `resources.json` as a projection of that decision. Do not start new backends
   yet. A projection write failure leaves a committed but pending operation.
4. Before any local backend operation, persist the last-applied definitions,
   incarnations and the complete cleanup obligations for the transition. This
   catalog must include the old backend details and stop hooks, rather than only
   resource names. Retain it until cleanup and an applied marker are durable.
5. Suspend grants/acquisition for affected resources and their transitive
   dependents. Stop dependents before dependencies, using the old definitions
   and stop hooks. Backend replacement and deletion require cleanup. Dependency
   edits require dependency readiness to be reevaluated before dependent restart.
   Policy/group changes may require placement reconciliation. Stop completion,
   outstanding hooks, probes, handoffs and backend workers are part of the barrier.
6. Establish that every old owner affected by the transition has stopped, or
   that its old lease has expired under the existing lease timing/recovery rules.
   A quorum is sufficient: an unreachable full member must not block changes.
   A reachable member whose backend stop failed does block the change, because
   waiting cannot prove removal of an address or termination of a service.
   Until this step completes, members stay in the old generation and unaffected
   resources keep running, renewing and failing over. See [stop claims](#stop-claims).
7. Remap runtime state only after the local drain and old-generation ownership
   barrier. Preserve unaffected incarnations and rebuild all index references.
   Persist the applied snapshot/marker before admitting normal votes under the
   new generation. Start eligible resources in dependency order under new leases.
8. Mark the request applied once the coordinator's application barrier has
   succeeded: every participating online member has applied, and excluded owners
   have satisfied step 6. Applied means definitions installed and cleanup complete,
   not that every service health check succeeded or every resource is running.

The existing INI reload retains its existing all-participant drain-before-apply
behavior during rolling upgrade. It does not become a durable dynamic transaction
by reusing its in-memory fingerprints. Shared validation and transition planning
must not silently weaken its current barriers.

## Restarts, catch-up and missing files

| Durable state at interruption | Required recovery |
| --- | --- |
| Promise or accepted value, no known decision | Recover agreement; a replacement proposer must carry forward any chosen value. Do not assume abort. |
| Decision committed, projection stale/missing | Verify the local journal/history and rewrite the projection; never reload resource authority from INI. |
| Cleanup catalog persisted, backend action interrupted | Retry/probe cleanup conservatively using recorded old definitions. Do not vote or host affected resources until resolved. |
| Cleanup finished, applied marker not persisted | Repeat idempotent reconciliation; do not infer application from a missing backend alone. |
| Applied marker persisted | Recover the matching incarnation catalog, perform ordinary lease restart recovery, then rejoin resource voting. |
| Known active journal or cleanup catalog missing/corrupt | Enter recovery-only mode with an actionable diagnostic. Obtain verified state and reconcile/fence local backends; never initialize empty state automatically. |

Full-snapshot catch-up may skip committed revisions for definitions only. It
must preserve local cleanup obligations from the last applied catalog, and use
incarnations carried in the destination snapshot. It cannot discard an unfinished
cleanup catalog when a newer snapshot arrives. Application is serialized locally;
configuration synchronization does not itself admit resource votes or ownership.
Quorum-only members retain decisions, incarnations and applied metadata, but
have no local backend operations to perform.

Ordinary full-cluster restart recovers each node's monotonic agreement records
before seeking a matching majority and admitting resource activity. Revisions
alone cannot establish authority. Historical decision compaction must retain the
checkpoint's verified predecessor/decision evidence and the state needed for
unfinished requests and cleanup. The committed checkpoint path now supports
multi-revision catch-up; durable request-status history and compaction remain
unfinished.

Disk replacement or restoring stale backups is disaster recovery, not an ordinary
restart. A node with lost/rolled-back promises must remain excluded from votes
until an explicit recovery procedure establishes a safe new voting state. Do not
allow a former minority or stale restored majority to overwrite current history.
Automatic repair of lost agreement state and membership reconfiguration remain
unsupported; operators must retain a verified majority's durable state or stop
and fence the cluster before an explicit history reset. Backup/restore tooling
must capture journal and application catalogs together, never only resources.json.

## Implemented local application catalog

`config_application.c` implements the local durable catalog. Daemon startup now
loads existing agreement and application records before considering INI snapshot
refresh. An existing `activation.json` intent first restores the frozen baseline
and resumes interrupted local journal/catalog initialization. After local preparation,
missing records require recovery rather than recreation. This does not authorize
configuration voting or activate JSON authority. It retains an immutable base for
both handles. Supported activated state uses fenced startup recovery; unsupported
initialization or missing-history states still refuse startup.
The catalog is connected to activated daemon application; its synchronous
primitives run through the same background storage worker used for
agreement. It uses the same exclusively locked state directory as agreement and
a node/membership-bound,
checksummed `application.json` record. The record contains canonical complete
last-applied and optional pending configuration values, plus the two preceding
complete applied snapshots, including incarnations, backend properties and hooks. It does not contain lease ownership or epochs.

A missing catalog may only be initialized with explicit authorization while the
agreement is still at revision-zero bootstrap. It cannot be recreated from a
current active snapshot. Begin accepts only a decision already learned by the
local agreement handle, and persists old plus pending definitions before any
backend operations. Repeating the same begin is idempotent; a different newer
decision cannot overwrite an unfinished pending catalog. It must wait until
cleanup and completion are durably recorded. After that, a newer full snapshot
can be applied directly without forgetting local cleanup history.

The planner maps matching name/incarnation/backend identities across sorted
arrays. Deleted or replaced incarnations require old-backend cleanup; changes to
dependencies require drain, including transitive dependents. Backend identity
conflicts under one incarnation and reuse of an incarnation absent at the applied
revision are rejected. Policy/group placement reconciliation and actual
stop/start execution remain responsibilities of the future daemon coordinator.

Finish requires the exact pending digest and the caller's completed cleanup and
old-owner barrier. In one atomic record replacement it promotes pending to
applied, shifts old applied into history slot 0 and old slot 0 into slot 1,
and drops only the snapshot outside that bounded window. Finish itself does not stop a backend or prove
that cleanup occurred. Failed persistence poisons the handle; reopen from disk
before further work. A directory-sync failure after rename is uncertain, so
recovery may observe either old/pending or completed state. Missing, corrupt,
foreign or agreement-conflicting records fail rather than resetting authority.
Tests cover restart mid-transition, newer decisions arriving during cleanup,
catch-up over deletion/recreation, dependency drains and failed durability.

The shared worker serializes agreement and application writes. It persists begin
or finish in the child and transfers a bounded, checksummed catalog back to the
parent. Parent import performs no filesystem I/O and accepts only the unchanged
catalog, staging the latest learned decision without dropping old definitions,
or completion of the exact pending application with the exact predecessor-history
rotation. Replays that erase cleanup/history obligations or regress the applied
revision are rejected. Cancellation or an
uncertain worker result poisons both handles until disk recovery after child exit.
Tests cover shared-writer exclusion, delayed publication, large pipe results,
stale imports, failed file/directory sync, and cancellation. The internal
reconciliation sequencer below now coordinates catalog writes and explicit
backend barriers; the local adapter below supplies backend/remap callbacks and
the activated daemon manager drives them. Missing-history catch-up remains pending.

## Internal reconciliation sequencer

`config_reconcile.c` implements the local ordering state machine. It requires an
explicit start after durable activation authorization and startup fencing. The
activated daemon manager supplies concrete backend/owner/projection callbacks;
this module does not install an automatic authority switch or permissive defaults. An already
current catalog returns done without adapters; callers must separately establish
ordinary restart and generation admission, including a crash after applied
persistence but before the prior process completed admission.

One reconciler takes a coordinator ownership hold that blocks configuration votes
until admission finishes. Catalog BEGIN/FINISH use the same background writer as
agreement/checkpoint operations, with separate application completion counters so
a catalog result cannot be mistaken for a peer transaction vote. BEGIN must be
durable before any adapter is invoked. Recovery of an existing pending catalog
uses its exact target even if newer decisions have already been learned.

The required nonblocking adapters execute in this order:

1. Quiesce affected grants/acquisition while preserving eligible unaffected work.
2. Drain local backends and indexed workers using old definitions/hooks and safe
   dependency ordering; failed stops block application.
3. Establish the old-owner barrier through confirmed stop or valid lease expiry;
   known/suspected failed cleanup needs confirmed repair/fencing.
4. Install the target while keeping resource activity fenced. Close old indexed
   sessions and operations, then remap only matching name/incarnation/backends.
5. After the exact installed target is durably recorded as applied, establish
   generation/restart/lease admission before releasing the hold.

Adapters which enable synchronization before final admission supply paired
`cancel_admission`/`complete_admission` callbacks. The sequencer cancels before
discarding an admitted target for newer learning, on admission failure, authority
loss, or stop. Completion runs only after final durable/current checks and after
the coordinator application hold is transferred. Single-stage test/custom
adapters may omit both callbacks; supplying just one is rejected.

Adapters return pending, complete, or blocked. A completed step must maintain its
guarantees until admission or shutdown. They may not block the lease event loop,
retain borrowed plan pointers, or reenter/mutate the coordinator or durable
handles. Asynchronous results must bind to the immutable target digest/incarnation
and monotonically increasing reconciler attempt. Adapters copy needed data; late
results cannot stand in for another attempt. Quorum-only nodes skip the three
backend/owner steps, while still installing metadata and completing admission.

A failed adapter preserves the exact stage, error and cleanup target in blocked
state. It advances only after an explicit retry following external repair;
no elapsed timeout proves cleanup or admission. Uncertain persistence is terminal
recovery state and cannot use that retry path. Both kinds of failure retain the
voting hold. An applied marker alone cannot enable votes while admission is
pending or failed.

Checkpoint learning may advance during drain. It cannot overwrite the pending
application. The sequencer finishes that target, then stages the latest decision
without admitting the intermediate generation. It also waits for any in-flight
checkpoint before admission, preventing the old generation from being admitted
while a newer decision is being imported. Stop/install callbacks are trusted
local safety barriers, not distributed owner acknowledgements created by this
module. Live adapters must provide the actual peer, backend and lease checks.

Shutdown stops the shared coordinator and retains storage and snapshots until its
writer is reaped. Closing a live owning reconciler is refused. Adapters must also
cancel/drain their asynchronous work before disposal. A restart resumes from the
durable pending catalog and repeats idempotent barriers, rather than interpreting
an interrupted callback or absent process as successful cleanup. Tests exercise
ordering, failed stops, pending owners, failed generation admission, newer
checkpoints during drain/admission, quorum-only paths, uncertain BEGIN/FINISH
writes and shutdown while a writer is stopped at fsync.

## Local backend drain and runtime adapter

`config_live.c` now supplies explicit local quiesce/drain/install/admit callbacks
for the reconciliation sequencer. It is not started automatically. Initialization
requires both a projection publisher and a distributed old-owner barrier provider;
there are no permissive defaults. The publisher receives the latest learned value,
which may be newer than a pending application, and must complete an idempotent
asynchronous publication. The owner provider must establish generation-bound
stop, lease-expiry or fencing evidence. Gossip and a timer alone are not that
proof. Unexpected positive provider statuses block the transition.

Quiesce verifies the live table against the durable last-applied catalog and the
target against pending state. It cancels moves and affected lease operations,
fences new acquisitions and renewals for changed/dependency-affected resources,
and leaves releases available. Late acquisition, hook, VIP probe/add and service
start completions cannot activate a fenced definition. Administrative starts and
moves are refused while affected definitions are being reconciled.

Drain calls the existing local backend stop path with the OLD definition and stop
hooks. Dependencies wait for their dependents to stop AND finish post-stop work.
Active/queued hooks, probes, VIP/service workers and handoffs remain part of the
barrier. Known cleanup failure blocks for explicit repair/fencing; it is not
cleared by time or a new configuration. Local drain is rechecked before both the
owner provider and installation, so a late failure cannot be overlooked.

Installation fences indexed resource traffic, waits for the generation helper's
all-worker barrier, and cancels peer/lease/move operations before copying runtime
state. Only matching name, birth and backend identities retain runtime ownership,
leases, private promises and administrative state across sorted index changes.
New/replaced incarnations start stopped, ownerless and with empty epoch/promise
state; changing a configuration revision does not increment unchanged epochs.
Dependency indices come from the validated new table. A pending earlier target
continues to completion before a newer checkpoint can replace its cleanup work.

During the brief remap/admission pause, owned unchanged resources may keep only
their EXISTING valid lease. No missing quorum/admission can extend it. Expiry
still invokes the ordinary backend drop path and known stop failures remain
unsafe. Background health work does not restart indexed workers during that
pause. After the exact applied marker is durable, the adapter admits generation
traffic so ordinary state-sync/restart recovery can run. It releases the remaining
definition fences only after local voting readiness and quorum are established.

The running daemon still lacks automatic owner-provider integration, the startup
reconstruction/cleanup adapter and automatic activation wiring. The explicit
network provider below supports sequential transitions with all-member receipt
retirement and a retained completion scope.
This live adapter assumes the last-applied backend/ownership state was recovered;
ownerless runtime entries alone do not establish that old backends are absent.
Tests exercise local callbacks with controlled backend/provider doubles, including
old stop hooks, dependent post-stop work, failed cleanup, malformed provider
status, mandatory barriers, sorted remapping, retained ownership/promises,
replacement identity reset, lease expiry and generation admission. They do not
yet constitute an end-to-end dynamic-cluster backend transition test.

## Live installation and admission rechecks

The explicit live adapter rechecks latest-learned publication at the final
table-installation boundary on full and quorum-only members. A decision learned
while cleanup/owner proof waits must be published even if the saved pending
target is older. Projection failure blocks before remapping; repair retries
retain that pending target. Exact installation retries also recheck publication
without repeating indexed-session cancellation or remapping.

Live generation admission discards cached peer sync/voting flags on entry and
keeps every resource grant fenced while permitting matching-generation restart
traffic. It requires fresh online established wire-6 peer instances, exact
generation metadata, completed synchronization, the restart waiting floor and
quorum. Cached vote counts, stale sockets, expired observations or mismatched
generations do not release activity. A cancellation re-fences traffic/voting and
invalidates synchronization; a retry must synchronize again. Only the sequencer's
completion callback releases resource fences after transferring its hold.
The activated daemon manager now drives these adapters for learned-definition
updates after startup admission. Public definition commands use the guarded submission path described below.

## Durable projection publisher

`config_projection.c` supplies the concrete asynchronous publisher used by
`lcs_config_live_init_with_projection()`. It borrows the bootstrap snapshot
directory and the reconciliation coordinator; these must remain open until the
shared worker exits. The distributed owner barrier is still a required caller
provider. Neither initializer starts automatic daemon application.

Publication shares the single storage worker with configuration agreement and
application markers. Only the latest learned dynamic value may be submitted,
after frozen initialization and the durable activation barrier. The child writes
the exact schema-2 document, including revision and incarnation metadata, using
private mode-0600 replacement, file fsync, rename and directory fsync. Parent
polling performs no filesystem I/O. Agreement and application records remain the
authority; `resources.json` is a derived projection, never a new decision.

Completion identifies the published revision and value digest. If a newer
checkpoint arrived before the callback observes completion, it schedules the
latest projection before reporting success. Repeated calls for the same completed
value require no new write. A known projection file error blocks application and
clears that receipt, while retaining healthy agreement/application handles for
retry after repair. A failure after rename may already have replaced the file;
retry rewrites the authoritative value. A cancelled, broken or uncertain worker
retains the existing conservative recovery requirement and must be reaped before
storage closes. Startup must rewrite/verify projection from recovered authority;
an in-memory publication receipt does not survive restart.

Tests cover shared-writer exclusion, delayed fsync, exact contents and permissions,
superseded completion, retry after directory fsync failure, symlink rejection,
cancellation lifetime, and publication through the local application adapter.

## Stop claims

`config_stops.c` decides when a member may install new definitions. Members
advertise their claims in the wire-6 metadata sent after HELLO, together with
the membership, baseline and cluster UUID.

A **stopped** claim for revision N means: every local backend outside revision N
is stopped and fenced. A running member makes it after its complete local drain,
a restarted one after verified cleanup, for the latest revision it has learned.
The claim stays true for the rest of the cluster's history. Committed revisions
are linear, the pending target was durable before the claim, incarnations are
never reused, and a restarted daemon cleans up and catches up before hosting.
Therefore claims survive lost sessions and restarts, a claim for a newer revision
covers older ones, and no rounds, deadlines or confirmations are needed.

A full member may install revision N once it claims N and every other full member
either claims N as well, or has been unreachable for `peer_timeout_ms`. A
reachable member without a claim is always waited for: it may still be stopping
a service. If it advertises failed cleanup, `config status` names it.

The member then advertises N as **cleared**, waits until connected peers have
been sent that, and installs. Quorum-only members have no owner evidence of their
own. They stay in the old generation until some full member has cleared N, so a
waiting change does not take the majority away from running resources.

### Excused members

If a member was excused, the installation is **unverified**. The excused member
may still run an old backend under a lease granted shortly before. Each voter
then refuses grants for resources introduced after the old revision until
`lease_ms + peer_timeout_ms` after its own installation, the same delay which
follows a daemon restart. Every majority that could have renewed the old lease
shares a voter with any majority granting the new one, and that voter stopped
renewing at its installation. This is the guarantee ordinary failover relies on;
it does not detect a host which lost its daemon but kept an address configured.
Unchanged resources are not delayed: voters keep their existing grants.

After the same delay following admission by a majority, the member advertises the
revision as **verified**: no excused member can hold or renew an older lease any
more. A returning member can rely on that instead of on other absent members.

### Sessions during a change

Installing resource changes preserves established peer TCP sessions. Pending resource
RPCs from the previous generation are cancelled, and resource frames remain bound
to their generation. Peers synchronize the new generation over the existing
connection before becoming eligible to vote. Acquisition and renewal skip peers
which advertise that they cannot vote, so recovery heartbeats do not make a
healthy majority wait for unanswered lease RPCs. Releases can still be sent.
Changes to host slots can still close
the affected peer sessions. A running resource keeps its granted lease until that
lease's own deadline, even if its peers switch first and quorum is briefly not visible.

## Explicit startup backend cleanup

`config_startup.c` now supplies a concrete, explicitly invoked local cleanup
runner. It requires recovered frozen authority, an intact activation barrier and
a healthy applied/pending catalog. It does not enable the daemon's distributed
startup path; normal startup still refuses persisted distributed history until
the remaining recovery/admission manager is integrated.

The runner copies and binds the complete last-applied snapshot, its two retained
predecessors and any pending value. It cleans **every** backend in the applied
and retained historical snapshots on this node because ownership is unknown
after a process restart. It processes the current table first, then each older
table, with dependents first within each table. Even an empty current table can
have historical backends that require cleanup. It does not use the edited INI definitions or
replace old cleanup with the pending/newest target. Before FINISH, new definitions
cannot start backends, so the retained applied snapshot covers possible active
backends; after FINISH, the applied catalog already names the installed target.
This relies on the application's existing no-activation-before-FINISH ordering.

Cleanup runs dependents before dependencies, using each applied definition's old
pre-stop hook, VIP deletion/systemd stop, and post-stop hook. It waits for each
hook/backend worker to exit before proceeding. A pre-stop failure still attempts
backend removal and post-stop, but prevents a successful recovery result. Failed
backend removal, failed post-stop or timeout blocks for explicit repair/retry;
it never turns into proof through elapsed time. Hooks must be idempotent,
foreground commands because recovery can repeat them with ownership unknown.

The runner uses the existing backend async workers; parent polling performs no
filesystem I/O or blocking backend calls. Backend operations use at least the
existing five-second bound (or the configured hook timeout if longer); hooks
use the configured hook timeout. Cancellation retains worker identity and
snapshot storage until reaping. A changed/poisoned catalog invalidates completion,
cancels outstanding work and requires recovery rather than ordinary retry.
Quorum-only nodes skip backend work. Empty applied tables need no backend work.

Recovery hooks use the ordinary resource/type/address/unit/event environment,
plus `LCS_RECOVERY=1` and `LCS_CONFIG_REVISION` naming the applied revision.
`LCS_EPOCH` and `LCS_LEASE_ID` are zero: cleanup does not fabricate ownership or
private voter promises. VIP, systemd and hook process groups are bound to their
launching daemon. Hook programs execute under a group supervisor so the hook's
foreground child commands are cancelled on daemon death as well as on timeout;
workers do not retain daemon listeners or storage descriptors.

Successful cleanup is checked against the same catalog and the new daemon
instance. When predecessor history is available,
`lcs_config_startup_restore_completed()` restores the latest completed scope and
its preceding completion record from exact saved snapshot pairs. It restores
only local proof under the new instance, never old replies or an all-member
certificate. Fresh all-full-member application confirmation must retire that
scope before `lcs_config_startup_restore_pending()` can recreate a pending stop
scope. Applied revision numbers alone and discarded history are insufficient. Completion leaves
`requires_recovery` set and does not write journals/catalogs, install runtime
ownership, admit a resource generation, or enable lease/configuration voting.
The caller must keep activity fenced, perform ordinary lease/restart recovery,
and integrate the authoritative runtime table before admission. Close the runner
only after all its workers are reaped; its decoded snapshot is owned until close.

Tests reopen durable history with conflicting INI definitions and a newer pending
deletion, verify current/historical backend and hook details and dependency order,
and recreate exact pending/completed proof under a new instance. They cover service/VIP/hook failures, explicit
repair/retry, timeouts, cancellation, poisoned catalogs, completion invalidation,
quorum-only skips, refusal to invent missing predecessor history, and daemon death with
backend/probe workers and hook child commands still running. These use real worker
processes with dry-run backends; they do not constitute live daemon recovery.

## Durable completed predecessor history

Application catalog record format 2 adds a fixed two-element `history` array,
newest predecessor first; unused entries are `null`. Each entry is a complete
canonical value with its request ID, digest, revision/incarnations, backend
properties and hooks. At applied `C` with history `[B, A]`, the saved local
transitions are `A -> B` and `B -> C`; they need not be consecutive consensus
revision numbers. The optional pending value is still retained separately.

FINISH writes the applied value, empty pending value and rotated history in the
same fsync/rename/directory-fsync operation. There is no window where the new
applied marker exists without its saved predecessors. A failed or interrupted
write retains the existing uncertainty/recovery requirement. BEGIN and unchanged
worker results must preserve history exactly; FINISH import must match the exact
old applied/pending/history values. Stale, cleared or fabricated history cannot
cross the local worker handoff. Disk recovery validates canonical digests, strict
keys/checksum, contiguous history slots, increasing revisions and identity-aware
backend lineage. The history is local application evidence, not peer consensus
or lease ownership evidence.

Why two predecessors: a fast member may finish `B -> C` while a slow member is
still collecting application confirmation for `A -> B`. On restart the saved
`A`, `B`, and `C` definitions permit cleanup and reconstruction of both exact
local completion scopes. Startup cleanup must finish every saved table before
reconstructing either scope. Stop hooks can repeat, so retained hook programs
must remain usable and idempotent while these records reference them. A failure
in a historical backend/hook blocks proof even if the current table was cleaned.

`lcs_config_startup_restore_completed()` then restores local APPLIED proof for
`B -> C` and the preceding completion record for `A -> B`, bound to the **new**
daemon instance. A slow member's exact older query can be answered. Other members
must discard old-instance replies and re-collect from admitted sessions; local
reconstruction does not restore a global certificate. A pending `C -> D` waits
until fresh full-member confirmation retires `B -> C`, then uses a new stop round.
No table remapping, lease admission or configuration vote is enabled by this step.

Record format 1 is still readable but has no recoverable completed predecessor
history. When its applied revision is nonzero, ordinary BEGIN/export preserves
format 1 until a real FINISH establishes a known predecessor; that FINISH writes
format 2 with one saved predecessor. Unknown older entries are never fabricated.
Startup cleanup may verify the available current backends, but cannot acknowledge
unknown completed scopes or bypass missing history to start another pending
scope. Missing-history recovery remains gated. Released legacy INI configurations have no distributed catalog
and retain their existing upgrade path.

The history is bounded: four possible full values (applied, pending and two
predecessors), each within the existing 512-KiB resource-document cap. The catalog
limit is 4 MiB plus 32 KiB to accommodate JSON string escaping and metadata.
The shared writer still limits parent pipe processing to 64 KiB per poll. No new
library, peer frame/layout/version or CLI protocol is needed for this disk format.

## Explicit recovery controller

`config_recovery.c` drives the recovery sequence once an existing durable barrier
has been recovered. It is an internal, explicitly started controller; the daemon
still refuses distributed startup until its concrete installation, generation and
lease-admission paths are connected. It does not activate dynamic commands.

Start it before ordinary backend/hook/probe/handoff workers are allowed to run,
or after cancelling/draining them under the existing global fences.
The controller takes the shared coordinator's application hold before starting
work and retains it even in `READY`. Cleanup and storage use their asynchronous
workers; no parent-side fsync, backend stop or hook wait is introduced.

The sequence is:

1. Preserve an existing durable pending target even when the learned checkpoint
   is newer. If there is no pending target and application is behind, persist
   BEGIN through the shared writer before cleanup captures its exact catalog.
2. Clean all applied and saved historical definitions, including hooks, then
   claim the latest learned revision. Quorum-only nodes skip physical cleanup.
3. For a pending target, wait until [stop claims](#stop-claims) allow it. A
   catalog which is already current needs no other member at this point.
4. Invoke the mandatory nonblocking table installation callback with an immutable
   target, plan and attempt ID. It restores/remaps definitions and
   incarnation-aware private promises while keeping backends, leases and votes
   fenced; it cannot admit resources.
5. Persist the exact target through the shared writer, then run fresh cleanup.
   Finish the saved pending revision before staging the latest learned value. A
   newer checkpoint can wake a `READY` controller without releasing its hold.

`READY` means the latest learned catalog is installed and physically cleaned;
**recovery and backend/reactivation fences remain held** until the admission
handoff below. The controller leaves `requires_recovery` set and never grants
resource/configuration votes or starts backends.

Backend/hook failures retain their runner and masks for an explicit repair/retry
and are advertised to peers. Installation retries preserve their immutable
target. Uncertain writes, lost authority, or an unexpected catalog change are
terminal: retain fences and require disk recovery.

Shutdown cancels both cleanup runners and the shared
writer, then continues polling until all child processes are reaped. Snapshots,
the writer lock and application hold cannot be disposed of early. Closing after
shutdown releases only that controller hold on an already-closing coordinator;
it never performs admission.

The regression harness uses two independent durable stores and actual shared
writer children with parent fsync forbidden. It automatically recovers differing
pending/applied revisions, injects cleanup/installation faults, and exercises
checkpoint wake-up, quorum-only nodes, failed fsync, writer/backend cancellation
and absent members.
No wire layout, disk format, public command or release version changes.

## Concrete recovery table installation

`config_recovery_live.c` supplies the controller's mandatory definition-table
installer. It remains an explicit adapter: the daemon's distributed-startup guard
is still present until the scheduler drives recovery and its explicit admission handoff. It does not enable runtime mutation commands or reinterpret a partial
revision-zero initialization as activated state.

Call `lcs_config_recovery_live_prepare()` before listeners or ordinary work. It
requires valid recovered authority and a nonzero applied schema-2 catalog, no
peer/CLI/handshake sessions, no indexed operations or workers (including removed
resource slots), and no existing ownership epochs or private lease promises.
It decodes the exact last-applied definitions from durable state, never the INI
resource table or a newer pending target. The bootstrap must be frozen with no
legacy snapshot writer/queued refresh, matching state-directory/lock descriptors,
and an open projection directory/name. Static settings must still pass the
ordinary resource-only candidate boundary.

Preparation establishes global definition/remapping fences before cancellation,
publishes the applied generation with resource admission disabled, initializes
all resource/grant slots as unowned, and refreshes the ordinary restart waiting
floor. It does not clean a backend or authorize voting. Occupied slots and saved
promises cannot be silently erased to make preparation succeed. Preparation is a
one-time operation; errors after fencing leave fences held.

The install callback accepts only its controller's exact target and attempt in
INSTALL, with a valid snapshot-bound cleanup runner and global recovery fences.
The controller calls it for a pending target only once stop claims allow that.
The adapter
validates complete old/target definitions, static settings and every incarnation
mapping before changing daemon tables. Pending workers/operations return pending;
conflicting attempts, scope evidence or mappings fail closed.

Generation cancellation runs against old indices before runtime tables are copied
and remapped. A matching name, birth revision and backend retains the observed
safety epoch, private grant (including an unexpired promise/deadline), failover
count, home policy and disabled policy at its new sorted index. Physical cleanup
means observed ownership is normalized to STOPPED/unowned with no active public
lease, queued worker or activation attempt. A new incarnation/backend gets fresh
unowned state and no old promise. Removed slots are cleared. Private promises are
never serialized as resource gossip or converted into observed ownership.

The install callback is
idempotent for the exact attempt, full table and generation digest; a retry does
not close sessions again or reset preserved promises. It leaves recovery,
definition/remapping fences, the application hold and generation admission in
place. Ordinary state sync, restart waiting and quorum remain mandatory; the explicit
admission handoff below now coordinates these checks before releasing fences.

The regression drives two recovery controllers with the concrete daemon-table
adapter on one full member. It inserts a resource before existing sorted indices,
changes another backend, preserves an unexpired private promise at the matching
resource's new index after cancellation callbacks, resets new/replaced slots, and
verifies fresh proof after generation-session invalidation. It also covers stale
generation retries, wrong maps, workers in removed slots, occupied pre-listener
state and a quorum-only concrete installation that performs no backend hooks.
The transport cancellation is simulated in this harness; live daemon/lab startup
is not claimed. No wire layout, public command or release version changes.

## Recovery projection publication barrier

The concrete recovery adapter now owns a `config_projection` provider borrowing
the daemon's frozen bootstrap and shared storage coordinator. Every successful
installation callback requires the **latest learned** value to have been durably
published to `resources.json`. This includes already-current startup tables,
quorum-only installations and idempotent retries after generation-session changes.
Publication is a derived-file obligation, not a decision or ownership certificate.

An existing pending application may be older than the learned checkpoint. The
adapter publishes the checkpoint, then installs its original immutable pending
target after the owner barrier. It never overwrites the projection with that
older target. If a checkpoint advances before a prior projection completion is
observed, the provider consumes that completion but publishes the new revision
before reporting success. Completion binds to the coordinator's revision/digest;
BEGIN/FINISH and projection jobs share the same single writer.

The callback validates its target, mapping, cleanup, owner proof and outstanding
workers before starting publication. No table changes, generation-session closure
or promise remapping occur until publication succeeds. A successful projection
never bypasses catalog application.

Known destination errors (including an unsafe symlink) leave agreement/application
handles healthy and retain the pending target, old tables, promises and global
fences. Repair the destination and explicitly retry the blocked installation;
the provider publishes the current learned value again. A cancelled or broken
shared writer retains the normal uncertainty requirement and needs disk recovery.
The bootstrap, state lock and projection directory remain borrowed/immutable until
the shared writer has exited. Shutdown cancels and reaps that writer before the
outer owner may close its descriptors, including when the child was stopped
inside fsync. Parent event-loop code performs no projection fsync/rename.

Regressions cover a full-member symlink failure and repair before table changes,
a quorum-only checkpoint advancing before an earlier publication is observed,
exact file contents and mode, and cancellation of a stopped projection writer.
They verify the application/voting hold, recovery fences and unadmitted generation
remain intact. Projection errors cannot fall back to INI or turn file edits into
committed definitions. The startup manager below now drives this publisher;
there is no wire or catalog format change.

## Explicit generation and restart admission handoff

`lcs_config_recovery_live_begin_admission()` starts a second stage from exact
caught-up `READY` state. `READY` alone continues to mean fenced, and is not
permission to start resources. The generic controller requires all three trusted
provider callbacks (step, cancel, complete); it installs no permissive admission
or timeout defaults. Revision-zero initialization cannot use this handoff.

At entry the applied value must equal the latest committed decision, its exact
definitions/generation must be installed, its projection must be published, and
the writer must be idle. Full members must have retired the exact latest completed
owner scope, with no pinned receipt, active round or borrowed cleanup worker.
The verified cleanup/catalog and application/voting hold remain bound throughout.

The concrete step enables matching-generation frames and clears only the global
remapping gate, so ordinary restart state synchronization can proceed. It requests
new sync and clears cached per-peer ready/matching/synchronized flags. The
all-resource definition mask and coordinator application hold remain in force;
lease grants, acquisitions, backend placement and configuration votes stay fenced.
Ordinary local restart-ready heartbeats may become true during synchronization;
that flag alone cannot release these resource/configuration fences.

The step uses the existing cluster restart/quorum helpers and additionally checks
the restart waiting floor and fresh synchronized peers against current admitted
instances, established sockets, wire-6 capability, exact generation digests and
peer timeouts. Both synchronized and ready-voter counts must satisfy the configured
quorum. Cached flags, a closed/old-instance session, a different generation,
incomplete cleanup, or elapsed time without synchronization cannot complete
admission. Quorum-only nodes perform the same metadata/restart checks without
backend work or owner-stop evidence.

While `ADMITTING`, a new checkpoint or writer job cancels admission and restores
global remapping, resource and voting fences **before** the controller may stage
new learning. It keeps its application hold and retained cleanup snapshots, then
finishes recovery and requires fresh explicit admission. Private promises and
observed epochs survive this cancellation. Authority loss or a failed admission
provider is terminal and re-fences before stopping owner replies; shutdown does
likewise before cancelling/reaping any workers.

Once the provider verifies readiness, the controller rechecks its exact authority
and scope, closes its owned cleanup snapshot, detaches the startup-history query
provider and transfers the still-open coordinator/owner network. It retains owner
request serials, admitted instances and the latest completion tombstone. Slow
peers can still confirm that completed scope after the startup runner is freed;
unknown future scopes remain pending. It then clears the in-memory
`requires_recovery` flag and application hold, enters `COMPLETE`, and invokes the
completion callback to release the all-resource fence. No backend is started and
no epoch or private promise is incremented/reset by this handoff. Subsequent
ordinary lease/placement logic owns those actions.

`stop()` and `close()` after `COMPLETE` cannot shut down the transferred coordinator
or network; their live owner must handle normal shutdown. An interrupted handoff
still owns those objects and retains fences until normal cancellation/reaping.
The `process()` return of 1 now means either fenced `READY` or transferred
`COMPLETE`; callers must inspect the phase rather than using that integer as an
admission certificate.

Tests use the real cluster restart/quorum helpers with simulated admitted peer
observations. They exercise waiting floors, stale sync, old protocol/instance,
closed/expired sessions, generation mismatches and missing voters; verify a
checkpoint cancels admission before applying another target; cover full and
quorum-only transfer, authority loss and shutdown; and retain promises, serials
and late completion replies across successful transfer. The daemon integration
below adds socket-level recovery/admission coverage; lab admission validation
remains outstanding. There is no wire, catalog-format, public command or
release-version change.

## Daemon startup manager

`config_manager.c` now prepares supported activated catalogs before listeners,
then drives the recovery controller and explicit admission from the scheduler.
Normal indexed resource work and CLI mutations remain fenced until recovery
transfers ownership. Blocked rounds retry with fresh evidence; terminal failures
retain fences and stop the daemon. Shutdown stops both configuration transport
and recovery, retaining borrowed storage until cleanup and writer children exit.
Mixed wire-5/6 INI startup retains its existing resource path. Once every configured
member supports wire 6 and advertises matching complete definitions, the scheduler
initiates durable locking and proceeds through explicit all-member lock, drain,
readiness and majority activation before handing off to this manager. Human INI
files remain unchanged. See [automatic migration](dynamic-config-agreement.md#draining-a-running-ini-generation-after-freezing).

The real-process integration regression starts two full members with different
saved pending revisions and a quorum-only member already applied at the latest
revision. It checks isolated-node fences, saved historical hook cleanup, exclusion
of edited INI definitions, failed-cleanup blocking and repair retry,
convergence/admission/placement, and a node restart
which recreates a missing projection from the journal. This fixture creates
offline crash-state records through internal APIs; it is not an administrative
activation procedure. Missing predecessor history remains unsupported.

After startup admission, the manager initializes one persistent live adapter and
reconciler over the transferred coordinator/owner network. New learned decisions
start application only when the shared writer is available. Backend, hook, lease
and peer work continue while automatic placement and local mutations pause.
Completed transitions retain adapter attempts and owner request serials for the
next decision. Projection and transport failures retry with retained fences and
receipts; failed local cleanup proof is never reset by retry. Uncertain durable
state or lost coordinator eligibility fences and stops the daemon for restart
recovery. Shutdown stops the reconciler, drains its ordinary resource workers and
reaps the shared writer before closing its retained plan or borrowed storage.

A real-process checkpoint fixture advances only a stopped quorum-only store,
then rejoins over normal wire-6 catch-up. Both full-member processes remain running
through replacement, creation, priority modification and deletion down to an empty
catalog. A symlinked projection blocks before old-owner completion; after repair,
application retries and admits the exact revision. The fixture is not an admin
mutation or activation interface. Public definition commands use the guarded submission path described below.
The same case with `LCS_IT_RESTART_DURING_APPLICATION=1` stops a full member while
its projection is blocked, then verifies pending-catalog restart recovery against
the other full member's retained live owner receipt.

## Durable local admission receipts

After an actual live ADMIT callback and final sequencer handoff, the reconciler
can issue a same-process receipt bound to its exact attempt, revision and complete
value digest. Startup recovery issues the equivalent receipt only after its own
fresh generation/restart/quorum admission finishes. FINISH and already-current
catalog shortcuts cannot issue these receipts. A newer value or blocked/stopped
attempt cannot borrow another attempt's completion.

The daemon manager persists this receipt through the same request-history writer
before reporting its application cycle complete. A crash before that publication
leaves the request's admission outcome unknown; a crash after durable publication
retains a true historical completion fact. Later resource failure, restart cleanup
or a newer configuration does not undo that earlier fact. Request history whose
admission lies ahead of, or conflicts with, its applied catalog fails recovery.

`lcs config request-status ID` can report `applied` for this local receipt. It does
not claim current resource availability or that every peer acknowledged final
admission. On quorum-only members it proves metadata admission, not backend work.
Public definition commands now wait for this receipt with a fixed deadline;
ordinary unknown/reserved facts remain conservative.

## Originating client descriptors

The internal origin submission API can seal a client descriptor in the same
`requests.json` write as its original request identity, before PREPARE. Descriptor
format 1 hashes sorted, compact, ASCII-escaped JSON containing `descriptor_version`,
`request_id`, static `membership`, integer `base_revision`, `base_digest` and the
exact ordered `argv` array. Arguments are bounded to 128 entries and 64 KiB total
UTF-8 argument bytes including terminators. Empty argument strings are preserved;
argument reordering produces a different descriptor even if the edit is equivalent.

A retry with an omitted expected base must use the known request's original base
when calculating its descriptor, rather than the latest learned revision. The
stored value fingerprint alone cannot reconstruct a command after its base has
advanced. Descriptor and value fingerprints must both match when reserving an
already-known client request. This check does not authorize another proposal.

Descriptors are local origin evidence, not peer messages or consensus proofs.
Peer reservations, learned-only records and journals from formats 1/2 have no
client descriptor. Existing records cannot acquire one retroactively. A future
mutation endpoint receiving a retry without matching origin evidence must retain
an unknown result and direct the client to status/origin lookup; it cannot assume
that the arguments match or resubmit them. Learning/admission updates preserve an
origin descriptor, and worker imports cannot change, erase or attach one to an
existing identity. Record format 3 adds this evidence without changing peer wire
versions. Public mutation commands use this origin descriptor and never automatically
resubmit an existing ID.

## Client outcomes

Every mutation carries an idempotent request ID and expected base revision/digest.
Persist request identity and outcome as part of decision/status history before
acknowledging it. Retrying the same ID with different content is a conflict.
Recovering someone else's previously accepted value does not commit the waiting
client's edit; report that edit's own status or predecessor conflict.

Definition mutation submissions use these results (existing runtime commands and
read-only request-status queries keep their current exit codes):

| Result | Meaning | Exit status |
| --- | --- | --- |
| `applied` | Decision is durable and its application barrier completed. | 0 |
| `rejected` | Request was not admitted, or a durable final outcome establishes it did not commit. Include a reason such as validation, stale base, unsupported members or no quorum. | 1 |
| `pending` | Request is known; agreement or application has not finished. Include committed revision when known and any cleanup failure. | 2 |
| `unknown` | The responder cannot establish the request's outcome, including client timeout/disconnect. This is not an abort. | 3 |

Structured output includes request ID, result, committed revision/digest when
known, applied revision and an actionable reason. A known committed request with
failed cleanup stays `pending`, rather than becoming rejected. A timeout before
decision observation is `unknown`; query/retry the same request ID rather than
blindly submitting a second edit. Status retention/compaction must make expired
request IDs explicitly unknown, never falsely rejected or reusable within a
retained history.


## Public local definition submission

Local message types 43/44 compile resource/group edits into one successor using
the existing strict editor and immutable static context. Before submission the
daemon requires activated JSON authority, an admitted full member, healthy
existing request history, an exact current expected base, no recovery/application/
reload fence, quorum and an eligible serialized configuration coordinator.
Wire-6 instances must form the transaction quorum. No request initializes missing
history or activation metadata. Candidate errors and admission failures do not
write a reservation. A full journal rejects new IDs without evicting history.

A known ID is resolved before new-submission gates. Only an exact origin command
fingerprint can return its historical applied result or committed/pending fact.
A missing fingerprint stays unknown; changed arguments/base reject this submission
without claiming the original was aborted. No retry starts another proposal.

Each submitted client waits independently for its own local admitted receipt,
for at most 30 seconds. A transport COMPLETE or UNKNOWN phase does not end the
application wait: the decision writer/observer may still be finishing. A committed
receipt without admission is pending; absent proven commitment is unknown. Socket
closure discards only the waiter. It never cancels the serialized worker, rolls
back the reservation or resets consensus/application. The CLI preserves its ID
on unknown transport/malformed-response results and has a 35-second socket timeout.
These results do not imply current backend health or every peer's admission.
See [syntax and operator recovery](resource-json.md#runtime-definition-commands).


## Atomic import submission

Local BEGIN/CHUNK messages 45/46 accumulate a complete, bounded document before
calling the same mutation admission/transaction/wait path. Per-socket upload state
has a fixed ten-second deadline and exact contiguous offsets/sequence; no chunk
refreshes it. Incomplete or malformed uploads are discarded with no reservation,
worker, proposal or resource action. Thirty-two socket slots bound document buffers
to at most 16 MiB total, released on completion/close/shutdown. No disk staging is
performed. The admission wait begins only after all bytes arrive.

Import validates source schema/revision/incarnations and the complete final graph
in immutable static context, then assigns successor identities from the current
committed definitions. It never trusts source identity metadata to resurrect an
old backend incarnation or skip a revision. The original client descriptor hashes
`["config", "import", SHA256(exact input bytes)]` with the same original expected
base, ID and membership as ordinary edits. File paths and stdin choice are absent.
Changed whitespace conflicts under the same ID. Known exact retries inspect their
own historical result before any new candidate is compiled. Ordinary resource
mutation frames cannot impersonate this import descriptor namespace.


## Scope-bound mutation failure reporting

Mutation waiters and verified origin retries explain published request facts
without changing them. Application errors are bound to the manager's actual
blocked reconciler/recovery target (ID, revision, complete digest), rather than
assuming that the latest committed value is the pending cleanup target. A newer
learned request cannot borrow an older cleanup failure. Historical applied facts
remain true after later coordinator/backend failures; unproven admission remains
pending/unknown. The diagnostic formatter performs no I/O or state transition.

A fatal storage/coordinator failure can stop normal scheduling before its next
CLI poll. Before stopping the manager or closing storage, shutdown revisits only
existing mutation waiters, queues their known pending/unknown result and root
recovery reason, and tries a nonblocking flush of the bounded response. It never
accepts new commands, waits for readers, retries persistence, releases fences or
cancels an uncertain write on the client's behalf. Partial/lost delivery retains
the client's existing unknown-transport behavior. Recovery still requires the
normal retained-journal and fresh cleanup/admission proof.
