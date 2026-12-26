# adapter/linux: Linux backend of the kernel adapter (contract 3)

A `domain` CLI and a small Go library (`internal/dom`) that implement the
unprivileged half of contract 3 on Linux with bubblewrap, user namespaces,
cgroups v2 and Btrfs. Pure standard library, no root, no dependencies.

This is a Linux host adapter, not an openSUSE adapter. Application and
compositor code must not assume a specific package layout or a systemd service
manager. Domain setup honors `AURORA_HOST_CA_BUNDLE` and the standard
`SSL_CERT_FILE`, `CURL_CA_BUNDLE`, and `REQUESTS_CA_BUNDLE` host settings, then
discovers common CA bundle locations. An explicitly configured `SSL_CERT_DIR`
is mounted read-only at stable paths inside network-enabled domains and
rewritten to those in-domain paths; at most eight usable directories are used.
Validated certificate PEMs from their OpenSSL hash entries are also merged into
the stable bundle for clients that do not load the directory path reliably.
The DRM backend asks libseat for an active
logind or seatd session. Runtime code does not invoke a distribution package
manager. Optional developer diagnostics may report host service state, but do
not gate the desktop on systemd.

On 2026-11-11, the CA provider was smoke-checked inside the cached Ubuntu
container image: it selected Ubuntu's standard
`/etc/ssl/certs/ca-certificates.crt` path and honored `SSL_CERT_FILE`. The
minimal image had no CA bundle installed, so this checks path selection only.
On 2026-11-12, the adapter's `create`/`show`/`destroy` lifecycle passed there
using plain-directory storage. A later runtime smoke installed bubblewrap,
uidmap, and a subordinate UID/GID range inside a disposable Ubuntu 22.04
container. The parent-controlled UID/GID mapper now uses the stable
`newuidmap`/`newgidmap` helpers rather than util-linux's newer `--map-users`
option. The Ubuntu 22.04 util-linux 2.37.2 check successfully installs both
maps and reaches bubblewrap; the container's outer namespace policy then
rejects bubblewrap mount setup with `Failed to make / slave: Permission denied`,
even with container-scoped `CAP_SYS_ADMIN`. The same mapped payload and cleanup
pass on the development Linux host. A checksum-verified Ubuntu 22.04.5 KVM VM
then completed the current adapter's `create`, subordinate-UID `run`, and
`destroy` flow using Ubuntu's util-linux 2.37.2 and bubblewrap 0.6.1. The payload
confirmed a non-root in-domain uid, readable Ubuntu CA bundle, and private mount
namespace. A follow-up strict-attestation run registered the live domain cgroup,
uid, and namespaces with busd, then completed `bus.ping@v1` from inside the
domain with `cgroup=ok`, `namespaces=ok`, `ancestry=ok`, and `uid=ok` in the
daemon log. This closes Ubuntu bus namespace attestation; granted-profile TLS
validation is recorded below, and compositor validation remains open. Both runs used disposable VM
overlays and seeds; no host packages or UID maps were changed.

On the openSUSE development host, `demos/network-grants/run.sh` passed 89 checks
in 15 steps. Curl 8.23 inside a real domain verifies a locally generated,
SAN-matching private CA that is available only through the configured hashed
`SSL_CERT_DIR`, without `-k`. OpenSSL independently verifies that CA with
`SSL_CERT_FILE` disabled and the mounted directory enabled. To support curl
builds that reject CA directories when a bundle is configured, domain setup
adds validated certificate PEM blocks from hashed entries to the read-only
compatibility bundle; unrelated filenames and private-key blocks are excluded.
The demo also verifies that a denied host is never reached, mismatched TLS SNI
is refused, telemetry is bus-stamped, policy revocation takes effect, and
temporary domains are cleaned up. Two claims remain unproven by design: TLS
tunnel contents and manifest verbs as a source of host grants.

The curl run exposed that bubblewrap had created synthetic `/etc` parents with
mode 0700. OpenSSL could read the mounted CA through the sandbox setup, but curl's
stat/open as the app uid received `EACCES`. The adapter now sets the minimal
`/etc` and `/etc/ssl` directories to searchable 0755; only selected public files
are mounted there, and the CA bundle remains read-only. Ubuntu VM execution now
confirms the bundle is readable, and a strict bus namespace smoke passes on the
same Ubuntu release. The full network/TLS profile demo subsequently passed in
Ubuntu KVM; live review of network controls and the compositor remains open.

    go build ./... && go test ./... && ./demo.sh

