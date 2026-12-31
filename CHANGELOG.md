# Changelog

## v1.2.0

- A silent host no longer stops resources on the other hosts. Leases are taken and renewed as soon as a majority agrees.
- One host can run all 32 resources. Previously renewals and releases failed above about 8.
- Service resources have an optional `force_kill` attribute: kill the service if it still runs when its lease ended. By default only systemd decides.
- Services may take as long to start and stop as their unit allows, instead of 5 seconds. Stopping `lcsd` waits for them; the packaged unit allows 120 seconds.
- After a failed stop is repaired, or its host restarted, the resource runs again. `resource clear-conflict` confirms that a dead host is off.
- Resources are no longer interrupted to move them to a host which cannot run them: one which is recovering, failed to start them, or lacks a resource they depend on. A recovering host no longer keeps resources stopped.
- An administrative stop waits for the `pre_stop` hook. Moves run it as well, which the manual promised but they skipped.
- A resource which repeatedly fails to start on one host is started on another. Previously only failures considered permanent had this effect.
- A group member which cannot start on any host no longer keeps the members below it stopped.
- Strict anti-affinity groups no longer put two members on one host because of their home nodes or a manual move. Such a move is refused with `group-conflict`. If there are not enough hosts, the member with the lower priority now stays stopped.
- A host which stalled while a `pre_start` hook ran no longer starts the service after its lease ended.
- `lcs resource move` answers when the resource runs on the target, or with the reason why it could not start, instead of before the start.
- Other hosts no longer show a slowly starting or stopping resource as active.
- `peer_timeout_ms = 0`, which never worked, is refused. `renew_ms = 0` is refused for new clusters; clusters upgraded from 1.1 keep it.
- Adding a resource no longer changes the order in unrelated groups, and default priorities no longer clash with explicit ones. The order of existing groups is kept by an upgrade.
- An address or systemd unit which another resource uses is refused with `backend-used`. Existing configurations which do so keep working, with a warning.
- The conflict check before adding a VIP waits its whole time, also when there is other traffic on the network.
- A VIP address which something else removed, such as a network restart, is added again within about a second. If that is impossible, the VIP moves to another host.
- Without `bind`, `lcsd` accepts IPv6 connections as well as IPv4. IPv6 sources must be listed in `allow_from`, as before.
- After a crash, leftover addresses and services are removed at once. Previously `lcsd` first waited for DNS, and ended when a name could not be resolved. Names of other hosts are now resolved in the background, until it succeeds.
- A SIGHUP while `lcsd` starts no longer ends it.
- `lcs status`, `lcs nrpe` and the metrics no longer report hosts as recovering, or a lost quorum, for a moment during every configuration change.
- After a crash of `lcsd`, an unfinished lookup of host names no longer occupies its port. The packaged unit was not affected.
- IPv6 VIPs can be used as soon as they are active. Before, services could not bind to them for another 1-2 seconds.
- `lcsd` can no longer hang on SIGTERM when nothing reads its log. Services also work with syslog enabled.
- A service which systemd restarts by itself is stopped before another host starts it, so it no longer runs twice. A reloading service keeps running.
- Once a host has cluster state, only the `[cluster]` section of its configuration file counts. Leftover or invalid other sections no longer prevent a start.
- The metrics endpoint waits for the request, so scrapes no longer fail with a reset connection when it arrives late or has long headers. Metrics of large clusters are complete, and all samples of a metric are together, as the format requires.
- `lcs` prints an error when `lcsd` closes the connection. Before, it could end without any message.
- With `--json`, commands print valid JSON also when `lcsd` cannot be reached and when a reported value is not valid text.
- A change is `rejected` instead of `unknown` when `lcsd` is not running or too old, because nothing was submitted.
- `lcs host add`, `host remove` and `cluster set` show the request ID when their outcome is open, and exit with 2 (pending) or 3 (unknown) as other changes do.
- `lcs config validate` checks a document like `config import`. It refused every document on hosts whose `lcs.conf` has no `[node]` sections.
- New resources need an address which a host can have, and a `.service` unit which can be started: `0.0.0.0/0`, multicast addresses or `app@.service` are refused. Existing ones keep running, with a warning.
- The `port` of the `[cluster]` section applies to all nodes without a port, as documented, also to those listed before it.
- While `lcsd` stops, it answers status commands and refuses others at once, instead of leaving them waiting while it used a full CPU core.
- When `lcsd` ends because of an internal error, it reports a failure, so that systemd starts it again.
- Commands in hooks react to a closed pipe as usual. Before, hooks inherited from `lcsd` that SIGPIPE is ignored.
- The messages of `lcs` are easier to understand and say what to do. `resource start`, `resource stop` and `resource clear-conflict` tell what they did instead of `operation completed`, and a move to a quorum-only host says that this is the reason.
- Lines in `lcs.conf` may have any length. Before, the rest of a line with more than 511 bytes, even of a comment, was read as another line. Names of resources and groups with more than 63 characters are refused; before, such a resource ran without a name.
- In a cluster which still uses its configuration files, a starting host votes only after leftover VIPs were removed, as it did for services. Losing quorum meanwhile no longer interrupts or forgets this clean-up.
- A `pre_stop` hook which waits for a cancelled hook no longer runs after the resource was stopped, when quorum or the lease is lost meanwhile.
- A host which was suspended stops its resources as soon as it continues, because its leases ended meanwhile. Before, it could keep them for up to `lease_ms` although another host ran them.
- A move no longer fails because the connection to a host which is not needed breaks while the lease is requested.
- Two healthy hosts no longer disconnect from each other when a configuration transfer between them was interrupted and the next one is refused, or when a third host sent them wrong data.
- A running resource is no longer interrupted when a host fails just after a configuration change was put in use, while another one is about to follow it.
- A stop which takes long is logged once. Before, the same line could be written up to 50 times per second.
- Control characters and invalid bytes, which may come from other hosts, are escaped in the log.
- After an upgrade of the Debian package, a running `lcsd` is restarted. Before, it stayed stopped until someone started it.
- `lcs.conf` is readable for root only, because it may contain the secret. An upgrade corrects this for files which contain one and have the permissions of earlier packages. `apt purge` deletes the configuration file and the cluster state.
- If the name of a host has several addresses, the others are tried when something else accepts the connection on the first one. Also with `lcs host add`.
- The manual describes how to replace a host with damaged state, rebuild a lost cluster from an exported configuration, continue an upgrade without a lost node, and go back to 1.1. Each procedure is an automated test.
- The manual, the man pages and the configuration template describe the released behaviour; notes about its development were removed from them.

