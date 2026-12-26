# controller

`controllerd` loads app manifests, registers one bus service named `registry`, and runs verbs inside isolated domains. `controller` is a thin CLI for driving it. Phase 5 of the plan (registry, provenance v0); Phase 8's supervisor is not here.

    cd controller && go build ./... && go test ./... && ./demo.sh

    controllerd --apps apps[,more/dirs] [--socket S] [--domain-bin P] [--exec id=path ...] [--require-isolation] [--no-gesture-grants] [--require-powerbox] [--powerbox-key F] [--timeout 1m] [--approval-timeout 60s] [--auto-approve]

Manifests are read from `<dir>/<app>/manifest.toml` and validated with `contracts/manifest`. An invalid or duplicate manifest is logged as `SKIPPED <path>: <reason>` and skipped.

## Registry protocol

Requests go to service `registry` with the verb in the envelope's `verb` field. Payloads are JSON.

`registry.apps@v1`, request `{}`:

    {"apps":[{"id":"org.aurora.lumen","name":"Lumen","version":"0.1.0","verbs":["resize@v1","export@v1","histogram@v1"],"atlas_columns":[{"id":"created-by","title":"Created by","type":"string","width":160,"verb":"describe@v1"}]}]}

`atlas_columns` is omitted when an app declares none. It is presentation metadata only; listing a
column does not grant filesystem access or authorize its provider verb. Atlas/provider requests
must still pass their own caller and current-path authority checks.

`registry.refresh@v1`, request `{}` (session socket only), re-reads the configured app paths and
adds new, executable windowed apps that declare no verbs and request only `device:wayland`. A
malformed/unreadable catalog or a new app with broader capabilities refuses the whole refresh.
Existing app manifests and removals stay unchanged until controller restart; changed existing
manifests are reported in `deferred`, including whether `manifest.Diff` says fresh consent is
required, and uninstalls are listed in `removed_pending`. The CLI form is `controller refresh-apps`.

`registry.verbs@v1`, request `{"accepts":"image/png"}` (`accepts` optional; omitted means all verbs of all apps):

    {"verbs":[{"name":"resize@v1","app":"org.aurora.lumen","effect":"write","accepts":["image/png","image/jpeg"],"summary":"..."}]}

`registry.describe@v1`, request `{"app":"org.aurora.lumen","verb":"resize@v1"}`:

    {"app":"org.aurora.lumen","verb":"resize@v1","effect":"write","summary":"...","accepts":["image/png","image/jpeg"],
     "input":{"width":"int","height":"int?"},"output":{"image":"image/*"},"capabilities":["path:~/Pictures"]}

`input`/`output` are the manifest's field-to-type maps; a `?` suffix means optional.

`registry.provenance.describe@v1` accepts one path or a bounded batch, request
`{"paths":["/run/aurora/drops/17/report.pdf","/run/aurora/drops/17/photo.png"]}`:

    {"scope":"paths covered by this window's current read-only file drops","descriptions":[{"path":"/run/aurora/drops/17/report.pdf","known":true,"app":"org.aurora.magick","verb":"convert@v1","domain_attested":false,"verification":"controller-claim; not independently verified","source":"..."},{"path":"/run/aurora/drops/17/photo.png","known":false}]}

This domain-only bridge rejects paths outside the caller's live read-only drop and serializes the
lookup against drop release. A batch is limited to 256 unique clean absolute guest paths, all of
which must be covered by live read-only drops owned by the caller window. The controller resolves
the guest paths to host index keys internally, then rewrites the responses to guest paths so host
mount locations are not disclosed. The endpoint does not grant ongoing index access or expose
other files' records. A one-path request retains the `description` response field for compatibility.

`registry.invoke@v1`, request:

    {"app":"org.aurora.lumen","verb":"resize@v1","input":"/abs/path/in.png","args":{"width":800},"output":"/abs/path/out.png",
     "ticket":"<optional powerbox ticket for the input>","output_ticket":"<optional, for the output>"}

Success (response envelope):

    {"ok":true,"output":"/abs/path/out.png","provenance":{"file":"/abs/path/out.png","app":"...","verb":"...","inputs":["..."],"args":{},"isolated":true,"ts":"..."},
     "isolated":true,"grants":[{"path":"/abs/path/in.png","mode":"ro","source":"gesture"},{"path":"/abs/path/out.png","mode":"rw","source":"gesture"}],
     "result":{...},"log":"..."}