Requires `bwrap`, and for snapshots `btrfs-progs` on a btrfs data dir. The
data dir is `$AURORA_DOMAINS_DIR` or `${XDG_DATA_HOME:-~/.local/share}/aurora/domains`.

## Operations and their Linux mapping

| Contract 3 operation | Command | Linux mechanism | Status |
| --- | --- | --- | --- |
| Terminate domain processes | terminate <n> | writes 1 to the domain's cgroup v2 cgroup.kill atomically; returns an explicit error when the kernel lacks this operation rather than signaling a racy PID list | implemented; controller invokes only after the five-second close deadline |
| Create / destroy domain | `create`, `destroy [--keep-data]` | dir tree with `config/ data/ cache/` as btrfs subvolumes (plain dirs elsewhere, said in the output); metadata in `domain.json` | implemented |
| Run in domain | `run <n> -- cmd` | `unshare` makes a user namespace and maps the domain's subuid (`newuidmap`), `bwrap` makes new pid, ipc, uts, cgroup (and net) namespaces inside it, tmpfs root, new session, read-only `/usr` + merged-usr links, minimal `/etc`; `setpriv` drops to the domain's uid with two capabilities (see "Per-domain uid") | implemented |
| Restrict filesystem and syscalls | (none) | the mount namespace is the filesystem restriction; Landlock and seccomp are **not** applied | partial (mount ns only) |
| Grant file / folder | `grant <n> <path> [--ro\|--rw]`, `revoke` | bind mount of exactly that path at the same absolute path | implemented |
| Mount a file into a RUNNING domain | `drop <n> <path> [--ro\|--rw]`, `undrop <n> <id>` | nsenter into the domain's user namespace, a private copy of the host mount namespace there to `open_tree` exactly that inode (opened with no symlinks, device and inode re-checked), `mount_setattr` read-only, then `setns` into the domain's mount namespace and `move_mount` onto a placeholder under `/run/aurora/drops/<id>/` (the domain's own socket dir). Needs the per-domain-uid mode: without it the mount namespace belongs to an outer user namespace and the command refuses with that reason. Decision 0020 | implemented; tested against a sandbox shaped like a per-uid run (`dropmount_test.go`), not against a real `domain run` with a subuid range, which this host lacks |
| Grant net host | `grant <n> --net <host>` | the domain always keeps `--unshare-net`; a grant lets it reach that one name through a host-side proxy on a unix socket (HTTP `CONNECT` / absolute-URI, TLS SNI checked). Exact names only: no wildcards, no ports. Decision 0015 | implemented (by name; tunnelling over a granted host and local-network egress are not stopped, see 0015) |
| Grant device | (none) | would be a `--dev-bind` of one node | not built |
| Snapshot / roll back | `snapshot [--tag]`, `rollback` | `btrfs subvolume snapshot` of all three subvolumes; rollback deletes the live subvolume and re-snapshots the snapshot (so it can be reused) | implemented on btrfs, clear error elsewhere |
| Resource budget | `limit --memory --pids --cpu` | cgroup2 files in a per-domain cgroup under the user's delegated `user@UID.service`; `run` starts the domain inside it (`CLONE_INTO_CGROUP`) | partial: see below |
| Identity | `exec-id`, `sockpath`, `cgroup`, `nsid`, `uid` | see below | implemented (MVP) |
| Suspend / resume | (none) | cgroup freezer (`cgroup.freeze`) is in the same delegated tree and would work; not built | not built |
| Shared memory | (none) | memfd + seals; belongs to the bus work | not built |
| Show / list | `list`, `show` | reads metadata | implemented |

### Resource limits on this host

systemd delegates only the `pids` controller to the user manager here
(`cat /sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/cgroup.controllers`
prints `pids`). So `--pids` is enforced and tested; `--memory` and `--cpu`
are recorded in the metadata but **cannot be enforced unprivileged**. `domain
limit` prints `NOT ENFORCED` per controller with the reason and exits 3, and
`domain run` prints a warning each time. Enabling them needs root once, e.g. a
drop-in `[Service] Delegate=memory cpu io pids` for `user@.service`. This was
not attempted (no sudo).

## Identity and SO_PEERCRED

The bus derives the sender's identity from the connection, never from a
message. Chosen mechanism: **a per-domain socket directory**. `domain run`
creates `$XDG_RUNTIME_DIR/aurora/domains/<name>/` (mode 0700) and bind-mounts it
into the domain at `/run/aurora`; the domain gets
`AURORA_BUS_SOCKET=/run/aurora/bus.sock`. The bus listens at
`domain sockpath <name>` (`<dir>/bus.sock`) once per domain. A connection
accepted on that listener comes from a process that was given that directory,
i.e. from that domain; the bus labels it with `domain exec-id <name>`
(`domain:<name>:<16-hex-id>`) and reads `SO_PEERCRED` for pid/uid as extra
evidence (pid is translated into the bus's pid namespace). The bus side is
implemented: `busd --domain "$(domain exec-id N)=$(domain sockpath N)"` (or the
`bus.domain.add@v1` control verb, which the controller calls on create and
`bus.domain.remove@v1` on destroy). `bus/demo-identity.sh` runs it end to end
with two real domains; the bus README has the capability handles that hang
off that identity. The test suite
connects from inside a domain to a host-side listener on that socket.

### Kernel-attested membership (`domain cgroup`)

Every `domain run` now starts the sandbox inside the domain's own cgroup
(`<user@UID.service>/aurora-domains/<name>`, created if missing, with or
without limits, via `CLONE_INTO_CGROUP`). `domain cgroup <name>` prints that
path in the form `/proc/<pid>/cgroup` uses (not `/sys/fs/cgroup/...`), for the
bus to register: `busd --domain ID=SOCK --domain-cgroup ID=$(domain cgroup N)`
or `"cgroup"` in `bus.domain.add@v1`. The bus then reads SO_PEERCRED's pid and
`/proc/<pid>/cgroup` and refuses a connection from outside it
(`bus/README.md`, "Attestation"). No controller is needed, only a delegated
cgroup subtree; without one `domain cgroup` fails with the reason and `run`
warns `running WITHOUT a domain cgroup`. Tested (`TestRunPlacesProcessInDomainCgroup`):
a python process started by `Run` connects to a host listener and its
SO_PEERCRED pid's cgroup is the domain's; a host process's is not.

The cgroup is named after the domain only, so two stores on one host with a
domain of the same name share it. The path is as seen from the host cgroup
namespace; a bus daemon in another cgroup namespace would see different paths.

### User fonts in the sandbox

`domain run` exposes conventional per-user font directories under
`/run/aurora/fonts/` as read-only mounts, so apps can use installed families
without receiving the user's full data directory. Before mounting, the adapter
resolves each font path and accepts it only when its target is beneath the
canonical `HOME` or an explicitly configured `XDG_DATA_HOME`. A font-directory
symlink that escapes those roots is skipped, and the same canonical target is
mounted only once when the configured and conventional font roots overlap. The
Linux adapter builds with this check; selecting and rendering a user-installed
font such as Hack still needs live desktop review.

### Namespace identity (`domain nsid`)

A process in the cgroup is not necessarily the domain: the cgroup directory is
owned by the host uid, so a same-uid process can write its pid into
`cgroup.procs`. A process started by `domain run` is additionally in bwrap's
own pid, mount, ipc and uts namespaces, which the kernel names by the inode of
`/proc/<pid>/ns/<type>`. `domain run` starts bwrap with `--info-fd` (to learn
the sandbox init pid) and `--block-fd` (to hold the payload), reads
`/proc/<init>/ns/{pid,mnt,ipc,uts}`, records `{pid, start time, ids}` in
`domain.json` (`ns`) for the long-lived run, and, if `AURORA_BUS_SOCK` is set, sends
`bus.domain.ns@v1` to that daemon BEFORE releasing the payload, then removes
the registration when the run ends. `domain run --transient <name> -- <cmd...>`
registers a short-lived helper with busd for attestation but leaves `domain.json`
pointing at the long-lived window run. The controller uses this for approval
preflight helpers, so a finished helper cannot overwrite the namespace that a
later file drop must mount into. `domain nsid <name>` prints the live run's
`type:inode` pairs and fails if the recorded init pid is gone (the identity is
PER RUN: every run makes new namespaces, and pinning them would need
CAP_SYS_ADMIN, so there is no per-domain namespace). The user namespace is not
recorded: bwrap swaps it after `--block-fd` releases (when it sets up `/dev`),
so its inode is not the payload's at that point. A registration failure is a
warning; a bus that attests namespaces then refuses the domain. Tested:
`TestNSIDMatchesTheRunningPayload`, `TestRunRegistersWithBus` (registration
precedes the payload, removal follows).

### Per-domain uid (`domain uid`)

Each domain's processes run under their own SUBORDINATE uid, so
`SO_PEERCRED` on the bus socket reports a uid that is neither the host user's
nor another domain's. Needs `/etc/subuid` and `/etc/subgid` entries for the
user, `newuidmap`/`newgidmap` (setuid helpers, no root needed), util-linux
`unshare` (2.38+, which calls them) and `setpriv`. Without them `run` warns
`running WITHOUT its own uid` and uses the old single-uid sandbox.

*Scheme.* The domain's host uid is `subuid_start + (fnv32a(name) mod count)`,
probing upward past ids other domains hold (under a lock on
`<store>/.uid.lock`); the result and the gid are recorded in `domain.json`
(`uid`, `gid`) when the domain is created (or on first use for older domains)
and kept while still inside the user's range. `domain uid <name>` prints it.

*Sequence.* `run` execs `unshare --user --fork --kill-child` around a small
host-side shell gate. The child stops itself before exec; the parent finds its
PID through `/proc`, calls `newuidmap`/`newgidmap` to install both ranges, then
resumes it. This avoids depending on util-linux's newer `--map-users` option
syntax and leaves `setgroups` available long enough for the child to clear
inherited supplementary groups. The mapped child (now namespace root, with full
capabilities in that namespace only) execs `bwrap` WITHOUT `--unshare-user`,
which does the mounts and namespaces and execs `setpriv --reuid 1+off --regid 1+off --clear-groups`, which keeps only
`CAP_DAC_OVERRIDE` and `CAP_FOWNER` (bounding, inheritable, ambient),
sets no-new-privs and execs the payload. cgroup placement, `--info-fd` /
`--block-fd`, namespace registration and grants are unchanged (the cgroup fd
goes to the `unshare` process; its children inherit). Bubblewrap still holds
the payload until the controller has recorded and registered its namespaces.

*Compatibility status (2026-11-12).* The parent-controlled mapping path builds
and completes a full `domain run` payload and `domain destroy` cleanup in an
isolated temporary store on the development Linux host. Ubuntu 22.04's
util-linux 2.37.2 also passes UID/GID map setup and reaches bubblewrap in a
disposable container, confirming the older option syntax is handled. The
container's outer namespace policy rejects bubblewrap's mount setup
(`Failed to make / slave: Permission denied`), even with `CAP_SYS_ADMIN` added
to that container. A checksum-verified Ubuntu 22.04.5 KVM VM subsequently
completed domain create, subordinate-UID payload execution, CA-bundle access,
private mount namespace creation, and destroy. A second Ubuntu VM run now
passes strict bus namespace attestation with live namespace registration and
cgroup, namespace, ancestry, and UID checks. The full 89-check network-grants
demo also passes in the Ubuntu VM, including private-CA TLS through an explicit
host grant. The live desktop host was not changed; Deskbar interaction and
established-tunnel revocation through a real client still need review.

*Files (chosen: map the real uid, give the domain DAC_OVERRIDE/FOWNER; not
chown).* The domain's subvolumes and every path grant are owned by the real
uid, which appears inside as uid 0. A subuid process cannot normally touch
them, so the payload keeps the two capabilities that bypass owner checks, in
the domain's user namespace only; they work exactly over inodes whose owner is
mapped there (the real user's, and the domain's own subuids), which is the
set of files the domain could already reach as the real uid. Nothing is
chowned, so existing data, snapshots, and rw grants keep working unchanged.
Consequences: (1) files the domain creates are owned by its subuid on the
host, so the host user cannot read 0600 files in `data/` or delete them
directly; `destroy`, `rollback` and snapshot cleanup fall back to
`rm -rf` run as namespace root (`rmInUserns`), and the same is needed for
files the domain created inside an rw grant; (2) the domain holds
`CAP_DAC_OVERRIDE`+`CAP_FOWNER` where it used to hold none, so a file in a
granted directory is readable and chmod-able regardless of its mode; (3) inside
the domain `id` shows the namespace uid (`1+off`), which has no `/etc/passwd`
entry. Tested: `TestDomainProcessPeerCredIsItsSubuidAndDomainsDiffer`,
`TestUIDCollisionProbesToNextFreeID`, `TestDomainFilesAndCapsUnderSubuid`.

*What it attests, and what it does not.* The bus can require the peer's uid
(`busd --domain-uid ID=$(domain uid N)`), which refuses every host process
running as the real user on uid grounds alone. It does NOT stop a same-user
attacker: the subuid range belongs to the same user, so that user can map it in
a user namespace of its own, and the namespace the domain lives in was created
by that user, so it can enter it. See Weaknesses and `bus/README.md`.

Weaknesses, stated plainly:

- Membership is attested, intent is not. A same-user host process can no longer
  become the domain by writing to `cgroup.procs` (refused on uid and namespaces;
  `bus/demo-identity.sh` 8c), nor by entering the namespaces while keeping its
  own uid (8f, refused on uid). Per-domain uids alone did NOT close the setns
  attack: the sandbox's user namespace is owned by the host user, who holds
  every capability in it, so the attacker `setns`es in, joins the cgroup, takes
  the domain's uid and connects (8g). The bus now also requires the peer to
  descend, by real parent, from the registered sandbox init pid (the pid this
  adapter records in `nsrun.go` and registers); the 8g attacker forks after
  `setns`, its parent is the host, and it is refused on ancestry alone (measured
  on this host). A real `domain run` process, including one whose parent exited
  (reparented to the sandbox init), is accepted. This does NOT stop an attacker
  that acts THROUGH a real domain process (for example by `ptrace`-injecting
  into it); that experiment was not run, and ancestry accepts such a process by
  construction. Outside the namespace, a plain `setuid` to the domain's uid
  fails (8h); a forged uid in the attacker's own user namespace (8i) still
  fails on namespaces (8j). Closing injection needs a uid the host user does not
  control (root-created namespaces) or a policy denying `ptrace`/`setns` to the
  user's other processes.
- A passed file descriptor still lets the receiver speak as the domain.
- Any process the domain starts is in the cgroup and is that domain; the bus
  cannot tell the app from a shell it spawned.
- A domain given another domain's socket directory still cannot use it: its
  processes are in the wrong cgroup.
- `AURORA_DOMAIN_ID` in the environment is a convenience, not an attestation:
  the domain can read and forward it.
- Without cgroup delegation (no systemd user session) there is nothing to
  attest with and the bus falls back to socket identity (loudly; or refuses
  under `--attest-domains=require`).

## What is and is not isolated (honest caveats)

This is a toy. bwrap with user namespaces is real isolation, and the test suite
proves the default domain cannot read a file in `$HOME`, a granted file is
readable alone, `--ro` grants are not writable and there is no network by
default. Not done:

- No Landlock, no seccomp filter: the domain can make any syscall the kernel
  exposes to an unprivileged userns (the attack surface of userns itself,
  and kernel bugs, are in scope for a determined attacker).
- Net grants are by name and enforced by a proxy (0015), not by the kernel:
  a domain that tunnels over a granted host, or whose granted name resolves
  to a loopback or private address, is not stopped. The domain's own network
  namespace is always empty, so raw sockets, hard-coded IPs, QUIC and DNS
  find nothing.
- `/etc/passwd`, `group`, `nsswitch.conf`, `ld.so.cache` (plus certificate
  stores with a net grant; no resolv.conf or hosts) and all of `/usr` are
  readable. `/usr` is not secret, but it is not nothing.
- The Linux adapter finds common host CA bundle paths and binds one at
  `/etc/ssl/cert.pem`; set `AURORA_HOST_CA_BUNDLE` when a distribution
  or local trust setup uses another path. If no usable bundle is found,
  `domain run` warns that TLS verification may fail unless a usable
  `SSL_CERT_DIR` is configured. An explicit directory is exposed read-only
  under `/etc/ssl/aurora-certs/dirs/` and the guest variable points only to those
  mounts. Standard `/etc` trust directories are still mounted for clients that
  use their normal defaults.
  Go/OpenSSL-backed curl, Python requests, Git, and Node receive the stable
  bundle path through their conventional environment variables. The adapter
  leaves `CURL_CA_BUNDLE` unset because curl 8.23 rejected the same bundle when
  that variable overrode the working `SSL_CERT_FILE` setting; verify this with
  each supported curl TLS backend on the target distribution.
- Granting a directory exposes everything below it; a granted path is
  canonicalised (symlinks resolved) when granted. `grant --exact` is for a
  caller that already resolved and authorised the path (the controller): it
  binds the path as given and refuses it unless it is absolute, clean and
  already canonical, so a symlink swapped after the caller's check fails the
  grant instead of redirecting it. A swap between the grant and `run` (bwrap
  resolves again) is not closed; that needs fd-based binds.
- Running domains are not stopped by `destroy`; the data tree is removed from
  under them. Metadata writes are atomic but not locked across processes.
- Btrfs: unprivileged `btrfs subvolume delete` fails (EPERM) on non-empty
  subvolumes, so `destroy` and `rollback` empty then remove them. A nested
  subvolume created inside `data/` would need the `user_subvol_rm_allowed`
  mount option. Subvolume deletion of snapshots is the same.
- `/usr/sbin` is often not on an unprivileged PATH; the tool also probes
  `/usr/sbin/btrfs`.
