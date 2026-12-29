# LCS — Lease-based Cluster Service

LCS is a lightweight high-availability daemon that manages resources such as virtual IP addresses (VIPs) and systemd services across a cluster of Linux nodes. Ownership of each resource is controlled by a short-lived lease that must be continuously renewed by a majority of voting nodes. When a node loses quorum or crashes, the lease expires and another eligible node takes over.

`lcsd` is the cluster daemon. `lcs` is the CLI used to query and control the local daemon.

The daemon prepares a local JSON resource snapshot while the cluster uses INI
authority. Once every configured member supports wire 6 and advertises matching
definitions, it automatically locks the baseline, drains old resources, collects
readiness and agrees on JSON activation. Admitted full members then resume hosting
and allow dynamic resource commands. Mixed-version clusters retain INI operation.
See [resource JSON and storage](resource-json.md) for
the current implementation stage, build dependencies, state paths, and recovery
behavior. Use `lcs config status` or `lcs --json config status` to inspect
prepared definitions across members. Matching snapshots do not enable dynamic
authority. Already
activated durable catalogs can resume through fenced startup recovery, as
described in [activated startup recovery](resource-json.md#activated-startup-recovery).
For those catalogs, `lcs config status` also shows local durable committed,
applied and pending revisions/digests, recovery state, admission and cleanup
errors. Peer entries remain advisory preparation metadata. Dynamic definition
commands are available on admitted JSON full members with healthy request history;
see [runtime definition commands](resource-json.md#runtime-definition-commands).
Use `resource create/update/delete`, `resource group add/remove/delete` and group
policy updates with `--request-id` and optional expected-base checks. Mutation
results use exits 0 applied, 1 rejected, 2 pending and 3 unknown.
Daemon responses carry stable diagnostic codes and context; the CLI supplies
human explanations and relevant examples. In JSON, use `code`/`error_code` for
scripts rather than matching `reason` text. See [CLI diagnostic codes](cli-diagnostics.md).
Coordinated initialization now seals required request history before preparation.
A format-2 prepared intent with missing/corrupt history fails before listeners;
retain/recover its state. Automatic upgrade activation uses this history after
all-member capability, definition, freeze and readiness checks. See [initialization history](resource-json.md#required-request-history-during-initialization).

Automatic initiation also waits for every member's legacy startup cleanup and
lease-voting recovery to complete. A failed startup cleanup can retry before
migration locks and resource-frame fences are installed.

A node restarting from a durable resource freeze can rejoin wire-6 coordination
with voting, resource placement and mutations fenced. It restores the retained
baseline before startup cleanup, reports `application_state: frozen` in
`lcs --json config status`, and exports that baseline through `lcs config export`.
Later valid INI resource edits do not replace it. Existing durable freezes resume
local initialization after fresh confirmations from every configured member,
including quorum-only voters. Pristine prepared nodes retain their journals and
resource fences across restart. Ordinary INI startup now initiates durable locking
after all-member capability and matching-definition checks; local preparation
alone does not enable dynamic commands.

After local preparation of an existing durable freeze, the scheduler automatically
collects readiness from every configured member and persists its barrier.
`config status` can report `all-member readiness persisted; awaiting activation`
while retaining frozen INI authority and resource/mutation fences. A valid barrier
over revision-zero history also permits recovery of retained promises, request
reservations and an accepted activation value with its exact request identity,
without rewriting records or inferring commitment. In-memory
collection timeouts can retry; uncertain persistence requires disk recovery.
A learned revision-one activation can resume initial application after restart
or on a running frozen node without restarting,
using retained baseline cleanup, old-owner proof and fresh sync/quorum before
admission. During baseline cleanup, local diagnostic format 6 reports JSON
authority with committed revision 1, applied revision 0 and admission disabled;
cleanup failures remain visible as blocked. After an existing durable freeze
reaches readiness, a full member automatically
proposes the unchanged baseline's schema-2 activation through majority agreement.
Retries use fresh request IDs and higher ballots, preserving unknown reservations
and recovering accepted values. Quorum-only members never initiate proposals.
Ordinary INI startup now starts durable locking automatically once every
configured member supports wire 6 and advertises matching complete definitions.

An explicit durable freeze of a running INI generation blocks new acquisitions.
Every member, including quorum-only voters, must confirm its durable reload lock
before owners drain. Existing unexpired leases may renew while those confirmations
are collected. The subsequent drain uses the retained hooks and dependency order;
a lock confirmation alone cannot authorize initialization.
FROZEN acknowledgements and local initialization wait for cleanup, workers and
lease state to drain. Failed cleanup remains frozen and is reported by
`config status`; repair/restart retains the baseline. Quorum-only nodes execute
no backends. Automatic first-freeze initiation includes quorum-only members in the capability
and definition checks; offline, unknown or older members block it. See [the live drain contract](dynamic-config-agreement.md#draining-a-running-ini-generation-after-freezing).

Use `lcs config request-status ID` or `lcs --json config request-status ID` to
inspect a request's published local reservation/commit/admission facts. `committed` means
its consensus decision was recorded, not resource application or final client
success. `applied` records that this node actually completed configuration admission
and persisted its receipt; it is historical completion, not current resource health
or an acknowledgement from every peer. `reserved` leaves its eventual outcome unknown; `unknown` is not rejection,
abort or permission to reuse the ID. Missing/poisoned history is identified
explicitly. This read-only query remains available during recovery and transitions;
see [request facts](resource-json.md#inspecting-a-requests-local-facts).
Mutation failure reasons include the bound cleanup or storage error
when available, with repair instructions. Commitment with blocked admission stays
pending; uncertain persistence stays unknown. An older/newer request's failure
cannot change a recorded historical applied result. See
[mutation failure diagnostics](resource-json.md#mutation-failure-diagnostics).
Use `lcs config export` to save locally committed resource/group JSON, or
`lcs config export applied` for locally applied definitions. With INI authority
both export effective running definitions at revision zero. Export is read-only
and available during recovery and blocked application; `--json` gives the same
document. See [export details](resource-json.md#exporting-definitions).
Use `lcs --request-id ID [--expected-revision N] config import FILE|-` for an
atomic complete resource/group replacement on an admitted JSON full member.
Import validates the whole document and assigns the next revision/identities;
missing definitions are deleted. Retry requires the exact original file bytes.
See [atomic bulk import](resource-json.md#atomic-bulk-import).
Use `lcs --config /path/node.conf config validate FILE` for offline validation
against that cluster's static context, or omit `--config` to use `/etc/lcs/lcs.conf`.
`FILE` may be `-` for stdin; `--json` reports validity, revision and counts or an
error. This checks document validity without contacting the daemon, running
resources/hooks or changing state. It does not establish live transaction
eligibility. See [validation details](resource-json.md#validating-a-document-offline).
After startup recovery, activated nodes apply newly learned definitions live.
Local mutations and automatic placement pause during that transition while
backend, hook, lease and peer work continue. Transport failures retain
fences for retry; failed backend cleanup requires repair and verified restart
cleanup. See [live application](resource-json.md#activated-startup-recovery).

---

# Node roles

Every node listed in the configuration is a voting cluster member. All voting members participate in quorum, lease grants, lease renewal, and cluster-state decisions. There is no dedicated arbiter and no single lease authority.

**full-member** — can vote and can run resources such as VIPs and services. Every full-member is eligible to host every configured resource.

**quorum-only** — can vote and participates in leases, but never runs resources or activates VIPs. This role is intended for arbiter-style placement in small clusters—for example, two full-member nodes plus one quorum-only node—without requiring a third full server.

Quorum is calculated as `floor(voting_members / 2) + 1`. In a 3-node cluster any two nodes form quorum, regardless of their roles.

---

# Hosts

A host with neither `[node]` sections nor saved cluster state is *waiting*: it does not vote or run anything, and answers only requests to create or join a cluster.

| Command | Effect |
|---------|--------|
| `lcs cluster init [address=ADDRESS]` | Create a cluster with this host as its only member. `address` is needed only when other hosts use `peers_only`. |
| `lcs host add ADDRESS [port=PORT] [role=full-member\|quorum-only]` | Add the waiting host at `ADDRESS`, a name or IP which all other members can reach. Run it on a full member. |
| `lcs host list` | Show all hosts with their permanent number, role, state and address. |
| `lcs host remove NAME` | Remove a host. Run it on another full member. |
| `lcs cluster set KEY=VALUE...` | Change `lease_ms`, `renew_ms` or `peer_timeout_ms` of the running cluster, see [Lease timing](#lease-timing). |

The cluster `name` and `secret` must be the same on both sides when a host is added. Afterwards a random cluster UUID identifies the cluster. A new host takes its lease timing from the cluster, not from its file. Its name is `node` from its file, or else its fully qualified host name.

A new host first copies the configuration and counts for quorum only once it is connected and up to date. If `lcs host add` is interrupted, run it again. Running resources are not interrupted by adding hosts, nor by removing hosts which do not run them.

Hosts are changed one at a time and need quorum. Mind how it changes with the size of the cluster:

| Voting hosts | Votes needed | Hosts that may fail |
|--------------|--------------|---------------------|
| 1 | 1 | 0 |
| 2 | 2 | 0 |
| 3 | 2 | 1 |
| 4 | 3 | 1 |
| 5 | 3 | 2 |

Two hosts are therefore less available than one. Add a third one, `quorum-only` if it should not run resources.

## Removing a dead host

`lcs host remove NAME` also works when the host is down. Resources it ran start elsewhere after its last lease expired. If it comes back later, the other hosts tell it that it was removed: it stops everything and waits. It keeps its old state in the `removed` subdirectory of the state directory. Add it again with `lcs host add`; it gets a new number. `lcs host add` then first waits until the host has noticed its removal.

A reinstalled host, or one whose state directory was lost, is a new host. Remove the old entry first, then add it.

## Lost majority

If so many hosts are permanently lost that no quorum is left, name all of them on one remaining host:

```
lcs host remove server1 server2 --force
```

Run this on one host only, and only if the removed hosts are really down: hosts which still run and see each other would continue as a second cluster and could activate the same addresses.

## Clusters upgraded from 1.1

Hosts from `[node]` sections are imported in alphabetical order and get the numbers 1, 2, 3 and so on. All commands above work once every node was upgraded. From then on only the `[cluster]` section of `lcs.conf` counts. All other sections may be deleted; leftovers are ignored, even invalid ones. Only `address` and `port` in the `[node]` section of an original host are still used, by the node whose file contains them. Lease timing also belongs to the cluster now, see [Lease timing](#lease-timing); different values in a file are ignored and mentioned in the log.

---

# Recovery

With the packaged configuration file, a host keeps its cluster state in `/var/lib/lcs`. With another file `/path/x.conf` this is `/path/x.conf.state`. `lcs config export` shows the resources.

**Do not restore `/var/lib/lcs` from a backup or snapshot, and do not copy it to another host.** It contains what this host has promised to the others. Clear it instead and add the host again, as described below. What is worth backing up is the exported configuration:

```
lcs config export > lcs-backup.json
```

To *clear the state* of a host means, while `lcsd` is stopped there:

```
rm -rf /var/lib/lcs/*
```

## One host does not start, or lost its state

`lcsd` refuses to start with missing or damaged state instead of guessing. The other hosts keep running. Replace the host:

1. On another host: `lcs host remove NAME`. Use `--force` if there is no quorum, for example in a cluster of two.
2. On the affected host: stop `lcsd` and clear its state. Delete all sections except `[cluster]` from `lcs.conf`.
3. Make sure that it does not run anything of the cluster any more, since `lcsd` no longer knows what it ran: no virtual IP in `ip addr`, no managed service. Rebooting is the simplest way.
4. Start `lcsd`, then run `lcs host add ADDRESS` on another host.

## All hosts lost their state

1. On every host: stop `lcsd`, clear the state, delete all sections except `[cluster]`, check that nothing of the cluster is still running, and start `lcsd`.
2. On one host: `lcs cluster init`, then `lcs host add` for each other host. Use the same host names as before if resources have a `home_node`.
3. On the same host: `lcs config import lcs-backup.json`. It does not include the lease timing; if you had changed it, repeat `lcs cluster set`.

## A host is lost during the upgrade from 1.1

The conversion after the last node was upgraded needs every node listed in the files. If one is lost at that moment, the others wait for it: `lcs config status` keeps showing `Resource configuration: INI`, and resources may be stopped or run without failover. Normally bring that node back; the conversion then continues by itself. If it is lost for good:

1. Stop `lcsd` on all remaining nodes.
2. On each of them clear the state and delete the `[node]` section of the lost node, and references to it, from `lcs.conf`.
3. Start `lcsd` on all of them. They convert without the lost node, which can be added later with `lcs host add`.

## Going back to 1.1

Before the last node is upgraded, simply install the old version again on the upgraded nodes. Nothing was converted yet.

Afterwards all nodes have to go back together, because the versions no longer work with each other:

1. Save the configuration with `lcs config export`.
2. Stop `lcsd` on all nodes.
3. Check `lcs.conf` on every node. Version 1.1 knows only what is in this file, and upgrading does not change it. Add the hosts and resources which were created or changed with commands, and remove settings which 1.1 does not know, such as `allow_from` and `peers_only`.
4. Install the old version on all nodes and start it.

Before upgrading again, clear the state on every node. Otherwise the hosts continue with the configuration from before the downgrade.

---

# Configuration

Configuration uses an INI-style file. New clusters need only `name` and optionally `secret` in the `[cluster]` section, the same on every host; see [Hosts](#hosts). `[node]`, `[group]`, `[vip]` and `[service]` sections describe a whole cluster in the file. They are imported once, when all listed nodes run version 1.2 or newer, and ignored afterwards. Comments starting with `#` or `;` may be whole-line comments or inline comments after values.

## `[cluster]`

| Key | Required | Default | Description |
|-----|----------|---------|-------------|
| `name` | yes | — | Cluster name. Must be identical on all nodes. |
| `node` | with `[node]` sections | fully qualified host name | Local node name, at most 63 characters. Must match one `[node NAME]` section if there are any. |
| `bind` | no | *(all addresses)* | Local bind address for daemon-to-daemon TCP. Without it, `lcsd` accepts IPv6 and IPv4. |
| `allow_from` | no | `10.0.0.0/8,172.16.0.0/12,192.168.0.0/16` | Comma-separated source CIDRs accepted on the peer TCP listener. `0.0.0.0/0` disables filtering for both IPv4 and IPv6. Changes require restart. |
| `peers_only` | no | `false` | Additionally require an incoming source to match a configured remote node IP, and HELLO's claimed node to match that source. Requires an explicit numeric `address` for every node. Changes require restart. |
| `socket` | no | `/run/lcs/lcsd.sock` | Unix socket path for the local CLI. |
| `pidfile` | no | *(none)* | Pidfile path, used only with `--daemonize`. |
| `secret` | no | *(none)* | Shared cluster secret verified during peer handshake. |
| `port` | no | `3322` | Default daemon-to-daemon TCP port. |
| `lease_ms` | no | `5000` | Lease duration in milliseconds. |
| `renew_ms` | no | `1000` | Lease renewal interval in milliseconds. Must be less than `lease_ms`, and not zero. Clusters upgraded from 1.1 may keep zero, which renews without a pause. |
| `peer_timeout_ms` | no | `5000` | Time in milliseconds before an unresponsive peer is considered down. Must not be zero. |
| `probe_count` | no | `3` | Number of ARP / Neighbor Discovery probes and announcements. |
| `probe_timeout_ms` | no | `300` | Per-probe conflict-detection wait in milliseconds. |
| `hook_timeout_ms` | no | `5000` | Maximum time in milliseconds allowed for each VIP hook to complete. |
| `syslog` | no | `true` | Send log output to syslog. |
| `vip_backend` | no | `netlink` | VIP address management backend: `netlink` or `ip`. |
| `metrics` | no | `true` | Enable the Prometheus metrics HTTP endpoint. |
| `metrics_bind` | no | `127.0.0.1` | Bind address for the metrics endpoint. |
| `metrics_port` | no | `9120` | TCP port for the metrics endpoint. |

## `[node NAME]`

| Key | Required | Default | Description |
|-----|----------|---------|-------------|
| `role` | yes | — | `full-member` or `quorum-only`. |
| `address` | when `peers_only = true` | node name | Peer address: IPv4, IPv6, or hostname. With `peers_only`, every node must explicitly supply a numeric IPv4/IPv6 address. |
| `port` | no | cluster `port` | TCP port override for this peer. |

## `[group NAME]`

| Key | Required | Default | Description |
|-----|----------|---------|-------------|
| `type` | yes | — | `keep-together` or `anti-affinity`. |
| `mode` | yes | — | `strict` or `best-effort`. |

`keep-together` prefers all VIPs in the group on the same full-member. In `strict` mode, lower-priority VIPs remain down if they cannot be placed with the active group owner. In `best-effort` mode, LCS prefers co-location but may temporarily place VIPs independently.

`anti-affinity` prefers VIPs in the group on different full-members. In `strict` mode, lower-priority VIPs remain down when there are not enough online full-members. In `best-effort` mode, LCS prefers separation but may place multiple VIPs on the same node if needed.

A `strict` anti-affinity group comes before home nodes: a VIP does not go home while another member runs there, and VIPs without a free home avoid the home nodes of the others if possible. `lcs resource move` to a node which runs another member is refused; move or stop that one first. Only a resource with `depends_on` ignores the group, because it always runs with the resources it needs. While a node runs 1.1, home nodes and manual moves still come first.

Higher-priority members start first. A member which cannot start on any node, because it is broken, stopped, or waits for such a resource, does not hold up the others. Once repaired, it starts when the rules of the group allow it; running members are not stopped for it.

Group placement is enforced during automatic VIP placement and during periodic rebalance. Rebalance is deterministic: only the first online full-member by sorted node name starts automatic group moves, and only one rebalance move runs at a time. Automatic rebalance uses the same controlled move machinery as `lcs resource move`, so the old owner releases first, the cluster records a newer lease epoch, and the target activates only after it obtains a majority lease.

For best-effort anti-affinity, if multiple group VIPs temporarily run on one node because too few full-members were online, LCS moves lower-priority VIPs away when another full-member becomes available. For keep-together, if grouped VIPs end up split across full-members, LCS moves lower-priority VIPs to the active owner of the highest-priority grouped VIP.

For `keep-together` groups, a manual `lcs resource move` request for any group member is redirected to the highest-priority member first. This prevents a lower-priority follower from being moved away and then immediately moved back by rebalance.

## `[vip NAME]`

| Key | Required | Default | Description |
|-----|----------|---------|-------------|
| `address` | yes | — | VIP address in CIDR notation, e.g. `192.0.2.10/32` or `2001:db8::10/128`. |
| `interface` | yes | — | Linux interface on which the VIP is added and probed. `ip` display names like `bond1.3675@bond1` are accepted and normalized to the kernel interface name before `@`, for example `bond1.3675`. |
| `group` | no | — | Group name from a `[group NAME]` section. |
| `priority` | no | lowest free numbers | Positive integer priority inside the group. Higher numbers are higher priority. Priorities must be unique within a group. Resources without one get the lowest free numbers, higher for names which sort earlier. |
| `home_node` | no | — | Preferred full-member node for this VIP. |
| `depends_on` | no | — | Comma-separated resource names that must be active on the same node before this resource can start. |
| `pre_start` | no | — | Absolute path to a script run after the lease is obtained but before the conflict check and VIP add. |
| `post_start` | no | — | Absolute path to a script run after the VIP is activated and announced. |
| `pre_stop` | no | — | Absolute path to a script run before planned VIP removal. |
| `post_stop` | no | — | Absolute path to a script run after planned VIP removal. |

If `home_node` is set, LCS places and rebalances the VIP back to that node whenever the node is online. It does not move a running resource there while the node is recovering, while a resource it depends on runs elsewhere, or for 5 minutes after a start failed there. `resource start` on that node ends the 5 minutes. If `home_node` is not set, ungrouped VIPs keep the existing behavior and remain wherever they were last placed unless failover moves them. A manual `lcs resource move` away from the home node blocks automatic return for that VIP; a later manual move back to the configured home node clears the block.

## `[service NAME]`

Service resources are systemd units managed over D-Bus. They use the same placement fields as VIPs: `group`, `priority`, `home_node`, `depends_on`, and the hook fields.

| Key | Required | Description |
|-----|----------|-------------|
| `systemd_unit` | yes | Systemd `.service` unit name, for example `nginx.service`. |
| `force_kill` | no | `true` kills the service with SIGKILL if it still runs when its lease ended. Default `false`: only systemd decides. |

Systemd service support is enabled by default on systems with `libsystemd` development headers installed. Build `lcsd` with `make WITH_SYSTEMD=0` to explicitly disable service operations. Without systemd support, service resources parse but cannot be started, stopped, or health-checked.

The managed unit should not be enabled to start independently on every node. LCS should be the actor that starts and stops it, otherwise systemd may run it outside the cluster lease.

LCS also replaces `Restart=` in the unit: when the service ends, LCS cancels the waiting restart and starts the service again on an eligible node.

The unit itself limits how long a start or a stop may take (`TimeoutStartSec=`, `TimeoutStopSec=`; 90 seconds by default). LCS waits for that and renews the lease meanwhile. `hook_timeout_ms` applies only to hooks. If a service may take longer than about 100 seconds to stop, also raise `TimeoutStopSec=` of `lcsd.service`, which is 120 seconds.

A host which loses contact with the majority stops its services, and another host starts them about `renew_ms` after the lease ended. A service which needs longer to stop then runs on both hosts for a while. If that is worse than a hard end, for example with shared storage, set `force_kill`:

```sh
lcs resource update app force_kill=true
```

LCS then kills all processes of the unit when the lease ended, also if no other host is left to take over. Planned stops, moves and configuration changes are never cut short, because the other hosts wait for them. The change does not restart the service. In a configuration file, use the key only when no host runs 1.1 any more, which does not know it.

## Resource dependencies

`depends_on` declares hard resource dependencies. A resource starts only after all
listed dependencies are active on the same node. When a dependency stops, moves,
or is released during shutdown, LCS releases local dependents first, so shutdown
order is the reverse of startup order.

Multiple dependencies are comma-separated, and chains are supported. For example,
if `worker` depends on `app` and `app` depends on `web-vip`, startup order is
`web-vip`, then `app`, then `worker`; stop order is `worker`, then `app`, then
`web-vip`. Configuration validation rejects unknown dependencies,
self-dependencies, and dependency cycles.

### VIP hooks

Hook scripts are executed directly with `exec`, not through a shell. The following environment variables are provided to each hook:

`LCS_CLUSTER`, `LCS_NODE`, `LCS_RESOURCE`, `LCS_RESOURCE_TYPE`, `LCS_SYSTEMD_UNIT`, `LCS_VIP`, `LCS_ADDRESS`, `LCS_INTERFACE`, `LCS_EVENT`, `LCS_EPOCH`, `LCS_LEASE_ID`, `LCS_HOOK_TIMEOUT_MS`

Hooks must be foreground programs that wait for their work to finish. A process
group supervisor cancels the hook and its foreground child commands on timeout,
cancellation or daemon exit. Hook workers do not keep daemon sockets/storage
open. Stop hooks should be idempotent because cleanup may need to repeat them.

The startup cleanup runner for an already-activated durable catalog also
sets `LCS_RECOVERY=1` and `LCS_CONFIG_REVISION` to the last-applied revision.
Recovery uses saved applied and retained predecessor definitions with epoch/lease
ID zero, since ownership is unknown. Retained stop-hook programs must remain
usable and idempotent while recovery records reference them. A failing or missing hook of an earlier definition is only logged once the resource is confirmed stopped. See [startup cleanup](dynamic-config-application.md#explicit-startup-backend-cleanup).

A hook must exit with status `0` to be considered successful. If `pre_start` fails or times out, activation is aborted and the lease is released. If `pre_stop` fails or times out, the failure is logged but the VIP is still removed. An administrative stop and a move wait for `pre_stop`. Hook execution runs asynchronously in the daemon event loop, so peer communication and lease renewal continue while a hook is running. If quorum is lost or the local lease expires during a hook, `lcsd` skips any remaining stop hooks and removes the VIP immediately.

---

# Running the daemon

## `lcsd` command line

Usage:

```
lcsd [--version]
lcsd [-c CONFIG|--config CONFIG] [--daemonize] [--no-syslog] [--no-timestamp] [-v|--verbose] [-vv] [-vvv] [-vvvv]
```

Options:

| Option | Description |
|--------|-------------|
| `-c CONFIG`, `--config CONFIG` | Read daemon configuration from `CONFIG`. If omitted, the compiled default is `/etc/lcs/lcs.conf`, but production units should pass this explicitly. |
| `--daemonize` | Fork into the background. Foreground mode is the default and is recommended under systemd. |
| `--no-syslog` | Disable syslog output. Use this under systemd to avoid duplicate log lines because journald already captures foreground stderr. |
| `--no-timestamp` | Disable timestamps in foreground stderr output. Use this under systemd because journald already adds timestamps. |
| `-v`, `--verbose` | Increase log verbosity by one level. Can be repeated as `-vv`, `-vvv`, or `-vvvv`. |
| `--version`, `-V` | Print the daemon version and exit. |
| `--help`, `-h` | Print usage information and exit. |

Verbosity levels are cumulative:

| Level | Example | Typical use |
|-------|---------|-------------|
| `0` | *(no flag)* | Normal operational logs. |
| `1` | `-v` | Lease decisions, peer state, and useful debug messages. |
| `2` | `-vv` | Placement decisions and more detailed state-machine messages. |
| `3` | `-vvv` | Lower-level peer/RPC debugging. |
| `4` | `-vvvv` | Very noisy scheduler and placement skip details. |

Exit status:

| Code | Meaning |
|------|---------|
| `0` | Clean exit, `--help`, or `--version`. |
| `1` | Runtime startup failure, such as invalid config, bind failure, daemonization failure, or setup failure. |
| `2` | Invalid command-line arguments. |

## Systemd (recommended)

The package installs a systemd unit that runs `lcsd --no-syslog --no-timestamp` as a simple service. No pidfile is required. `--no-syslog` avoids duplicate journald entries because systemd already captures foreground stderr. Enable and start the service with:

```
systemctl enable --now lcsd
```

## Foreground / debugging

Running `lcsd` without `--daemonize` keeps the process in the foreground and writes logs to stderr:

```
lcsd --config /etc/lcs/lcs.conf
```

Use `--verbose` for detailed debug output covering state changes, quorum events, lease decisions, VIP operations, and conflict detection.

## Daemonized

```
lcsd --daemonize --config /etc/lcs/lcs.conf
```

Set `pidfile` in the configuration if you want `lcsd` to write a pidfile in this mode.

---

# Local CLI

`lcs` communicates with the local `lcsd` through the configured Unix domain socket (default `/run/lcs/lcsd.sock`). Only `lcs host add` also connects to another host, to the TCP port of the host being added.

## `lcs` command line

Usage:

```
lcs [--version]
lcs [-s SOCKET|--socket SOCKET] status
lcs [-s SOCKET|--socket SOCKET] nrpe
lcs [-s SOCKET|--socket SOCKET] reload
lcs [-s SOCKET|--socket SOCKET] cluster init [address=ADDRESS]
lcs [-s SOCKET|--socket SOCKET] host add ADDRESS [port=PORT] [role=full-member|quorum-only]
lcs [-s SOCKET|--socket SOCKET] host list
lcs [-s SOCKET|--socket SOCKET] host remove NAME [--force]
lcs [-s SOCKET|--socket SOCKET] resource list
lcs [-s SOCKET|--socket SOCKET] resource move RESOURCE NODE
lcs [-s SOCKET|--socket SOCKET] resource start RESOURCE
lcs [-s SOCKET|--socket SOCKET] resource stop RESOURCE
lcs [-s SOCKET|--socket SOCKET] resource enable RESOURCE
lcs [-s SOCKET|--socket SOCKET] resource disable RESOURCE
lcs [-s SOCKET|--socket SOCKET] resource clear-conflict RESOURCE
```

Options:

| Option | Description |
|--------|-------------|
| `-s SOCKET`, `--socket SOCKET` | Connect to this local `lcsd` Unix socket instead of `/run/lcs/lcsd.sock`. Useful for tests, multiple local daemons, or non-default packaging paths. |
| `--version`, `-V` | Print the CLI version and exit. |
| `--no-colors` | Disable terminal colors. |
| `-v`, `--verbose` | Show request IDs, committed values and permanent start-failure explanations. `-vv` is also accepted. JSON diagnostics are always complete. |
| `--help`, `-h` | Print usage information and exit. |

Commands:

| Command | Description |
|---------|-------------|
| `status` | Print cluster quorum, node status, VIP state, ownership, epochs, group metadata, and conflict details as seen by the local daemon. |
| `nrpe` | Print one monitoring-plugin style line and exit with Nagios-compatible status codes. |
| `reload` | Refresh cached peer DNS addresses and ask the local daemon to begin the same coordinated resource-configuration reload as `SIGHUP`. DNS failures retain the previous cache. |
| `cluster init`, `cluster set`, `host add`, `host list`, `host remove` | Create a cluster, change its timing and manage its hosts, see [Hosts](#hosts). |
| `resource list` | Print a compact resource-only view. |
| `resource move RESOURCE NODE` | Request a controlled cluster-level handoff of `RESOURCE` to `NODE`. The target must be an online `full-member`. |
| `resource start RESOURCE` | Clear a runtime administrative stop and retry a local permanent start failure. Persistent policy must be enabled. |
| `resource stop RESOURCE` | Administratively stop a resource in cluster memory and release it through the normal stop path, including hooks. The stop is not persisted across a full cluster restart. |
| `resource enable RESOURCE` | Persistently enable a disabled dynamic definition and allow normal placement. Already enabled succeeds without changes; use `resource start` to clear runtime stops/failures. |
| `resource disable RESOURCE` | Persistently disable a dynamic definition and drain it through normal stopping. Survives a full cluster restart. |
| `resource clear-conflict RESOURCE` | Clear a resource conflict state after an administrator has inspected and fixed the underlying address conflict. Also confirms that a host which is offline with a failed stop is really off. |

`lcs status` shows how long the observed cluster membership has stayed in the current shape. This timer resets whenever any node changes between online and offline, including `3/3 -> 2/3`, `2/3 -> 3/3`, or `2/3` with one offline node changing to `2/3` with a different offline node.

Each node is reported with one state: `offline` when it is unreachable,
`recovering` when it is reachable but not yet eligible to vote after a restart,
or `online` when it is reachable and voting-ready.

In terminals, `lcs status` and `lcs resource list` use green for healthy quorum,
online nodes, and active resources; red for lost quorum, offline nodes, stopped
resources, and failures; and yellow for recovering nodes, starting/stopping
resources, and administrative stops. Status section headings are bold.
Use `lcs --no-colors status` to disable colors. Colors are also disabled for
redirected or piped output, JSON output, `TERM=dumb`, or a nonempty `NO_COLOR`
environment variable. The `nrpe` command always produces output without colors.

Example:

```
Cluster
  quorum: yes (2 votes, need 2, membership for 4m 12s)
  protocol: 1.1.0 (wire 5)
```

`lcs nrpe` prints a single monitoring-plugin style line and exits with Nagios-compatible status codes:

- `0` OK: quorum is available, all nodes are online, and all resources are active.
- `1` WARNING: quorum is available and resources are active, but at least one node is offline or recovering.
- `2` CRITICAL: quorum is unavailable or at least one resource is not active.
- `3` UNKNOWN: local status could not be read.

Example:

```
OK - quorum=yes votes=3/3 need=2 membership_for=2h 13m 04s nodes=3/3 resources=1/1 active
```

General `lcs` exit status:

| Code | Meaning |
|------|---------|
| `0` | Command succeeded. For `nrpe`, this means OK. |
| `1` | Command reached the daemon but failed, or status could not be fetched. For `nrpe`, this means WARNING. |
| `2` | Invalid command-line arguments. For `nrpe`, this means CRITICAL. |
| `3` | Used by `nrpe` for UNKNOWN when local status cannot be read. |

---

# Logging

`lcsd` runs in the foreground by default and logs to stderr and syslog. Pass `--daemonize` to fork into the background, or `--no-syslog` to disable syslog. When running under systemd, use `--no-syslog` so journald does not receive duplicate copies of each message. Logged events include:

- Daemon startup and shutdown
- Quorum gained and lost
- Lease grant, renewal, and release decisions
- VIP activation and removal
- Move requests
- Conflict detection results
- Peer connection state changes

---

# Metrics

When `metrics = true`, the Prometheus endpoint includes cluster quorum, votes, node status, resource status, and the local membership-shape timer:

```
lcs_cluster_membership_seconds{cluster="ingress"} 252
lcs_resource_state{cluster="ingress",resource="app",type="service",state="active"} 1
lcs_resource_owner{cluster="ingress",resource="app",type="service",node="node1"} 1
lcs_resource_stop_failed{cluster="ingress",resource="app",type="service"} 0
```

`lcs_cluster_membership_seconds` is the number of seconds since this daemon's observed online/offline membership last changed.

---

# Security

The peer TCP listener accepts sources from the RFC 1918 private IPv4 ranges by
default: `10.0.0.0/8`, `172.16.0.0/12`, and `192.168.0.0/16`. Other sources are
closed before HELLO processing and handshake-buffer allocation. This applies to
incoming peer connections, not the local Unix CLI socket or metrics listener.

Set `[cluster] allow_from` to replace the defaults with up to 16 comma-separated
IPv4 or IPv6 CIDRs (maximum 255 characters). For example:

```ini
allow_from = 192.168.10.0/24, fd12:3456:789a::/64
```

Loopback, link-local, public IPv4, and all IPv6 sources are excluded by default.
Localhost clusters need an explicit entry such as `127.0.0.0/8`; IPv6 peer
networks must also be listed explicitly. IPv4-mapped IPv6 sources are checked
against the IPv4 entries. Setting `allow_from = 0.0.0.0/0` disables the CIDR
filter for both IPv4 and IPv6. `::/0` permits IPv6 sources only. Empty or
malformed lists prevent startup. The policy is local to each node and changes
require restarting that daemon; resource reload cannot change it.

Source filtering limits network access; it does not authenticate members of an
allowed network. Use firewall rules and the shared secret as additional layers.

For a tighter restriction, enable `[cluster] peers_only = true`. It defaults to
false. Every node section, including the local and quorum-only nodes, must then
explicitly configure a numeric IPv4 or IPv6 `address`; missing addresses and
hostnames prevent startup. A source must match another configured node's IP
before HELLO is processed, and HELLO's claimed identity must match that same IP.
IPv4-mapped IPv6 addresses match their IPv4 equivalents. Ports do not identify
peers for this check, and multiple nodes may share an IP.

Hosts added with `lcs host add` are checked against the address given there, also when it is a name. The first host is known to the others only if it was created with `lcs cluster init address=ADDRESS`.

This is an additional check: `allow_from` must also permit the source. Setting
`allow_from = 0.0.0.0/0` does not disable `peers_only`. Configure the source IP
actually seen by the receiving node; multihomed routing or NAT can otherwise
cause rejection. This policy also requires daemon restart to change. It is an
IP restriction, not cryptographic node authentication.

Cluster traffic runs over plain TCP and is intended for a dedicated, isolated management network or VLAN. There is no TLS or per-message cryptographic signing.

The optional `secret` key in `[cluster]` enables a shared secret that is verified during the peer handshake. This protects against accidental cross-cluster connections and misconfiguration, but is not a substitute for proper network isolation.

---

# Leases

VIP ownership is controlled by a short-lived lease granted and renewed by majority quorum. Only a full-member node that holds a valid lease may activate a VIP. The owning node continuously renews the lease with a majority of all voting members. If it detects that quorum has been lost, it drops the VIP.

If a node crashes or becomes unresponsive without releasing the lease cleanly, the lease expires after `lease_ms` milliseconds. Only after expiry can another eligible full-member acquire a new lease and take over the VIP. This ensures no two nodes intentionally activate the same VIP simultaneously.

Lease authority is always the current voting majority. There is no designated lease master.

A newly started daemon is online but temporarily ineligible to vote. It remains
in recovery for `lease_ms + peer_timeout_ms` and must complete initial state
synchronization with enough currently reachable peers to form a quorum including
itself. This guarantees that any lease grant forgotten by a restart has expired
before the node can grant a conflicting lease. Recovery state is held only in
memory; no lease or epoch files are written to disk.

Before recovery can complete, a full-member also removes every configured VIP
and stops every configured systemd service locally. This prevents a resource
left running by a crashed daemon or enabled unit from overlapping a later
cluster owner. If shutdown cannot be verified, the node remains `recovering`,
advertises the resource as `stop_failed`, and retries temporary cleanup failures with capped backoff. Permanent failures wait for a manual `resource stop RESOURCE` after repair. The failure must
be corrected locally or the node must be fenced before the cluster will use the
resource again. Quorum-only nodes do not perform resource cleanup.

## Lease timing

`lease_ms`, `renew_ms` and `peer_timeout_ms` in `lcs.conf` count when a cluster is created or converted. From then on the hosts agree on them. Change them on a full member, while the cluster runs:

```
lcs cluster set lease_ms=10000 renew_ms=2000
```

This needs quorum, does not interrupt resources, and applies to all hosts, including ones which return or are added later. `lcs config export` shows the current values. Allowed are 500 to 300000 ms, for `renew_ms` 100 to 300000 and less than `lease_ms`. A longer `lease_ms` delays the takeover after a crash; a very short one makes resources stop during short network problems. `config import` does not change the timing.

While a node still runs 1.1, all nodes must have the same values in their files. To reduce `lease_ms` or `peer_timeout_ms` then, stop all daemons, change every file, and start them again.

Lease validity is measured against each node's local monotonic clock. Wall-clock timestamps from different machines are never compared. Durations and epochs are carried in lease messages, but a node's lease is valid only as long as its own monotonic timer has not passed the accepted expiry. If the local timer indicates expiry, the node treats the lease as expired and removes any associated VIP.

---

# Resource epochs

Each resource carries a monotonically increasing epoch number held in memory. Epochs are not persisted to disk.

Every lease grant, renewal, ownership change, and move request includes the epoch
it applies to. Each voter separately remembers its private promised epoch, which
prevents it from granting older proposals. New acquisition proposals exceed both
that promise and the observed resource epoch. A failed acquisition advances only
the private promise; it does not advertise a new ownership epoch.

A node can observe the current majority owner's lease even when its own failed
proposal has a higher promised epoch. Learning that ownership never changes its
voter grant or lowers its promise, and does not authorize a vote for the older
lease. Stale ownership announcements and announcements blocked by local unsafe
state are ignored without disconnecting the peer; malformed protocol messages
are still rejected. State synchronization cannot extend owner or voter leases.

On startup, `lcsd` does not activate any resource immediately. It first confirms
that configured local resources are inactive, then connects to peers and merges
their current resource state and epochs. It cannot vote or own a resource until
startup cleanup, restart recovery quarantine, and initial synchronization have
all completed. If majority quorum is unavailable, the node does not own any
resources.

Each daemon start generates a fresh random instance ID. Peers use the combination of node ID, instance ID, epoch, and lease ID to detect and discard stale messages from old daemon instances or lingering connections.

If the entire cluster restarts and all in-memory epochs are lost, the cluster
begins a new incarnation from baseline epochs. Before normal operation, every
full-member removes configured VIPs and stops configured systemd services. A
node that cannot prove a resource inactive remains non-voting and propagates
`stop_failed` instead of allowing automatic placement.

---

# Moving a Resource

The `lcs resource move` command performs a controlled cluster-level handoff. It does not directly add the VIP on the target node.

When a move is requested, the cluster:

1. Verifies majority quorum is available.
2. Verifies the target node is an eligible full-member for the VIP.
3. Advances the resource epoch.
4. Instructs the current owner to release the VIP and stop renewing the old lease.
5. Waits for the current owner to confirm removal, or waits for the old lease to expire if the owner is unreachable.
6. Grants a new majority lease for the advanced epoch to the target node.
7. Allows the target node to complete the normal VIP activation safety checks before adding the VIP.

The release includes the `pre_stop` and `post_stop` hooks of the resource and of those which depend on it, so a move takes as long as they do.

The target node activates the VIP only after it holds a current majority lease for the new epoch and the previous owner has either confirmed release or its old lease has expired.

The command answers when the resource runs on the target, or with the reason why it does not. After a failed start, the resource starts on another node as usual. If the start takes longer than about 100 seconds, or a configuration change interrupts the waiting, the command reports that the resource was moved and is still starting, and exits with 0. It also does so while the target node runs 1.1.

---

# Starting and Stopping a Resource

`lcs resource stop RESOURCE` sets an in-memory administrative stop flag for the resource and broadcasts it to the cluster. If the resource is active, the owner releases it using the same stop path as planned handoff and shutdown, including `pre_stop` and `post_stop` hooks. Automatic placement and rebalance skip the resource while the flag is set.

If local removal fails, the owner enters `stop_failed` and keeps ownership visible instead of reporting a safe release. After fixing the local cause, run `lcs resource stop RESOURCE` again on that node to retry cleanup. If the resource cannot be proven stopped, fence or reboot the node. When it returns and has cleaned up, the resource starts again by itself. If the node stays off, run `lcs resource clear-conflict RESOURCE` on another node. **Do that only when the node is certainly off**, otherwise the resource may run twice. While the node is online the command is refused.

`lcs resource start RESOURCE` clears that flag and allows normal placement to start the resource again. The flag is intentionally not persisted; if the whole cluster is restarted, resources start according to the persistent enabled policy and normal placement rules.

---

# Automatic Resource Placement

When the cluster reaches majority quorum and a resource has no known owner, `lcsd` automatically places it on the first eligible full-member ordered by sorted node name. If the resource has dependencies, placement waits until they are active on the same node. Placement follows the normal sequence: advance the epoch, acquire a majority lease, run type-specific safety checks, then start the resource.

Grouped VIPs may override this default target selection:

- `keep-together` chooses an existing active group owner when possible.
- `anti-affinity` chooses an online full-member that does not already host another active member of the same group when possible.
- `strict` mode may leave lower-priority VIPs stopped until the rule can be satisfied.
- `best-effort` mode may temporarily violate the rule to keep VIPs available, then rebalance when topology allows.

---

# VIP activation safety

An address or systemd unit can belong to one resource only; commands and imports which would use it twice are refused. If a configuration from an earlier version already does so, `lcsd` logs a warning when it starts.

Before activating a VIP, a node must hold a valid majority lease and pass a same-L2 conflict check. `lcsd` sends ARP probes for IPv4 VIPs and Neighbor Discovery probes for IPv6 VIPs to detect whether another host on the segment already owns the address.

Before activating a service resource, a node must hold a valid majority lease and successfully request `StartUnit` for the configured systemd unit over D-Bus. While the node owns the service, LCS periodically checks the unit `ActiveState`. A reloading unit counts as active. In any other state, LCS stops the unit and then releases the resource so the cluster can place it again.

If a resource fails to start on a node, the cluster tries the other nodes, and prefers them for 5 minutes. If it failed on all of them, they take turns, with up to 30 seconds between the attempts of a node. A resource with `depends_on` stays on the node of the resources which it needs. While a node runs 1.1, a resource is retried on the same node only.

If a conflict is detected—even when quorum indicates this node should own the VIP—activation is blocked. The resource enters a conflict state, `lcsd` logs the condition, and the VIP remains inactive until an administrator investigates and resolves the conflict manually.

If a resource stop cannot be confirmed, LCS does not release, ACK, or locally apply ownership that would imply the resource is safely stopped. The resource enters `stop_failed`; for services this normally requires external fencing if systemd cannot stop or prove the unit is inactive.

Conflict detection runs in a worker while the resource remains `starting`. The daemon continues processing peer traffic and renewing the activation lease while the ARP or Neighbor Discovery probes run. Probe results are accepted only if quorum and the same lease are still valid; cancellation, lease expiry, or ownership replacement prevents the worker result from activating the VIP. The probe count and per-probe timeout are controlled by `probe_count` and `probe_timeout_ms` in the configuration.

After successful activation, `lcsd` announces the VIP with a gratuitous ARP reply (IPv4) or an unsolicited Neighbor Advertisement (IPv6). An IPv6 VIP can be used at once: the kernel does not repeat the conflict check.

The owner checks once a second that the address is still there. If something else removed it, for example a restart of the network service, `lcsd` logs a warning, adds and announces it again, and dependent resources keep running. If that fails, for example because the interface is gone, the VIP moves to another host.

---

# Availability

The cluster remains operational whenever majority quorum is available. In a standard 3-node deployment any single node can be down and the cluster continues to manage VIPs normally. No single node is a point of failure.

Resource and group definitions can be changed while a node is down, as long as the cluster has quorum. Running resources which the change does not affect are not interrupted. If an unreachable full member could still run something the change replaces or removes, changed and new resources start only after its last lease must have expired (`lease_ms + peer_timeout_ms`, 10 seconds by default). When that member returns, it stops its old resources and applies all missed changes before it can vote or host resources.

A full member which is reachable but cannot stop its old resource blocks the change until it is repaired; `lcs config status` names it.

Broken or stalled storage does not affect a running cluster. Hosts stay connected, keep their resources, and moves and failover work. Only configuration changes on, or depending on, the affected host wait until its storage works again; `lcs config status` and the log report it. Starting `lcsd` needs working storage.

---

# Conflict resolution

Automatic placement is deterministic. In a healthy cluster with synchronized state, all nodes should calculate the same target full-member for a stopped resource, so only that selected node attempts to acquire the lease. Group placement and rebalance use deterministic rules as well, with a single coordinator selected from the first online full-member by sorted node name.

If two nodes still race for the same resource because of simultaneous manual moves, transient state divergence, or unstable connectivity, lease epochs and majority quorum prevent both from winning. A node that fails to obtain a majority releases any partial grants and retries later. Retry scheduling includes randomized jitter, so contenders are unlikely to keep retrying in lockstep forever.


## Persistent enable policy and runtime failures

On an admitted dynamic JSON cluster, `lcs resource disable NAME` commits
`enabled: false` and initiates stopping, including dependency draining and hooks.
`lcs resource enable NAME` commits enabled policy, clears runtime administrative
stops and local start-failure latches when transitioning from disabled to enabled,
and allows normal placement. Like every definition command or import which would
change nothing, repeating enable/disable returns `done` without a new revision,
storage write, request record or resource action. It still checks admission, quorum, expected revision
and known request-ID conflicts. Use `resource start NAME` to retry runtime stops
or start failures on an already enabled resource.
Both commands use the same quorum, request IDs and revision guards as definition
edits. They are unavailable in legacy INI mode. Enabling does not bypass cleanup,
quorum, dependency or conflict checks and does not guarantee immediate activation.

Enabled/disabled is configuration policy, independent of the runtime states
`stopped`, `starting`, `active`, `stopping`, `conflict`, `start_failed` and
`stop_failed`. JSON status distinguishes `enabled`, `runtime_stopped`,
`start_failed` and `cleanup_retryable`.

A permanent start failure latches `start_failed` on the affected node/resource.
Other eligible nodes may host it; dynamic members advertise their local failure
so placement can avoid that node. Repair the cause and run `lcs resource start
NAME` on the affected node. A transition from persistently disabled to enabled
also clears start-failure latches cluster-wide. Failure latches and retry timers live only in RAM; they do not
silently change enabled policy. Changing the resource backend resets its runtime
identity. A daemon restart also retries through startup cleanup.

Transient backend failures retry after 1, 2, 4, 8, 16 and then 30 seconds, capped
at 30 seconds. Permanent failures, such as a missing configured interface,
malformed VIP address, missing/masked systemd unit or a typed permission denial,
require repair and a manual retry. Unknown errors and timeouts are treated
conservatively as transient. A failed pre-start hook or startup cleanup hook is
permanent unless it exits 75
(`EX_TEMPFAIL`); a signal is transient. Runtime pre-stop failures still attempt
backend cleanup; runtime post hooks remain advisory. Startup recovery retains its
requirement for successful cleanup hooks.

A start failure that may have left an active backend must complete rollback
before becoming a safely stopped start failure. Unconfirmed cleanup remains
`stop_failed`, with ownership/recovery fences retained. Run `resource stop NAME`
on the affected node after repair. Retrying locally owned failed cleanup is allowed
even without quorum; starting and persistent policy edits still require quorum.
The stop also retains a runtime administrative stop when startup recovery
completes. Neither permanent
classification nor lease expiry is proof that a backend stopped.

VIP cleanup checks actual local addresses. A missing interface is harmless when
the address is absent everywhere locally. If the address exists elsewhere or
inspection fails, cleanup must not claim success. A successful delete is checked
again, including when a wrong prefix prevented removal. Runtime failure handling
adds no disk journal or storage dependency to leases, heartbeats or VIP moves.


Dynamic definition application keeps established peer TCP connections open.
Resource messages carry a membership, revision and digest envelope; a newer
revision requires fresh state synchronization before resource voting resumes.
Old resource RPCs are cancelled against their old table, while configuration
traffic and partially transmitted bytes remain intact. Late old resource frames
are ignored, and conflicting digests or membership identities are rejected.
Initial legacy migration still uses its existing freeze and drain safeguards.