`grants` says what the domain was given and how that was authorised (see "Ambient and gesture grants"). `approval` (see "Approval") appears for `external` and `destructive` verbs; `needs_approval:true` when approval was required and given. `isolated`, `result` (the app's stdout if it is JSON) and `log` (tail of the app's stderr) are additions; a launcher may ignore them. For a `read` verb (e.g. `histogram@v1`) there is no `output` or `provenance`; the data is in `result`, and passing `output` is an error.

Failure: an **error-kind envelope** whose payload carries both the bus's `code`/`message` and the registry's shape:

    {"ok":false,"error":"...","detail":"...","code":"no_such_app","message":"..."}

(`error` and `message` are the same text.) Codes: `no_such_app`, `no_such_verb`, `bad_request`, `bad_input`, `bad_output`, `unsupported_type`, `bad_args`, `not_implemented`, `app_failed`, `no_output`, `domain_error`, `isolation_unavailable`, `exec_error`, `approval_denied`, `approval_timeout`, `approval_unavailable`, `gesture_grant_refused`, `powerbox_required`, `ticket_unavailable`, `ticket_malformed`, `ticket_bad_signature`, `ticket_expired`, `ticket_reused`, `ticket_wrong_app`, `ticket_wrong_verb`, `ticket_wrong_mode`, `ticket_wrong_path`. The same shape is used for failures of the other three verbs. `bus` clients see it as a `RemoteError`; the payload is still readable.

Validation before anything runs: `input` and `output` absolute, input an existing regular file, output directory exists, output differs from input, the input's type (sniffed bytes, then extension) matches the verb's `accepts`, and `args` match the verb's `input` schema (no unknown keys, required keys present, `string`/`path`/`int`/`float`/`bool` types checked).

## How a verb runs

