# G119 — Root1 broker-driven Edict services

**Status**: COMPLETE — phase 7 verified, 2026-12-30

## Objective

AgentC/J3 is a secure application platform under development. A root Edict program starts independent long-lived worker processes and authorizes their communication through one native Root1 authority. This goal covers only reusable platform infrastructure and synthetic workloads.

**Development context:** When handing off work, state which protection the change provides: private state, explicit grants, or safe recovery. Use supervisor and worker process terminology. Failure tests operate only on test-owned processes and disposable directories. The current cooperative same-user design does not isolate hostile code.

[Implementation plan](../../../../.hermes/plans/2026-12-28_171345-root1-service-hub.md) · [Directory proposal](../../WorkProducts/WP_DirectoryBackedHubSessionsProposal.md) · [Layered mmap design](../../Concepts/LayeredMmapMicroVmArchitecture/index.md)

## Acceptance criteria

- [x] Phase 1: a real exec'd child consumes an assigned mmap inbox and exclusive eventfd; parent polling cannot steal wakeups; bounded full/reuse paths verified.
- [x] Phase 2: exclusive private hub directory, atomic catalog, restart epochs, separate child writer locks and session save isolation.
- [x] Phase 3: raw Edict service processes receive seed and mapped resources, initialize private VMs, report ready, handle repeated events without stdin and stop cleanly. Startup failure reaps the group.
- [x] Phase 4: root script controls topology and lifecycle, requester and echo exchange two correlated pairs with retained state, undeclared routes fail, replacement fences stale traffic.
- [x] Hardening: repeated failure/replacement, full remote inbox with another reader progressing, descriptor cleanup and blocked output checks.
- [x] Additional hardening: stall a managed worker, fill its inbox through Edict, verify independent progress, FIFO drain, reuse and shutdown under backpressure.
- [x] Phase 5a: explicit root grant, sealed producer backing, G106 advertisement, independent reader mapping, bounded slice and release.
- [x] Phase 5b: replacement and withdrawal while pinned, durable version floors, stale reacquisition and crash/expiry coverage.
- [x] Phase 6a: broker authorization, capacity-safe remote grant delivery on release and recovery, stale token rejection and detach cleanup.
- [x] Phase 6b: integrate logical grants into managed Edict services; test unexpected exits of owner, waiter and reader processes with supervisor-controlled deadlines.
- [x] Phase 6c: restart the supervisor with a worker still active, reject stale grants and retry a committed topology installation after a lost acknowledgment.
- [x] Phase 6d: explicitly admitted independent read-only attachment, status, deregistration and reconnect.
- [x] Phase 6d: root-authorized add/remove of pre-approved reader definitions while running, with durable operation-specific retries.
- [x] Phase 7a: measure startup, idle behavior, p50/p99 latency, messaging throughput (messages/s), completed request/reply pairs/s, queue pressure, descriptors and pinned bytes across inline, mapped and slow-reader workloads.
- [x] Phase 7a follow-up: bound transient VM memory while preserving intentional workspace retention. Repeat the isolated turn probe and long RPC run before transport tuning.
- [x] Phase 7b: share validated common code across service processes while retaining different private bindings. Adapt scheduler integration only if required.
- [x] Phase 7c: synthetic producer, printer and aggregate service consume one immutable version with independent reader lag measurements.

## Summary

G119 delivers root-managed Edict workers with explicit IPC and publication grants, private state, restart fencing, benchmark coverage, shared compiled code and managed same-version fan-out. Fan-out does not add durable publication backing, multi-target replacement streams, or multi-target independent client admission.

## Progress

### 2026-12-30

#### Phase 7c — same-version managed fan-out

