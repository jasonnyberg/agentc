# G119 — Root1 broker-driven Edict services

**Status**: ACTIVE — phases 1–4 verified; phase 5 not started, 2026-12-28

## Objective

A root Edict program starts independent long-lived Edict programs and authorizes their communication through one native Root1 authority. This is generic infrastructure before G117, not a market-data service.

[Implementation plan](../../../../.hermes/plans/2026-12-28_171345-root1-service-hub.md) · [Directory proposal](../../WorkProducts/WP_DirectoryBackedHubSessionsProposal.md) · [Layered mmap design](../../Concepts/LayeredMmapMicroVmArchitecture/index.md)

## Acceptance criteria

- [x] Phase 1: a real exec'd child consumes an assigned mmap inbox and exclusive eventfd; parent polling cannot steal wakeups; bounded full/reuse paths verified.
- [x] Phase 2: exclusive private hub directory, atomic catalog, restart epochs, separate child writer locks and session save isolation.
- [x] Phase 3: raw Edict service processes receive seed and mapped resources, initialize private VMs, report ready, handle repeated events without stdin and stop cleanly. Startup failure reaps the group.
- [x] Phase 4: root script controls topology and lifecycle, requester and echo exchange two correlated pairs with retained state, undeclared routes fail, replacement fences stale traffic.
- [x] Hardening: repeated failure/replacement, full remote inbox with another reader progressing, descriptor cleanup and blocked output checks.
- [ ] Additional hardening: stress the whole Edict pump against a stalled handler (native inbox saturation is not a whole-service load test).
- [ ] Later (phase 5): actual immutable publication acquisition and retained read-only views, not JSON copies.
- [ ] Later (phases 6–7): grant recovery, independent attachment, measurements and extension examples.

## Progress

### 2026-12-28

- Final verification: corrected inherited `SIGCHLD=SIG_IGN` auto-reaping after reproducing both child statuses as -1. The raw kernel now resets and checks signal dispositions before spawn. `Hub*.*` 29/29, all 10 process tests passed 20 repetitions, full TCC-on CTest 9/9. Demo again returned `ack:red:1|ack:blue:2` and both child statuses 0. Next functional slice: phase 5; remote participant IDs currently reserve the high bit and support inline messages only. Do not silently pass them through the local resource-owner mask or assume they qualify for G106 leases.

- Reproduced three supervision failures, then fixed them: failed stop actions now fail the run, stopping while a replacement is bootstrapping cancels that launch, and a full or disconnected stdout pipe cannot block the router. `Hub*.*` 28/28, `HubProcessTest.*` 9/9 for 20 repetitions. After reconfiguring with `-DAGENTC_ENABLE_TCC=ON -DAGENTC_TCC_ROOT=$HOME/tinycc -DAGENTC_INSTALL=OFF`, `/usr/bin/ctest --test-dir build --timeout 150 -j4` passed 9/9.

- `build/edict/edict --hub DIR demo/hub/root.edict` twice against one private directory: distinct child PIDs, four routed descriptors per run, `ack:red:1|ack:blue:2`, both children reaped with status 0. Catalog advanced to epoch 2, stopped with no live bindings. See `demo/hub/README.md` for entry and action contracts.
- The nine cases in `tests/root1_remote_inbox_tests.cpp` passed 20 repetitions, 64/64 reflect tests. `RemoteInboxSurvivesExecAndLocalPoll` holds a second inbox full while an exec'd reader completes both bursts. Directory and private-save tests validated lock/epoch and private snapshot boundaries. Process tests exercise two requests, startup error, denied route, oversize, script-only third service and mid-request replacement with fresh correlation. `HubTransportTest` rejects stale channels. Private workspace survives turns, not a process restart.
- Initial no-TCC CTest failed only in `TccRuntimeTest` (12 cases; `edict/tests/tcc_runtime_test.cpp:96-106` skips inside a helper, then runs assertions). Use the local TCC build for the full baseline. `/usr/bin/ctest` avoids the broken Python launcher earlier in PATH.

- Started with root-managed launch before independent attachment. Preserve local Root1 imports and one-shot intern behavior. Root owns membership and routes, each service consumes only its own doorbell. No arbitrary writable Listree sharing.
- Baseline before changes: Ninja `build/` configured with packaging and TCC off using cached dependencies in `build-pkg/_deps`; `reflect_tests --gtest_filter='Root1*'` passed 22/22 and focused `edict_tests --gtest_filter='Root1*.*:InternWorkerTest.*Execed*:EdictSessionCliTest.*:StaticDeclarationImageTest.*'` passed 33/33. No default install build claim (`cmake/agentc.pc.in` absent).