- Broken or stalled storage no longer stops running hosts. Configuration changes wait until it works again; leases, moves and failover continue. The daemon also no longer waits for a stalled log. This also holds when storage stalls in the middle of a change, on the host itself or on a quorum-only host whose vote is needed.
- The number of configuration changes is not limited. Each host remembers the latest 128 for retries and status queries.

- Clusters no longer have to be described in the configuration file. With only `name` and optionally `secret` configured, `lcs cluster init` creates a cluster and `lcs host add/list/remove` manage its hosts at runtime, without interrupting running resources. Existing `[node]` sections are imported once after an upgrade.
- Changes submitted on two hosts at the same moment are both made, one after the other.
- A change needs any majority of working hosts. A host which stalls after its first answer, or a needed one which returns within about 20 seconds, no longer makes it end as `unknown`.
- A cluster secret may contain any characters. One which is not valid UTF-8 made `cluster init` and `host add` fail.
- Hook paths may contain any characters, as in 1.1. With one which is not valid UTF-8, `lcsd` did not start after an upgrade.
- A returning host catches up although the storage of another host hangs.
- Hosts have permanent numbers and quorum follows the agreed list. A new host counts only once it is synchronized. Dead hosts can be removed, also without a majority (`--force`), and learn about it when they return, also with `peers_only`, or at the latest from `lcs host add`.
- Commands and imports which would change nothing succeed without another configuration revision or runtime action.
- `lcs cluster set lease_ms=... renew_ms=... peer_timeout_ms=...` changes the lease timing of a running cluster without interrupting resources. The values in `lcs.conf` count only when a cluster is created or converted.
- A host which crashed during the automatic conversion and was removed before it returned now notices that, and can be added again.
- Kept established peer connections during dynamic definition changes, using monotonic generation envelopes and fresh resource synchronization to fence stale messages. Lease acquisition and renewal skip recovering non-voting peers so their unanswered requests do not delay a healthy majority.

