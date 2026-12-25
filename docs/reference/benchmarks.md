# workerlet benchmarks

The v0.7.0 candidate reached its first response in **8.10 ms** with a
precompiled 1M bundle. The same application took **61.94 ms** from source.
After warmup, **1,007 copies** of that app fit within 2 GiB of service PSS.
A separate test measured **726.89 MiB** while **256 different apps** served traffic.

- [Compare runtimes](#serving-and-memory) on five HTTP workloads.
- [Compare independent apps](#independent-application-density) under steady traffic.
- [Size a pool](#copies-of-one-application-in-2-gib) of identical workers by bundle size.
- [Compare workerlet builds](#what-changed-between-builds) with the same Hono bundle.
- [Check long-lived connections](#websocket-and-sse-stability) while traffic is still flowing.

## Current benchmark inputs

All seven stacks run the same Hono `5.0.5` throughput workload. The reference
binaries are workerd `v1.20261217.1`, Node.js `v26.15.1`, Bun `1.5.0` and
Deno `2.9.10`. The workerd binary reports `2026-12-17`. Its application
compatibility date stays at `2026-08-20`.

workerlet runs the Web API handler with `nodejs_compat` off. The Node.js rows
run separate Node processes. To test Node built-ins inside a workerlet worker,
use the [compatibility guide](../guides/use-nodejs-compat.md).

## Latest Accepted Record (`capsid-perf-lane-v4`)

The latest published benchmark point below was captured on the `v0.7.0`
candidate under the historical `schema: 4` (`capsid-perf-lane-v4`) contract;
new `v0.7.1+` formal lanes emit `schema: 5` (`workerlet-perf-lane-v5`).

| Field | Recorded value |
| --- | --- |
| Source | `2a1a5f8f4d64a0780a78b993ec8a6d4befb52f73`, untagged v0.7.0 candidate |
| Tree | `603211656538fbb65309a1155156e72648a440f5` |
| Session | `local-wsl-v070-v4-20261223T155630Z-2a1a5f8` |
| Machine | 2026-12-23 UTC, WSL2 Linux x86-64, i5-12400F, CPUs 0–3 of 12 |
| Build | Local Release with LTO, GCC 13.3.0, debugger and mimalloc off |
| Engine | txiki.js v26.11.0 and QuickJS-Turbo `v0.18.0-turbo.4` at `c5b166d0` |
| Isolation | Strict Linux sandbox, C ABI for startup and managed Host for serving and density |
| Evidence | 24 startup cases, 12 single-app pool counts and 35 serving results across 2,097 files |

The preflight recorded 0.03% busy time across the Linux guest over six
seconds. The four readings form one aggregate. Separate quiet windows and
exclusive use of the physical Windows machine remain unverified. The
[release record](release-status.md) tracks package qualification separately.

## Serving and memory

Each throughput figure is the median of five rounds. Each round starts
with five seconds of warmup followed by 15 seconds of measurement.
The client kept 64 requests in flight on 64 connections and checked
145,443,544 responses byte for byte during the measured rounds.
That count excludes 43,705,792 warmup responses.

| Stack | Execution | JSON 1 KiB | JSON 16 KiB | Stream 1 KiB | Dynamic API | Hono API | After trickle (MiB) | After load (MiB) | JSON 1 KiB QPS/MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **workerlet** | Strict Linux sandbox | 71,738.6 | 28,006.3 | 63,478.5 | 44,501.4 | 17,425.4 | 16.5 | 28.3 | 2,534.9 |
| workerd | V8 isolate | 36,359.8 | 24,086.8 | 24,802.4 | 25,045.3 | 20,576.4 | 62.9 | 500.6 | 72.6 |
| Deno | `--allow-net=127.0.0.1` | 137,570.9 | 42,973.4 | 81,629.5 | 53,820.0 | 33,970.0 | 42.2 | 130.7 | 1,052.6 |
| Node `--jitless` | V8 without JIT | 11,999.4 | 11,951.1 | 10,464.7 | 8,759.3 | 3,241.6 | 63.5 | 138.4 | 86.7 |
| Bun `--jitless` | JSC without JIT | 132,075.8 | 42,646.1 | 132,065.8 | 47,213.5 | 21,504.0 | 18.6 | 21.5 | 6,143.1 |
| Node.js | V8 with JIT | 109,940.0 | 40,119.8 | 90,901.9 | 53,616.6 | 21,570.0 | 65.3 | 183.6 | 598.8 |
| Bun | JSC with JIT | 137,830.1 | 47,139.1 | 143,602.4 | 102,067.7 | 67,409.0 | 19.3 | 39.4 | 3,498.2 |

<details>
<summary>Final-round latency in milliseconds (p50 / p95)</summary>

| Stack | JSON 1 KiB | JSON 16 KiB | Stream 1 KiB | Dynamic API | Hono API |
| --- | ---: | ---: | ---: | ---: | ---: |
| **workerlet** | 0.80 / 1.65 | 1.95 / 4.16 | 0.94 / 1.77 | 1.35 / 2.26 | 3.47 / 4.86 |
| workerd | 1.58 / 1.97 | 2.73 / 5.71 | 2.30 / 2.97 | 2.29 / 2.92 | 2.74 / 4.09 |
| Deno | 0.37 / 1.00 | 1.31 / 3.73 | 0.68 / 1.50 | 1.11 / 2.11 | 1.87 / 3.34 |
| Node `--jitless` | 5.37 / 8.00 | 5.19 / 9.59 | 6.01 / 8.65 | 7.13 / 9.70 | 18.93 / 20.27 |
| Bun `--jitless` | 0.36 / 1.21 | 1.29 / 3.68 | 0.36 / 1.23 | 1.26 / 2.74 | 3.06 / 5.32 |
| Node.js | 0.47 / 1.19 | 1.31 / 3.67 | 0.58 / 1.41 | 1.15 / 2.18 | 2.99 / 5.17 |
| Bun | 0.35 / 1.10 | 1.20 / 3.54 | 0.34 / 1.02 | 0.51 / 1.30 | 0.81 / 1.89 |

</details>

**Memory after traffic.** Proportional set size (PSS) divides the cost of
shared pages among the processes using them. We summed PSS across each
service tree in two separate runs.

- **After trickle** uses a fresh service that handled 10 requests/s for 15 seconds.
- **After load** uses another service that ran all five workloads at 64 connections.

After each run, the probe waits one second and samples until two readings
agree within 32 KiB. The final column divides 1 KiB JSON throughput by
the after-load reading. This ratio uses one settled value per stack across
all workloads. It cannot tell you peak memory during the JSON test.

The Node.js and Bun runs have no sandbox.
Deno restricts network access to loopback. These boundaries differ from
a strict workerlet worker or a workerd isolate.

**Dynamic API** parses the URL and headers, awaits a microtask, builds an
eight-item order and returns JSON with an FNV-1a checksum. **Hono API**
exercises routing, middleware, path parameters and JSON. workerlet led
workerd on the first four workloads. On Hono, workerd led by 3,151 requests/s.

## Cold start and density

The **10K**, **100K** and **1M** fixtures contain 10,432, 100,488 and
1,000,632 bytes of workerlet source. The other runtimes use slightly different
entry points. Each size shows **time to the first validated response (ms) /
PSS after 50 more requests (MiB)**. The final column gives the median
warm request time for each size.

| Startup | 10K | 100K | 1M | Warm ms (10K / 100K / 1M) |
| --- | ---: | ---: | ---: | ---: |
| workerlet source | 4.99 / 7.2 | 8.70 / 7.3 | 61.94 / 7.4 | 0.042 / 0.039 / 0.042 |
| workerlet bytecode | 4.26 / 7.0 | 4.52 / 7.3 | 8.10 / 8.7 | 0.041 / 0.041 / 0.040 |
| workerd | 24.04 / 62.7 | 28.30 / 64.4 | 43.55 / 77.3 | 0.185 / 0.214 / 0.194 |
| Deno | 35.97 / 38.5 | 41.03 / 39.1 | 108.21 / 46.0 | 0.147 / 0.131 / 0.127 |
| Node `--jitless` | 79.28 / 60.6 | 78.45 / 61.1 | 106.47 / 75.8 | 0.206 / 0.182 / 0.187 |
| Bun `--jitless` | 9.20 / 16.0 | 14.56 / 16.9 | 56.10 / 27.0 | 0.120 / 0.122 / 0.122 |
| Node.js | 48.52 / 63.5 | 52.98 / 64.0 | 69.35 / 79.3 | 0.214 / 0.188 / 0.189 |
| Bun | 9.01 / 17.5 | 14.29 / 18.4 | 51.11 / 28.7 | 0.124 / 0.119 / 0.119 |

The probe discards the first launch for each configuration. It measures
five launches. Timing stops at the first validated response. The probe then
sends 50 warm requests and measures settled PSS. workerlet uses the C ABI
and excludes the calling process. Other runtimes use loopback HTTP.
The transports contribute to the timings. Bytecode compilation happens
before the timer starts.

### Independent application density

At 256 active apps, workerlet used **726.89 MiB** of service memory and
workerd used **1,467.05 MiB**. Both served the same bundles through one
HTTP listener per runtime. Each set contained equal numbers of Hono,
itty-router, orders and pricing apps. Within each family the apps share
a template, with distinct fee rules and private module state.

<a href="https://rowanellis-113.github.io/workerlet/#economics">
  <picture>
    <source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="assets/readme-density-mobile-dark.svg" />
    <source media="(max-width: 640px)" srcset="assets/readme-density-mobile-light.svg" />
    <source media="(prefers-color-scheme: dark)" srcset="assets/readme-density-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="assets/readme-density-light.svg" />
    <img alt="Measured service memory at 32, 128 and 256 independent applications. Dashed lines project the app count at 2 GiB." src="assets/readme-density-light.svg" width="100%" />
  </picture>
</a>

**What we measured.** Each app handled 100 warmup requests, then one
request per second for 60 seconds. We sampled PSS every second across
the service process tree, including routing. workerlet ran one strict worker
process per app. workerd ran one service per app and a JavaScript gateway
in a shared process.

We alternated launch order and took the median of each run’s median PSS.
Each runtime ran four times at 32 apps and twice each at 128 and 256.
The [interactive chart](https://rowanellis-113.github.io/workerlet/#economics)
also shows the first request, the end of warmup and the highest sample
during traffic.

**What we estimated.** The dashed lines extend a linear fit through the
three medians, weighting each app count equally. The intersection with
2 GiB gives **732 apps for workerlet** and **363 for workerd** if memory
keeps growing at the same rate. Fitting only the 128- and 256-app points
gives 733 and 362 respectively.

We stopped at 256 apps without imposing a 2 GiB limit. Bursts, larger working
sets and brief peaks between samples can all reduce capacity.

This separate WSL2 run on December 24 used the same binaries as the
December 23 v0.7.0 density lane. The service used CPUs 0–3 and the
client and sampler used CPUs 4–7.
The [16 trial summaries](../data/app-density-v070.json) sit outside the
release archives. [Run the benchmark](../../bench/app-density.md) to
collect the raw observations and replay the calculation.

### Copies of one application in 2 GiB

Each cell gives **copy count / total PSS in MiB**. workerlet runs the same
source bundle in separate worker processes. The workerd cells share a
process. A cold copy completes one request and a warm copy completes 100.

| Pool | Phase | 10K | 100K | 1M |
| --- | --- | ---: | ---: | ---: |
| **workerlet** workers | cold | 1,137 / 2,047.7 | 1,123 / 2,045.9 | 1,031 / 2,047.5 |
| **workerlet** workers | warm | 1,106 / 2,045.1 | 1,094 / 2,045.6 | 1,007 / 2,046.0 |
| workerd cells | cold | 859 / 2,047.0 | 743 / 2,047.9 | 340 / 2,043.0 |
| workerd cells | warm | 563 / 2,047.0 | 505 / 2,046.4 | 267 / 2,041.9 |

The probe stops traffic and requires two identical service PSS readings.
All 12 searches reached the memory boundary before the copy cap.
The counts describe verified pools within a PSS budget. They do not
establish a maximum under an enforced cgroup limit.

## What changed between builds

Read each row from v0.6.1 (`9649f8e1`, December 15) to v0.7.0
(`2a1a5f8f`, December 23). The earlier and later records used the same
machine on different days. The same 1M source bundle fit 285 warm copies
in 2 GiB on the earlier build and 1,007 on the later one (**3.53×**).
The 1M startup time fell 45.2% for bytecode and 7.7% for source.

| Bundle | Source ms | Bytecode ms | Warm copies in 2 GiB |
| --- | ---: | ---: | ---: |
| 10K | 8.41 → 4.99 (−40.7%) | 7.93 → 4.26 (−46.3%) | 779 → 1,106 (+42.0%) |
| 100K | 12.69 → 8.70 (−31.4%) | 8.55 → 4.52 (−47.1%) | 680 → 1,094 (+60.9%) |
| 1M | 67.10 → 61.94 (−7.7%) | 14.77 → 8.10 (−45.2%) | 285 → 1,007 (+253.3%) |

### Throughput with a fixed bundle

**Recorded QPS** compares the two dated sessions. Hono changed from
4.13.23 to 5.0.5, and 29 of 35 results across all stacks fell.
**Same-session QPS** compares just the two workerlet builds with the same
load generator, Hono 5.0.5 bundle, CPU set and concurrency. The p95 latency
comes from the fifth round. Each QPS figure is a five-round median.

| Workload | Recorded QPS | Change | Same-session QPS | Change | Same-session p95 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| JSON 1 KiB | 79,937.7 → 71,738.6 | −10.3% | 70,494.4 → 70,078.2 | −0.6% | 1.72 → 1.65 |
| JSON 16 KiB | 30,875.1 → 28,006.3 | −9.3% | 25,241.3 → 28,371.9 | +12.4% | 4.81 → 4.65 |
| Stream 1 KiB | 68,977.2 → 63,478.5 | −8.0% | 61,298.3 → 62,142.7 | +1.4% | 1.74 → 1.72 |
| Dynamic API | 47,621.5 → 44,501.4 | −6.6% | 44,194.4 → 43,160.6 | −2.3% | 2.23 → 2.31 |
| Hono API | 19,552.1 → 17,425.4 | −10.9% | 17,191.4 → 16,856.6 | −1.9% | 5.61 → 5.04 |

The same-session check validated 32,904,904 responses across 50 rounds.
PSS after load rose from 26.9 to 28.0 MiB. After light traffic it rose
from 16.3 to 16.5 MiB. The older build ran first. This single run order limits what
we can attribute to the runtime. The [individual rounds](../data/performance-review-v070.json)
remain separate from the seven-stack results.

## WebSocket and SSE stability

The [stability record](../data/stability-v070.json) covers the Linux managed
Host and the same build. The SSE run sampled the same worker every 600 events
and held the response open for five seconds after the final event. The test
used `workerlet/app-v3` with a 2,700-second request timeout.

| Test | While open | After completion |
| --- | --- | --- |
| 18,000 SSE events in 30 minutes | Minutes 1 to 30, worker PSS 7,908 → 7,340 KiB and Host PSS 8,819 → 7,151 KiB | Digest matched. Worker settled at 7,628 KiB and Host at 7,263 KiB. |
| 80,000 WebSocket frames | Worker and Host PSS both changed by 0 KiB from frame 40,000 to 80,000 | Host descriptors returned to 17. |
| 32 simultaneous WebSockets | 16,000 frames, worker PSS 8,574 KiB with all sockets open | Host descriptors 17 → 49 → 17. Worker stayed at 10. |
| 150 clean closes and 50 resets | Repeated connection churn | Net descriptor change was zero in both processes. |
| Paused TCP reader | The sender paused at 1,775 of 4,000 messages of 4 KiB each | All messages arrived after the reader resumed. |
| Five Web Streams pipelines | 25 runs of 80,000 chunks. Maximum measured JS heap growth from 20k to 80k was 0 bytes. | The deliberate retention control detected 32,460,000 bytes. |

The local and managed SSE tests each delivered all 80,000 chunks on
one worker. Across the five Web Streams pipelines, the settled heap
remained 5,320 to 24,981 bytes above the initial reading. The table
reports growth while the streams were open.

The first WebSocket echo run measured **19,417.5 frames/s**. Five additional
runs ranged from **25,316.5 to 38,835.0**, with a median of **38,647.3**
versus **38,461.5** for the earlier build (+0.5%). The Node.js 24.14.0
driver includes setup, close and a 300 ms wait. The first run supplies
the memory timeline. The repeat median describes throughput.

## Evidence and replay

- The [session review](../data/performance-review-v070.json) records build
  settings, response counts, checksums and the fixed-bundle comparison.
  The [source manifest](../data/performance-source-manifest-v070.json)
  identifies the 2,130 measured source entries.
- The [archive index](../../perf-site/archive-index.json) lists the three
  bundles for each verified record. [Replay them locally](../../perf-site/README.md#restore-and-independently-check-an-existing-point)
  to check the results without rerunning workloads.
- The [independent app trials](../data/app-density-v070.json) have their own
  [replay command](../../bench/app-density.md#run-and-replay). The three
  archives exclude these trials.
- Choose an earlier record in the [interactive charts](https://rowanellis-113.github.io/workerlet/)
  to see its original measurements and inputs. Independent app and stability
  charts retain their own version labels.

## Reproducing Benchmarks Locally

For a quick comparison on Linux, run the CLI from the repository root.
The first command uses a local installation or downloads the latest release
into `bench/.cache/`. The second adds the pinned runtimes, cold start and
single-application pools. To measure different apps under traffic, run
[the independent app benchmark](../../bench/app-density.md#run-and-replay) separately.

```sh
python3 bench/bench.py
python3 bench/bench.py --bootstrap-all --lanes all
```

The quick density profile uses the 10K fixture, 512 MiB of service PSS
and 20 requests per warm copy. For all three sizes, 2 GiB and 100 requests
per warm copy, use `--full`. To test the current checkout, select its build directory.

```sh
python3 bench/bench.py --build-dir ./build-release --lanes all --full
```

The benchmark container includes the reference runtimes. It requires a
privileged Linux container with a private cgroup namespace. Use a dedicated
benchmark machine. The ordinary application image has different requirements.

```sh
docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/workerlet-bench:latest

docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/workerlet-bench:latest --lanes all --full
```

Check the versions in the output. A local run, even with `--full`, produces
an observation. A [publishable record](../../bench/SPEC.md) requires all
three tests from one session and replay of the archived evidence. Use
`python3 bench/bench.py --help` for runtime selection and cache options.

## Historical source

Read the dated checkpoints and their recorded measurements in the
[English journal](../history/archives/2026-11-17/performance-benchmarks.md.txt). They are not current release instructions.