The app contract (what the controller expects of an app, chosen to match Lumen's JSON-on-stdin form): an executable `run`, `<last id segment>` (`lumen`) or `bin/<last id segment>` in the app directory, or one given with `--exec id=path`. It is called as `<exe> --verb NAME` with `{"input":F,"output":F,"args":{...}}` on stdin and answers JSON on stdout; exit 0 is success.

Per invoke, in a domain named `app-<up to 11 chars of the id, sanitised>-<16 hex of sha256(full app id)>` (for example `app-org-aurora-921cd3f28d8d99c9`). The readable part is lossy (`.` and `-` both become `-`); the hash of the whole id is always appended, so distinct valid ids such as `org.aurora.lumen` and `org.aurora-lumen` can never share a domain, its `config/`, `cache/`, `data/` or its `data/app` image. (Injective up to a 64-bit hash collision; a 32-character name cannot do better.) Invokes are serialised per domain name, so the lock matches what is shared by construction.

1. `domain create` if the domain does not exist.
2. Copy the app directory (and the `--exec` binary) into the domain's own `data/app`. The app's code is part of the domain, not a grant.
3. The controller creates the single output file (empty; an existing one is truncated; a symlink or non-regular file at that name is refused), then `domain grant <d> <input> --ro --exact` and `domain grant <d> <output file> --rw --exact`. The output's directory is not granted: siblings of the output file are neither readable nor writable, and the directory is not listed inside the domain beyond the granted files. Nothing else is granted. A `read` verb gets only the input. `--exact`: the controller resolves symlinks once, classifies that path and hands those same bytes to the domain, which binds them as given and refuses the grant if the path is not already canonical (a symlink changed since the check), rather than resolving again.
4. `domain run <d> -- /domain/data/app/<exe> --verb ...` with the request on stdin, under the `--timeout`.
5. `domain revoke` both grants, also when the app failed.

So the domain sees `/usr` read-only, its own `/domain/*`, the input file and the output file (nothing around them), and no network. This is what makes decision 0002's claim about wrapped CLI tools true: the tool is run in a domain granted exactly its declared input and output. `controller/internal/service` has tests that run a real bwrap domain: one checks the grants are gone afterwards and an ungranted file is unreadable; the other probes from inside the domain during the invoke that a sibling of the output file is unreadable and unwritable and the output file is writable. Invokes sharing a domain are serialised; different domains run in parallel.

**Finding the domain CLI:** `--domain-bin`, then `$AURORA_DOMAIN_BIN`, then `domain` on `PATH`, then `adapter/linux/out/domain` found upwards from the working directory. Build it with `cd adapter/linux && go build -o out/domain ./cmd/domain`. The domain data dir follows the CLI's (`$AURORA_DOMAINS_DIR`).

**Fallback:** if the CLI or `bwrap` is missing, controllerd warns at start and at every invoke (`WARNING: running ... UNISOLATED on the host`), runs the app directly, and reports `"isolated":false` in the reply, the event and the xattr. `--require-isolation` turns this into an `isolation_unavailable` error instead.

## Bus identity of app domains

When controllerd ensures an app's domain it asks the adapter for `domain exec-id` and `domain sockpath` and registers the pair with busd (`bus.domain.add@v1`, over its session-socket connection). `domain run` binds that socket's directory into the domain at `/run/aurora` and sets `AURORA_BUS_SOCKET=/run/aurora/bus.sock`, so an app that dials it appears on the bus as `domain:<name>:<hex>` instead of `uid1000:<comm>` (`cmd/busprobe` and `demo.sh` show this with a real bwrap domain). Registration is once per domain per controllerd run; "already registered" counts as success. On SIGINT/SIGTERM controllerd unregisters what it registered (`Invoker.Close`/`Teardown`); domains themselves are never destroyed by the controller.

Failure is not fatal: busd refusing, the identity lookup failing or no bus all log a WARNING and the invoke proceeds. The record then has `domain_attested:false` (or no `domain`), and the app cannot reach the bus as its domain. The socket is the identity, with the weaknesses in `bus/README.md`.

## Provenance v0

For every verb that writes a file, after the file exists, controllerd publishes on `provenance.created`:

    {"file":"/abs/out.png","app":"org.aurora.lumen","domain":"domain:app-org-aurora-921cd3f28d8d99c9:4b6f615504be4fd5","domain_attested":true,"verb":"resize@v1","inputs":["/abs/in.png"],"args":{"width":800},"isolated":true,"grants":[{"path":"/abs/in.png","mode":"ro","source":"gesture"},{"path":"/abs/out.png","mode":"rw","source":"gesture"}],"approval":{"required":true,"route":"interactive","decision":"allow","request_id":"...","by":"uid1000:aurora","at":"<RFC3339>"},"ts":"<hlc>"}

and writes the same JSON to the output file's `user.aurora.provenance` xattr (a failure logs a warning; the event is still sent). `ts` is a hybrid logical clock from the bus's `hlc` package, local to controllerd. `domain` is the app's domain identity, the name the bus can attest, beside `app` (a manifest id). The event itself is still published by the controller, so its envelope `from` stays `uid1000:controllerd`: that is the truthful actor (the controller ran the verb; the app is not the publisher and never touches the bus for this). The app's identity belongs in the payload. `domain_attested` says busd had that domain registered when the verb ran. A failed invoke publishes nothing. `controller provenance <file>` reads the xattr back. Paths are canonical (symlinks resolved).

## Ambient, gesture and powerbox grants

Every filesystem grant (the input file `ro`, the output file `rw`) is classified before the domain is touched, and the class is recorded in the reply, the bus event and the xattr.

- **ambient**: covered by a `capabilities.paths` entry in the app's manifest. The user consented to it at install time (decision 0002). The grant must be the declared path or below it, and access is honoured: a `read` declaration covers only `ro` grants, `write` covers both.
- **gesture**: not covered. Legitimate only because the caller asked for it for this one invocation, which is the plan's powerbox model: picking a file grants that file and nothing more. The user's action is the authority, not the manifest.

- **powerbox**: not covered by the manifest, but the request carries a valid grant ticket minted by the powerbox picker (`shell/cmd/powerbox`) for exactly this path, mode, app and verb. A valid ticket outranks a manifest declaration for the grant it names.

Tickets (`controller/ticket`): HMAC-SHA256 over `{path, mode, app, verb, nonce, exp}`, single use, 60s by default. `ticket` authorises the input grant (`ro`), `output_ticket` the output grant (`rw`). A bad ticket is refused with its own code and never downgraded to a gesture; a request refused for any other reason does not spend its tickets. The key is a 0600 file, `$XDG_RUNTIME_DIR/aurora/powerbox.key` (`--powerbox-key`, `$AURORA_POWERBOX_KEY`), shared with the picker and created by whichever starts first; controllerd refuses a key file that is not 0600 and owned by it, and without a usable key refuses every ticket (`ticket_unavailable`).

**What this is not.** The ticket proves a process holding the key signed it, not that a human chose the file. Any same-user process that can read the key file can mint tickets, and the picker is an ordinary terminal process, not a compositor-drawn trusted path. `--require-powerbox` therefore raises the cost of a same-user bus client asking for an arbitrary path; it does not stop one that reads the key or drives the picker. The spent-nonce ledger is in memory and a restart forgets it. Full statement: decision 0007.

Enforced today:

- A verb with effect `read` takes no `output`, so it can only ever receive the `ro` input grant (pinned by a test).
- A verb's `capabilities = ["path:..."]` must name a declared capability. This is checked by the manifest validator at load; the app is skipped with the reason (`SKIPPED <path>: ... "path:~/X" is not among the app's requested capabilities`).
- `external` and `destructive` verbs that need any grant that is not `ambient` (gesture or powerbox) are **blocked until approved**; see "Approval".
- `controllerd --no-gesture-grants` refuses any invoke needing a gesture grant with `gesture_grant_refused`, before any domain call. Default off.
- `controllerd --require-powerbox` refuses any grant that is neither ambient nor powerbox with `powerbox_required`, before any domain call and before tickets are spent. Default off. `--no-gesture-grants` still refuses only gesture grants, so it lets powerbox grants through too; `--require-powerbox` is the stricter-in-intent setting.
- Approval is required for gesture and powerbox grants alike: a picked file is still a grant the manifest never declared, and the picker's ticket proves a key was held, not that the user meant a destructive act.

The coverage rule lives in `internal/invoke/grants.go` (`classify`); `contracts/manifest` does not export one. `~/` expands from `$HOME`, symlinks are resolved on both sides. Decision record: `contracts/decisions/0007-ambient-and-gesture-grants.md`.

Limitation: plain `aurora open <file>` passes whatever path was typed, so it is a gesture; with `--require-powerbox` on, use `aurora open --pick`. Without it (the default) the manifest still narrows nothing by itself. The compositor's trusted path (see "Approval") covers approvals only; the picker is still a terminal program.

## Approval

A verb whose effect class is `destructive` or `external` and whose invoke needs any grant that is not `ambient` does not run until someone allows it. There are two ways it is asked, tried in this order: the **compositor route** (below) when the compositor's trusted socket answers, else the **bus route** (steps 1 to 4). Order inside `Invoke`: validation, grant planning and ticket checks, `--no-gesture-grants` / `--require-powerbox`, **approval**, then ticket redemption, the domain lock, the output file, grants and the run. A deny, timeout or cancel therefore leaves no output file, no domain call, no spent ticket and no provenance.

1. The controller publishes `approval.requested`: `{request_id, app, domain, domain_name, domain_attested, verb, effect, grants:[{path,mode,source}], args, timeout_seconds, expires_at}`. These are the values it will run, taken from the same variables, not re-read later.
2. It waits for a decision, `--approval-timeout` (default 60s). No decision means **deny**: `approval_timeout`, "no decision within 60s, so the answer is deny". It publishes `approval.decided` `{request_id, decision, by, reason}` either way.
3. A decision is a request to the `registry` service: `approval.decide@v1 {"request_id","decision":"allow"|"deny"}` (`controller decide <id> allow|deny`). **Who may decide:** busd stamps `from` from SO_PEERCRED, and the controller accepts only `uid<its own uid>:<process>`. An app's domain connects as `domain:<name>:<hex>` and gets `not_permitted`; so does any other uid. The request id is random, unknown and already-decided ids fail (`no_such_request`), and the first decision wins.
4. A denial returns `approval_denied` ("... was denied by uid1000:aurora").
5. Outcome: the reply and the provenance (event and xattr) carry `approval:{required, route, decision, request_id, by, key?, at}`. Routes: `compositor` (below), `interactive` (a decision arrived on the session socket), `auto-approve`, and `ambient` (destructive/external but every grant declared in the manifest, `required:false`: consent happened at install). Write and read verbs carry no `approval` field.
6. With no `Approver` (an `Invoker` built without one) such verbs are refused with `approval_unavailable`. It fails closed.

**Compositor route.** Before the bus route, the controller dials the compositor's trusted socket (`--compositor-socket`, env `AURORA_TRUSTED_SOCK`, default `$XDG_RUNTIME_DIR/aurora-trusted.sock`; `--no-compositor-approval` disables it) and sends the real app, domain name, domain bus identity, verb, effect, grants and args with the timeout. The compositor draws the prompt itself and reads the keystroke (`compositor/README.md`, "Trusted path"); the reply is `allow` or `deny` plus the key. Allow records `approval:{route:"compositor", by:"compositor", key:"a", ...}`; deny and timeout give `approval_denied` (naming the key) and `approval_timeout`, with nothing run. On this route no `approval.requested` is published, so the launcher's terminal prompt does not also appear and nothing on the bus can answer; `approval.decided` is published with `route:"compositor"`. **Domain verification in the answer.** The compositor checks the domain identity against busd itself and replies `domain_verified` (`"true"`, `"false"`, `"unknown"`) and `domain_verify_detail`; the controller records both in `approval` (provenance event and xattr), mapping anything else, or a missing field from an older compositor, to `"unknown"`. `"true"` means busd has that domain registered with a cgroup it attests. It does not mean the invoke ran in it: the controller says which domain it intends, the compositor only checks that domain exists. To make `"true"` reachable the controller now registers each domain with busd **with its cgroup** (`domain cgroup <name>`; before, it registered none, so busd could not attest it and every domain would have verified `false`), and, when the domain already exists, makes sure it is registered before it asks. A domain's first invoke has no domain yet, so its prompt honestly shows unverified (`demo-verified.sh` step 1). A cgroup that cannot be read registers the domain without one and logs a WARNING. Namespace attestation (`"ns":true`) is not requested, so busd's cgroup-only caveat in `bus/README.md` applies.

**Bus-attested domain (pre-flight).** Before the compositor prompt the controller runs `cmd/aurora-preflight` inside the app's domain (`domain run`, the same way as the payload). The helper needs no grants: it connects to `$AURORA_BUS_SOCKET` (`/run/aurora/bus.sock`, the domain's own socket), publishes `approval.preflight` with the request id, app, verb, effect and grants, and waits for a ping to confirm busd handled it. busd stamps `from` with the domain identity; the compositor reads the event from the bus log by request id and shows the bus's domain, flagging a disagreement with the one the controller named (`compositor/README.md`, "Bus-attested domain"). To make this possible the controller now creates the domain and registers it with busd (with its cgroup) before the prompt, so even a first invoke has a domain to attest; the helper binary is copied to `<domain>/data/helpers/` (`domain.CLI.InstallHelper`, an optional `HelperInstaller` of the runner). The helper is found by `--preflight-bin`, next to `controllerd`, or in `PATH`; if none is found, or it fails or times out (5 s), the controller logs a WARNING, still sends the prompt, and the compositor shows the domain as the controller's claim. Provenance `approval` gains `domain_source` (`"bus"` or `"claim"`), `domain_shown` (the identity displayed) and `domain_mismatch`. Cost, measured with `demo-attested.sh`: `domain run` of the helper took 11 ms against 10 to 11 ms for `domain run /bin/true` (sandbox setup is the whole cost); controllerd logged 14 ms for install plus run. Tests: `internal/invoke/preflight_test.go` (helper runs in the domain with request id and verb; helper failure and a runner that cannot install a helper still prompt and record a claim). Demo: `demo-attested.sh` (real busd, controllerd, compositor, domains and helper: a bus-attested prompt, the timing, a disagreement, and a same-uid forger shown as a claim). The bus route now runs the same pre-flight (below).

**Bus route pre-flight.** On the bus route (the compositor absent, refusing, or its reply refused) the controller runs the same helper in the domain under the bus request's own id, then reads `approval.preflight` from `bus.log@v1` itself (`internal/invoke/approval_bus.go`, `preflight_log.go`; same rules as the compositor's `attest.rs`: `from` is a `domain:<name>:<id>` sender, request id, app, verb, effect and grants equal the request's, within 60 s, exactly one sending domain). It differs in one check: it does not re-ask `bus.inspect@v1` whether busd still lists the domain. The pre-flight now runs whenever a helper is configured, not only with a compositor. `approval.requested` then carries `domain` (the bus's identity when attested, else the controller's claim), `domain_attested` (now true only when an event attested it; before, true when the domain was merely registered with busd), `domain_source` (`bus` or `claim`), `domain_mismatch` and `domain_claim` (what the controller expected, when the bus disagreed; `domain` and `domain_name` are then the bus's). Provenance for the interactive route records `domain_source`, `domain_shown`, `domain_mismatch`, `domain_verified` (`true` only for an event, else `unknown`) and the reason (`domain_verify_detail`: `not attested: ...` for a claim). No event, a failed helper, a stale or session-socket event, or two domains for one id: the request is still published and the log says `unverified CLAIM`. **Responder display:** `shell/launcher` prints `domain: <identity> (bus attested: <bool>)` from `domain` and `domain_attested`, so it already shows the attested identity and `false` for a claim. It does not read `domain_source`, `domain_mismatch` or `domain_claim`, and shell/ was not changed here; a mismatch therefore appears there only as the bus's identity, without the "controller expected X" line. Tests: `internal/invoke/approval_bus_test.go` (attested identity carried and recorded; mismatch shown and flagged; no event, session-socket sender, stale event and two domains each shown and recorded as a claim; failed helper and no helper are claims). The same limits as the compositor route apply to what the bus attests (where the helper ran).

**Signed replies.** After the peer check the controller verifies the compositor's reply (`compositor_sig.go`). `sig` is HMAC-SHA256 under the approval key (`$AURORA_APPROVAL_KEY`, else `$XDG_RUNTIME_DIR/aurora/approval.key`, created if absent by whichever of the controller and compositor starts first, 0600, loaded only if a regular file owned by this user with mode 0600: `ticket.LoadKey`) over request id, decision, key, reason, `domain_verified`, `domain_verify_detail`, `domain_source`, `domain_identity` and `domain_mismatch`. A reply with no signature, a signature that does not verify, or a verified signature for a different request id is refused with a `*SignatureError`: the controller logs `WARNING: REFUSING THE COMPOSITOR'S REPLY: ...`, discards whatever it said, and falls back to the bus route. An unusable key file (loose mode, wrong owner or size) refuses before the socket is dialled, so nothing is sent. Tests (`compositor_sig_test.go`): valid signed reply accepted and recorded; unsigned refused with the fallback and reason logged; wrong key; a real signature replayed from another request id (and with the id rewritten); a signed `deny` with decision, key, reason, domain source, identity, mismatch or verified flipped after signing; a squatter answering `allow` with no signature and with a made-up one, nothing runs; the key file made 0600 and a loose one refused before dialling; and `TestResidualSquatterThatCanReadTheKeyFileIsAccepted`, which asserts the limit below. Demo: `demo-signed.sh` (real busd, controllerd, headless compositor, domains, helper).
- **Residual.** The key protects against a squatter that cannot read the key file. Any same-uid process can, by default, so a same-uid squatter that reads it is accepted (the demo shows this). It is key possession, as for the powerbox ticket, not kernel authentication of the compositor. A squatter also still receives the request text before the controller can judge its reply (a challenge before sending would prevent that; not done), and the signature does not bind the verb, grants or args shown. Real separation needs the compositor and the key under another uid (`--compositor-uid` then makes the uid check bite) or a kernel-attested identity.

**Authenticating the compositor.** After dialling, before sending anything, the controller reads `SO_PEERCRED` on the connection (uid and pid of the process that called `listen`) and `/proc/<pid>/cgroup`. It refuses the socket unless the peer's uid is the expected one (`--compositor-uid`, default the controller's own euid) and no component of the peer's cgroup is `aurora-domains`; an unreadable cgroup refuses. On refusal nothing is sent to the peer (it sees a connection and a hang-up), the controller logs `WARNING: REFUSING THE COMPOSITOR ROUTE: ... failed the credential check: <reason> ... falling back to the bus route` and uses the bus route. Accepted peers are logged with uid, pid, exe, comm and cgroup (exe and comm are information, not checked: a same-uid process chooses its own). **What this does not stop:** a same-uid host process outside any domain that binds the socket path before the compositor does passes every check here. It stops other users' processes, and processes confined in a domain. The signed reply (above) now raises the bar for the same-uid squatter from "bind the path" to "read the key file"; it does not stop one that reads it. The uid-check route (the compositor as its own uid, with `--compositor-uid`) is still the way to close the rest. pid reuse between `SO_PEERCRED` and the `/proc` read is not defended against. Tests (`internal/invoke/compositor_peer_test.go`): a legitimate peer accepted and logged; wrong uid, a domain-cgroup peer and a denied-cgroup peer refused, the impostor never receives a request, the fallback and the reason are logged; unreadable cgroup fails closed; provenance carries `true`, `false`, `unknown`, and junk becomes `unknown`. Demo: `demo-verified.sh` (real busd, controllerd, headless compositor and bwrap domains): an unverified prompt, a verified one, a forged request, an impostor refused for uid and one refused while running inside a real domain.