- Added persistent dynamic `resource enable/disable`, separate from runtime start/stop, with enable initiating placement and disable draining resources.
- Classified backend failures: permanent start failures latch per node, temporary failures retry with capped backoff, and unsafe cleanup retains fences until verified or manually retried. Missing-interface VIP cleanup verifies actual address absence; runtime failures remain in RAM.
- Extended unreleased local status to format 1005 with separate enabled, runtime-stop and failure facts. Peer protocol remains 6 with released wire-5 rolling-upgrade support.

- Resource changes, restarts and catch-up now need only a quorum. Previously one unreachable full member blocked every definition change, and the waiting change also stopped unrelated running resources. An unreachable member's leases are given time to expire before anything replaced or added is started.
- A definition change no longer interrupts unaffected resources when members switch to it at slightly different times, and a proposal asks a briefly busy or reconnected member again instead of ending with an unknown result.

- Automatic conversion now gives the cluster a random UUID, agreed by all members and shown by `config status`. Members of different clusters are refused even when their names and secret match. Rolling upgrades from v1.1.x are unaffected: the UUID is created only after every member is upgraded.

- Fixed automatic conversion and recovery repeatedly restarting owner-stop collection when members reconnect after installing definitions. A reconnecting daemon is asked again within the same round; a restarted daemon still invalidates it. Members replacing cleanup evidence report pending rather than failed, and keep sessions alive between installation and admission. A repeated freeze answer no longer drops the connection to a healthy peer.

- New or changed VIP backends submitted through dynamic definition commands or import now require an existing interface on the submitting node. Missing links return `interface-not-found` with the resource/interface context and a CLI hint to list available links.
- Replaced unreleased text-based daemon/CLI errors with numeric diagnostic codes and structured context. The CLI supplies explanations and examples; JSON exposes stable diagnostic identifiers. Pending/unknown outcomes remain distinct, and detailed backend/storage diagnostics stay in daemon logs.

- Added runtime resource and group definition commands, policy changes, JSON validation/export/import, and distributed configuration with automatic conversion after all configured members finish upgrading. Human-maintained INI files remain unchanged.
- Peer wire protocol 6 is introduced in v1.2.0; the supported range remains 5–6 for rolling upgrades from v1.1.x.
- Validated binary rolling upgrade, real VIP and dependent systemd service operations, witness catch-up and full-cluster restart on three lab hosts. Activation showed a 16.583-second gap between successful ICMP replies; storage-stall isolation and broader failure testing remain outstanding (see `docs/lab-validation-2026-12-22.md`).

The following development notes record implementation stages; references to
unfinished work describe the state at that stage, rather than the final command
availability above.

- Added an explicit local request-fact journal core with immutable ID/base/value bindings, idempotent reservations, exact learned-decision observation, checksummed atomic persistence and monotonic worker imports. Added restart/process-exit, sync-uncertainty, corrupt/foreign state, conflict and capacity regressions. No automatic eviction or fabricated outcomes: worker/startup/transaction integration, completed-client outcomes and public mutation commands remain unfinished.

- Added offline `lcs [-c CONFIG] [--json] config validate FILE|-` using the shared strict resource JSON parser and static INI context. It validates both schemas, roles/groups/dependencies and size bounds without contacting a daemon or changing files/resources. The CLI now links the Jansson runtime already required by the package. Bulk import and public definition mutations remain unfinished.

