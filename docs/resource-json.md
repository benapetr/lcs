# Resource configuration as JSON

Hosts, lease timing, groups and resources of a cluster are one JSON document with a
revision number. Every change makes a complete new revision, which a majority of the hosts
decides. This page describes the commands which change it, their results, and the document.

It applies to clusters created with `lcs cluster init`, and to upgraded clusters after
[all nodes run version 1.2 or newer](manual.md#clusters-upgraded-from-11). Before that,
resources are changed in the [configuration files](config.md#reload-before-the-conversion),
and the commands below are refused with `not-activated`.

The internal design is described in
[agreement](dynamic-config-agreement.md) and [application](dynamic-config-application.md).

## Commands

Run them on any full member. They need quorum.

```text
lcs resource create NAME vip address=CIDR interface=INTERFACE [KEY=VALUE...]
lcs resource create NAME service systemd_unit=UNIT [KEY=VALUE...]
lcs resource update NAME KEY=VALUE...
lcs resource delete NAME
lcs resource enable NAME
lcs resource disable NAME
lcs resource group create GROUP [type=TYPE] [mode=MODE]
lcs resource group update GROUP KEY=VALUE...
lcs resource group add GROUP RESOURCE...
lcs resource group remove GROUP [RESOURCE...]
```

Keys of resources are `address`, `interface`, `systemd_unit`, `group`, `home_node`,
`priority`, `depends_on`, `pre_start`, `post_start`, `pre_stop`, `post_stop` and
`force_kill`. They mean the same as [in the configuration file](manual.md#vip-name). Keys
of groups are `type` and `mode`.

- `update` changes only the given keys. An empty value, as in `home_node=`, removes an
  optional one. The type of a resource cannot be changed.
- A running resource is interrupted only if its address, interface, unit or dependencies
  change, or if a resource it depends on is interrupted.
- `delete` is refused while other resources depend on the resource.
- `group add` creates the group if necessary, as `keep-together` and `best-effort`.
  `group remove` without resources, or for the last one, deletes the group. The resources
  remain.
- The address of a new or changed VIP must be one which a host can have, not `0.0.0.0`, a
  multicast address or a prefix length of 0. The unit must end with `.service`; one of a
  template needs an instance, as in `app@blue.service`. Existing definitions which break
  these rules keep running, with a warning in the log.
- The interface of a new or changed VIP must exist on the host where the command runs,
  unless the resource is disabled. This says nothing about the other hosts.
- `disable` and `enable` are explained in
  [Disabled resources and failures](manual.md#disabled-resources-and-failures).

`lcs resource remove` and `lcs resource group delete` are other names for `delete` and
`remove`.

## Results

Resource commands and `config import` wait up to 30 seconds until the change is in use on
this host. Text output is `result: done`, or the outcome with an explanation.

| JSON `result` | Exit code | Meaning |
|---------------|-----------|---------|
| `applied` | 0 | The change is in use on this host. |
| `unchanged` | 0 | There was nothing to change. No new revision was made. |
| `rejected` | 1 | Nothing was changed. Also when `lcsd` does not run or is too old. |
| `pending` | 2 | The change is decided, but not in use on this host yet. It will be, once the obstacle named in the message is gone. |
| `unknown` | 3 | It is not known whether the change is made, for example after a timeout or a lost connection. |

JSON output also contains `request_id`, `committed_revision`, `committed_digest`,
`applied_revision`, `reason`, and for scripts `code` and `error_code`, see
[CLI diagnostic codes](cli-diagnostics.md). Values which are not known are `null`.

`applied` tells that the configuration is in use, not that a resource runs already. See
`lcs status` for that.

When two hosts submit changes at the same moment, one is made first and `lcs` submits the
other one again, so both are made.

## Repeating a command safely

Every change has a request ID. `lcs` generates one, or you name it:

```sh
lcs --request-id add-public resource create public vip address=192.0.2.10/32 interface=eth0
```

After `pending`, `unknown` or an interruption, repeat exactly the same command with the
same ID **on the same host**. It reports what became of the first attempt and never makes
the change twice. With `config import` the file must have the same bytes. The same ID with
another command is rejected. When `lcs` generated the ID, it is part of a `pending` or
`unknown` result.

`lcs config request-status ID` shows what this host knows about a request:

| State | Meaning |
|-------|---------|
| `applied` | It was in use on this host. |
| `committed` | It was decided. |
| `reserved` | It was submitted; the outcome is not known here. |
| `unknown` | This host knows nothing about it. That does not mean that it was not made. |

Each host remembers the latest 128 changes. An older ID counts as new.

To make a change only if nobody changed anything meanwhile, add `--expected-revision N` or
`--expected-digest SHA256`. An `overtaken` command with `--request-id` is not submitted
again by itself, because its ID is used up.

## Status

`lcs config status` shows, for this host:

| JSON | Meaning |
|------|---------|
| `authority` | `json`, or `ini` before the conversion. |
| `cluster_uuid` | Identity of the cluster. Hosts with another one are refused. |
| `committed_revision` | Latest decided configuration. |
| `applied_revision` | Configuration recorded as in use. |
| `pending_revision` | Configuration which is being put in use, or `null`. |
| `application_state` | `active` normally; `recovering` after a start and during a change, `admitting` at the end of a start, `blocked` when something must be repaired, `failed`, `stopping`, and `frozen` during the conversion. |
| `error` | What a change is waiting for, or `null`. |
| `admitted` | Whether this host finished its start or the latest change. It says nothing about quorum. |
| `dynamic_commands` | Whether this host accepts the commands above. |

Before the conversion, `prepared_members`, `matching_members` and `nodes` show which nodes
run version 1.2 or newer and have the same definitions. All must match before the cluster
converts. `activation_ready` is always false.

## Export

```sh
lcs config export > lcs-backup.json
```

This prints the latest decided configuration, `lcs config export applied` the one recorded
as in use on this host. They differ only during a change. Export also works without quorum. It
does not contain the settings of `lcs.conf`, such as the secret.

## Import

```sh
lcs config export > resources.json
# Edit it, then:
lcs --expected-revision 7 config import resources.json
```

`lcs config import FILE` replaces **all** resources and groups in one step. Those missing
in the file are deleted. Use `-` for standard input. The document may have up to 512 KiB.
Mistakes are found before anything is changed.

`cluster` must be the name of this cluster. Hosts, lease timing, UUID and revision come
from the cluster, not from the file, so an older export or one of a lost cluster can be
imported. Resources which are the same as before are not interrupted.

## Validating a document offline

```sh
lcs config validate resources.json
lcs --config /path/node.conf --json config validate - < resources.json
```

This checks a document like an import does, but without a running daemon and without
changing anything. The cluster name comes from the configuration file, `/etc/lcs/lcs.conf`
by default. Home nodes are checked against the hosts in the document, else against the
`[node]` sections of the file, and not at all if neither lists any. So an import can still
refuse a home node which the cluster does not have. Interfaces, units, hooks and permissions
are not checked. The exit code is 0 for a valid document, 1 for an
invalid one, and 2 for wrong arguments.

## Document format

An exported document has schema version 2:

```json
{
  "schema_version": 2,
  "cluster": "production",
  "cluster_uuid": "6f1c2f5e-8a0b-4d0e-9a57-0a2c5f0f6b11",
  "revision": 12,
  "timing": {"lease_ms": 5000, "renew_ms": 1000, "peer_timeout_ms": 5000},
  "hosts": {
    "server1": {"id": 1, "slot": 0, "role": "full-member", "port": 3322, "address": "192.0.2.11"}
  },
  "next_host_id": 2,
  "groups": {
    "web": {"type": "keep-together", "mode": "best-effort"}
  },
  "resources": {
    "public-vip": {
      "type": "vip",
      "address": "192.0.2.100/24",
      "interface": "eth0",
      "group": "web",
      "priority": 2,
      "home_node": "server1",
      "depends_on": [],
      "birth_revision": 3
    },
    "nginx": {
      "type": "service",
      "systemd_unit": "nginx.service",
      "group": "web",
      "priority": 1,
      "depends_on": ["public-vip"],
      "enabled": false,
      "birth_revision": 5,
      "policy_revision": 9
    }
  }
}
```

For an import, version 1 is enough. It has only `schema_version`, `cluster`, `revision`
(0), `groups` and `resources`, without the fields described below.

- Unknown or repeated fields are refused.
- `depends_on` is a list of names. `enabled` and `force_kill` are booleans; without them,
  a resource is enabled and not killed.
- A hook path is a string. If it is not valid UTF-8, which JSON cannot hold, it is an
  object with the bytes in hexadecimal instead: `"pre_start": {"hex": "2f6f70742fe9"}`.
- `birth_revision` is the revision in which a resource got its present address, interface
  or unit, and `policy_revision` the one in which it was last enabled or disabled. LCS
  maintains both. Leave them alone when editing; for a new resource use the `revision`
  of the document as `birth_revision`.
- `id` is the permanent number of a host, and `slot` its internal position. A host which is
  being added has `"joining": true` and a `pair_key`. Only `lcs host` changes hosts.
- `timing` is changed only by [`lcs cluster set`](manual.md#lease-timing).

## Stored state

A host keeps the configuration and its votes in `/var/lib/lcs/`, or with another
configuration file `/path/x.conf` in `/path/x.conf.state/`. The directory must belong to
the user of `lcsd` and must not be writable by others. `lcsd` locks it while it runs.

**Do not edit, copy or restore these files.** `lcsd` does not start with missing or
damaged ones, and does not create them again, because it could then contradict what it
promised to other hosts. [Recovery](manual.md#recovery) describes how to replace such a
host.

Leases, owners and stops with `lcs resource stop` are never stored.

Building needs `pkg-config` and the development packages of Jansson and OpenSSL:
`libjansson-dev` and `libssl-dev` on Debian and Ubuntu, `jansson-devel` and
`openssl-devel` on RPM systems.