If the socket is absent, refuses the controller (`{"error":..}`), or hangs up without an answer, the controller logs `compositor prompt unavailable (...); falling back to the bus route` and uses the bus route in full, recording `interactive`. A connection error never means deny and never means allow. Cancelling the invoke closes the connection and the compositor withdraws the prompt. Tests: `internal/invoke/approval_test.go` (a fake compositor socket: allow, deny, timeout, absent, refused, ambient untouched). Demo: `demo-trusted.sh` runs the real compositor headless (keystrokes injected through its headless-only test affordance), denies one invoke and allows another with `route: compositor` in the xattr, then stops the compositor and shows the fallback.

`--auto-approve` is a **test and scripting affordance that defeats the point of approval.** It allows every such invoke immediately, logs `WARNING: AUTO-APPROVED` with the verb, grants and arguments each time, and records route `auto-approve`, `by:"controllerd"`.

What this guarantees: a confined app cannot approve itself or anyone else; a blocked verb has done nothing; the user is shown the real verb, grants and arguments; the answer to silence is deny; the record says how it was approved.

What it does not (bus route): anything of the same uid that is not in a domain connects as `uid<N>:<comm>` and can decide, or publish a fake `approval.requested`; the decision is not bound to who or what the user saw. The prompt is drawn by a launcher on `/dev/tty`, which any process that can write to the terminal can imitate.