- Added read-only `lcs config export [committed|applied]` for effective INI and activated JSON definitions, including recovery/blocked application. Large snapshots use bounded local chunks pinned to one value; clients reject incomplete/inconsistent streams before emitting stdout. Added strict codec, large-export and malformed-stream coverage. Public definition mutations, validation and bulk import remain unfinished.

- Connected learned-definition updates to the activated daemon manager and scheduler: apply through shared storage, old-definition drain, exact owner proof, remapping and fresh generation admission while full members remain running. Added projection repair and consecutive live replacement/creation/priority/deletion integration coverage. Placement/CLI mutations pause during application; failed cleanup proof stays blocked and uncertain persistence requires restart recovery. Public definition commands and automatic activation remain unfinished.

- Hardened explicit live definition application before manager integration: recheck latest-learned JSON publication at installation, require fresh matching-generation peer synchronization for admission, and fence all grants until the sequencer transfers its hold. Superseding decisions, failed admission, authority loss and shutdown cancel synchronization and retain fences. Added repair, stale-peer and cancellation regressions; normal live manager wiring remains unfinished.

- Added activated JSON configuration diagnostics to `lcs config status` and `--json`: local committed/applied/pending revisions and digests, recovery/admission state and blocked errors. JSON authority uses a distinct local response format; legacy INI status and peer metadata remain compatible. Dynamic definition commands remain disabled.

- Connected already-activated JSON catalogs to daemon startup and scheduler recovery, including differing pending revisions, historical cleanup, projection repair, exact owner barriers and fresh generation/quorum admission. CLI mutations and normal placement remain fenced during recovery; shutdown retains workers/storage until reaped. Added real three-process recovery/restart coverage. Automatic activation, missing-history recovery and normal live definition commands remain unfinished.

- Added explicit two-stage recovery admission: permit matching-generation restart sync under resource/configuration-vote fences, then require restart waiting, fresh peer synchronization and quorum before transferring the coordinator/owner network and releasing fences. New learning, authority loss and shutdown re-fence; successful transfer preserves private promises, request serials and the latest completion scope. Daemon startup/scheduler wiring remains unfinished.

- (Removed again: `resources.json`, a readable copy of the resources.) Recovery table installation required publication of the latest learned resources.json through the shared writer, including older pending targets, quorum-only nodes and idempotent retries. Added projection-error repair, superseded-completion and stopped-writer cancellation coverage while retaining catalog/lease fences. Automatic daemon startup and final generation/restart admission remain unfinished.

- Added the concrete fenced recovery table adapter: restore exact last-applied JSON definitions before listeners, validate pristine startup state, remap matching incarnation epochs/private grants/policies after verified cleanup, and reset new/replaced resources. Generation-session closure requires fresh owner proof; retries preserve promises without repeated remapping. Automatic startup, projection and generation/lease admission remain unfinished.

- Added an explicit nonblocking startup recovery controller using the shared catalog writer, asynchronous cleanup, exact all-full-member receipt barriers, fresh proof handoffs and a mandatory fenced table-installation callback. It handles differing pending revisions, checkpoint wake-up, repair retries and cancellation while keeping votes/leases fenced even when caught up. Automatic daemon startup/admission and missing-history transfer remain unfinished.

- Added a single-use startup-cleanup handoff after durable catalog progress, preserving owner request IDs and peer-instance observations while rebuilding exact scopes and discarding stale rounds/replies. Added a two-member recovery regression with separate stores and differing pending/applied targets; missing-history transfer and automatic manager/admission remain gated.

- Added an explicit recovery provider for differing old-generation owner scopes backed by physically cleaned retained snapshots. Exact digest/drain checks and send-time revalidation prevent fabricated or stale cleanup replies; APPLIED requires the exact current durable target. Missing-history recovery, differing-target coordination and automatic daemon admission remain gated.

