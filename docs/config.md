# Configuration file reference

New clusters need only `[cluster]` with `name` and optionally `secret`; hosts and
resources are then managed by commands, see [Hosts](manual.md#hosts) and
[resource commands](resource-json.md#commands).

Clusters can also be described completely in the file, as in versions before 1.2. The
same definition must then exist on every node, with only `node` in `[cluster]`
changed per host. `lcsd` imports such a file once, when all listed nodes run
version 1.2 or newer and have the same definitions. This is called the *conversion*.
Resources stop during it, for 17 seconds in a test with three hosts. The file itself is not changed. Afterwards
everything outside `[cluster]` is ignored, apart from addresses of `[node]` sections;
see [upgraded clusters](manual.md#clusters-upgraded-from-11).

`lcs config status` shows `Resource configuration: INI` before the conversion and
`JSON` after it.

## Changing resources

| Cluster | How to change hosts, groups and resources |
|---------|-------------------------------------------|
| New, or converted | With `lcs` commands on one host. Editing the file has no effect. |
| Not converted, because a node still runs 1.1 | Edit the file on every node, then [reload](#reload-before-the-conversion). |

Other settings of the `[cluster]` section are read when `lcsd` starts, except the lease
timing, which is changed with [`lcs cluster set`](manual.md#lease-timing).

## Reload before the conversion

After the conversion, `lcs reload`, `systemctl reload lcsd` and `SIGHUP` only look up
the addresses of the other hosts again. `lcs reload` also answers that definitions are
managed with commands.

Before it, they change groups and resources without a restart. Hosts, addresses, lease
timing and other settings cannot be changed this way.

1. Deploy the edited file to every node which is online.
2. Run `lcs reload` on one of them.

The nodes which are online load their files, and continue only if there is a quorum, at
least one full member, and all files agree. Then they stop the resources which were
removed or whose address, interface, type or unit changed, and start the new ones. All
others keep running. If the files differ or a node disconnects, nothing changes: correct
the cause and reload again.

A node which was offline cannot rejoin with the old file. Deploy the new file there and
run `lcs reload` on it. Do the same before restarting a node: a restarted `lcsd` uses the
edited file at once, and the others refuse it until they were reloaded.

## Hooks

The `pre_start`, `post_start`, `pre_stop` and `post_stop` programs must run in the
foreground and wait for child commands to finish. They are killed with their children
when they take longer than `hook_timeout_ms`, when they are cancelled, or when `lcsd`
ends. Stop hooks may run repeatedly, also for a resource which is already stopped. See
the [hook environment](manual.md#vip-hooks).

## Full template

```ini
# /etc/lcs/lcs.conf
#
# LCS configuration is INI-like:
#   [cluster]       one required cluster section
#   [node NAME]     one required section per cluster member
#   [group NAME]    optional resource placement group sections
#   [vip NAME]      one section per managed VIP resource
#   [service NAME]  one section per managed systemd service resource
#
# Names may contain letters, numbers, "_", "-" and ".", up to 63 characters.
# A key without a value is an error; leave the line out instead.
# Boolean values may be true/false, yes/no, on/off, or 1/0.
# IPv4 and IPv6 addresses are both supported.

[cluster]
# REQUIRED: cluster name. Peers reject nodes from a different cluster.
name = example

# REQUIRED: local node name. Change this on each host to match one [node NAME].
node = node1

# OPTIONAL: local address used for daemon-to-daemon TCP.
# Default: empty, which accepts IPv6 and IPv4 on all local addresses.
bind = 192.0.2.11

# OPTIONAL: source networks accepted on the peer TCP listener.
# Default: 10.0.0.0/8,172.16.0.0/12,192.168.0.0/16 (RFC 1918 IPv4 only).
# An explicit list replaces the defaults; this example permits its peer subnet.
# Add loopback or IPv6 peer networks explicitly when needed.
# Use 0.0.0.0/0 to disable filtering for BOTH IPv4 and IPv6.
# Maximum 16 CIDRs / 255 characters. Changes require a daemon restart.
allow_from = 192.0.2.0/24

# OPTIONAL: additionally restrict incoming connections to configured peer IPs.
# Default: false. When true, EVERY node (including this node and quorum-only
# nodes) must explicitly set address to a numeric IPv4 or IPv6 address.
# Hostnames and omitted addresses are rejected; DNS is not used for this check.
# Both allow_from and peers_only must permit the source. 0.0.0.0/0 disables
# only allow_from, not peers_only. HELLO's claimed node must match its source IP.
# Configure the actual source IP seen by peers (routing/NAT can change it).
# Changes require a daemon restart.
peers_only = false

# OPTIONAL: daemon-to-daemon TCP port.
# Default: 3322.
port = 3322

# OPTIONAL: local Unix socket path used by the lcs CLI.
# Default: /run/lcs/lcsd.sock.
socket = /run/lcs/lcsd.sock

# OPTIONAL: pidfile path used only when lcsd is started with --daemonize.
# Default: empty, which disables pidfile creation.
pidfile = /run/lcs/lcsd.pid

# OPTIONAL: shared cluster secret checked during peer handshake.
# Default: empty, which disables shared-secret checking.
# This is not transport encryption; keep the cluster network isolated.
secret = change-me-shared-secret

# OPTIONAL: majority lease duration in milliseconds. This and the next two
# count when a cluster is created or converted. Afterwards all hosts use the
# agreed values; change them with "lcs cluster set lease_ms=...".
# Default: 5000.
lease_ms = 5000

# OPTIONAL: lease renewal interval in milliseconds.
# Must be lower than lease_ms, and not zero.
# Default: 1000.
renew_ms = 1000

# OPTIONAL: peer liveness timeout in milliseconds. Must not be zero.
# Default: 5000.
peer_timeout_ms = 5000

# OPTIONAL: number of address-conflict probes before VIP activation.
# Default: 3.
probe_count = 3

# OPTIONAL: timeout for each conflict probe in milliseconds.
# Default: 300.
probe_timeout_ms = 300

# OPTIONAL: maximum runtime for each hook in milliseconds.
# Must be greater than 0.
# Default: 5000.
hook_timeout_ms = 5000

# OPTIONAL: send daemon logs to syslog.
# Default: true.
syslog = true

# OPTIONAL: VIP address management backend.
# Allowed values: ip, netlink.
# Default: netlink.
vip_backend = netlink

# OPTIONAL: enable Prometheus metrics HTTP endpoint.
# Default: true.
metrics = true

# OPTIONAL: Prometheus metrics bind address.
# Default: 127.0.0.1.
metrics_bind = 127.0.0.1

# OPTIONAL: Prometheus metrics TCP port.
# Default: 9120.
metrics_port = 9120

[node node1]
# REQUIRED: node role.
# full-member can vote, hold leases, and run VIP resources.
# quorum-only can vote and hold lease state but never activates VIPs.
role = full-member

# OPTIONAL: peer address for daemon-to-daemon TCP. It may be an IPv4 address,
# IPv6 address, or hostname. If omitted, the node section name is resolved.
# An explicit address takes precedence over the node name.
# With peers_only = true, every node must explicitly set a numeric IP here.
address = 192.0.2.11

# OPTIONAL: per-node peer TCP port.
# Default: the [cluster] port value.
port = 3322

[node node2]
role = full-member
address = 192.0.2.12
port = 3322

[node node3]
role = quorum-only
address = 192.0.2.13
port = 3322

[group public]
# REQUIRED for group sections: placement rule type.
# keep-together keeps grouped VIPs on the same full-member when possible.
# anti-affinity spreads grouped VIPs across different full-members when possible.
type = keep-together

# REQUIRED for group sections: enforcement mode.
# strict may leave lower-priority VIPs stopped if the rule cannot be satisfied.
# best-effort places VIPs anyway, then rebalances when the rule can be satisfied.
mode = best-effort

[vip public_v4]
# REQUIRED: VIP address in IPv4 or IPv6 CIDR form.
address = 198.51.100.50/24

# REQUIRED: Linux interface used for this VIP.
# If copied from "ip addr", display names like bond1.3675@bond1 are accepted
# and normalized to the kernel interface name before "@", for example bond1.3675.
interface = eth0

# OPTIONAL: placement group name. Must match a [group NAME] section.
# Default: empty, meaning this VIP is not grouped.
group = public

# OPTIONAL: group priority. Higher number means higher priority.
# Priorities must be unique within one group.
# Default: the lowest free numbers in the group, higher for earlier names.
priority = 200

# OPTIONAL: preferred full-member node for this VIP.
# Manual moves away from the home node block automatic return until the
# resource is manually moved back home.
# Default: empty, meaning this VIP keeps current placement unless normal failover
# or group rebalance moves it.
home_node = node1

# OPTIONAL: comma-separated hard resource dependencies.
# This resource starts only after all dependencies are active on the same node.
# Dependents stop before this resource stops.
# depends_on = base-vip, storage-vip

# OPTIONAL: hook run after majority lease acquisition, before conflict probing and VIP add.
# The path must be absolute. Default: no hook.
pre_start = /usr/local/libexec/lcs/public-pre-start

# OPTIONAL: hook run after successful VIP activation.
# The path must be absolute. Default: no hook.
post_start = /usr/local/libexec/lcs/public-post-start

# OPTIONAL: hook run before planned VIP removal.
# The path must be absolute. Default: no hook.
pre_stop = /usr/local/libexec/lcs/public-pre-stop

# OPTIONAL: hook run after planned VIP removal.
# The path must be absolute. Default: no hook.
post_stop = /usr/local/libexec/lcs/public-post-stop

[vip public_v6]
address = 2001:db8:100::50/64
interface = eth0
group = public
priority = 100

# OPTIONAL: hooks may be omitted per VIP by leaving these keys out.
# If omitted, no hook is executed for that event.

[service app]
# REQUIRED: systemd unit name managed through D-Bus.
systemd_unit = app.service

# OPTIONAL, default false: kill the service if it still runs when its lease ended.
# Hosts running 1.1 do not know this key.
# force_kill = true

# OPTIONAL: service resources use the same placement controls and hooks as VIPs.
group = public
priority = 50
home_node = node1
depends_on = public_v4
# pre_start = /usr/local/libexec/lcs/app-pre-start
# post_start = /usr/local/libexec/lcs/app-post-start
# pre_stop = /usr/local/libexec/lcs/app-pre-stop
# post_stop = /usr/local/libexec/lcs/app-post-stop
```

