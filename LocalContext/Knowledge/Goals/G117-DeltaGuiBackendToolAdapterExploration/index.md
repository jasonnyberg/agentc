# Goal: G117 — AgentC / DeltaGUI Market Data Hub Integration

**Status**: IN PROGRESS — Phases 0–3 implemented and verified 2026-07-07; provider auth/API request boundary added 2026-07-09; DeltaGUI backend-contract compatibility server + checks landed 2026-07-12; full implementation extracted to standalone `~/brokerage-provider` 2026-08-17; Phase 4 live-ingest/migration path remains (to be done in `~/brokerage-provider`, not agentc)
**Created**: 2026-06-21
**Redesigned**: 2026-07-07
**Parent/Track**: AgentC Market Data Hub / TinyCC Native Interoperability / Downstream Applications
**Depends On**: 🔗[G116 — TCC Native Symbol Cache and C ABI Bridge](../G116-TccNativeSymbolCacheCAbiBridge/index.md)

## Objective

Redesign the DeltaGUI backend integration as an AgentC-native market-data hub: AgentC configures provider subscriptions, ingests stock/option information and streaming quotes, normalizes those events, retains configurable history, computes requested highlights, and publishes both raw/derived data to interested subscribers such as DeltaGUI, strategy agents, alerts, and research tools.

The earlier "DeltaGUI backend tool adapter" scope is now the **first bridge slice** inside this larger design: a narrow AgentC-owned `extern "C"` façade over one safe/read-only DeltaGUI/backend capability, registered through the G116 symbol allowlist and invoked from isolated TCC workers.

## Rationale

The desired integration is not simply "let AgentC call DeltaGUI." The higher-value architecture is to rebuild the backend responsibilities as an application of AgentC itself:

- AgentC owns the control plane, subscription policy, event normalization, durable state/history, highlight computation, and subscriber publication.
- DeltaGUI becomes a first-class subscriber/client of the hub and, during migration, may also expose selected existing backend capabilities through a stable C ABI façade.
- Provider-specific credentials, OAuth state, stream transports, native handles, and C++ implementation details remain behind native/provider boundaries.
- Generated C/TCC adapters are used as controlled, isolated adapter executors, not as a general-purpose way to compile or bind arbitrary DeltaGUI C++.

This reframing preserves the TinyCC safety model while giving G117 a concrete product direction: an AgentC-hosted pub/sub market-data platform for stocks, options, histories, and derived highlights.

## Integration Role Model

| Participant | Role in G117 |
|---|---|
| **AgentC / Edict** | Authoritative market-data application substrate: configuration, orchestration, subscriptions, event routing, history policy, highlight requests, and subscriber publication. |
| **Native provider adapters** | Transport/credential boundary for Schwab, TradeStation, and future market-data providers. They fetch/stream and normalize raw provider payloads but do not own subscriber policy. |
| **DeltaGUI** | Eventual visualization/subscriber client. During migration it may also be a legacy capability source through a narrow C ABI façade. |
| **C ABI façade** | Anti-corruption boundary over selected C++ backend capabilities. It exposes JSON/string/scalar contracts and hides C++ types, provider handles, and credentials. |
| **TCC worker adapters** | Isolated generated-C executors that call only allowlisted façade/helper symbols and return structured JSON/Listree envelopes. |
| **Subscribers** | DeltaGUI, AgentC agents, strategy evaluators, logs, notebooks, and alert/watchdog consumers interested in configured data/highlights. |

## Conceptual Architecture

