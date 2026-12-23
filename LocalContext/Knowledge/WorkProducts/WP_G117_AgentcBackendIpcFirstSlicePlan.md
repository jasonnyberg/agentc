# WP — G117: AgentC-hosted TradeStation Pub/Sub Backend, IPC Shim, and CLI/GreekScope Clients — First-Slice Plan

**Goal**: 🔗[G117 — AgentC / DeltaGUI Market Data Hub Integration](../Goals/G117-DeltaGuiBackendToolAdapterExploration/index.md)
**Status**: PLAN (no code yet). Written 2026-11-07 in the agentc session, to be executed from the DeltaGUI session.
**Related**: 🔗[WP_G117_MarketDataHubPhase0Inventory](WP_G117_MarketDataHubPhase0Inventory.md), 🔗[WP_EdictNativeAgentModuleArchitecture](WP_EdictNativeAgentModuleArchitecture.md), 🔗[WP-ListreeTraversalStateReadOnlySlabAudit-2026-05-14](WP-ListreeTraversalStateReadOnlySlabAudit-2026-05-14/index.md)

## 1. Intent

Run the market-data hub as an **AgentC (Edict) kernel process** that owns provider state and credentials, and let thin clients attach to it:

- an Edict/CLI client,
- the GreekScope Godot client, through a REST adapter that keeps the existing `greekscope_backend_cpp` HTTP contract.

The platform (agentc) and the application (DeltaGUI/GreekScope) are developed in unison: the platform grows only where the demo needs it.

## 2. Verified current state (2026-11-07)

Repos and locations:

| Piece | Location | State |
|---|---|---|
| AgentC platform | `~/agentlang/agentc` (branch `hermes`, clean) | Installed to `~/.local`; `agentc` opens a raw Edict REPL, `agentc --chat` opens chat; `chat!` word exists |
| Hub, façades, compat server | `~/DeltaGUI/backend_cpp/brokerage_provider/markethub/` | Consolidated into DeltaGUI ("consolidate w/agentc brokerage provider"). `~/brokerage-provider` is a stale history copy, ignore it |
| Compat server binary | `~/DeltaGUI/build/backend_cpp/brokerage_provider/markethub/markethub_compat_backend` (`--provider schwab|tradestation --port N`) | `markethub/check_backend_compat.sh --no-build --backend <bin> --all` passes all routes for both providers (run 2026-11-07) |
| GreekScope client | `~/DeltaGUI` (Godot); `BackendMarketDataProvider.gd` | Default backend URL `http://127.0.0.1:8765` |

Hub is compiled C++ (`market_hub.cpp`, `market_event.cpp`: quote cache, bounded history, highlight rules, `DeltaFeedSubscriber`, `EnvelopeCollectorSubscriber`). Edict reaches it only through the TCC bridge tests and C ABI façades (`greekscope_facade`, `tradestation_facade`). **The hub is not currently hosted by an Edict program.**

Existing IPC pieces in agentc (inspected, not yet exercised for this purpose):

- `edict --socket <path>` (`edict/main.cpp:402`) — Unix-domain socket mode, `listen(server_fd, 1)`, i.e. a single client at a time.
- `cpp-agent/socket_server.cpp` — asio local stream acceptor used by the daemon.
- Read-only mmap slab images (`PROT_READ, MAP_PRIVATE`): static bytecode, declaration images, slot-table images, session image store. These are immutable snapshots, **not** live shared mutable memory. Blockers for live shared slabs are listed in the 2026-05-14 slab audit (allocator `inUse` refcounts, `pinnedCount`, code-frame `.ip`).

## 3. Decision: socket first, slab images later

The control plane is a Unix socket carrying JSON/Edict values. The file-backed slab mechanism is reserved for an **optional bulk-read fast path** (publish a read-only snapshot image, such as an option chain, which clients map). It is not the primary IPC, because live shared-mutable slabs need a coherence design (single writer, versioned images, no reader mutation) that is not done.