What the compositor route adds: the prompt is drawn by the compositor above all clients, cannot be captured by Wayland clients, and the answer is a keystroke the compositor read while the focused client got none; nothing on the bus or the socket can answer it. What it still does not give: the controller authenticates the compositor by uid, by not being in a domain cgroup, and by an HMAC under a key file (a same-uid host process that binds the socket path first cannot answer `allow` without reading that key, but any same-uid process can read it; the signature covers the decision and the domain shown, not the verb, grants or args), the compositor's domain is bus-attested only for the location the helper ran in, not proven to be where the payload runs (the controller chooses both; a same-uid process that can `domain run` into any domain can get it attested), nor the rest of what it displays, any same-uid non-domain process can put up a misleading prompt, a look-alike client window is not prevented, and a human keypress is not proven (key events come from the backend). Only the `--headless` compositor was exercised, with injected keys. Full list in `compositor/README.md`; decisions 0003 and 0007. `domain_attested:false` on the first invoke of a domain just means busd had not registered it yet.

The fixture app's `delete@v1` (`testdata/apps/demo`, effect `destructive`; it writes a tombstone file, it deletes nothing) exists to test this. `demo.sh` ends with the block, deny, allow, timeout and ambient cases against a real busd, controllerd and bwrap domain, decided by `controller decide` (a script cannot drive `/dev/tty`).

