# Edict hub services

Run the Linux demo from the repository root with the raw kernel (not the chat
launcher). The directory must be new or owned by the current user with mode 0700.

```sh
hub=$(mktemp -d "${TMPDIR:-/tmp}/edict-hub.XXXXXXXX")
./build/edict/edict --hub "$hub" demo/hub/root.edict
```

The root emits JSON lines for ready, route, error, completion and reap events.
These are best-effort diagnostics: full pipes or lines over `PIPE_BUF` can drop
events rather than stall the broker. `on.stop` must return `{"action":"none"}`;
failure during shutdown marks the run failed.
Inspect `$hub/catalog.json` after exit: `state.status` should be `stopped`,
`state.live` empty. Reusing the directory advances the epoch, not the service
counter. The hub retains definition records and coordination files on disk;
use a dedicated runtime directory and retire it only when no users remain.

`root.edict` declares the topology and starts the demo. `requester.edict` sends
`red`, waits for `ack:red:1`, sends `blue`, then completes with
`ack:red:1|ack:blue:2`. `echo.edict` owns the decimal counter in its workspace.
The root returns the combined string in its `stop` action.

## Lifecycle and limits

- Entries are trusted regular files beside the root script. Root1 spawns the
  same executable for each entry. Only the private control channel crosses exec;
  the worker receives its individual shared inbox and eventfd over that channel.
  Managed workers also receive a sealed read-only compiled image, one per entry
  for the supervisor's lifetime. `ready` traces report the image device/inode
  and the number of mapped handler/helper bindings. The VM owns its private
  bindings, seed and activation state; unmatched generated words compile locally.
  Images are not persisted, and are not a format for executing untrusted bytecode.
  Do not put credentials in `input`: definitions are recorded in the catalog.
- Root `on.ready` authorizes `start` after all workers are ready. `on.complete`
  returns `stop`, `none` or a reader membership change (below).
  `on.exit` can request `restart` after an unexpected
  running service exit (at most three replacements per service). There is no
  automatic replay. Startup failure or `fail` aborts the group.
- The root stamps sender identity, request sequence and correlation. The 96-byte
  inline slot carries a 10-byte header, sender ID, operation and text payload.
  `needs_publication` rejects oversize messages; use a separate explicit
  publication grant for bulk data. `would_block` signals capacity pressure.
  The ring holds 64 descriptors.
  Reply permissions are per route, scoped to a single request with a five-second
  timeout. Losing the responder reports `peer_lost` to the requester.
- The directory alone does not enable attachment. State locks isolate writers,
  but this mode does not snapshot or restore service workspaces. There is no
  durable queue or isolation from other processes running as the same user.

## Same-version publication fan-out (Linux)

```sh
python3 -B demo/hub/fanout.py --binary build/edict/edict
```

`fanout.edict` starts a producer, printer and aggregator as separate managed
processes. The producer requests one `publish` with a `targets` array; the root
must separately grant `publication:true` for every named recipient and the
operation. The existing `to` form still addresses one reader. This fixture uses
managed one-shot routes, not version replacement or independent client admission.

The aggregator counts passing observations and keeps its mapping until the
printer reads the label and releases its view. The final result is
`sample|passes:2`. The runner checks equal version and backing device/inode,
independent releases, and clean shutdown. It also removes one publication grant
in a temporary fixture and checks that the entire request is denied. The lag
fields are nanoseconds from the supervisor's `published` trace to each reader's
`mapped` and `released` trace. This controlled ordering check sets no latency
target and is registered as `hub_fanout_smoke` when Python is available.

## Measuring the platform (Linux)

Use a Release build and Python 3.9+ with readable `/proc` task statistics.
Run on an otherwise idle host. The runner creates a fresh private hub per trial
under Python's temporary directory, runs only synthetic Edict services and
stops them before removing the directory. It prints summaries to stderr and
JSON to stdout, or writes a new file with `--output`.

```sh
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DAGENTC_INSTALL=OFF
cmake --build build-release --target edict -j8
python3 -B demo/hub/benchmark.py --runs 3 --messages 2000 --batches 100 --idle 1
```