- Added application catalog format 2 with two complete predecessor snapshots retained atomically by FINISH. Startup cleanup now covers historical backends/hooks and can restore exact completed scopes and the preceding completion record under a new instance before fresh all-member confirmation. Format-1 catalogs remain readable without invented history; missing-history/differing-generation catch-up and automatic startup/admission remain gated.

- Added an explicit startup cleanup runner using recovered last-applied backend definitions and old hooks in dependency order, with bounded asynchronous workers, retry/cancellation and catalog-bound completion. Verified cleanup can recreate a pending stop scope under a new daemon instance; completed-history recovery and automatic startup/admission remain unfinished. Backend and supervised hook process groups now terminate with their daemon to prevent late orphan work.

- Added exact all-full-member application confirmation before retiring old-owner stop receipts. A retained completion scope serves slow peers across subsequent transitions and is replaced only after every full member applies the next scope. Failed/expired collections retain receipts; restart/catch-up recovery and automatic application remain unfinished.

- Connected explicit old-owner stop collection to wire-6 peer message 38 and local drain callbacks for one pinned transition. Added bounded pending responses, retry/deadline handling, session-change invalidation, cleanup-failure revocation and a final pre-install proof check. Receipt release/history, startup recovery and automatic application remain unfinished.

- Added internal old-owner stop-proof primitives with exact catalog/drain scopes, pinned instance-bound receipts, strict message codecs and all-full-member collection. Missing peers, failed cleanup, conflicting evidence and timeouts cannot become success. Peer transport, receipt lifecycle, startup recovery and automatic application remain unfinished.

- Added an asynchronous learned-resource projection publisher through the shared configuration writer, including revision-bound completion, safe file replacement, retryable projection errors and an explicit local-adapter initializer. Distributed old-owner proof, startup reconciliation and automatic activation remain unfinished.

- Added explicit local application callbacks for definition fencing, backend drain with old hooks/dependency ordering, and incarnation-aware runtime remapping. Unchanged ownership/private promises are preserved, replacements start with fresh identity state, and existing leases cannot be extended through missing quorum/admission. Distributed old-owner proof remains a mandatory unfinished provider; startup recovery and automatic activation remain disabled.

- Added wire-6 resource-generation envelopes binding lease/state-sync/control traffic and voting heartbeats to the applied snapshot, membership and daemon instances before dispatch or RPC completion. Different generations retain configuration catch-up access without resource votes. Explicit install/admit APIs fence traffic around indexed-operation cancellation and durable matching applied state; live adapters and automatic activation remain unfinished.

- Added an internal reconciliation sequencer with durable cleanup intent, explicit backend/old-owner/install barriers, and a voting hold through durable application and generation admission. Pending cleanup survives newer checkpoints; quorum-only nodes skip backend work, and failed barriers or uncertain writes stay fenced. Live daemon adapters, startup reconciliation and automatic activation remain unfinished.

- Added wire-6 committed checkpoint pulls across revision gaps, with fixed deadlines, instance/membership/baseline binding and original majority validation. Catch-up retains higher promises and old applied/pending cleanup definitions, including delete/recreate identities, and shares the existing storage writer. Prepared nodes poll admitted peers after the durable readiness barrier; automatic activation and live resource application remain unfinished.

- Added an internal wire-6 configuration proposer that coordinates durable prepare/accept/learn operations, correlates instance-bound replies, and recovers complete previously accepted values. Fixed deadlines, duplicate-vote protection and unknown-outcome retries are covered by the three-node transport harness. Automatic activation, synchronization and live resource application remain unfinished.

- Added wire-6 configuration acceptor/learner messages with instance/proposer admission, bounded snapshot transfer, durable PROMISE/ACK/LEARNED replies and majority-decision validation. Session loss does not cancel an in-flight write; uncertain persistence reports outcome-unknown. Learned decisions keep further votes blocked until application catches up. Automatic network proposal, activation and dynamic commands remain unfinished.