## Capability handles on the grant path

For each grant of an invoke the controller mints a daemon handle (`bus.mint@v1`) naming the resource, `file:<abs path>:<ro|rw>` (a path that does not fit the daemon's resource syntax, or exceeds 128 characters, is named `filehash:<sha256 of path>:<mode>`; `prov.Resource` computes both). The TTL is the invoke timeout plus 10s. The controller is minter and holder. It then presents all handles in `caps` of a `bus.ping@v1`, which the daemon rejects unless the sender holds every one (`cap_unknown`, `cap_not_held`, `cap_revoked`, `cap_expired`), and attaches them to the `provenance.created` event, so the bus log's `cap_ids` for that message names them independently of the xattr. They are revoked (`bus.revoke@v1`) when the invoke returns, on success and on every failure path after minting. The record carries the id per grant, plus `cap_epoch`:

    "grants":[{"path":"/abs/in.png","mode":"ro","source":"gesture","cap":"cap:03b2c31cd45eb509"},{"path":"/abs/out.png","mode":"rw","source":"gesture","cap":"cap:292a3ccebb605905"}],"cap_epoch":"cap:47afdf610964e873"

If there is no bus, minting fails, or the daemon refuses the presentation, the invoke still runs and the record has no `cap` (or an unaccepted one) and a `cap_note` saying why (`cap_note` is also in the reply). Capability bookkeeping never fails an invoke. The event is delivered to subscribers with the live tokens; only the holder can use them, and they are revoked at the end of the invoke.

`controller provenance <file> --verify` sends the record to controllerd (`registry.verify@v1`, session-socket callers only), which asks busd:

- **Outstanding** (listed by `bus inspect`): the minter must be the controller's identity and the resource must equal the one recomputed from the record's path and mode. Independent evidence from the daemon.
- **No longer outstanding** (revoked or expired; the daemon does not list them): `bus.revoke@v1` by id is idempotent for the minter, so success proves the daemon has the row and the controller minted it. The resource is then compared with the controller's in-memory ledger, which is not independent evidence. Without a ledger entry (controllerd restarted, daemon did not) the result is inconclusive.
- **Unknown to the daemon**: not verified only if the daemon is shown to have been running when the record was written, which is what `cap_epoch` is for: the daemon never prunes rows, so if it still knows the epoch handle it never restarted and an unknown id was never minted. If the epoch is unknown too, the result is **inconclusive**: handles are in memory, a restart forgets all of them, and a forged id cannot be told from a forgotten one. Removing or altering `cap_epoch` degrades a result to inconclusive; it never produces verified.
- A handle minted by a different identity: not verified.

What a `verified` proves: the daemon issued that handle id to the controller's bus identity (still live, or, for dead ones, at some point), for the resource the record states (independent only while live), and the record's ids were not swapped between grants. What it does not prove: that the app held or used anything (it holds nothing); that the file named was in fact accessed (the controller says what it did, and a controller that lies can mint a handle and not use it, or use none); that the record is unmodified in other fields (`args`, `inputs`, `approval` are not covered); that the xattr is genuine (the controller's bus identity is the MVP `uid:comm`, so any same-uid process named `controllerd` is the same identity as far as the daemon can tell); or anything about a record older than the daemon's current life. Minting policy is the MVP's: any identity may mint any resource name, so the resource string is a name, not a binding to the file. Verification after a daemon restart is inconclusive, not negative.

## CLI

    controller [--socket S] apps
    controller verbs [--accepts MIME]
    controller describe <app> <verb>
    controller invoke <app> <verb> --input F [--output F] [--ticket T] [--output-ticket T] [--arg k=v ...]   # v is parsed as JSON, else a string
    controller decide <request_id> allow|deny
    controller provenance <file> [--verify]   # --verify: exit 0 verified, 3 NOT verified, 4 inconclusive

## Not implemented

- The app does not hold a capability. Handles (below) are minted, held and revoked by the controller; a one-shot app has no live connection for `bus.transfer@v1`, and none is transferred.

- The manifest's `capabilities.paths` are consulted only to classify grants (ambient or gesture). By default a gesture grant is given on request, so a verb declaring `~/Pictures` can still be asked to write anywhere the caller names; only `--no-gesture-grants` refuses that. The powerbox v0 tickets make a gesture distinguishable from a bare request but are not a trusted path (see above), and the approval behind destructive/external verbs is a compositor-drawn prompt only when a compositor answers, else a terminal prompt (see "Approval" for what neither guarantees). The `net`/`device` capabilities are never granted.
- No consent, no installation step, no signature or `image_hash` check, no hot reload of manifests: apps are read once at start.
- The domain has no Landlock/seccomp, no enforced memory/CPU limits and no btrfs snapshot per invoke (all adapter limits, see `adapter/linux/README.md`).
- Grants are persisted by the domain CLI: if controllerd is killed mid-invoke the grants stay until the next invoke of that app re-grants and revokes them. Nothing sweeps stale grants. Domains are never destroyed.
- Granting the input as a single file means a verb with several inputs is not supported; `inputs` in provenance is always one entry. Provenance does not chain to the input's own record, and an app that wants to write its output atomically (temp file, then rename) cannot: the output is a bind-mounted file and a rename over it fails inside the domain, so apps must write it in place (Lumen does, via `os.Create`). If the invoke fails, an output file the controller created is removed; one that already existed has already been truncated. A path swapped between the grant check and `domain run` (bwrap resolves again at start) is not closed, only the controller-to-grant gap is.
- The provenance event's envelope `from` is the controller's MVP `uid:comm` identity, so any same-user process can publish a fake `provenance.created`; the xattr is unauthenticated and can be edited or lost on copy. There is no event log of provenance beyond the bus log.
- Effect classes: read versus non-read decides whether an output is granted; `destructive` and `external` additionally require approval when a grant is not ambient.
- Output size, stdout size and CPU are not capped beyond the timeout; stdout and stderr are buffered whole in memory.
- Tests: the real-domain test skips itself when `bwrap` is absent or the domain CLI cannot be built; Lumen itself is not exercised by `go test` (the demo does that).
