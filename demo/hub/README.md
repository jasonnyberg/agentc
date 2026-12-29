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
counter. Each launch leaves its definitions and coordination files on disk;
use a dedicated runtime directory and retire it only when no users remain.

`root.edict` declares the topology and starts the demo. `requester.edict` sends
`red`, waits for `ack:red:1`, sends `blue`, then completes with
`ack:red:1|ack:blue:2`. `echo.edict` owns the decimal counter in its workspace.
The root returns the combined string in its `stop` action.

## Lifecycle and limits

- Entries are trusted regular files beside the root script. Root1 spawns the
  same executable for each entry. Only the private control channel crosses exec;
  the child receives its individual shared inbox and eventfd over that channel.
  Do not put credentials in `input`: definitions are recorded in the catalog.
- Root `on.ready` authorizes `start` after all children are ready. `on.complete`
  returns `stop` or `none`. `on.exit` can request `restart` after an unexpected
  running service exit (at most three replacements per service). There is no
  automatic replay. Startup failure or `fail` aborts the group.
- The root stamps sender identity, request sequence and correlation. The 96-byte
  inline slot carries a 10-byte header, sender ID, operation and text payload.
  `needs_publication` rejects oversize messages; bulk publication is not wired
  yet. `would_block` signals capacity pressure. The ring holds 64 descriptors.
  Reply permissions are per route, scoped to a single request with a five-second
  timeout. Losing the responder reports `peer_lost` to the requester.
- The directory is not a join endpoint. State locks isolate writers, but this
  mode does not snapshot or restore service workspaces. No durable queue or
  hostile same-user isolation is implied.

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