```mermaid
flowchart LR
    subgraph Providers["External Market Data Providers"]
        Schwab["Schwab REST / WSS"]
        TradeStation["TradeStation REST / SSE"]
        FutureProviders["Future providers"]
    end

    subgraph Hub["AgentC Market Data Hub"]
        Config["Provider + Subscription Config"]
        Ingest["Provider Ingest Adapters"]
        Normalize["Canonical Stock / Option Event Model"]
        Bus["Pub/Sub Event Bus"]
        Cache["Current Quote Cache"]
        History["Configurable History Store\nlength + resolution"]
        Highlights["Highlight Engine\nfilters, movers, spreads, Greeks, alerts"]
        Policy["Credential + Native Handle Policy"]
    end

    subgraph Bridge["G117 Transitional Bridge"]
        Symbols["G116 Symbol Allowlist"]
        TccWorker["Isolated TCC Worker\nGenerated C Adapter"]
        Facade["AgentC-owned extern C façade\nover selected DeltaGUI/backend capability"]
    end

    subgraph Consumers["Subscribers"]
        DeltaGui["DeltaGUI UI / Visualization"]
        Agents["AgentC / Edict Agents"]
        Strategies["Strategy Evaluators"]
        Logs["Logs / Research Notebooks"]
        Alerts["Alerts / Watchdogs"]
    end

    Schwab --> Ingest
    TradeStation --> Ingest
    FutureProviders --> Ingest
    Config --> Ingest
    Policy --> Ingest
    Ingest --> Normalize
    Normalize --> Bus

    Bus --> Cache
    Bus --> History
    Bus --> Highlights
    Cache --> Highlights
    History --> Highlights
    Highlights --> Bus

    Symbols --> TccWorker
    TccWorker --> Facade
    Facade -. transitional source .-> Normalize

    Bus --> DeltaGui
    Bus --> Agents
    Bus --> Strategies
    Bus --> Logs
    Bus --> Alerts
```

## Target Product Semantics

### Provider and subscription configuration

- Configure providers, credentials, stream transports, symbols, option scopes, field filters, and subscriber requests through AgentC-owned JSON/Listree state.
- Keep provider credentials and native runtime handles behind native/provider boundaries; do not pass them into Edict dictionaries or worker task envelopes.

### Normalized event model

Define canonical additive schemas for at least:

- `underlying_quote` — latest bid/ask/last/mark/volume/timestamp for an equity/ETF.
- `option_quote` — option contract quote, Greeks/IV/open interest when available, provider freshness metadata.
- `option_chain_snapshot` — bounded snapshot for a configured symbol/scope.
- `history_sample` — downsampled/retained quote or metric sample at a configured resolution.
- `highlight_event` — derived publication such as mover, unusual spread, stale quote, IV/Greek shift, liquidity change, or strategy-relevant threshold.

### Pub/sub and history

- The hub publishes normalized quote/snapshot/highlight events to named subscribers.
- A current quote cache keeps the latest values for fast subscriber/bootstrap reads.
- A history store retains configurable lengths/resolutions, for example tick, 1s, 1m, 5m, or per-subscriber policy.
- Highlight computations can read both current cache and retained history.

### Highlight publication

- Subscribers request "highlights" by declarative filters rather than receiving every raw quote.
- Highlight definitions should be machine-testable: source event types, lookback window, freshness rule, threshold/ranking policy, and output schema.
- Derived events are re-published onto the same hub so DeltaGUI and agents consume a uniform stream.

## Scope

### In scope

- Architecture and schema design for an AgentC-hosted market-data pub/sub hub.
- Inventory of DeltaGUI/backend provider, quote, stream, cache, and analytics capabilities worth migrating or exposing.
- One safe/read-only C ABI façade over an existing backend capability as a transitional bridge.
- G116 allowlisted symbol registration for the façade.
- Isolated TCC adapter demo returning structured JSON/Listree.
- Initial fixture or single-provider ingest path that exercises the hub model without requiring full DeltaGUI rewrite.
- Subscriber-facing publication contracts for DeltaGUI and AgentC workers.
- Credential/native-handle ownership boundaries.

### Out of scope for the first G117 slice

- Compiling DeltaGUI C++ with TinyCC.
- Making TinyCC depend on Cartographer/libffi.
- Passing raw provider/runtime handles, function pointers, sockets, or credentials through Edict/worker state.
- Replacing all existing DeltaGUI backend code in one pass.
- Full broker-grade market data quality guarantees; early validation may use fixtures or limited live provider paths.
- Trading/order-routing behavior.

## Implementation Phases

### Phase 0 — Architecture and inventory

1. Inventory existing DeltaGUI/GreekScope backend capabilities: provider config/auth, chain snapshots, quote cache, stream lifecycle, subscriptions, history/scaffolded storage, analytics/highlights.
2. Classify each capability as:
   - **source** — existing code AgentC may temporarily call through a façade,
   - **hub responsibility** — logic to rebuild natively in AgentC,
   - **subscriber responsibility** — UI/client behavior that should remain in DeltaGUI.
3. Define canonical event schemas and subscriber query envelopes.
4. Define history retention/resolution policy and freshness/data-quality rules.

