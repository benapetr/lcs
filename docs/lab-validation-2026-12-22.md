# Native three-host dynamic configuration validation

On 2026-12-22, a three-host lab run passed binary rolling upgrade,
automatic INI conversion, dynamic definition commands, real VIP and systemd
resource operations, witness catch-up, and full-cluster restart checks.
Migration was not interruption-free: the largest observed gap between successful
ICMP replies was 16.583 seconds during final-member upgrade and activation.

## Environment and scope

| Host | Address | Role |
| --- | --- | --- |
| lab1 | 192.168.2.229 | Full member |
| lab2 | 192.168.2.230 | Full member |
| lab3 | 192.168.2.167 | Quorum-only |

All hosts ran Debian 13, kernel `6.12.113+deb13-amd64`. Native builds used
Jansson, OpenSSL and systemd development packages already installed on the labs.
The baseline was tag `v1.1.1`, commit
`b525dbad938eb386916e74f0408530f9b4e7afb1`.
The candidate daemon was commit
`4c1dccb48ee5d2a0d8d8cf1a4c33a199c146f715`.
Both report application version 1.1.1; source identity and negotiated protocol
distinguish them. Mixed clusters used protocol 5; the upgraded cluster used 6.

The isolated cluster used TCP port 24322 and configuration/runtime files under
`/var/tmp/lcs-lab-20261222-4c1dccb` on each host. Builds were kept under
`/home/petrbena/lcs-lab-20261222-4c1dccb/{legacy,current}`.
Existing package/service configurations and earlier lab fixtures were untouched.

VIPs `198.18.42.200/32` and `198.18.42.201/32` were assigned to real `enX0`
interfaces with the native backend and address probing enabled. An observer route
on lab3 enabled ICMP checks. A temporary systemd unit,
`lcs-lab-20261222.service`, ran `sleep infinity` as `nobody:nogroup` on full
members. This exercised actual systemd start/stop and dependency handling.

## Completed checks

- [x] Start all three released-version daemons from static INI configurations;
  verify quorum, unique physical VIP ownership and ICMP reachability.
- [x] Upgrade lab2 while the old lab1 remains owner; verify ownership/epoch stay
  unchanged. Stop the old owner gracefully and verify the upgraded member takes
  over the actual VIP.
- [x] Upgrade both full members while retaining the legacy witness; verify
  protocol 5, legacy resource configuration and rejection of dynamic creation.
- [x] Upgrade the final witness; verify automatic activation of JSON revision 1,
  protocol 6, admission on all members, identical exported definitions and
  unchanged human-maintained INI files.
- [x] Create a second VIP through the public CLI in an aissh terminal; repeat its
  request ID and verify an idempotent result. Verify replicated revision 2,
  unique physical address assignment and reachability.
- [x] Define a resource group and change its policy; create an actual systemd
  service depending on the first VIP (revisions 3–5).
- [x] Move the first VIP to lab2; verify both grouped VIPs and the dependent
  service move together, with unique physical ownership and successful pings.
- [x] Stop/start the second VIP using runtime commands, including a request from
  the quorum-only member; verify physical address removal/restoration.
- [x] Stop owning daemon lab2 gracefully; verify lab1 and the witness retain
  quorum and both VIPs plus the service transfer to lab1. Restart/re-admit lab2.
- [x] Stop the witness, update a VIP definition using the two full members
  (revision 6), and restart the witness; verify catch-up and admission. Verify
  definition creation on the quorum-only member is refused.
- [x] Delete the actual service and verify it is inactive on both full members;
  remove group membership, delete the group and delete the second VIP
  (revisions 7–10), verifying its physical address disappears.
- [x] Export, edit, validate and import definitions through the public CLI;
  change the remaining VIP priority to 99 at revision 11, retry idempotently and
  verify identical exports on all members.
- [x] Stop every daemon, verify VIP removal, restart every daemon and verify
  admission at revision 11, identical exports, unchanged INI files and unique,
  reachable physical VIP ownership.
- [x] Inspect final status through all three aissh terminals. The CLI is
  command-based; it does not provide an interactive REPL.

The live text status exposed an obsolete unconditional `Dynamic commands:
unavailable` line below the correct enabled status. The CLI fix removes that
contradiction and updates the existing legacy status assertion. The corrected
CLI was rebuilt on all three hosts; `config-bootstrap-status` and `json-output`
integration cases both passed on lab1.

## Reachability observations

Continuous timestamped ICMP observations from lab3 recorded these gaps between
successful replies in one run:

| Operation | Observed reply gap |
| --- | ---: |
| Final-member upgrade and automatic conversion | 16.583 seconds |
| Graceful owning-daemon stop and takeover | 1.836 seconds |
| Intentional full-cluster stop/restart | 6.735 seconds |

These are reachability observations, not heartbeat measurements, exact outage
durations, or availability guarantees. Neighbor resolution and ping scheduling
can affect reply gaps. The migration interruption needs further investigation
before claiming seamless rolling activation.

## Remaining coverage

This supplements CI process tests, which use localhost and dry-run backends.
It does not establish storage-stall isolation: the planned disk-stall work and
its acceptance tests remain outstanding. It also does not cover abrupt host
failure/fencing, network partitions, the complete systemd definition update/import
matrix, disk-full recovery, or Debian/RPM package installation and upgrade
lifecycles. Failover above used SIGTERM, not power loss or SIGKILL.

## Cleanup and evidence

All temporary daemons and the observer ping were stopped. Both temporary
systemd unit files and lab3's observer route were removed. Final checks found
neither test VIP on any host and no remaining test daemon. Build directories,
configuration snapshots, state and logs remain for inspection.

Local evidence is under `/tmp/lcs-lab-results-20261222-4c1dccb/`: timestamped
`events.jsonl`, per-host command transcripts, checkpoint JSON snapshots,
`ping-summary.json`, `vip1-ping.log`, `cleanup.json`, build identities and
per-host evidence archives collected after shutdown. This temporary directory
is not a permanent artifact store. The host build directory also contains
`cli-fix-integration.log` on lab1.
