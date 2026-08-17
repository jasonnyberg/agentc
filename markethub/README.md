# AgentC Market Data Hub (`markethub/`)

Downstream application module for G117: an AgentC-hosted market-data pub/sub hub
for provider subscriptions, normalized stock/option events, bounded history,
derived highlights, and DeltaGUI/agent subscribers.

## Separation constraint (G117)

This module is intentionally **kept separate from the core AgentC machinery**.
It is a *consumer/application* of AgentC facilities:

- It links against `libedict` only from its **tests/bridge** side (to drive the
  G116 TCC symbol allowlist + isolated worker execution).
- The hub library itself (`markethub`) is standalone C++ (std-only) and is never
  linked into `libedict`, the Edict VM, or any core AgentC target.
- No new VM opcodes, no `edict_vm_*.cpp` additions, no core-header changes.
- Dependency direction is one-way: `markethub → AgentC`, never `AgentC → markethub`.

## Layout

- `include/markethub/market_event.h` — canonical event model (`underlying_quote`,
  `option_quote`, `option_chain_snapshot`, `history_sample`, `highlight`).
- `include/markethub/market_hub.h` — pub/sub hub: subscriptions, quote cache,
  bounded/downsampled history, highlight engine, fixture ingest.
- `src/` — implementations.
- `facade/greekscope_facade.cpp` — AgentC-owned `extern "C"` façade over the
  DeltaGUI/GreekScope GEX analytics capability (Phase 1 transitional bridge).
  Compiled directly from `~/DeltaGUI/backend_cpp` sources without modifying them;
  built only when that tree is present (`AGENTC_MARKETHUB_DELTAGUI_ROOT`).
- `tests/` — `markethub_tests` (hub MVP + highlights + TCC bridge demo).

## TradeStation/Schwab brokerage provider boundary (moved)

The provider-owned brokerage auth/API request boundary (`brokerage_provider.h`
/ `.cpp`), its gtest coverage, and the live-provider smoke harness
(`markethub_live_smoke` / `live_backend_smoke.sh`) have moved out of this
project into the standalone `~/brokerage-provider` project so they can be
built/run independently and imported elsewhere (e.g. DeltaGUI) without a
dependency on AgentC. See that project's README for build, live-smoke, and
opt-in live-test instructions. This module no longer builds, tests, or links
against them.

## DeltaGUI backend-contract compatibility

`markethub_compat_backend` is a standalone HTTP server that mirrors the
DeltaGUI `greekscope_backend_cpp` fixture/local route contract — the same
endpoints exercised by DeltaGUI's `check_backend_cpp.sh` and
`check_backend_tradestation.sh`:

| Route | Behavior |
|-------|----------|
| `GET /api/health` | `{ok, backend, provider, time}` |
| `GET /api/config` | `{backend, config_present, client_secret_present, ...}` |
| `GET /api/auth/{provider}/status` | `{backend, authenticated, token_file_present}` |
| `GET /api/ready` | 503 + `{config, capabilities}` when not configured |
| `GET /api/market/options?symbol=...&fixture=true` | MarketSnapshot with 17-field contracts |
| `GET /api/quotes/status?symbol=...` | `{ok, ready, known_contract_count}` |
| `GET /api/quotes/cache?since=N` | `{ok, quotes:[...]}` |
| `GET /api/stream/status` | `{backend, state, stale, last_sequence}` |
| `POST /api/stream/start?symbol=...[&fixture=true]` | Fixture populates events; live returns `starting` + upstreams |
| `GET /api/stream/deltas?since=N` | `{ok, latest_sequence, count, events:[...]}` |
| `POST /api/stream/fixture/update?symbol=...&bid=...&ask=...` | Injects a delta event |
| `GET /api/stream/options?symbol=...` | 501 placeholder with `event_schema` |
| `POST /api/stream/stop` | `{state: "stopped"}` |
| * | 404 `{ok:false, code:"not_found"}` |

Run the compatibility checks:

```bash
# Both providers (default):
./markethub/check_backend_compat.sh

# Single provider:
./markethub/check_backend_compat.sh --schwab
./markethub/check_backend_compat.sh --tradestation
```

Or via CTest:

```bash
ctest --test-dir build -L compat --output-on-failure
```

These tests are credential-free and run by default in the normal test suite.
They verify that the AgentC-based backend produces the same HTTP contract
shapes and field semantics as the native DeltaGUI backend.

## Design references

- `LocalContext/Knowledge/Goals/G117-DeltaGuiBackendToolAdapterExploration/index.md`
- `LocalContext/Knowledge/WorkProducts/WP_G117_MarketDataHubPhase0Inventory.md`