### Phase 1 — Transitional C ABI bridge probe

1. Pick one safe/read-only capability, preferably fixture-backed or cache/status-oriented.
2. Expose it through an AgentC-owned `extern "C"` façade returning JSON/string output with explicit memory ownership.
3. Register only the selected façade symbols through the G116 symbol cache.
4. Demonstrate an isolated TCC adapter calling the façade and returning a normalized JSON/Listree envelope.

### Phase 2 — Hub MVP

1. Add a fixture or one-provider ingest path that emits canonical quote/snapshot events.
2. Route events through an AgentC-owned pub/sub bus abstraction.
3. Maintain a current quote cache plus bounded history at one configurable resolution.
4. Publish events to at least one DeltaGUI-shaped subscriber and one AgentC/Edict-shaped subscriber.

### Phase 3 — Highlight engine

1. Define a first highlight schema and a machine-testable rule, e.g. quote freshness breach, option spread width outlier, IV shift, or selected-contract price movement.
2. Compute highlights from current cache plus bounded history.
3. Re-publish highlights to subscribers as ordinary hub events.

### Phase 4 — Migration path

1. Retire or shrink any DeltaGUI backend responsibilities that are now AgentC-owned.
2. Keep DeltaGUI focused on visualization, interaction, and subscriber-side presentation.
3. Preserve provider-specific transport/auth behind native/provider adapters.

## Acceptance Criteria

### Design acceptance

- [x] Inventory current DeltaGUI/backend capabilities and classify them as source, hub responsibility, or subscriber responsibility. *(WP_G117_MarketDataHubPhase0Inventory §1)*
- [x] Define canonical JSON/Listree schemas for `underlying_quote`, `option_quote`, `option_chain_snapshot`, `history_sample`, and `highlight_event`. *(WP §2; implemented as `markethub::MarketEvent` with `type="highlight"` for highlight_event)*
- [x] Define subscriber query/envelope semantics for raw quotes, chain snapshots, history windows, and requested highlights. *(WP §3; `DeltaFeedSubscriber::deltasSinceJson`, `EnvelopeCollectorSubscriber::collectJson`, `MarketHub::historyWindowJson`, declarative `SubscriptionFilter`)*
- [x] Define history retention/resolution policy, freshness rules, and data-quality behavior for missing/stale fields. *(WP §4; `HistoryPolicy`, `freshnessUnix()` fallback, absent-field rule)*
- [x] Document credential, provider-state, socket, native-handle, and C++ ownership boundaries. *(WP §5)*

### Bridge acceptance

