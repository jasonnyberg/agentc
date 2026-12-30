# Root1 service baseline — 2026-12-30

The two-worker relay delivered **295.45 messages/s**; the eight-worker ring
reached **1,376.00 messages/s aggregate**. In a separate correlated exchange,
two workers completed **178.60 pairs/s** (357.20 messages/s). These are Edict
application turns with a native supervisor, not a limit on the mailbox itself.
The memory measurements below are a reason not to extrapolate to long runs.

## Conditions and timing

Working tree based on `e101bd1` with `AGENTC_HUB_TIMING=1`. Linux x86-64,
AMD Ryzen AI 9 HX 370, GCC 16.2.1, CMake Release `-O3 -DNDEBUG`, TinyCC on,
installation off. Three independent launches per case, run serially. No CPU
affinity or frequency controls. The [raw data](baseline-7a.json) includes the
kernel, individual trials and a separate longer run. See the [runner and metric
definitions](README.md#measuring-the-platform-linux) for reproduction.

Medians across three trials, including the median of each trial's nearest-rank
p50 and p99. The measured windows contain 2,000 messages, 2,000 RPC pairs or
100 publications per trial. Startup is process launch to last worker ready.

| Synthetic workload | Rate per second | Ready ms | p50 ms | p99 ms | Measurement interval |
|---|---:|---:|---:|---:|---|
| Two-worker relay | 295.45 messages | 48.83 | 3.323 | 5.407 | successive one-way sends |
| Eight-worker ring | 1,376.00 messages | 82.99 | 0.527 | 3.140 | aggregate inter-arrival, not latency |
| Echo RPC | 178.60 pairs | 51.02 | 5.538 | 7.948 | full request/reply cycle |
| 256 KiB mapped, one slice | 70.54 batches | 43.07 | 13.769 | 21.858 | request to next request |
| 256 KiB mapped, sixteen slices | 8.97 batches | 46.28 | 111.739 | 138.460 | request to next request |

Mapped payload rates were **17.64 MiB/s** and **2.24 MiB/s** respectively.
Each publication matched the producer's device, inode, size, layer and version,
with a release before the next request. One batch (262,144 bytes) was pinned at
a time. Median time from the mapping report to release rose from 6.19 ms to
98.35 ms with the extra reader work. Both cases included two supervisor catalog
checkpoints per batch. Inline cases recorded none in the timed window.

## Resources and limits

All 15 trials had zero net descriptor growth, no queue-full errors and no
unreleased publications on shutdown. Across 15.012 seconds of post-drain idle
samples the supervisor and workers accumulated zero scheduled runs and zero
recorded CPU time. Scheduled runs are a proxy, not a kernel wakeup count.

| Workload | Open FDs at end | Largest sampled inline queue | End RSS MiB | End PSS MiB | PSS growth MiB |
|---|---:|---:|---:|---:|---:|
| Relay | 43 | 1 | 211.83 | 106.58 | 86.15 |
| Ring | 133 | 3 | 459.98 | 129.86 | 86.40 |
| RPC | 43 | 1 | 257.71 | 155.80 | 135.52 |
| Mapped | 43 | 1 | 141.39 | 35.90 | 15.31 |
| Slow mapped | 43 | 1 | 256.55 | 157.76 | 137.52 |

RSS double-counts shared pages. PSS prorates them. Memory and FD snapshots are
asynchronous; growth is the median of paired end-minus-start differences. Queue
samples are taken just after inline enqueue, including requests for mapped data,
not the publication notification itself. The maximum is over all trials. These
are closed-loop workloads, not saturation tests. For the separate full-inbox
case see [whole-service backpressure](README.md#whole-service-backpressure-check).

## Open finding: memory retained across turns

One additional `--runs 1 --cases rpc --messages 6000 --timeout 120` run
completed at 143.66 pairs/s. Worker PSS rose from 19.94 MiB after warm-up to
213.29 MiB at midpoint and 406.66 MiB at completion (about 66 KiB/pair).
Supervisor PSS stayed between 7.04 and 7.09 MiB. These samples show no plateau.

To separate VM retention from transport, run:

```sh
cmake --build build-release --target hub_turn_memory
build-release/demo/hub_turn_memory
```

A single `HubProgram` replies to the same synthetic event 1,000 times, with no
broker, sockets, or publications. Each returned payload is checked. Live
`ListreeValue` slots went from 425 to 128,425, `ListreeItem` slots from 353 to
72,353, and blob usage from 2,051 to 576,051 bytes. Counts were unchanged after
the VM went out of scope. This reproduces retention independently of IPC; it
does not establish which ownership path accounts for every retained allocation.
Investigate temporary value ownership and blob lifetime before transport tuning.
Keep the workspace, compiled handlers and intentionally retained state intact.
