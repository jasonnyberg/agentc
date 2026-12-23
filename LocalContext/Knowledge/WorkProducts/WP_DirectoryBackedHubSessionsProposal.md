# Proposal — Directory-Backed AgentC Hub Sessions and Application Membership

**Status:** PROPOSED — architecture/contract only; no new runtime mechanism implemented.  
**Date:** 2026-11-23  
**Immediate consumer:** [G117 — AgentC / DeltaGUI Market Data Hub](../Goals/G117-DeltaGuiBackendToolAdapterExploration/index.md).  
**Architecture:** [Layered mmap Micro-VM Architecture](../Concepts/LayeredMmapMicroVmArchitecture/index.md).

## 1. Review finding and naming

The shared-memory hub architecture already exists in substantial pieces. The missing integration is a directory-backed, independently attachable **live hub session**: authoritative discovery, application membership, publication/mapping grants and cross-process lifecycle in one contract.

Existing architecture calls the build-time immutable image builder **Root0**, and the live coordinating resource broker **Root1**. The user's “ring-0 hub” describes the latter role. Use `hub` for user-facing terminology and retain Root0/Root1 internally; this is a user-space service, not CPU ring 0 or a service requiring root privileges.

| Existing work | Implemented/design boundary relevant here |
|---|---|
| G071 / G096 / G102 | Named per-VM session directories, authoritative bootstrap/root/allocator images and explicit rehydration. Opening the same named session is not a multi-application join protocol. |
| G103 / G105 | Read-only declaration images, static ownership and borrowed static/bytecode views. Not a blanket guarantee that arbitrary saved Listree graphs are directly shareable without reconstruction. |
| G106 | Native logical publication-layer registry with owner/lease/epoch and manifest validation. Its WorkProduct explicitly defers Edict publication primitives, PublishedSlab notification and worker handoff integration. |
| G107 | Fork/exec workers independently mount declared read-only images/bytecode; application rendezvous and persistent membership are separate concerns. |
| G110 / G111 | Native resource broker, mutable MAP_SHARED coordination/mailbox layouts, eventfd/epoll, recovery primitives and Edict wrappers. The imported wrapper currently constructs a process-local broker. |

Primary source anchors: `core/root1_resource_broker.h` (CoordinationSlab, publication/participant APIs and private registry), `core/root1_resource_broker.cpp` (file-backed mappings), `edict/edict_root1_primitives.cpp:112–117` (local singleton), and `edict/main.cpp` (named-session and single-client REPL socket paths). This proposal does not reinterpret completed prototype goals as a completed independently attachable hub service.

### Verified integration gaps — source audit

- Imported Root1 primitives and the named-session scheduler construct separate local broker instances; neither is a client attach path (`edict/edict_root1_primitives.cpp:112–127`, `edict/main.cpp:193–196`).
- `registerParticipantOnSlab()` assigns IDs from its broker's private counter; participant unregister/slot reclamation is absent. Independent brokers must not allocate identities against one coordination file (`core/root1_resource_broker.cpp:531–558`).
- `reconstructParticipantFromSlab()` creates fresh local eventfds and mailbox references, not another process's wakeup channel, publication table or lease state (`core/root1_resource_broker.cpp:565–607`).
- PID-death handling recovers resource leases but does not itself deregister participants or retire their publications. Publication expiry is a separate sweep (`core/root1_resource_broker.cpp:1006–1018,1092–1104`).
- Existing manifest validation uses substring matching rather than parsed schema validation. Publication monotonicity is checked only against currently visible publications; retirement/expiry erases that epoch floor (`core/root1_resource_broker.cpp:77–133,959–1013`). These are prototype limitations, not sufficient admission checks for the new directory contract.
- **Persistence isolation is mandatory:** raw Edict's default snapshot save JSON-round-trips the root, calls `SessionImageStore::clear()` and rewrites the selected session directory. That clear recursively removes `sessionPath()` (`session_state_store.cpp:378–390,426–427`; `session_image_store.cpp:488–490`). Never point that store at the hub-directory root. A session-directory path is neither a live join protocol nor automatically a zero-copy shared-allocator mode.