- [Fan-out fixture](../../../../demo/hub/README.md#same-version-publication-fan-out-linux): one producer publishes one sealed backing to two explicitly authorized managed services. Printer and aggregator map the same version, device/inode and extent, then release separately. The aggregator keeps its pin until after the printer releases. A partial grant is denied before either recipient gets data.
- The Release run returned `sample|passes:2` from one 47-byte publication. Supervisor trace lag from publish to map/release was 2.473/27.098 ms for the printer and 2.559/34.198 ms for the aggregator in one controlled run; these are ordering evidence, not throughput targets.
- Native publication tests passed 13/13. `hub_fanout_smoke` passed 20 Release repetitions, including partial authorization denial. Full development and Release CTest suites passed 11/11 each.

#### Phase 7b — shared compiled code and private bindings

- The supervisor compiles each trusted entry into one sealed memfd, reused on replacement. Managed bootstrap transfers it separately from inbox and seed. Children validate access mode, seals, backing identity, extent, content checksum and bounded image sections, then execute entry bytes and matching handler/helper literals directly from the read-only mapping. Seed-derived code without an exact match is compiled privately, as are the per-VM bindings and activation frames. No scheduler change or durable bytecode format.
- `HubProcessTest.SameEntryKeepsPrivateBindingsAcrossRequests` verifies four distinct PIDs and equal code backing identity for each same-entry pair, distinct identities across entries, and independently retained echo prefixes and `1, 2` counters. Focused cases reject malformed images and wrong-incarnation grants, exercise seed-derived fallback, and reclaim per-turn storage while borrowing mapped code. Six focused cases passed 12 repetitions each; development CTest 10/10 and Release benchmark smoke passed. The isolated 1,000-turn Release probe held 303 values and 291 items and reclaimed both at teardown.

#### Phase 7a — worker memory follow-up

- Heap factories now transfer the allocator's initial reference, replacement releases the old owner, and Listree tears down circular links. Connected allocators share a recursive lock to avoid opposite lock orders during construction and destruction. File-backed nodes retain arena ownership. Private service payloads no longer append to the snapshot blob arena; code frames copy bytecode without an unowned staging buffer.
- `HubProgramTest` checks exact live counts after replacing 4 KiB frozen input bindings across turns, keeping a second VM independent, and after load and handler failures. Replacing a binding in a mutable parent releases the alias without writing to the frozen input. No per-turn reset.
- [Reproduction and results](../../../../demo/hub/README.md#worker-memory-check) · [raw samples](../../../../demo/hub/retention-7a.json). Isolated 1,000-turn probe: 303 values, 291 items, zero snapshot blob bytes throughout; zero live values and items at teardown. Combined worker PSS for 6,000 RPC pairs: 13.06 → 13.06 → 13.02 MiB (warm/middle/end), 220.91 pairs/s in one trial. No net descriptor growth across the long run or five shorter workloads.
- Development CTest 10/10, Release benchmark smoke, 130 focused Edict tests and 73 allocator/Root1 tests passed. Thread, transaction and cognitive validation tests passed five repetitions. The isolated probe and two focused lifetime/failure tests ran with Clang's preloaded leak detector without a leak report.

#### Phase 7a — platform measurements

- [Release baseline and reproduction](../../../../demo/hub/baseline-7a.md) · [per-trial data](../../../../demo/hub/baseline-7a.json). Three runs per workload. Relay 295.45 messages/s, eight-worker ring 1,376.00 messages/s aggregate, echo 178.60 pairs/s (5.538 ms p50, 7.948 ms p99). Mapped batches 17.64 MiB/s, slow reader 2.24 MiB/s. No inline checkpoints or net FD growth. Idle task scheduling is measured as a wakeup proxy.
- The original 6,000-pair check showed worker PSS growing by about 66 KiB/pair. `hub_turn_memory` reproduced retained values in a single `HubProgram` without transport. See the follow-up above.
- 45 Root1 and 129 focused Edict tests passed. Development CTest 10/10 including `hub_benchmark_smoke`; Release smoke passed separately. App-specific goals, plans and dependencies are out of scope.

#### Whole-service backpressure

- `HubProcessTest.WholeServiceBackpressure*` runs the raw supervisor and three Edict workers. A verified pause of one responder let the sender fill all 64 slots. Each of three further requests returned `would_block`; each error handler triggered a successful correlated round trip through the other responder. Hub status remained available.
- One case resumed the responder and checked all accepted correlations and payloads in order, then sequence 65 on the same inbox. The other entered `stopping` with the ring still full, then resumed the worker to acknowledge stop. All three workers exited successfully, the slot detached and the catalog was clear. No runtime changes needed.
- Both cases passed 20 repetitions (40 executions); 45 Root1 and 128 focused Edict tests passed, full TinyCC-on CTest 9/9. [Reproduction](../../../../demo/hub/README.md#whole-service-backpressure-check). Phase 7 should measure steady-state traffic separately: this fixture uses admission and deregistration as input barriers and includes their catalog writes.

#### Phase 6d — live membership and durable retries

- [Membership demo](../../../../demo/hub/README.md#root-controlled-reader-membership): `on.complete` in the root Edict program can add or remove a route declared in `readers` or `reader_candidates`. The worker and client protocols cannot do this. The supervisor commits the changed policy, live state, offers and receipt together before `on.reader_committed`. Version 2 catalogs retain up to 1024 reader changes per directory; older supervisors reject them.
- `HubProcessTest.ReaderMembershipWithdrawsActiveOfferAndFencesRetry` verified removing a connected guest with an outstanding offer while another reader continued. Other cases cover pre-ready removal, pinned bytes, retry after a missing acknowledgment, different installations, conflicting operations/IDs, invalid records and restart without reissuing a withdrawal. A prior mapping stays readable; neither a pin nor a live binding is restored.
- Two real CLI runs in one fresh directory returned the same epoch 1 receipts (revisions 5 and 14) with just two changes in the catalog. Guest read once, then was denied, including both attempts in epoch 2. Viewer read in both epochs. 45 Root1 and 126 focused Edict tests passed, 18 admission/membership cases × 20 repetitions (360 executions), full TinyCC-on CTest 9/9. Next: stalled managed-handler backpressure through the full event loop, separate from independent-client timeout.

#### Phase 6d — independent read-only admission

- See [demo instructions](../../../../demo/hub/README.md#independent-read-only-clients). Only a nonempty root `readers` policy enables `control.sock`. Both sides check peer credentials; a declared name restricts the permitted route, not which same-user executable can claim it. No REPL, writer grants, inbound descriptors or client-defined code. Reader policy is covered by the installation receipt.
- `HubProcessTest.IndependentJoin` verified two `--hub-join DIR viewer` calls in one epoch with fresh participants, matching producer device/inode per 262144-byte read and tail `ABCDEFGH`. A separate live probe stalled after publication; `--hub-status` changed from 1 to 0 after 5.028 s. Both subsequent reads succeeded; the supervisor stopped with no live bindings, publications or socket.
- `HubReadersTest` covers fresh inbox backing, stale identities, duplicate admission, rejection of client descriptors/actions, pre-ready expiry, producer replacement, pin cleanup and withdrawal before acknowledgment. Disconnect ends future authority, not existing read mappings.
- Verification: 45 Root1 and 119 focused Edict tests passed, 11 admission tests × 20 repetitions (220 executions), `/usr/bin/ctest --test-dir build -j4 --timeout 150` 9/9 (TinyCC on, install off). Next: separate root-controlled add/remove from transient registration. Test active withdrawal, conflicting request IDs and commit-before-ack retries without replaying live grants.

### 2026-12-29

#### Phase 6c — supervisor restart and durable installation receipts

- `HubProcessTest.RestartFencesOldEpoch`: a paused worker kept its writer lock across the supervisor outage. The next epoch could not open a second writer. A different app started in epoch 3, rejected the saved grant (`stale_grant`) and used a fresh inbox. The original slab remained byte-for-byte unchanged. The worker exited on connection loss when resumed and released its lock.
- Catalog snapshots and control frames reject duplicate keys and raw NULs. Frame identities require unsigned integers. The writer checks the committed epoch under its app lock. Incomplete stages and uncommitted manifests do not become offers on restart.
- Optional `request_id` covers service, route and resource declarations, not external script contents, live registrations or execution. A test supervisor exited after the durable install but before delivering its receipt. A retry returned the original receipt without another definition write. Altered records and conflicting IDs fail closed. Two CLI runs of the `resources.edict` demo with `request_id=press-v1` both returned `press:release` and the same epoch 1/revision 2 receipt; grants changed from `1:1`, `1:2` to `2:1`, `2:2`. See `demo/hub/README.md`.
- 45 Root1 and 107 focused Edict tests passed, all 23 process tests passed 20 repetitions (460 executions), full `/usr/bin/ctest --test-dir build -j4 --timeout 150` 9/9 (TinyCC on, install off). Next: `HubProcessTest.IndependentJoin`. Start with a disabled-by-default private endpoint, local peer credentials plus explicit admission and a fresh read-only binding. Test denial and reconnect without restarting the supervisor before extending membership operations.

#### Phase 6b — managed logical leases

- `build/edict/edict --hub "$(mktemp -d)" demo/hub/resources.edict`: holder renewed and released grant 1; waiter released grant 2 and completed `press:release`. Both exited 0. The stopped catalog had no owners, bindings or publications. `demo/hub/README.md` describes policy, callbacks and limitations.
- `HubResources` binds root-approved services on each launch and times ownership from transfer, including unclaimed time, using the supervisor's monotonic clock. Root1 validates claims and tokens. The child separates grant order from message order. No writable application data is shared. Expiration invalidates a token, not work already performed.
- `HubProcessTest` separately covers death while owning, waiting and holding a mapped publication; the last reclaimed one pin before replacement. A 400 ms idle lease transferred without a client tick and rejected the prior owner's renewal. In a separate live SIGKILL probe, the waiter received `owner_lost` after the holder was reaped. Killing a reader during an 8 MiB writable stage initially aborted the hub on late commit; after the fix the producer received `peer_lost`, no payload reached the replacement, and the hub exited 0.
- Verification: 45 Root1 and 98 focused Edict tests passed. All 21 `HubProcessTest` cases passed 20 repetitions (420 executions). Full `/usr/bin/ctest --test-dir build -j4 --timeout 150` 9/9 (local TinyCC on, install off). Next: `HubProcessTest.RestartFencesOldEpoch`. Service replacement does not prove root-crash recovery or idempotent catalog mutations.

#### Phase 6a — native broker gate

- Reproduced unregistered free acquisition, dropped grant descriptors on both release and recovery, a stale lease expiring a later acquisition by the same owner, and a wrong-generation release. Root1 now serializes validation and transfer under its mutex. `authorizeRemoteResource` binds one live inbox to a generation-bearing key and broker-side state. Public remote IDs keep bit 63; inside `ResourceState` bit 62 tags a remote owner and bit 63 denotes contention. Serial allocation and local reconstruction exclude both bits. Use `owner()`, not a raw mask.
- `acquireOrQueue` reserves two descriptor slots before accepting a wait. Fewer slots returns `WouldBlock` without queueing (local imported Edict result: `would_block`). Ordinary sends cannot consume reservations. Immediate remote acquisition requires one slot. Only a new grant emits a token; `hasRemoteGrant`, release and renewal check it. Detach after reap cancels waits and recovers leases. A permanent wake failure after enqueue fences the endpoint; do not replay.
- `RemoteGrantCannotDisappear` covers zero/one/two slots, normal and expired handoff. `RemoteInboxSurvivesExecAndLocalPoll` now also verifies an exec'd helper consumes a full ring ending in `OwnerDied` and `OwnershipGranted`, returns the token, and exits; detach transfers ownership to the local waiter. This is a native helper, not the Edict service pump.
- Verification: `reflect_tests --gtest_filter='Root1*'` 45 passed; 11 focused cases passed 100 repetitions. `edict_tests --gtest_filter='Root1*.*:Hub*.*:StaticDeclarationImageTest.*:InternWorkerTest.*Execed*:EdictSessionCliTest.*'` 86 passed. Full `/usr/bin/ctest --test-dir build -j4 --timeout 150` 9/9 (TinyCC on, install off).
- Next: `HubProcessTest.DeadOwnerAndWaiterCleanup`. Add explicit root-declared logical grants, root monotonic deadlines (remote leases currently default to detach-only), child descriptor handling and authenticated token checks on the supervisor's broker. Keep resource state alive through detach. The local import broker is separate. No mutable mappings, resume or independent join implied.

#### Phase 5b — replacement while pinned

- `build/edict/edict --hub "$hub" demo/hub/replacement.edict` twice in one fresh private directory: same layer, different sealed inodes, two mappings before either release, `AAAA|BBBB` both times. Versions 1/3 then 4/6; final `publication_floor=6`, stopped, no live bindings or offers. Before the change the same script returned the same text but used two layers and had no floor.
- `publication:true,replace:true` opts one route into a lease for the hub epoch. Exact withdrawal retains the lease floor. Each pin counts against quota and survives producer detach. The catalog carries a global high-water mark across restarts because versions share the correlation sequence. Neither ephemeral payloads nor route-to-layer assignments are durable. Default one-shot grants remain separate. See `demo/hub/README.md`.
- Live probes with temporary demo variants (not CTest): stopped the reader after `next`, observed offer withdrawal after 5.06 s while the hub stayed running, then `stale_publication`, a successful `AAAA` slice and release of v1. Separately killed the producer while stopped with an 8 MiB writable shared staging map. Root reaped status 9, restarted incarnation 3, skipped the interrupted version and published version 4 on a fresh inode. The original reader released versions 1 and 4; only those manifests existed.
- Automated checks: 52 hub and 35 Root1 tests passed; 10 focused cases (replacement process, publication suite and catalog crash) passed 20 repetitions. Full `/usr/bin/ctest --test-dir build -j4 --timeout 150` passed 9/9 (local TinyCC on, install off). Writable-stage and one-shot timeouts still fail the group. Phase 6 starts with `RemoteGrantCannotDisappear`; independent attachment and mutable resource recovery are not implemented by this slice.

#### Phase 5a — historical baseline

- `build/edict/edict --hub "$(mktemp -d)" demo/hub/publication.edict`: producer and reader reported distinct PIDs, identical device/inode and 262144-byte extent. Reader closed the FD, sliced its retained read-only mapping, released it and completed with `262144:ABCDEFGH`. Both exited 0. A normal send route alone was denied. See `demo/hub/README.md`.
- Root1 leases each fresh logical layer to a local custodian. Remote high-bit participant IDs stay out of resource words. G106 validates typed v1 manifests; ring carries handle, generation and version, no inline bytes. Producer fills a sized memfd, Root1 seals writes and verifies metadata, recipient receives a read-only FD. Digest checks scan bytes without forwarding a payload through the root VM. The catalog lists only unclaimed offers. Manifests are historical, not durable payloads.
- Verification: 34 Root1 tests, 44 hub tests, 6 publication process/lifecycle cases repeated 20 times and full `/usr/bin/ctest --test-dir build -j4 --timeout 150` 9/9 (TinyCC on, install off). Native tests reject writable shared mappings, mismatched identities, stale/unauthorized acquisitions, duplicate manifest keys, invalid extents and out-of-bounds slices.
- Reproduced a fifth queued publish terminating the producer while four staging grants were outstanding. `PublicationBurstResumesAfterStagingGrant` now proves the child pauses inbox consumption, handles control frames, resumes the pending fifth message without another doorbell and honors STOP at capacity.
- Next proof: one stable layer, keep a v1 mapping readable while v2 becomes discoverable; reject stale acquisition and enforce version floors across retirement/restart. Current single-delivery pins survive producer detach but have no durable recovery. Distinguish this from native simulated detach/timeout tests; real mid-stage death, slow readers and service-level retry still need exercise.

### 2026-12-28

- Final verification: corrected inherited `SIGCHLD=SIG_IGN` auto-reaping after reproducing both child statuses as -1. The raw kernel now resets and checks signal dispositions before spawn. `Hub*.*` 29/29, all 10 process tests passed 20 repetitions, full TCC-on CTest 9/9. Demo again returned `ack:red:1|ack:blue:2` and both child statuses 0. Next functional slice: phase 5; remote participant IDs currently reserve the high bit and support inline messages only. Do not silently pass them through the local resource-owner mask or assume they qualify for G106 leases.

- Reproduced three supervision failures, then fixed them: failed stop actions now fail the run, stopping while a replacement is bootstrapping cancels that launch, and a full or disconnected stdout pipe cannot block the router. `Hub*.*` 28/28, `HubProcessTest.*` 9/9 for 20 repetitions. After reconfiguring with `-DAGENTC_ENABLE_TCC=ON -DAGENTC_TCC_ROOT=$HOME/tinycc -DAGENTC_INSTALL=OFF`, `/usr/bin/ctest --test-dir build --timeout 150 -j4` passed 9/9.

- `build/edict/edict --hub DIR demo/hub/root.edict` twice against one private directory: distinct child PIDs, four routed descriptors per run, `ack:red:1|ack:blue:2`, both children reaped with status 0. Catalog advanced to epoch 2, stopped with no live bindings. See `demo/hub/README.md` for entry and action contracts.
- The nine cases in `tests/root1_remote_inbox_tests.cpp` passed 20 repetitions, 64/64 reflect tests. `RemoteInboxSurvivesExecAndLocalPoll` holds a second inbox full while an exec'd reader completes both bursts. Directory and private-save tests validated lock/epoch and private snapshot boundaries. Process tests exercise two requests, startup error, denied route, oversize, script-only third service and mid-request replacement with fresh correlation. `HubTransportTest` rejects stale channels. Private workspace survives turns, not a process restart.
- Initial no-TCC CTest failed only in `TccRuntimeTest` (12 cases; `edict/tests/tcc_runtime_test.cpp:96-106` skips inside a helper, then runs assertions). Use the local TCC build for the full baseline. `/usr/bin/ctest` avoids the broken Python launcher earlier in PATH.

- Started with root-managed launch before independent attachment. Preserve local Root1 imports and one-shot intern behavior. Root owns membership and routes, each service consumes only its own doorbell. No arbitrary writable Listree sharing.
- Baseline before changes: Ninja `build/` configured with packaging and TCC off using cached dependencies in `build-pkg/_deps`; `reflect_tests --gtest_filter='Root1*'` passed 22/22 and focused `edict_tests --gtest_filter='Root1*.*:InternWorkerTest.*Execed*:EdictSessionCliTest.*:StaticDeclarationImageTest.*'` passed 33/33. No default install build claim (`cmake/agentc.pc.in` absent).
