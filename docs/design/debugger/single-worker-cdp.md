# Single-worker CDP debugger

Attach Chrome DevTools to one local worker to inspect a request, pause
execution or capture a profile. The Host owns the loopback listener.
The worker links the protocol core without a second network server.

[Attach in Docker](../../guides/run-application.md#debug-with-chrome-devtools-ghcriorowanellis-113workerlet) ·
[Build with CDP](../../guides/build-from-source.md#optional-single-worker-cdp-debugger) ·
[Engine hooks](../runtime/engine-foundation-upgrade.md)

## Start a session

Use a debugger build with one worker in local mode. The inspector grants
access to the worker's code and memory. Keep it on a trusted loopback
interface and disable it in production.

| Option | Purpose |
| --- | --- |
| `--inspect on` | Start the inspector and let the app run. |
| `--inspect-wait on` | Wait for the debugger before running the app. |
| `--inspect-brk on` | Pause at startup. Use a source bundle. |
| `--inspect-bindings on` or `--inspect-bindings id1,id2` | Expose selected Binding targets. The default is off. |
| `--inspect-brk-binding <id>` | Pause a specific Binding at startup. |
| `--inspector-ready-fd <fd>` | Notify the parent when the debugger is ready. |
| `--inspect-attach-timeout-ms <ms>` | Set an attach timeout. The default is zero. |

Replace `on` with a loopback address and port to choose the listener.
The Host accepts `127.0.0.1`, `[::1]` and `localhost`. Inspector readiness
and worker READY are separate. The Host suspends startup timing while it
waits for the debugger.

## Choose the input

Use a source bundle to set breakpoints by URL and inspect lexical variables.
The Host verifies the source name and compatibility identity before loading
trusted bytecode. Stripped bytecode lacks the source metadata required by
`--inspect-brk`.

| Debugging / Profiling Capability | `.js` / `esbuild` Source Bundle (`source`, default) | Trusted `.qjsb` Stripped Bytecode (`derive_attested_source_name` verified) |
| :--- | :--- | :--- |
| Expected source name & load API | `workerlet_worker_load_bundle_named` | Expected `file://<app_id>/<version>/bundle.qjsb`; only `kTrustedBytecode` calls `workerlet_worker_load_trusted_bytecode_named`; `bytecode` mode fails closed on compatibility mismatch |
| `scriptParsed`, `getScriptSource`, `--inspect-brk*`, `setBreakpointByUrl`, `debugger;` | **Full support** | **Unsupported** (no module `scriptParsed`; `.qjsb` with `--inspect-brk*` fails at startup) |
| Pause on exception, manual `Debugger.pause`, `evaluateOnCallFrame` | **Full support** (`scopeChain` includes `block`/`local`/`global`, block and lexical locals visible) | **Supported** (accurate 0-based line/col, `scriptId="0"`); `scopeChain` is `["local", "global"]`, pure expressions and preserved `local` parameters readable, stripped lexical bindings throw `ReferenceError` |
| `Runtime.evaluate`, `Console`, CPU `Profiler`, `HeapSnapshot` | **Full support** (snapshot `locations` is `[]`) | **Full support** (snapshot `locations` is `[]`) |

## Command handling

Validate the discovery request, Host, Origin and WebSocket handshake before
attaching. Reject malformed JSON with `-32700` and invalid requests with
`-32600`. Bound regular commands per target to 256 entries and 8 MiB.
Continue reading the frontend so resume and disconnect can make progress.
Worker-to-Host message reassembly stops at 32 MiB.

Each connection tracks debugger enablement, skip-all-pauses and outstanding
commands. A pause always enters the command queue. Issue a fast pause only
if the target is eligible when the command arrives. A delayed reply cannot
trigger a second pause. Reconnecting starts with fresh state.

<a id="73-fetchrpc-wire-v4-normative-inspector-frame-specification-and-fixed-test-vectors"></a>

## Inspector frames

Both endpoints must negotiate `kCapInspector` (bit 8). Inspector frames
use the standard [FetchRPC v4 header](../../reference/protocol/fetchrpc-v4.md).
The following table specifies little-endian payloads.

| `type` / Sub-opcode `op` | Dir | Valid Lifecycle Phase | `request_id` | Valid `flags` | Exact Little-Endian Payload Layout | Exact `payload_len` |
| :--- | :---: | :--- | :---: | :---: | :--- | :--- |
| **`kInspectorConfig = 29`** | H → W | **Once**: after `kHello`, before `kLoadBinding`/`kLoadBundle` | `0` | `0` | `u8 app_mode (1=Run,2=Brk,3=Wait)` + `u8 all_bindings (0\|1)` + `u16 filter_cnt (<=64)` + `u16 brk_len (<=128)` + `utf8 brk_id` + `filter_cnt × [u16 id_len(1..128) + utf8 id]` | `6 + brk_len + Σ(2 + id_len)` |
| **`kInspectorControl = 30`**<br>`op = 1` (`kClientConnected`) | H → W | After `kInspectorReady`, before `op = 5`/`kShutdown` | `target_id` | `0` | `u8 op (=1)` + `u32 conn_seq (> max_seen_seq)` | Fixed **`5`** bytes |
| **`kInspectorControl = 30`**<br>`op = 2` (`kClientDisconnected`) | H → W | After `kInspectorReady`, before `kShutdown` | `target_id` | `0` | `u8 op (=2)` + `u32 conn_seq (>0)` | Fixed **`5`** bytes |
| **`kInspectorControl = 30`**<br>`op = 3` (`kPauseInterrupt`) | H → W | After `kInspectorReady`, before `op = 5`/`kShutdown` | `target_id` | `0` | `u8 op (=3)` + `u32 conn_seq (>0)` | Fixed **`5`** bytes |
| **`kInspectorControl = 30`**<br>`op = 4` (`kTerminateInterrupt`) | H → W | After `kInspectorReady`, before `op = 5`/`kShutdown` | `target_id` | `0` | `u8 op (=4)` + `u32 conn_seq (>0)` | Fixed **`5`** bytes |
| **`kInspectorControl = 30`**<br>`op = 5` (`kShutdownPrepare`) | H → W | **At most once**: after `kInspectorConfig`, before `kShutdown` | `0` | `0` | `u8 op (=5)` | Fixed **`1`** byte |
| **`kInspectorControl = 30`**<br>`op = 10` (`kTargetRegistered`) | W → H | After `apply_sandbox()`, before `kInspectorReady` | `target_id` (`0..M`) | `0` | `u8 op (=10)` + `u8 kind (0=app,1=binding)` + `u16 name_len(1..128)` + `utf8 name` + `u16 uuid_len(=36)` + `ascii uuid_v4` | `6 + name_len + 36` (`43..170` bytes) |
| **`kInspectorControl = 30`**<br>`op = 11` (`kPauseStateChanged`) | W → H | After `kInspectorReady` | `target_id` | `0` | `u8 op (=11)` + `u8 state (0=Running,1=Waiting,2=Paused)` | Fixed **`2`** bytes |
| **`kInspectorControl = 30`**<br>`op = 12` (`kInspectorReady`) | W → H | **Once**: after initial registrations, before user module eval and `kReady` | `0` | `0` | `u8 op (=12)` + `u32 confirmed_capabilities` | Fixed **`5`** bytes |
| **`kInspectorControl = 30`**<br>`op = 13` (`kRequestTargetDisconnect`) | W → H | After `kInspectorReady` | `target_id` | `0` | `u8 op (=13)` + `u32 conn_seq (>0)` + `u16 ws_close_code (1000..4999)` + `u16 reason_len (0..123)` + `utf8 reason` | `9 + reason_len` (`9..132` bytes) |
| **`kInspectorControl = 30`**<br>`op = 14` (`kRuntimeConsumptionAck`) | W → H | After `kReady` | `0` | `0` | `u8 op (=14)` + `u64 cumulative_consumed_bytes` + `u64 cumulative_consumed_frames` | Fixed **`17`** bytes |
| **`kInspectorControl = 30`**<br>`op = 15` (`kRequestTerminated`) | W → H | After `kReady`, immediately before the terminated request's `kError` | `0` | `0` | `u8 op (=15)` + `u64 terminated_request_id (>0)` | Fixed **`9`** bytes |
| **`kInspectorMessage = 31`** | Both | After `kInspectorReady` | `target_id` | `1`(`Start`) / `2`(`End`) / `3`(`Start\|End`) / `0`(Mid) | **Every fragment carries generation header**: `u32 conn_seq (>0)` + `raw_utf8_slice` (UTF-8 code points may span fragments; validate complete UTF-8 upon same-generation `kFlagEnd`; silently drop stale generations) | **`5 <= payload_len <= 65536`** (zero-byte slices forbidden) |

### Fixed wire vectors

   - **Vector 1 (Host → Worker, `kInspectorMessage = 31`, single-frame `flags = 3`, `target_id = 0`, `conn_seq = 1`, JSON `{"id":1,"method":"Debugger.resume"}` 35 bytes, `payload_len = 39 = 0x27`, total 63 bytes)**:
     - 24B Header: `57 52 54 43  04 00  1f 00  03 00 00 00  00 00 00 00 00 00 00 00  27 00 00 00`
     - 39B Payload: `01 00 00 00` (`conn_seq=1`) + `7b 22 69 64 22 3a 31 2c 22 6d 65 74 68 6f 64 22 3a 22 44 65 62 75 67 67 65 72 2e 72 65 73 75 6d 65 22 7d`
   - **Vector 2 (Worker → Host, `kInspectorControl = 30`, `op = 14 kRuntimeConsumptionAck`, `flags = 0`, `request_id = 0`, `bytes = 1048576 = 0x100000`, `frames = 128 = 0x80`, `payload_len = 17 = 0x11`, total 41 bytes)**:
     - 24B Header: `57 52 54 43  04 00  1e 00  00 00 00 00  00 00 00 00 00 00 00 00  11 00 00 00`
     - 17B Payload: `0e` (`op=14`) + `00 00 10 00 00 00 00 00` (`bytes=1048576`) + `80 00 00 00 00 00 00 00` (`frames=128`)
   - **Vector 3 (Worker → Host, `kInspectorControl = 30`, `op = 13 kRequestTargetDisconnect`, `target_id = 2`, `conn_seq = 5`, `ws_close_code = 1013 = 0x03f5`, `reason = "inbox full"` 10 bytes, `payload_len = 19 = 0x13`, total 43 bytes)**:
     - 24B Header: `57 52 54 43  04 00  1e 00  00 00 00 00  02 00 00 00 00 00 00 00  13 00 00 00`
     - 19B Payload: `0d` (`op=13`) + `05 00 00 00` (`conn_seq=5`) + `f5 03` (`code=1013`) + `0a 00` (`len=10`) + `69 6e 62 6f 78 20 66 75 6c 6c`
   - **Vector 4 (Host → Worker, `kInspectorControl = 30`, `op = 5 kShutdownPrepare`, `flags = 0`, `request_id = 0`, `payload_len = 1 = 0x01`, total 25 bytes)**:
     - 24B Header: `57 52 54 43  04 00  1e 00  00 00 00 00  00 00 00 00 00 00 00 00  01 00 00 00`
     - 1B Payload: `05` (`op=5`)

<a id="744-pre-flush-shutdown-unblocking-consumption-acks-and-four-class-snapshot-accounting"></a>

## Shutdown and memory limits

1. Finish a partially written frame. Withdraw unsent requests before the
   next flush. If a request head started, complete it and send the cancel.
2. Send `kShutdownPrepare` before draining accepted terminal events. This
   lets the worker exit a debugger pause without a frontend resume.
3. Account for the 24-byte header and payload of each runtime frame.
   Cumulative consumption acknowledgements release the 8 MiB, 1,024-frame
   window. Deliver accepted terminals exactly once before shutdown.

The heap snapshot allocator accounts for fresh allocations, in-place
growth, relocated blocks and overlapping tables during rehash. A failed
resize keeps the old block live. Test both current bytes and peak bytes.

<a id="745746-cpu-profiler-clock-shifting-enqueued-subscriber-guard-pooled-token-reset-and-disjoint-call-id-spaces"></a>

## Request isolation

Adjust request deadlines for debugger pauses. Separate ordinary Binding
calls from inspector evaluations using distinct call ID ranges. Retiring
a request also retires subscribers that are already queued. Reset the
termination marker before a request token returns to service.

<a id="staged-implementation-roadmap-and-permanent-exit-criteria"></a>

## Regression tests

- [Shutdown order](../../../tests/test_inspector_preflush_shutdown.cc) exercises
  partial writes, a full window and a paused frontend.
- [Execution isolation](../../../tests/test_inspector_execution_isolation.cc)
  covers interruption and request ownership.
- [Snapshot accounting](../../../tests/test_quickjs_heap_snapshot_ledger.cc)
  checks allocation failures, resize cases and peaks.
- [CDP integration](../../../tests/test_inspector_cdp_e2e.mjs) checks sessions
  against a running Host.

The [original debugger design](https://github.com/rowanellis-113/workerlet/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/docs/design/debugger/single-worker-cdp.md) records the full stage-by-stage test matrix.