Use `--binary PATH` to select another kernel or `--cases relay ring8 rpc mapped slow`
to select individual workloads. Add `--rewrite-off` to disable rewrite rules in
the generated supervisor and worker fixtures without changing VM defaults.
The runner records the selected mode in its JSON output.
`hub_benchmark_smoke` exercises the same checks
with small counts under CTest when Python is available. It sets no rate target.
See [the original Release baseline](baseline-7a.md) and the
[worker memory follow-up](#worker-memory-check).

- `relay`: one 16-byte token between two workers using one-way send grants.
  `ring8`: eight workers in a ring, each starting one token. Each accepted hop
  counts once, not once for send and again for receive. Timing is the interval
  between successive routes, **not** per-message latency for concurrent work.
- `rpc`: one outstanding 16-byte echo request. Each completed pair has two
  messages. Latency is the interval from one request enqueue to the next,
  including the requester VM's reply handler. The reported rate is for the
  entire Edict service path, not a raw mailbox or IPC microbenchmark.
- `mapped` and `slow`: one 256 KiB sealed batch at a time. The reader takes
  one or sixteen local 4 KiB slices respectively, then releases before the
  next request. Rates use full backing bytes published, not slice bytes read.
  Checkpoints and durable manifests are included. A `mapped` to `released`
  interval measures the observed portion of a pin, not its full lifetime.
- `AGENTC_HUB_TIMING=1` adds supervisor monotonic timestamps, checkpoint counts
  and post-enqueue depth samples to the existing diagnostic trace. The default
  trace stays unchanged. The benchmark includes trace serialization and writing
  to a regular file. It discards 100 inline or 5 mapped warm-up cycles and
  records one extra boundary so N intervals always have N+1 timestamps.
  Each percentile uses nearest rank; summaries take the median across trials.
  Missing routes, bad correlations, unmatched publications, unexpected errors
  (including `would_block`) or incomplete cleanup invalidate the run.
- Startup ends at the last worker's `ready` event, before `start`. FD, RSS and
  proportional memory (PSS) snapshots cover the supervisor and all workers,
  excluding the Python runner. Samples near startup, warm-up, midpoint and
  completion are asynchronous; short-lived descriptors may be missed. Idle CPU
  and scheduling counts are summed from per-thread `schedstat` after traffic
  drains. Scheduling counts are a wakeup proxy, not kernel wakeup tracing.
  The shutdown reader registers **after** measurement. The closed-loop cases
  are not overload tests; use the separate saturation check below.

## Worker memory check

Run these separately, without restarting the VM between events:

```sh
cmake --build build-release --target hub_turn_memory edict
build-release/demo/hub_turn_memory
python3 -B demo/hub/benchmark.py --cases rpc --messages 6000 --runs 1 --timeout 120
python3 -B demo/hub/benchmark.py --runs 1 --messages 2000 --batches 100 --idle 1 --timeout 120
```

The [2026-12-30 follow-up](retention-7a.json) records one Release run per
case, not new performance medians. The isolated VM maintained 303 live values
and 291 items through 1,000 verified replies and returned both counts to zero
on destruction. It used no snapshot blob bytes: private service payloads
larger than 15 bytes are owned by their values, not the append-only snapshot
arena. They can survive a turn if deliberately retained in the workspace.

Combined worker PSS, excluding the supervisor, in MiB:

| Workload | Warm | Middle | End |
|---|---:|---:|---:|
| 6,000 RPC pairs, before | 19.94 | 213.29 | 406.66 |
| 6,000 RPC pairs, after | 13.06 | 13.06 | 13.02 |
| 2,000 relay messages | 13.14 | 13.14 | 13.10 |
| 2,000 eight-worker ring messages | 36.03 | 36.04 | 36.01 |
| 2,000 RPC pairs | 13.07 | 13.07 | 13.03 |
| 100 mapped batches | 12.98 | 13.15 | 12.94 |
| 100 slow-reader batches | 13.21 | 13.21 | 13.19 |

Use the exact live-slot checks in `HubProgramTest` for regression testing,
not a fixed PSS threshold. These runs exercise bounded workspaces, not
unbounded user histories or arbitrary cyclic application graphs.

## Whole-service backpressure check

```sh
./build/edict/edict_tests --gtest_filter='HubProcessTest.WholeServiceBackpressure*'
```

The Linux fixtures launch a supervisor, a sender and two responders. With one
responder paused, 64 requests fill its inbox. Each additional attempt returns
`would_block` to the sender's `on.error` without consuming a destination sequence
number. The handler sends a probe to the other responder and checks its reply.
There is no automatic retry. One case resumes the worker, checks FIFO replies
and reuses the inbox; the other requests stop while the inbox is still full,
then resumes the worker to acknowledge shutdown. Stop does not promise delivery
of pending messages.

Each test admission triggers one sender turn, including catalog updates for
registration and deregistration. These checks establish behavior under load,
not steady-state message latency or throughput.

## Independent read-only clients

Start the supervisor in one terminal. Copy the directory it prints and wait for
the `listening` event. The demo stops after two successful releases.

```sh
hub=$(mktemp -d "$TMPDIR/edict-readers.XXXXXXXX")
printf '%s\n' "$hub"
./build/edict/edict --hub "$hub" demo/hub/independent.edict
```

In a second terminal, set `hub` to that directory and run:

```sh
./build/edict/edict --hub-status "$hub"
./build/edict/edict --hub-join "$hub" viewer
./build/edict/edict --hub-join "$hub" viewer
```

Status reports the current epoch and active reader count. Both reads return
`size: 262144` and `tail: "ABCDEFGH"` from the producer's sealed backing. Match
`dev` and `ino` to each `published` event. The epoch stays the same, but the
incarnation, participant and publication change. Treat participant IDs as
unsigned 64-bit integers, not floating-point numbers.

- Without `readers` or `reader_candidates` entries there is no listener. The demo declares
  `{"id":"viewer","from":"feed","op":"sample"}`. Only this reader name,
  producer and operation are allowed. The producer handles `on.reader_joined`
  with a `publish` action and `on.reader_released` after a successful release.
- `control.sock` is a private Linux sequenced-packet socket (0600). The client
  checks the owner lock and committed epoch. Both ends check peer credentials.
  Any process under the same user can request a declared name; the name does
  not authenticate the executable. Duplicate registrations return `busy`.
  Clients cannot supply code or descriptors, invoke the REPL, edit membership,
  or acquire writer privileges.
- Each admission has a fresh inbox and doorbell. Only the private inbox is
  writable for coordination; its size is sealed. One read-only publication
  is permitted per connection. Release also deregisters. Disconnect, producer
  replacement or the five-second deadline from acceptance clears the binding
  and any pending offer or pin. Withdrawal cannot revoke bytes already mapped.
  At most 32 reader definitions and 32 simultaneous connections are supported.

## Root-controlled reader membership

Use a fresh directory and `demo/hub/membership.edict` instead of
`independent.edict` in the two-terminal example. Wait for `reader_committed`
with `operation: reader_add`, not just `listening`. In the second terminal:

```sh
./build/edict/edict --hub-join "$hub" guest
./build/edict/edict --hub-join "$hub" viewer
# Wait for reader_committed with operation reader_remove.
./build/edict/edict --hub-join "$hub" guest    # denied, exit 1
./build/edict/edict --hub-join "$hub" viewer   # succeeds and stops the demo
```

The producer reports completion events. Only the root's `on.complete` can
return a membership decision, such as
`{"action":"reader_add","id":"guest","request_id":"open-guest"}` or
`{"action":"reader_remove","id":"guest","request_id":"close-guest"}`.
The root's `on.reader_committed` receives the durable receipt and must return
`none` or `stop`. A worker or reader cannot issue these commands directly.

- A stable topology `request_id` binds the approved routes. `readers` are
  initially enabled; `reader_candidates` are initially disabled. The two
  lists must have distinct names and share the 32-entry limit. The listener
  can answer status even when all declared readers are disabled. A change can
  only enable or disable an approved route, never supply a new producer or op.
- Removal closes a pending or active session, withdraws its offer or pin and
  blocks new joins before acknowledgment. It cannot erase a prior mapping.
  Re-adding with a new request ID allows a fresh registration only.
- Use a distinct change ID per transition within a topology. A retry returns
  the original epoch/revision without reapplying the action, even after an
  opposite change. Reusing an ID for another name or operation, or requesting
  an invalid transition, fails the root program. On a second launch of this
  demo in the same directory, **both** guest attempts are denied: the original
  add receipt does not undo the later removal. Both viewer reads still work.
- The first change upgrades `catalog.json` to version 2 so older supervisors
  cannot ignore removals. `state.readers` lists enabled definitions; `state.live`
  lists current attachments. Preserve `reader_changes` and the referenced
  `coordination/<epoch>/reader-<revision>.json` files. The directory retains
  up to 1024 changes without eviction. Only the same verified topology restores
  its changes. A distinct installation ID starts a separate policy history.

## Supervisor restarts and topology receipts

AgentC is being developed as a secure application platform. The hub is designed
to keep application state private and to grant only the access the root program
declares. Tests use local, disposable hubs and their own worker processes.
This is a cooperative, same-user design, not a sandbox for untrusted code.

Each supervisor launch reserves a new epoch and creates fresh inboxes. Earlier
grants and control frames are invalid. A worker still holding its application
writer lock blocks another instance of that application, not a different app.
Grant strings are opaque: save and return the entire value, never just a number.

To retry an installation after a lost acknowledgment, set a stable top-level
`request_id` alongside `services` in the root topology, for example
`"request_id":"press-v1"`. Use the same hub directory and unchanged declarations.

- The supervisor commits service definitions, routes, resources and reader policy
  before reporting `topology_committed`. If the trace is lost, consult
  `catalog.json` → `topology_receipts` or retry the same request. The receipt
  contains the original installation epoch and revision, not the current launch
  epoch. An ID reused with different declarations is rejected before launch.
- A retry starts new processes; it does not replay grants, messages or VM state.
  The receipt covers declarations, not the contents of external script files
  or successful service execution. Use trusted, versioned entry files.
- Request IDs follow service naming rules. A directory retains up to 1024
  receipts without eviction. Keep the referenced `coordination/<epoch>/topology.json`
  and `applications/<id>/definitions/<epoch>.json` records. Without `request_id`,
  each launch writes new definitions as before.

## Logical resource leases

```sh
./build/edict/edict --hub "$(mktemp -d)" demo/hub/resources.edict
```

The holder acquires `press`, waits for the second process to queue, renews once
and releases. The waiter receives a different grant and completes with
`press:release`. Neither service receives a writable data mapping. A grant
coordinates cooperating scripts; it cannot revoke an external side effect.

- Declare up to 64 entries in the root's `resources` array. Each needs a unique
  `id` and a nonempty `allow` array of service IDs. `lease_ms` is a decimal
  duration from 1 to 60000 (default 5000). Routes confer no resource access.
- Return `{"action":"resource_acquire","resource":"press"}`. If the resource
  is busy, `on.queued` reports admission, not ownership. Each wait reserves two
  ring slots for recovery. `would_block` means the request was not queued.
- `on.granted` supplies `resource`, an opaque `grant` string and `cause`:
  `acquire`, `release`, `owner_lost` or `expired`. Save the token in the private
  workspace if needed. Return `resource_renew` or `resource_release` with exactly
  `resource` and `grant`; `on.renewed` or `on.resource_released` confirms it.
  `release` alone is for a publication view, not a resource.
- The supervisor uses a monotonic clock. A lease begins at transfer, including
  time spent unread in the inbox. Renewal resets the duration from acceptance.
  Expiry does not wait for a client tick. It invalidates the previous token
  and transfers to the next live waiter. A late claim, renewal or release
  receives `stale_grant` in `on.error`; an expired owner is not interrupted.
- Reaping a service removes its waits and recovers its grants. A replacement
  must request again. `state.owners` in the catalog maps resource names to
  live participant IDs; it is diagnostic, not evidence of a valid grant.

## One-shot publication (Linux)

```sh
./build/edict/edict --hub "$(mktemp -d)" demo/hub/publication.edict
```

The producer requests a writable staging mapping, writes its text there, then
closes the mapping and FD. Root1 seals the backing against writes and resizing,
validates metadata, registers a logical layer and advertises a `PublishedSlab`
descriptor. Only the designated reader incarnation can acquire it, once. The
`published` and `mapped` events should have different PIDs but matching device,
inode, size, layer and version. The reader reads the final eight bytes after
closing its FD, releases the mapping, then reports `262144:ABCDEFGH`.

- `publication:true` on a route authorizes `publish`, not normal inline `send`.
  Specify `to`, `op`, and `payload`. `repeat` is optional (defaults to one);
  the example repeats the unit locally to demonstrate a multi-page delivery.
  Root1 sees the extent and metadata, never a control packet with the full data.
- `on.publication` receives `from`, `op`, `size` and an opaque local `view`.
  Retain `view` in the workspace to use it on later turns. `slice` takes `view`,
  decimal byte `offset` and `length`; `on.slice` receives `view` and `payload`.
  Request valid UTF-8 text boundaries, up to 4096 bytes and 16 chained slices.
  `release` invalidates the view; `on.released` runs after broker acknowledgment.
- By default each delivery gets a new layer. Limits: 8 MiB each, 32 MiB total,
  64 live deliveries and eight per reader, including all retained versions.
  Staging and acquisition each have a five-second deadline. A staging timeout
  or unclaimed one-shot timeout fails the group. Pins last until release or exit.
  `pins_reclaimed` on each `reaped` event counts unreleased reader pins. If a
  reader process exits during staging, a later producer commit reports `peer_lost`
  instead of sending the old payload to the replacement.
- `$hub/publications/<epoch>/<layer>-<version>.json` is a historical manifest, not access
  to a payload. The sealed memfd is transient; no payload recovery after restart.
  The catalog lists unclaimed offers only. FNV detects accidental corruption,
  not hostile changes. Computing digests scans mapped bytes; only small slices
  are materialized in the receiving Edict VM.

## Replacement while pinned

```sh
hub=$(mktemp -d "${TMPDIR:-/tmp}/edict-replace.XXXXXXXX")
./build/edict/edict --hub "$hub" demo/hub/replacement.edict
./build/edict/edict --hub "$hub" demo/hub/replacement.edict
```

Set `"publication":true,"replace":true` on a root route to lease a stable layer
for that producer, reader and operation during the hub epoch. Each version has
its own sealed backing and single-use grant. The demo reader saves its first
view, requests a replacement on a separate inline route, and only then slices
both views. Expect `AAAA|BBBB` and two releases. Both `published` events name
the same layer but different inodes; each `mapped` event matches its producer.

- Staging does not hide a current offer. A successful replacement supersedes
  an unclaimed offer. An unclaimed replacement-route offer also expires after
  five seconds. A delayed acquisition gets `stale_publication` in `on.error`;
  handle that event if the producer may outpace the reader. Neither withdrawal
  nor producer exit revokes an existing mapping.
- Versions share the hub correlation sequence, so gaps are normal. The atomic
  catalog stores `publication_floor` across shutdown and restart, even with no
  visible offers. New versions exceed that floor. Layer assignments are local
  to the hub epoch, and no old offer, view or payload is restored.

## Adding a service

Add a service ID, entry filename and input object to `services` in the root.
Declare each permitted `from` → `to` operation in `routes`, including whether
it expects a reply. For example, a service that returns a prefixed message can
use `{"prefix":"received: "}` as input and this entry file:

```edict
[ {"action":"none"} ] @on.start
[
    {"action":"reply"} @out
    seed.prefix event.payload concat! @out.payload
    out
] @on.message
[ {"action":"fail"} @out event.payload @out.payload out ] @on.error
[ {"action":"none"} ] @on.stop
```

- Top-level code runs once and must leave an empty stack. Declare a block as
  `@on.kind` for each accepted event kind. Use `@word.name` for shared helpers;
  the adapter compiles both sets of blocks at load time.
- Each invocation has a fresh scope. `seed` and `event` are read-only data.
  Initialize durable **in-process** state at load time with `"initial" @workspace.last`;
  replace it in a handler with `workspace < event.payload /@last > /`.
  A new program instance starts with a fresh workspace.
- Return exactly one action object. The host owns delivery and correlation;
  do not manufacture a sender or reply ID. A VM error, unhandled failure,
  unexpected yield or invalid result ends the program.
- Use `concat!` to join text. Never evaluate payloads with `!`. Module source
  must be trusted; the private VM is not a sandbox for arbitrary programs.