- [x] Define a minimal C ABI façade over one safe/read-only DeltaGUI/backend capability. *(GEX analytics; `markethub/facade/greekscope_facade.h` — 5 functions, JSON/string/scalar only, malloc ownership via `agentc_greekscope_free`)*
- [x] Build or load the façade as a separate AgentC-side adapter library; do not pass raw backend/provider handles into Edict or worker contexts. *(`libagentc_greekscope_facade.so` compiled in AgentC's build from read-only `~/DeltaGUI/backend_cpp` sources; zero DeltaGUI modifications; auto-disabled when tree absent)*
- [x] Register selected façade symbols through the G116 symbol cache. *(`allowLibrarySymbol` per function; unauthorized-symbol relocate_error guard retested)*
- [x] Demonstrate an isolated AgentC/TCC adapter calling one façade function and returning a structured Listree/JSON result. *(`GreekscopeFacadeBridgeTest.IsolatedTccWorkerReturnsGexSnapshotJson`: generated-C adapter seeds fixture chain, returns GEX snapshot JSON with net_gex/gamma_flip_price through isolated worker exec)*

### Hub acceptance

- [x] Demonstrate at least one fixture or provider ingest path publishing canonical quote/snapshot events into an AgentC-owned bus. *(`MarketHub::ingestFixtureTick` — deterministic underlying+option events; `FixtureIngestFeedsCacheHistoryAndBothSubscriberShapes`)*
- [x] Maintain a current quote cache and a bounded history store with configurable length/resolution for the ingested events. *(`QuoteCache` latest-per-entity; `HistoryStore` bucket downsampling + per-series cap; `HistoryDownsamplesToBucketsAndBoundsSamples`)*
- [x] Publish at least one machine-testable `highlight_event` derived from current/history data. *(PriceMoveRule + StaleQuoteRule with injected clock; `PriceMoveRulePublishesHighlightOntoBus`, `StaleQuoteRuleFlagsOncePerStaleTransition`; highlights re-published on the same bus)*
- [x] Deliver raw or derived events to at least two subscriber shapes: DeltaGUI-style consumer and AgentC/Edict-style consumer. *(`DeltaFeedSubscriber` since-sequence replay mirroring `/api/stream/deltas`; `EnvelopeCollectorSubscriber` worker-envelope drain)*

### Provider-boundary acceptance

- [x] Define provider-owned authentication and market-data API request interfaces for TradeStation and Schwab without moving credentials, OAuth state, tokens, sockets, or live HTTP execution into Edict/worker state. *(`markethub/include/markethub/brokerage_provider.h`, `markethub/src/brokerage_provider.cpp`)*
- [x] Prefer TradeStation while keeping Schwab available behind the same native request-builder interface. *(factory marks TradeStation preferred; tests cover TradeStation OAuth audience/scope, symbol-search + quote-batch paths, and Schwab OAuth + option-chain paths)*

## Safety and Design Constraints

- TinyCC remains independent from Cartographer/libffi; do not make the TCC path depend on Cartographer headers, types, or invocation machinery.
- Generated C targets the fixed AgentC TCC ABI and can call only explicitly allowlisted helper/façade symbols.
- Native function pointers, sockets, provider sessions, OAuth credentials, and C++ object handles are process-local and non-durable.
- Worker failures must return structured timeout/cancel/crash/error envelopes without killing the coordinator.
- The AgentC hub owns subscriber policy and event/history semantics; providers own transport/auth details only.
- Prefer AgentC-side adapters before modifying `~/DeltaGUI`; any DeltaGUI change must be small, non-breaking, and only needed to expose a testable seam.
- The hub must be implemented in one or more modules kept separate from core AgentC machinery. It is a consumer/application of AgentC facilities (Edict, TCC workers, pub/sub, native adapters) — it must not be embedded within or entangled with the AgentC runtime core itself.

## Related References

- 📄[WP — G117 Market Data Hub Phase 0 Inventory](../../WorkProducts/WP_G117_MarketDataHubPhase0Inventory.md)
- 📄[WP — TinyCC Native Interoperability Plan](../../WorkProducts/WP_G112_TinyccNativeInteropPlan.md)
- 🔗[G116 — TCC Native Symbol Cache and C ABI Bridge](../G116-TccNativeSymbolCacheCAbiBridge/index.md)
- 🔗[AgentC Runtime C ABI](../../Contracts/AgentcRuntimeCAbi.md)
- 🔗[AgentC Runtime JSON Contract](../../Contracts/AgentcRuntimeJsonContract.md)

## Progress

### 2026-06-23
- Added `edict/tests/tcc_test_adapter.cpp` as a stand-in AgentC-side `extern "C"` adapter probe so the G116 symbol-cache path can be validated without modifying `~/DeltaGUI`.
- No DeltaGUI source has been touched yet; the actual backend inventory and façade selection remain deferred until the core TCC substrate ACs close.

### 2026-06-24
- Core TinyCC substrate goals G112-G116 are now complete and verified, so this goal's technical prerequisite is satisfied.
- The goal remains deferred until the user wants downstream DeltaGUI/market-data hub exploration.

### 2026-07-07
- Redesigned G117 from a narrow DeltaGUI backend adapter probe into an AgentC/DeltaGUI market-data hub integration goal.
- Preserved the C ABI/TCC façade as the first transitional bridge slice, but reframed AgentC as the pub/sub data hub responsible for provider subscription configuration, normalized stock/option events, bounded history, highlight computation, and subscriber publication.
- No implementation has started in this redesign pass.

### 2026-07-07 (implementation session)
- **Phase 0 complete**: capability inventory, source/hub/subscriber classification, canonical schemas, subscriber envelopes, history/freshness policy, and ownership boundaries captured in 📄[WP — G117 Market Data Hub Phase 0 Inventory](../../WorkProducts/WP_G117_MarketDataHubPhase0Inventory.md).
- **Phases 1–3 implemented** in new `markethub/` module (module-separation constraint honored: standalone hub library, one-way dependency markethub→AgentC, never linked into core targets; only `markethub_tests` links `libedict` to consume the G116 TCC surface):
  - `markethub/include/markethub/market_event.h` + `market_hub.h`, `src/` — canonical `MarketEvent`, pub/sub `MarketHub`, `QuoteCache`, bucketed/bounded `HistoryStore`, `DeltaFeedSubscriber`, `EnvelopeCollectorSubscriber`, `PriceMoveRule`/`StaleQuoteRule` highlight engine with injected clock, deterministic fixture ingest.
  - `markethub/facade/greekscope_facade.{h,cpp}` — `extern "C"` GEX analytics façade compiled read-only from `~/DeltaGUI/backend_cpp` (zero DeltaGUI modifications; auto-disabled when tree absent via `AGENTC_MARKETHUB_DELTAGUI_ROOT`).
  - `markethub/tests/` — 12 tests: hub MVP, highlights, dlopen façade contract, TCC allowlist bridge, isolated-worker GEX snapshot demo, relocate_error safety guard.
- **Verification (real runs)**: `markethub_tests` 12/12 PASSED (primary build, re-run after skip-guard fix); `TccRuntimeTest` 12/12 PASSED; full `edict_tests` 210/210 PASSED; façade-disabled build (`-DAGENTC_MARKETHUB_DELTAGUI_ROOT=/nonexistent`) 9 passed / 3 skipped / 0 failed.
- Fixed a test-infra pitfall: `GTEST_SKIP()` in a helper function does not skip the calling test — converted `requireBridge` helper to a `REQUIRE_BRIDGE` macro expanding at test scope.
- **Remaining**: Phase 4 (migration path — retire/shrink DeltaGUI backend responsibilities, live-provider ingest adapters, Edict-facing hub configuration surface) not started.

### 2026-07-09
- Added the first native brokerage-provider request boundary in `markethub/`: `BrokerageProvider`, `BrokerageConfig`, `BrokerageToken`, `HttpRequestSpec`, `brokerageTokenStatus`, and `createBrokerageProvider` for TradeStation and Schwab.
- TradeStation is the preferred provider path and mirrors DeltaGUI's working C++ provider shape: OAuth authorize URL with `audience=https://api.tradestation.com` and `scope=openid offline_access MarketData`, token exchange/refresh POST specs with Basic auth, option symbol search at `/v2/data/symbols/search/C=SO&R=...&Stk=...&Exd=36&OT=Both`, and `/v3/marketdata/quotes/{symbols}` batch quote specs (100-symbol limit).
- Schwab remains supported with the matching OAuth/token request specs and option-chain API spec (`/marketdata/v1/chains`, `contractType=ALL`, `strategy=SINGLE`, `includeQuotes=TRUE`, `toDate=2028-12-31`, optional `strikeCount`).
- Boundary remains native-only and non-executing: request specs redact Authorization headers and do not persist or expose live tokens/credentials to Edict/Listree/worker envelopes.
- **Verification**: TDD red compile failure observed for missing `markethub/brokerage_provider.h`; implementation then passed `PATH=/usr/bin:/usr/sbin:$PATH /usr/bin/cmake --build build --target markethub_tests -j2 && ./build/markethub/markethub_tests` (17/17) and full `./build/edict/edict_tests` (210/210).
- **Remaining**: execute these request specs in a provider-owned native adapter, normalize live responses into hub events, expose Edict-facing provider/hub configuration, and migrate DeltaGUI toward hub subscription.

### 2026-07-12
- Added `markethub/tools/markethub_compat_backend.cpp` — standalone HTTP server (no libcurl, no external deps) that mirrors the DeltaGUI `greekscope_backend_cpp` fixture/local route contract. Serves all 14+ routes from DeltaGUI's `check_backend_cpp.sh` and `check_backend_tradestation.sh`: `/api/health`, `/api/config` + `/api/config/status` alias, `/api/auth/{provider}/status` (full token_status shape), `/api/ready` (503), `/api/market/options?fixture=true` (17-field MarketSnapshot contracts), `/api/quotes/status` (with `sequence`, `symbol`, `stale`, `partial`, `time`), `/api/quotes/cache` (with `sequence` + full per-quote fields: `implied_volatility`, `open_interest`, `volume`, `sequence`, `timestamp`), `/api/stream/status`, `/api/stream/start`, `/api/stream/deltas`, `/api/stream/fixture/generate`, `/api/stream/fixture/update`, `/api/stream/options` (501 placeholder), `/api/stream/stop`, 404 handling.
- Added `markethub/check_backend_compat.sh` — credential-free compatibility check script that starts the AgentC backend and exercises every route with 16 assertions per provider, matching DeltaGUI's check script coverage including full contract shape validation, cache-first polling fields, stream lifecycle, fixture generate, and TradeStation upstream metadata.
- Added `markethub/markethub-backend.service` — systemd unit file for running the compatibility backend as a managed service (defaults to Schwab on port 8765, the Godot frontend's default).
- Wired two CTest entries (`markethub_compat_backend_schwab`, `markethub_compat_backend_tradestation`) labeled `markethub;compat` — run by default in the normal test suite, no credentials required.
- Updated `markethub/README.md` with full compatibility route table and run commands.
- **Verification**: `markethub_compat_backend` builds clean with `-Wall -Wextra -Werror`; compat CTest 2/2 passed (16 assertions each provider); existing `markethub_tests` 17/17 passed; DeltaGUI native checks (`check_backend_cpp.sh`, `check_backend_tradestation.sh`, `check_backend_tradestation_parity.sh`) all still pass. Backend verified running in background on port 8765 — Godot frontend's `BackendMarketDataProvider.gd` default URL works with zero Godot-side configuration changes.
- **Remaining**: Phase 4 live-provider ingest (execute brokerage request specs against real TradeStation/Schwab APIs, normalize live responses into hub events), Edict-facing hub configuration/subscription words, and DeltaGUI subscription migration.

### 2026-08-17
- Extracted the TradeStation/Schwab brokerage-provider boundary (`markethub/include/markethub/brokerage_provider.h`, `markethub/src/brokerage_provider.cpp`, `markethub/tests/brokerage_provider_test.cpp`, `markethub/tools/markethub_live_smoke.cpp`, `markethub/live_backend_smoke.sh`) out of `agentc/markethub` into a new standalone project at `~/brokerage-provider` (namespace `agentc::markethub` → `brokerage`), so the auth/API request-spec boundary can be built/run independently and reused across projects (e.g. DeltaGUI) without an AgentC dependency.
- `markethub`'s CMakeLists.txt/README.md no longer build, test, or reference the brokerage boundary; `markethub_compat_backend` and its CTest `compat` entries are unaffected (they never depended on `brokerage_provider.h`).
- **Verification**: new `~/brokerage-provider` project configures/builds clean (`cmake -S . -B build && cmake --build build -j4`) and passes its gtest suite (`ctest --test-dir build`: 1/1 core test passed, 4 live tests skip cleanly without credentials). `agentc` re-verified after removal: `cmake --build build --target markethub markethub_tests markethub_compat_backend -j4` builds clean; `markethub_tests` 12/12 passed; `ctest -L compat` 2/2 passed.

### 2026-08-17 (follow-up: full removal — no remnants left in agentc)
- Per explicit instruction ("no remnants left other than hrm historical records"), moved the *entire* remaining `agentc/markethub` module into `~/brokerage-provider/markethub/`: the pub/sub hub library (`market_event.{h,cpp}`, `market_hub.{h,cpp}`), the DeltaGUI-compat fixture backend (`markethub_compat_backend.cpp`, `check_backend_compat.sh`), the GreekScope GEX façade (`facade/greekscope_facade.{h,cpp}`), the façade↔TCC bridge test (`tests/facade_bridge_test.cpp`), the hub unit test (`tests/market_hub_test.cpp`), the systemd unit + notes (`markethub-backend.service`, `markethub-service.txt`), and the SELinux relabel hook (`relabel.sh`). `agentc/markethub` directory and its `add_subdirectory(markethub)` line in the top-level `agentc/CMakeLists.txt` were deleted.
- The new `~/brokerage-provider/markethub/CMakeLists.txt` keeps the façade and TCC-bridge test optional/gated (built only when a sibling DeltaGUI tree and/or built AgentC checkout are present via `AGENTC_MARKETHUB_DELTAGUI_ROOT`/`AGENTC_MARKETHUB_AGENTC_ROOT` cache vars), preserving the original one-way consumption boundary (markethub may consume AgentC's libedict/TCC surface for its own bridge test; core AgentC never links markethub).
- **Verification**: `~/brokerage-provider` (with `BROKERAGE_BUILD_MARKETHUB=ON`) configures/builds clean; `ctest --test-dir build`: 9/9 run, all passed (4 live-broker tests skip cleanly without credentials) — covering `brokerage_tests`, `markethub_tests`, `markethub_facade_bridge_test` (linking the sibling AgentC `libedict`), and both `markethub_compat_backend_{schwab,tradestation}` compat tests. `agentc` re-verified after full removal: `cmake --build build --target edict edict_tests -j4` builds clean; `edict_tests` 210/210 passed. (A pre-existing, unrelated build break in `cpp-agent/main.cpp` — a stale `SessionStore::loadRoot` signature mismatch predating this work — remains and is out of scope here.) Remaining `tradestation|schwab|brokerage|DeltaGUI` matches in agentc are now confined to `LocalContext/` goal docs, timeline, dashboard, and work-product records (historical) plus a generic test-string label (`agentc-deltagui-adapter-probe`) in `edict/tests/tcc_runtime_test.cpp`/`tcc_test_adapter.cpp` — no functional brokerage/DeltaGUI code remains in `agentc`.
- **Remaining**: none for this extraction; subsequent Phase 4 work happens in `~/brokerage-provider`.

### 2026-09-20 (Phase 4 native TradeStation parity slice)
- Added `markethub/facade/tradestation_facade.{h,cpp}` and `agentc_tradestation_facade`, compiling DeltaGUI's actual TradeStation provider, stream clients, quote cache, stream query/manager, and utilities read-only from `~/DeltaGUI/backend_cpp`. The C ABI exposes configuration/token/readiness status, native token refresh, normalized option snapshots, stream lifecycle, subscription mutation, deltas, and captured-payload normalization while keeping credentials/tokens native-process-only.
- Enforced a hard market-data-only boundary: no account, balance, position, order-entry, replacement, or cancellation symbol is exported; OAuth scope remains `openid offline_access MarketData`; the AgentC bridge allowlists only version/capability/fixture-snapshot/free symbols and proves token refresh relocation is rejected by default.
- Added `tradestation_native_smoke`, `tradestation_facade_tests`, `tradestation_facade_bridge_test`, and opt-in `tradestation_native_live_{options,stream}` CTests. Fixed the root-level `live_backend_smoke.sh` repository-root calculation. DeltaGUI remained unmodified.
- **Verification**: TDD red compile failure observed for missing façade header. Default `~/brokerage-provider` CTest 13/13 passed with six live tests skipped; credential-enabled native TradeStation live tests passed 2/2. OAuth refresh succeeded, live AMD REST normalization returned 916 contracts with a positive underlying price, and both underlying/option streams reached connected/subscribed and produced deltas before clean stop. Façade tests passed 5/5; AgentC/TCC bridge tests passed 3/3; no-DeltaGUI build passed 8/8 with optional targets disabled.
- **Remaining**: build the ANSI top-style terminal application over this native façade, integrate the provider event path with MarketHub as the shared cache/history bus, add user-facing Edict subscription/configuration words, and migrate consumers toward that service.

### 2026-11-23 — hub-session architecture review / proposal
- Existing G096/G102 session directories, G106 publication registry, G107 static mounts and G110 coordination/mailbox substrate provide much of the intended foundation. Imported Root1 wrappers remain process-local; independent applications still need a shared directory/attachment/membership contract.
- Recorded [Directory-Backed Hub Sessions and Application Membership](../../WorkProducts/WP_DirectoryBackedHubSessionsProposal.md), including a concrete generic multi-process first slice before brokerage integration. Root0 remains the static-image builder; the live hub maps to Root1.
- Current downstream source is `~/DeltaGUI/backend_cpp/brokerage_provider`; historical extraction/verification entries above retain their original paths. No G117 acceptance criterion was newly checked, and no runtime implementation or live broker test was performed in this proposal pass.

## Deferral Note

*(Superseded 2026-07-07: implementation began and Phases 0–3 are complete and verified. Retained for history.)* The core TinyCC substrate now exists, and G117 is technically unblocked. Keep implementation deferred until the user wants to start the AgentC market-data hub work. The first concrete slice should be Phase 0 inventory/schema design followed by the smallest safe Phase 1 C ABI façade probe. This remains an application/integration goal rather than part of the core TCC runtime mechanism.