- Connected explicit peer readiness collection to durable barrier persistence through the scheduler and shared configuration writer. Local PREPARE/ACCEPT jobs now have coordinator-level readiness/application gates and activation successor checks. Cancellation and shutdown retain storage until child exit; automatic migration, peer transaction votes and dynamic commands remain unfinished.

- Added explicit wire-6 readiness queries/replies with strict peer/instance admission, attempt correlation, and a fixed deadline for all-member collection. INI-only nodes reply not-ready without creating state; frozen definitions reject legacy resource reloads. Automatic initialization, activation, and live configuration mutation remain unfinished.

- Added the local durable all-member activation barrier and its shared storage worker, binding explicit readiness to the frozen baseline and every configured voter, including quorum-only members. Recovery validates barrier records before INI refresh; configuration voting remains blocked without proof or while local application is behind. Peer readiness exchange, automatic activation and live dynamic commands remain unfinished.

- Added background frozen-baseline initialization through the shared configuration storage worker. Initialization excludes INI refresh, publishes prepared handles only after successful child exit, and requires disk recovery after uncertain writes or cancellation. Automatic distributed activation remains unfinished.

- Added crash-safe local initialization for future dynamic activation: persist the complete frozen baseline before journal/catalog creation, resume partial initialization across restarts, and prevent INI refresh or missing-record regeneration after preparation. Coordinated automatic activation and dynamic mutation commands remain unfinished.

- Added negotiated wire-6 bootstrap metadata and read-only `lcs config status` with JSON output, reporting prepared and matching full definitions across configured members. Wire-5 HELLO, lease and reload compatibility is retained; matching metadata does not activate dynamic configuration or enable mutation commands. Wire 6 is labelled `unreleased` until its first release.

- Daemon startup now validates existing distributed agreement/application records before INI snapshot refresh or listener creation. Incomplete or unsupported distributed recovery blocks startup and preserves stored state instead of falling back to INI.

- Added background application-catalog begin/finish writes through the shared configuration storage worker, with monotonic result import and recovery after uncertain writes. Live dynamic configuration coordination remains unfinished.

- Fixed quorum-loss cleanup of asynchronous resource dependency chains: parent resources continue shutting down after dependent stops finish, instead of retaining active VIPs without quorum. Added a regression covering cleanup and recovery.

- Fixed final peer replies being discarded when readable data and connection closure arrive in the same epoll event, including committed configuration proofs needed by stale nodes.

- Added the local durable application catalog for future dynamic configuration, retaining old and pending backend definitions through cleanup/restart and planning incarnation/dependency drains. It is not yet connected to the daemon resource coordinator.

- Added schema-2 resource incarnation snapshots and successor validation for the future dynamic authority, including deletion/recreation and backend replacement identities persisted through agreement restart. Live activation and runtime message gating remain pending; legacy bootstrap still uses schema 1.

- Added the durable configuration-agreement core, majority proposal tracking, background storage workers, and bounded snapshot-transfer codecs. These are not yet connected to live peer transactions or activation; INI remains authoritative. Agreement hashing adds an OpenSSL libcrypto build dependency.
- Added the JSON resource snapshot and durable local bootstrap foundation for distributed configuration, including automatic preparation, background refresh after INI reload, and state-directory packaging. INI remains authoritative and runtime definition commands are not enabled yet. Building the daemon now requires Jansson development files.
- Added a validated internal candidate editor for future pcs-style resource and group commands, including affinity policies and revision checks. This is not yet exposed through the runtime CLI.
- Added optional `peers_only` source checking, disabled by default. When enabled, every node requires an explicit numeric IP address, incoming sources must match configured peers, and HELLO identities must match their source IPs. It works alongside `allow_from` and requires daemon restart to change.
- Added an incoming peer source-IP allowlist. Defaults accept RFC 1918 private IPv4 ranges only; configure `allow_from` for localhost, IPv6, or public peer networks, or set `0.0.0.0/0` to disable filtering for both address families. Disallowed sources are rejected before HELLO processing. Policy changes require daemon restart.