The audit inspected code and tests; it did not run new platform tests. Existing tests cover same-process remap/registry behavior, explicit-path exec mounts and limited forked-child death, not this complete independent-application lifecycle.

## 2. Directory as the authority

A hub is referenced by its **directory**, not a PID, remembered fd, globally fixed socket, or arbitrary live Listree pointer.

Illustrative runtime location: `/tmp/agentc-<uid>/hubs/<hub-name>/`. Allow an explicit hub-directory/base override; honor an appropriate private runtime/TMPDIR base in actual deployment and tests. `/tmp` storage may disappear at reboot or cleanup: it is a runtime namespace, not a durability guarantee.

Proposed layout:

```text
<hub-directory>/                         # owner-only directory
  owner.lock                            # stable inode; exclusive live broker lock
  catalog.json                          # atomic committed index: authoritative metadata
  control.sock                          # recreated native control endpoint
  coordination/
    <hub-epoch>/mailboxes.slab           # explicit mutable coordination ABI
  applications/
    <app-id>/
      state.lock                        # stable private-state owner lock, outside state/
      definitions/<revision>.json        # immutable membership/config records
      instances/<incarnation>.json       # identity and coordination-slot descriptors
      state/                            # PRIVATE existing per-VM session store
        bootstrap.json
        ... allocator/root images ...
  publications/
    <layer-id>/<publication-epoch>/
      manifest.json                     # immutable, validated publication description
      ... slab/image files ...
  hub-state/                            # optional PRIVATE hub VM persistence
    bootstrap.json
  staging/                              # uncommitted artifacts; never auto-advertised
```

The exact filenames are proposed, not currently supported commands or formats. Existing per-VM bootstrap formats remain unchanged inside `state/`; two live applications must not mount the same writable private session store. Keep owner locks and all hub membership/publication files outside any directory that the existing snapshot store can clear. Initial registration permits one active incarnation per logical app ID; parallel instances need distinct IDs/private stores.

### One authority per field

- `catalog.json` is the sole committed index of hub identity/epoch, application definitions and live-incarnation bindings, publication descriptors, approved mappings and lifecycle transitions. Referenced definition/publication files are immutable records, not independent competing registries.
- Shared coordination cells contain the epoch-scoped mailbox counters, heartbeats and other explicitly declared live mutable state. Do not rewrite JSON for every message or quote.
- The held owner lock plus a matching control-endpoint handshake establishes live broker ownership. A PID field or old catalog entry alone does not prove a broker is alive.
- Native broker tables are validated caches of this directory contract. They must not become a second undiscoverable source of membership/publication truth.
- Raw fd numbers, mmap addresses, VM pointers, provider handles and secrets are never authoritative catalog fields.

### Atomic commit rule

The broker is the single catalog writer. Applications request changes through the endpoint located by the directory; they do not race to edit registry files.

1. Validate identity, expected hub epoch/revision and requested transition.
2. Stage and finish referenced immutable artifacts; validate their headers, extents, format and digests.
3. Write a replacement catalog in the same directory and atomically rename it into place. Flush records/directory according to the configured crash-durability policy.
4. Acknowledge the committed revision, then notify participants.

Stable request IDs make retries idempotent, including a crash after commit but before acknowledgment. Orphan staging files are not registrations; recovery must not silently discover and publish uncommitted files. All returned references identify the hub epoch and catalog/publication generation they belong to.

## 3. Application membership and lifecycle

Separate declared membership from a live process attachment:

| Proposed operation | Meaning |
|---|---|
| `hub.create/start/open/status/stop` | Provision, own or discover one hub directory; inspect committed resources/liveness; drain and stop safely. |
| `application.add` | Add an enabled logical application definition: app ID, permitted role/resources and optional launch metadata. Does not implicitly prove that a process exists. |
| `application.register` | Attach an independently launched process to an existing enabled app ID; assign a fresh incarnation/participant and validated coordination resources. |
| `application.deregister` | Detach that live incarnation; withdraw its publications/grants, recover resources and retain the app definition for later restart. |
| `application.remove` | Disable/tombstone the logical application, reject new registrations and drain/deregister any active incarnation before reclamation. |
| `publication.publish/lookup/retire` | Advertise a validated immutable image/root, discover it and withdraw it using G106-style layers/epochs. |
| `mapping.acquire/release` | Record a participant's approved read mapping and its lifetime. These are logical handles, not shared native pointers. |