Credentials, tokens, sockets and native handles stay in the kernel/native façade and never cross the IPC boundary (G117 provider-boundary rule).

## 4. Target architecture

```
GreekScope (Godot) ──HTTP──▶ REST adapter ──Unix socket──▶ Edict kernel (hub owner)
Edict CLI client ─────────────Unix socket──────────────────▶   │
                                                               ├─ hub (cache, history, highlights)
                                                               └─ provider façade (credentials stay native)
```

- **Kernel**: an Edict process that starts the hub, ingests fixture or live events, and serves requests. State is held in a dict (field assignment is shared; assigning a bare global name inside an Edict function is local — see the `chat!` lesson).
- **Channel protocol** (request/reply, JSON lines): `status`, `quotes.cache`, `stream.deltas {since_seq}`, `history.window`, `highlights.subscribe`, `stream.start|stop`. Sequence numbers follow `deltasSinceJson` semantics.
- **REST adapter**: a thin translator, placed next to `markethub_compat_backend`, mapping the existing routes (`/api/health`, `/api/quotes/cache`, `/api/stream/deltas`, ...) onto the channel. Godot needs no change.
- **CLI client**: an Edict script that attaches, prints deltas and highlights.

## 5. First slice (fixture only, credential-free)

Acceptance for the slice:

1. An Edict kernel starts the hub through the existing C++ façade, ingests deterministic fixture ticks, and runs until stopped.
2. A second process attaches over a Unix socket and gets: current quote cache, deltas since a sequence number, and at least one highlight event.
3. The REST adapter in front of the kernel passes `check_backend_compat.sh --all` unchanged.
4. GreekScope, launched against the adapter on port 8765 with fixtures, shows data (manual check; record what was seen).
5. Tests: platform-side tests in agentc (socket server/client primitive), application-side tests in DeltaGUI (adapter and channel protocol).

Out of scope for the slice: live TradeStation ingest, Schwab, slab-image fast path, multi-client fan-out beyond what the demo needs.

## 6. Work order

1. **Probe the existing socket mode.** Run `edict --socket /tmp/x.sock`, connect from a second process, and record what it does and does not support (single client; blocking; can an Edict program keep a hub alive while serving?). Write down findings before designing anything.
2. **Decide the kernel's concurrency model** from step 1: either one serving loop that also advances the hub, or a hub-owned thread plus a request loop. Record the decision in this document.
3. **Channel protocol + client/server primitives** in agentc, test-first (loopback, error paths, reconnect with `since_seq`).
4. **Edict-hosted hub over the façade**, fixture ingest, served through the channel.
5. **REST adapter**; run `check_backend_compat.sh`.
6. **GreekScope against the adapter**; manual verification.
7. Only then: Phase 4 live ingest, then the optional slab-image fast path.

## 7. Open questions

- Does the existing `--socket` mode support more than one client, and can it serve while a background loop runs? (Step 1 answers this.)
- Hub via façade (C++ hub called from Edict) or reimplemented in Edict? Default: via façade for the first slice; revisit after the demo works.
- Which repo hosts the REST adapter? Default: DeltaGUI `brokerage_provider/markethub/tools`, next to `markethub_compat_backend`, since it reuses the HTTP contract code.
- Where does the channel protocol spec live? Default: this document until stable, then an agentc contract doc under `Knowledge/Contracts/`.

## 8. Ownership and process rules

- Platform changes (socket primitives, kernel features, Edict words) land in `~/agentlang/agentc`, committed separately from application work.
- Application and adapter code land in `~/DeltaGUI/backend_cpp/brokerage_provider`. Changes to existing DeltaGUI code stay small and non-breaking.
- GreekScope UI work reuses the shared probe/intersection rendering paths; toggles affect only the visual layer they name.
- Verify with real runs (build, tests, the compat script, a live attach), not compilation alone.
- Nothing is committed without the user asking.