## v1.1.1

- Fixed a reconnect loop after failed resource acquisition: tentative epochs remain private voter state, valid ownership observations can recover without weakening voter promises, and stale lease announcements no longer disconnect peers. Lease and state broadcasts now wait for the peer handshake to complete.
- Added terminal colors to `lcs status` and `lcs resource list`: green for healthy states, red for unavailable or failed states, and yellow for transitional or administratively stopped states. Use `--no-colors` to disable colors. Redirected output, JSON, and `nrpe` remain plain.
- Added deterministic lease and handshake regression coverage, a grouped IPv4/IPv6 rolling-restart integration test, and unit-test execution in CI.
- Peer wire protocol remains version 5, compatible with v1.1.0.

## v1.1.0

### Highlights
- Added dynamic configuration reload support and improved handling for rolling upgrades.
- Made resource backend operations asynchronous, which reduced blocking during VIP probing and worker cancellation.
- Introduced systemd-oriented worker integration and improved resource lifecycle handling.
- Added and refined resource management features, including new resource types, dependencies, and better move behavior.
- Strengthened cluster safety and recovery: startup consistency checks, node quarantine after restart, improved brain-split handling, and more robust state synchronization.
- Added a new CLI server interface with JSON output, plus expanded configuration, packaging, and documentation.

### Notable changes
- Config reload and startup validation now verify consistency before the cluster becomes active.
- Managed resources are stopped cleanly on startup and removed properly on shutdown.
- Resource moves are faster and more reliable, and quorum grant handling was added.
- VIP and resource operations are now handled asynchronously, improving responsiveness and reducing deadlock risk.
- New examples and docs were added for systemd service deployment, configuration, and cluster setup.

## v1.0.4

### Highlights
- Added scheduler-related improvements and cleanup work.
- Expanded example clusters and documentation for grouped and localhost-based deployments.
- Added NRPE support and related integration coverage.
- Improved logging and signal handling for better operational visibility.

### Notable changes
- The daemon and peer handling were adjusted to better support cluster operation and lifecycle behavior.
- The resource and scheduler layers were refined to improve control flow and coordination.
- New hook examples and config validation coverage were added.

## v1.0.3

### Highlights
- Improved packaging and RPM support.
- Added quorum age handling and related reliability improvements.
- Cleaned up redundant logging and adjusted protocol behavior.

### Notable changes
- Packaging scripts and service definitions were updated for smoother installation and operation.
- Cluster and lease logic saw small but meaningful robustness improvements.
- Utility support was added to better handle shared helper behavior.

## v1.0.2

### Highlights
- Added resource grouping support, including grouped resource movement and anti-affinity behavior.
- Introduced better config parsing and validation for grouped resources.
- Added comprehensive integration tests around groups, hooks, and cluster behavior.
- Expanded example configurations to demonstrate simple, grouped, and IPv6 clusters.

### Notable changes
- Grouped resources can now move together or obey anti-affinity constraints as configured.
- Hooks and resource management behavior were refined.
- Cluster, lease, move, and peer logic were adjusted to support the new grouping semantics.

## v1.0.1

### Highlights
- Major refactor of core cluster and lease logic.
- Added a new move engine and scheduler support.
- Expanded integration coverage for failover, remote moves, and restart scenarios.
- Improved local client and resource handling.

### Notable changes
- The internal architecture was reorganized to make resource movement and scheduling more structured.
- Failover and lease coordination behavior became more testable and robust.
- Metrics, logging, and peer communication were adjusted as part of the refactor.

## v1.0.0

### Highlights
- Initial public release of the project.
- Introduced the core clustering model: leases, peer communication, VIP/resource management, local client access, metrics, and basic daemon behavior.
- Included early integration tests and packaging support.

### Notable changes
- Established the baseline architecture for cluster membership, resource ownership, and lease handling.
- Added the initial command-line and daemon components used throughout later releases.