These names describe proposed semantics, not existing CLI or Edict words. Broker-managed spawning/supervision can follow manual independent-process attachment; it must not be required merely to join a hub.

App IDs are validated filesystem-safe names. A stable app ID, a process incarnation and a Root1 participant ID are distinct identities. Do not use a PID as durable authority or recycle an active generation. Peer identity is checked natively; process monitoring uses verified process identity/pidfds where available, plus explicitly defined heartbeat/lease clocks.

A dead or expired participant becomes unavailable, its publications lose discoverability, and its resource ownership is recovered. This needs an explicit native deregistration path: detach epoll/pidfd/eventfd state, recover resource and publication leases together, drain or quarantine mailbox references, and reclaim slots only after reader/writer quiescence or verified process death. Existing APIs do not supply that complete operation. Respect the current coordination prototype's fixed capacities (16 participant slots, 64 resource slots, 64 descriptors per mailbox, 96 inline bytes); reject exhaustion explicitly rather than aliasing identities or reusing live slots. A hub restart acquires the owner lock, advances the hub epoch, fences old requests/grants and requires clients to re-register. It creates new epoch-specific coordination backing rather than resetting/truncating a file still mapped by surviving old clients. Reattachment is not full resurrection of in-flight Edict activation frames.

## 4. Slab sharing contract

Every advertised mapping names an owner, logical layer, image/publication generation, format/ABI, root or byte range, backing identity/relative path, byte extent, digest, access mode and retention policy. Authorization is tied to the participant incarnation and hub epoch.

| Layer | Sharing mode |
|---|---|
| Static core/declaration/bytecode image | Immutable read-only; validated supported image format; process-local native bindings are recreated. |
| Application private VM/session slabs | One application owns writable state. Not implicitly shared because their files are in the hub directory. |
| Coordination/mailbox slab | Explicit MAP_SHARED mutable ABI with assigned slots, atomics, ordering and bounded-ring rules. Not general mutable Listree access. |
| Published result/snapshot/event batch | Private construction, then immutable publication; consumers receive validated read-only mappings or supported borrowed views. |

Preserve G106 logical layer IDs rather than handing independently allocated slab IDs directly to unrelated VM allocators. Existing FNV-based G106 manifest validation is not authentication; replace substring metadata checks with parsed, typed schema validation and add payload/extent validation before admitting new directory-managed publications. Keep format/hash algorithms versioned. Stronger digests can be added without silently changing legacy manifest acceptance.

Publishing an image does **not** authorize arbitrary `CPtr` attachment. Consumers use the reader appropriate to its format: a borrowed byte/static-table view, known G103 declaration mounting, or a specifically verified allocator attachment. Tests must distinguish real mapped/borrowed payload access from JSON parsing into fresh private Listree allocations.

Keep a committed per-layer epoch high-water mark/tombstone after retirement or expiry, and preserve it across reconstruction within the same hub identity. Removing a visible publication must not allow an old epoch to become valid again. A fresh hub incarnation also fences all old handles using its hub epoch.

Do not overwrite/truncate or reuse published backing paths while readers can retain mappings. Retirement withdraws discovery first; mapping leases/releases and quarantine bound later reclamation. Deregistration cannot forcibly revoke bytes already mapped in another process. A previously mapped immutable image may remain readable but is stale/not authorized for new publication use after epoch withdrawal.

## 5. Messaging and native-state boundary

Use the directory to discover the control endpoint and mapping descriptions, not as a filesystem queue for every event. The native side handles connection admission, endpoint I/O, mapping validation and process-local fds. Edict owns application policy over logical handles.

Cross-process eventfd use requires explicit native fd transfer or a socket-based wakeup fallback; writing another process's recorded integer fd is invalid. Reconstructing a new eventfd after restart does not reconnect an old client's fd automatically. Define one wakeup owner and one producer/consumer ownership model for each ring; the current bounded mailbox layouts are not an implicit arbitrary-MPMC transport.

The first control protocol must include version negotiation, hub epoch, request/correlation ID, bounded frame/payload lengths, structured errors and deadlines. Existing Root1 inline descriptors are small and cannot hold arbitrary quote/chain JSON; support explicit bulk-publication references rather than silently truncating payloads. Do not expose the raw Edict REPL as the external resource-management protocol.

## 6. Filesystem and trust rules

- Owner-only hub/base directories; restrictive control socket and artifact modes. Secure creation/opening rejects pre-existing symlinks, wrong owners and path traversal. Hub-managed publication paths stay beneath the opened hub directory; external static-image roots require an explicit trusted-root policy.
- Never unlink an active hub socket or replace the stable owner-lock inode to take ownership. Stale recovery requires verified lock ownership and matching epochs.
- The initial threat model is cooperative applications under one OS user. Catalog grants are not a sandbox against a malicious same-UID process that can read/chmod that user's files. Stronger isolation needs separate credentials/sandboxing and controlled backing-fd access.
- No credentials, native addresses or inherited runtime handles in shared slabs, launch records or catalog JSON. Launch configuration references secret sources without embedding values.
- Stopping/removing a hub is an explicit lifecycle operation, not arbitrary recursive directory deletion. All tests create and clean only their fixture-owned directories under configured TMPDIR.

## 7. First concrete implementation slice — not started

Implement a generic platform fixture before connecting brokerage or adding REST:

1. **Directory/catalog ownership:** secure create/open, exclusive live owner, versioned atomic catalog and inspect/status. Reject a second owner, malformed metadata, symlink/path attacks and unsupported versions.
2. **Independent application attachment:** one persistent hub and independently exec'd producer/reader applications find each other only by hub-directory path. Prove add/register/deregister/remove semantics, exhaustion/reclamation and reconnect without killing the hub. Ensure legacy per-VM snapshot saves cannot remove hub catalog, lock or publication files.
3. **Real shared publication:** producer publishes a supported immutable mapped payload with declared layer/epoch/extent; reader validates and reads the actual shared backing. Prove the bytes are not a copied JSON response and ordinary mutable VM roots are not shared.
4. **Lifetime/recovery:** reader retains an old image across replacement; retirement prevents new acquisition; publisher death and hub restart fence stale incarnations/grants. Test commit-before-ack retry, cleanup of orphan staging artifacts, bounded mailbox overflow and mapping reclamation.
5. **Edict surface:** expose only logical operations through a generic hub client module. Existing local Root1 use remains backward-compatible; explicit hub attachment must never silently fall back to a new local singleton.
6. **Downstream demonstration:** brokerage producer under `DeltaGUI/backend_cpp/brokerage_provider`, message-printer consumer, then a separate REST gateway. Native provider handles remain in the producer process. No market-specific types or credentials enter core AgentC.

Acceptance is actual multi-process runs and negative-path tests, not a schema-only demo or three VMs each importing separate local brokers. No existing completed goal is reopened or new implementation declared complete by this proposal.

## References

- [G106 publication contract and explicit deferred integration](WP_G106_Root1SlabAdvertisementRegistry.md)
- [G096 durable versus transient session state](WP_G096_AuthoritativeMmapSessionResume.md)
- [G107 process launch and handle policy](WP_G107_ProcessIsolatedLaunchContract.md)
- [Static slot-table image boundary](WP-StaticSlotTableImageBoundary-2026-05-19/index.md)
- [G110 broker design/prototype](../Archive/Goals/G110-EventfdEpollMicroVmIpcDesign/index.md)
- [Existing G117 first-slice plan, reviewed separately](WP_G117_AgentcBackendIpcFirstSlicePlan.md)
