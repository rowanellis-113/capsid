# Capsid v0.4.3 execution plan

**R6 passed the Request body transfer review on Linux x64 and Windows x64.** [Section 12](#12-r6-sign-off-review) records the closed REQ-19 finding, the Linux WPT result and outstanding release evidence. The baseline is the released `v0.4.2` tag (`128e385c8602c4dd276f0cead1acec8fe7ac569e`) and its published binaries. The patch retains `capsid/app-v2`, `capsid/host-v2`, C ABI v8 and FetchRPC v4. It covers public Fetch object and body semantics, Host diagnostics and memory retained by long-running response pipelines. The published WebSocket and handler contracts apply on both HTTP dispatch paths.

## 1. Establish the baseline

Record the commit, build type, OS, archive checksum, Host and Worker digests, command line, inputs and observable output. Use the same cases on the candidate. Tag each result as a released behavior, candidate measurement or external report.

- The v0.4.2 Windows x64 and Linux musl x64 probes showed URL mutation under `no-store` and `no-cache`, accepted an invalid cache/mode combination, lost Request fields on readback, and accepted an empty string body for GET. Both Host executables treated `--help` and `--version` as options missing a value. Start with these small ordinary-use cases.
- Preserve the previous dictionary conversion, Headers snapshot, Response.json ordering and live Headers iterator controls. Use the pinned WPT profile and applicable Web standards for expected results. Keep workerd captures as separately labeled interoperability evidence. [v0.4.2 verification runbook](../v0.4.2/implement-platform-and-web-api-fixes.md) · [Web conformance profile](../../reference/web-conformance.md)
- Start the stream measurement in section 5 on v0.4.2 while the Request fixes are developed. Establish an in-flight baseline before deciding whether Capsid needs a stream implementation change.

## 2. Qualify public API behavior

Start with the confirmed loss of unread bodies and inconsistent Response status. For each defect, run the same small program on the tagged release and the candidate. Follow with the neighboring success case. Use the connection and API-family tables below to check related behavior.

| Change | Acceptance through public entry points |
| --- | --- |
| Preserve the request URL for every cache mode. Remove the timestamp query rewrite. Enforce the Fetch rule that `only-if-cached` requires `same-origin`. | Preserve both `?sku=7` and an existing `?_=client-value` byte-for-byte on the already serialized URL. Compare construction, copy, clone and the target observed by a loopback HTTP origin for `no-cache` and `no-store`. An incompatible mode throws at construction and rejects at fetch with zero origin hits. Include valid same-origin construction as a positive control. |
| Carry the converted cache, keepalive, referrer policy and integrity metadata in the authoritative request state. Expose the standard `duplex` getter. | Read defaults (`default`, `false`, empty policy, empty integrity, `half`) and explicit values immediately, after `clone()` and after `new Request(existing)`. Exercise both native fast construction and JS dictionary conversion. Check an outgoing request in each runtime. Review the Binding proxy's documented metadata projection separately and record any intentional boundary. |
| Distinguish absent or null body from present zero-length body. | For GET and HEAD, omission and `null` succeed. An empty string, a zero-byte typed array and a nonempty string all throw `TypeError`. POST with an empty string succeeds with a present, zero-length body. Exercise both constructor paths and `fetch()`; rejected cases never reach the test origin. |

Follow `js/fetch.js` and `src/fetch_http_objects.cc` from dictionary conversion through native population, copying and outbound transport. Reuse the existing native slots where possible. Test metadata readback separately from transport effects. In particular, observe the origin before claiming a cache hit or an integrity policy. A network request on an `only-if-cached` miss or a successful response to a mismatched integrity digest needs its own disposition before advertising those capabilities. [Fetch Request](https://fetch.spec.whatwg.org/#request-class) · [Fetch HTTP network or cache fetch](https://fetch.spec.whatwg.org/#http-network-or-cache-fetch)

### Request sign-off matrix

The v0.4.2 targeted review verified dictionary conversion order, Headers snapshots and Response.json semantics. The pinned profile selects one file under `fetch/api/request/`, `request-init-002.any.js`. Other first-party tests cover additional cases. Record evidence by behavior and entry point so a passing file count cannot close an untested row. [Pinned manifest](../../../tests/wpt/manifest.json) · [First-party platform checks](../../../tests/fixtures/p1-platform-contract.js)

| Rule | Observed on v0.4.2 | Required candidate assertion and control |
| --- | --- | --- |
| REQ-01 · Method token | The constructor accepts `"two words"`. | An invalid token throws `TypeError`. Lowercase `post` normalizes to `POST`. |
| REQ-02 · Method and mode | A PUT request succeeds with `mode: "no-cors"`. | Construction throws `TypeError` and outbound fetch rejects before contacting the origin. A no-cors POST succeeds. |
| REQ-03 · Present empty body | GET accepts an empty string as its body. | GET and HEAD reject a present zero-length body. Both accept an absent or null body. Include the POST and origin controls above. |
| REQ-04 · Signal identity | A request and its clone expose the supplied signal by identity. Abort propagation alone passes. | The source request and its clone each expose a distinct dependent signal, stable across repeated reads. Both receive the original abort reason and a single event when the controller aborts. Also exercise already-aborted input. |
| REQ-05 · Failed transfer | Overriding an unread POST to GET throws but consumes the source body. | After the exception the source reports `bodyUsed === false` and yields `alpha`. Successful construction from the same initial state transfers the body. A normal clone leaves two readable branches. |

For each in-scope Request constructor, getter, body operation and copy rule, map the applicable Fetch step to a named assertion or a documented Capsid product boundary. Cover plain initialization and an equivalent dictionary with an accessor that forces conversion. Check the consumed, unread, locked and failed-construction states separately. For transport-facing behavior also run `fetch(url, init)` and `fetch(request)` against a controlled origin; record method, URL, body and call count. Keep incoming Host Requests and the documented Binding transfer projection as separate entry points.

For each repaired behavior preserve a released failing observation and the passing candidate trace, including source state after exceptions. Keep a passing neighbor for each rejection. A required row missing evidence stays open. The release summary should name the rows and platforms that passed and identify explicit deviations with their application impact. [Request constructor and clone algorithms](https://fetch.spec.whatwg.org/#request-class)

### Headers, Response and Body sign-off matrix

The v0.4.2 Windows x64 and Linux musl x64 releases produced identical results for these cases in User JS with zero Bindings and with one Binding installed. Exercise these rows on the candidate. Test transferred HTTP objects separately on both sides of the Binding boundary.

| Rule | Observed on v0.4.2 | Required candidate assertion and control |
| --- | --- | --- |
| HDR-01 · Request header guard | Setting `x-note` on a no-cors Request leaves it present. | Check the guard at construction and on mutation. The custom header stays absent and a safelisted header survives. Inspect the request at the origin. Preserve ordinary Headers validation, Set-Cookie and live iteration controls. |
| RES-01 · Redirect serialization | Location retains `https://EXAMPLE.test:443/a/../b`. | Location is `https://example.test/b` on the object and on the wire. |
| RES-02 · Invalid redirect URL | `Response.redirect("https://[")` succeeds. | An invalid URL throws `TypeError`. Cover a valid URL with default and explicit redirect status, invalid status, and URL/status error precedence. |
| RES-03 · Redirect header guard | A caller can overwrite the returned Location. | Mutation throws `TypeError` and the original Location survives. Check the clone as well. |
| RES-04 · Error header guard | `Response.error().headers` accepts a new header. | Mutation throws `TypeError` and leaves the header absent, including on the clone. Ordinary constructed Response headers remain mutable. |
| RES-05 · Read-only status | `Reflect.set(response, "status", 404)` succeeds on a 200 response and leaves `ok === true`. | The assignment returns false, status stays 200 and `ok` stays true. Check an independently constructed 404 response and the status actually delivered on the wire. |
| BODY-01 · Empty versus absent | Consuming `new Response("")` leaves `bodyUsed` false and a second read succeeds. | The first read returns the empty payload and marks the body used. The next read rejects with `TypeError`. A null body permits repeated empty reads. |
| BODY-02 · Rejected read under lock | With a reader holding an unread body, `response.text()` rejects but marks the body used. | The rejection preserves `bodyUsed === false`. Release the lock and recover the original bytes exactly once. Exercise both fixed and streaming bodies. |
| BODY-03 · Disturbed body after unlock | After reading a chunk and releasing the reader, `clone()` succeeds. | Both a partly read stream and a stream drained to EOF remain disturbed after unlock. Cloning throws `TypeError` in both cases. An untouched, unlocked body still clones and both branches yield the original bytes. |

The tagged zero-Binding regression explicitly expects a clone of an exhausted, unlocked Response to return an empty body. When implementing BODY-03, replace that expectation and retain its frozen/unfrozen and locked controls. Run the corrected assertion on the released behavior and the candidate. [v0.4.2 assertion](https://github.com/rowanellis-113/capsid/blob/v0.4.2/tests/test_worker_zero_binding.cc#L2415-L2428) · [Fetch clone algorithm](https://fetch.spec.whatwg.org/#dom-response-clone)

Use Fetch for the expected Response, Body and guarded Headers behavior. A server runtime used for comparison can also differ on a guard. Preserve the public `URLSearchParams` controls for duplicate pairs, value-sensitive deletion and membership, stable sort, encoding, size and live linkage to the parent URL. [Fetch Headers](https://fetch.spec.whatwg.org/#headers-class) · [Fetch Body](https://fetch.spec.whatwg.org/#body-mixin) · [Fetch Response](https://fetch.spec.whatwg.org/#response-class) · [URLSearchParams](https://url.spec.whatwg.org/#interface-urlsearchparams)

### Real connections and execution contexts

| Surface | Rechecked on v0.4.2 | Required additional release evidence |
| --- | --- | --- |
| Inbound and outbound WebSocket | Real loopback peers exercised Upgrade, subprotocol selection, inbound text and binary echo, outbound text echo and normal close code/reason. The fixture returned its specified 426 for an ordinary HTTP request. | Keep the existing interop cases for fragments, invalid text and early close. Exercise send under backpressure, disconnect while sending, resource release and a subsequent independent request. Use the published `WebSocketPair` contract for server-only extensions. [WebSocket guide](../../guides/use-websockets.md) |
| SSE producer | A real HTTP client read the first event and its blank-line terminator, acknowledged it on a second connection, then received the second multiline event and EOF. | Apply section 5 to sustained load, paused readers, client disconnect and post-cleanup memory. Distinguish serving an event stream from exposing a global `EventSource` client. [SSE event stream interpretation](https://html.spec.whatwg.org/multipage/server-sent-events.html#event-stream-interpretation) |
| Handler and Binding contexts | The app-v2 default fetch handler received one argument for GET and body-bearing POST and retained its default-export receiver. Both `env` and `ctx` were undefined. The Binding factory received a frozen null-prototype object with `config`, `secrets`, `log` and `onShutdown`. | Cover named and default exports, zero and enabled Bindings, request-owned cancellation and cleanup on shutdown. Mark Module Worker `env`, `ctx.waitUntil()` and global `EventSource` with their planned version in the support table. An application using an unavailable API must not be counted as a passing feature test. [Module Worker design](../../design/runtime/module-worker-runtime.md) · [Binding factory contract](../../guides/use-binding-rpc-v2.md) |

### Additional API families to verify

These are verification tasks. An existing first-party test can close a row when it exercises the listed public behavior on the candidate and its output identifies the case. Add a regression when an assertion is missing or a defect is reproduced.

| Surface | Operation and expected outcome | Failure or cleanup to observe |
| --- | --- | --- |
| Readable, writable and transform streams | Send numbered chunks through an identity transform to a slow sink. Pause and resume the sink, then compare the byte count, order and digest at EOF. | Abort an active default `pipeTo` with a known reason. Observe source cancellation, destination abort, settlement and release of both locks. Exercise the documented prevention flags separately. Section 5 covers in-flight retention. |
| AbortController and AbortSignal | Use one signal for two outstanding operations. Abort once with an explicit reason. Both subscribers see that reason; a second abort preserves it and emits zero additional abort events. | Start a fetch with a pre-aborted signal and verify zero requests at the loopback origin. Cancel one of two independently controlled requests while the other is receiving its body and check that the other request finishes. |
| Blob, File and FormData | Build a multipart body containing duplicate names, an empty field and a named file. Parse it through the receiver and check field order, filename, media type and exact bytes. Also check URL-encoded spaces and literal plus signs. | Mutate the original byte array after creating the Blob and verify snapshot isolation. Feed a multipart body with no boundary to `formData()`; check the exception and `bodyUsed`, then run a valid parse on a fresh body. |
| MessageChannel and MessagePort | Queue two numbered messages using an `addEventListener` receiver. Observe silence before `start()`, then FIFO delivery. Mutate the original object after sending and verify the receiver sees the captured value. | A duplicate entry in a transfer list raises `DataCloneError`; the buffer retains its bytes and a later valid transfer succeeds. Check the queued delivery boundary with a separate task. |
| Binding RPC and request ownership | Run two calls from one request and a control call from a sibling request. Transfer a readable body in each supported direction and verify exact bytes at the receiving end. | Cancel one call while pending, then allow its result to arrive. Check single settlement, return of stream/handle capacity, successful sibling calls and a healthy next request on the same worker. Record direct Binding-realm assertions separately from User JS executed with a Binding installed. |
| Public `capsid:*` modules | Choose a documented operation and exercise it with its required module and operation grants. Check that the published permission query agrees with the outcome where applicable. | Omit the operation grant while leaving the module authorized. Check the documented denial before any observable operation, then verify that a separately authorized operation still succeeds. |

Complete the inventory against the existing [Web conformance matrix](../../reference/web-conformance.md) and [module permission reference](../../reference/security/module-permissions.md), including supported URL, encoding, compression, timers, Web Crypto and WebAssembly subsets. Record a named gate, supported scope and last verified build for each family. Carry documented exclusions and outstanding evidence into the release summary. [Binding RPC lifetime and cancellation](../../guides/use-binding-rpc-v2.md)

### Measure the gap between the standard, the design and the release

The published profile selected 84 WPT files. Its qualification record sets `standardsConformanceClaimed` to `false`. In the pinned Request, Response and Headers directories, the profile selected 1/22, 2/25 and 2/12 standalone `.any.js` entries respectively, excluding support and resource directories. Together these account for **5/59 files**. Some of the remaining files require a browser or an origin fixture. First-party tests may already cover individual subtests. [Tagged qualification record](https://github.com/rowanellis-113/capsid/blob/v0.4.2/docs/data/current-status.json) · [Tagged WPT manifest](https://github.com/rowanellis-113/capsid/blob/v0.4.2/tests/wpt/manifest.json)

#### Released behavior on Windows x64 and Linux musl x64

Count each named public scenario once. The 12 Request scenarios exercised plain and accessor init dictionaries. The other 33 ran in application JS with zero Bindings and with one Binding installed. The paired observations agreed on both operating systems. Execution inside a Binding VM requires separate evidence.

| Surface | Sampled | Matched | Differed | Rules to follow up |
| --- | ---: | ---: | ---: | --- |
| Request | 12 | 7 | 5 | REQ-01 through REQ-05 |
| Headers | 9 | 8 | 1 | HDR-01 |
| Response | 11 | 6 | 5 | RES-01 through RES-05 |
| Body | 8 | 5 | 3 | BODY-01 through BODY-03 |
| URLSearchParams | 5 | 5 | 0 | Keep the five passing controls. |
| **Total** | **45** | **31** | **14** | Risk-selected scenarios. Whole-runtime alignment remains unmeasured. |

#### Independent WPT replay on the Windows release

The release adapter ran one selected control and six additional files in fresh Workers. The executable bytes matched the Windows x64 release zip with SHA-256 `e6abd784e4ab3ba95d2cffaaac47adc5d94cbb5de4072a372f01b5f75c303e3c`. All files came from WPT commit `1985b47aa8972a970f005957f2bfa036da1787c6`. [Pinned upstream test tree](https://github.com/web-platform-tests/wpt/tree/1985b47aa8972a970f005957f2bfa036da1787c6)

| Pinned file | Passed | Differed | Harness blocked | Follow-up |
| --- | ---: | ---: | ---: | --- |
| `fetch/api/headers/headers-errors.any.js` | 18 | 0 | 0 | Selected positive control. |
| `fetch/api/response/response-static-error.any.js` | 1 | 1 | 0 | Error response header mutation maps to RES-04. |
| `fetch/api/response/response-static-redirect.any.js` | 10 | 1 | 0 | Invalid redirect URL maps to RES-02. |
| `fetch/api/response/response-consume-empty.any.js` | 10 | 4 | 0 | Two subtests check BODY-01. Review the empty multipart parse and empty FormData serialization expectations separately against the applicable algorithms. |
| `fetch/api/request/request-constructor-init-body-override.any.js` | 1 | 1 | 0 | Passing an existing Request as the init dictionary raises a duplex error. Check the public duplex getter and body extraction separately from transferring a source Request. |
| `streams/readable-streams/count-queuing-strategy-integration.any.js` | 1 | 0 | 3 | The adapter lacks `assert_object_equals` for the high-water-mark 0, 1 and 4 assertions. |
| `url/urlsearchparams-append.any.js` | 4 | 0 | 0 | Additional passing control. |
| **Release adapter, 55 subtests** | **45** | **7** | **3** | Link overlapping WPT and probe failures to the same rule. |

A diagnostic rerun supplied the pinned WPT object comparator and equality function, checked that equal objects passed and unequal objects failed, and passed all four Streams subtests. Preserve the original three blocked results in the baseline. Before adding the file to CI, run it on the candidate through the maintained adapter with the same comparator controls.

#### Candidate scorecard and release gates

Use the [standing public API qualification process](../../reference/web-conformance.md#qualifying-public-api-changes) and its executable rule inventory for REQ-01 through BODY-03. Attach the per-platform JSON reports to the v0.4.3 review alongside the WPT, real-connection and memory evidence below.

Maintain one row per observable rule, including its standard clause and revision, Capsid's specified result, a public input or state transition, the actual baseline and candidate results, and the exact test and assertion. Record independent axes such as native/slow path, User/Binding runtime and OS on the same row. Give Capsid-specific contracts, including the handler call signature, their own inventory. Put exclusions outside the standards denominator with a rationale and a review date.

| Measure | Counting rule |
| --- | --- |
| Verified standards alignment | Of all inventoried applicable rules, count those with passing evidence of the standard result on the required paths. Split the rest into approved and verified deviations, observed discrepancies awaiting resolution, and unverified rules. Publish all four counts and the inventory revision. |
| Design fidelity | Of documented in-scope design rules, count those with passing evidence of the designed result. A test that enforces a deliberate deviation can pass here and still count as a deviation in the standards inventory. |
| Regression protection | Of the distinct confirmed discrepancies accepted for repair in this release, count those with a permanent assertion that fails on v0.4.2 for the expected reason and passes on the candidate. Target 100% for that repair set. |

Before tagging, publish the following alongside the per-family scorecard. Show a numerator and denominator for each measure. Mark an empty denominator as inapplicable.

1. **14/14 probe discrepancies assigned.** Give each rule above an owner and a disposition. For an accepted repair, attach the permanent assertion and both release and candidate outputs. For an approved deviation or deferral, record the decision, user impact and outstanding evidence.
2. **7/7 WPT differences reviewed.** Record the upstream subtest name, its normative expectation and the corresponding rule or new finding. A failed upstream expectation that still needs interpretation stays open. Keep the three harness-blocked subtests in their own column.
3. **54/54 additional Fetch files classified.** Compare the pinned `fetch/api/{request,response,headers}` tree with the tagged manifest. For each unselected file, record the runnable subtests, equivalent first-party assertions, missing harness or environment support, or a reasoned scope exclusion. For a partly covered file, list the uncovered subtests. Publish the number actually exercised.

For high-impact transitions include what happened after the call. A rejected constructor must preserve the original readable body when the specification puts failure before transfer. For a stream under backpressure, check retained memory while it is still open and separately after disconnect. Record seeded sequence failures using the smallest replay and the distinguishing assertion. Report unmeasured behavior explicitly.

## 3. Make Host behavior discoverable

| Deliverable | Acceptance |
| --- | --- |
| Handle `capsid-host --help` and `--version` before startup argument validation. Use the existing build version source. | Invoke each installed executable in an empty directory. Both exit 0 on stdout without starting a listener or worker. Help shows local and managed invocations and their platform availability. Version agrees with the installed package. A malformed startup option still fails with an actionable error. |
| Show the configured memory budget, resolved JS heap, active OS mechanism and applied limit together in existing operator diagnostics. Distinguish an unavailable mechanism from a zero measurement. | Compare the displayed values with the running child or the pre-spawn rejection. Use delegated Linux cgroup `memory.max`, the non-delegated Linux address-space guard, Windows Job Object commit limits and macOS heap plus `RLIMIT_NOFILE`. Include the 512/384 MiB case and the all-omitted case. Record the descriptor enforcement status on Windows and the absence of an OS memory ceiling on macOS. Preserve effective policy identity for the same inputs. [Platform limit matrix](../../design/host/platform-resource-limits.md) |
| Correct the bytecode selection instructions in the deployment guide. Document the selected artifact and reason in the committed generation's `artifact.json`. | Follow the guide with source only, a matching signed bundle, a provenance-valid compatibility mismatch with source available, and an invalid signature or incomplete triplet. Verify source, trusted bytecode, source with `compatibility-mismatch`, and rejected deployment respectively. For rejection, the previous active version continues serving. Reuse the existing Managed Host and attestation cases. [Deployment guide](../../guides/configure-application.md) · [Managed Host tests](../../../tests/test_host_managed.cc) |

## 4. Exercise sequences of user actions

Use a seeded generator around the actual Host and a small independent expected-state model. Start with the existing test harnesses. Keep each operation, input, seed, build identity and first divergent observation. On failure, delete steps while preserving the same discrepancy, replay the reduced sequence from a clean initial state and add it as a named regression.

- **Request and Headers.** Generate construct, set, append, delete, copy and clone steps, plus a cache-mode change. After every step compare URL, public fields and ordered header entries. Mutating a source after copying must leave the copy intact. Replay the v0.4.2 counterexample where one `no-cache` construction changes the URL. A bounded run of 32 fixed seeds is sufficient for initial PR feedback. Additional nightly seeds extend exploration.
- **Host lifecycle.** Chain deploy A, open an A stream, deploy B, serve a new B request, then complete or cancel the A stream and retire. Also generate a failed deployment. Check the observed version, exact body, terminal outcome and return of capacity at each applicable transition. Use a loopback gate or explicit acknowledgment to order racing actions.
- **Release contract.** Test each packaged CLI on its native OS. Check OS-enforced limits using the platform matrix in section 3. Keep deterministic cases in the normal suite so reproducing a failure never depends on finding its seed again.

## 5. Long-running streaming responses

### 5.1 Why the existing checks need another workload

On December 2, 2026, a workerd user reported retention across long-lived AI SDK pipelines on workerd `1.20261129.1` and Miniflare `5.20261129.0-beta`. They sent 80,000 small chunks and sampled V8 heap usage after forced GC every 20,000 chunks. Four identity transforms accumulated about 22 MiB by 60,000 chunks, then returned near baseline at the final sample after the pipe closed. Their direct and manual-pump controls stayed near baseline. This is a user report about those versions. Capsid uses QuickJS and needs independent measurements. [workerd issue #9002](https://github.com/cloudflare/workerd/issues/9002)

The existing managed soak checks three SSE ticks per request. The memory-wave client checks convergence **after** cancellation. Both can pass while a single open stream retains every previously delivered chunk. Reuse their real Host, cancellation and measurement paths. [Managed soak fixture](../../../tests/soak/fixtures/soak-app.js) · [Memory-wave client](../../../tests/soak/soak_memory_waves.cc)

### 5.2 Build a repeatable open-stream measurement

1. Use a demand-driven producer with fixed queue high-water marks, fixed-size numbered chunks and one in-flight write per manual pump. Count bytes, sequence numbers and a rolling digest at the sink. Keep only counters and samples in the harness. Compare direct delivery (zero transforms), one and four identity `pipeThrough` stages, explicit `pipeTo` into a draining sink, and four equivalent manual reader/writer stages. Exercise a real SSE response through the managed listener as well as the isolated stream pipeline. [Streams piping semantics](https://streams.spec.whatwg.org/#rs-pipe-to)
2. Warm one worker. Gate production at 0, 20k, 40k, 60k and 80k **consumed** chunks. Wait for sink acknowledgment and drain outstanding writes at each measurement. At 80k collect one sample with the source deliberately still open, then release EOF and collect a separate settled sample. Record worker identity throughout. Also run a paced stream for a proposed 30 minutes to cover timers and slow clients. Set the test request and listener deadlines explicitly for that duration.
3. Collect QuickJS `memory_used_size`, `obj_count` and allocator bytes through a C SDK harness. The metrics call can take an ordinary snapshot while a request is active. For a post-GC series, use a test-only safe point on the worker thread that runs QuickJS GC and acknowledges the checkpoint before the sample. Label ordinary and post-GC samples separately. On the end-to-end managed run, collect Host and Worker process samples separately (Linux PSS/private dirty or platform equivalent). Record delivered and outstanding bytes, stream count, queue limits and terminal events. [Memory metrics API](../../../include/capsid/runtime.h) · [Worker snapshot implementation](../../../src/worker/worker_runtime.cc)

### 5.3 Long-lived stream memory acceptance

| Scenario | Required observation |
| --- | --- |
| Long SSE and transform chains at constant demand | All numbered events reach the client in order. With bounded outstanding work, retained live heap reaches a plateau while the stream is open. An EOF-only sample cannot pass this gate. |
| Reader stops and later resumes | Withhold credit in the SDK test. For HTTP, slow or stop socket reads long enough to observe backpressure. Wait for configured queues and socket buffering to fill. Production then stops advancing beyond the bounded allowance. Resume reads and verify every remaining byte and a single normal completion. |
| Cancellation and disconnect | Exercise reader cancellation, a pipe aborted by `AbortSignal`, an abortive TCP disconnect, and a clean FIN on silent SSE. Record the expected producer cancellation or abort for each, return of outstanding credits and release of stream resources. Keep ordinary HTTP half-close distinct from a reset. Use the existing SSE idle and request timeout fixtures for their respective FIN cases. [Silent-stream drain tests](../../../tests/test_host_managed_executable.cc) |
| Same-worker recovery | After EOF, abort and disconnect, allow the documented reclamation turn. Repeat the operation on the same worker. Its retained heap returns to the warmed idle envelope, and a following short request succeeds with the original PID. A worker restart invalidates this measurement. |

**Set a numerical gate before evaluating the candidate.** On an ordinary Release build, run at least five independent warmed direct/manual controls and publish the observed variation. Record two allowances in bytes: the largest post-warm-up open-stream excursion and the largest post-cleanup idle excursion across the controls, each plus a fixed documented sampling margin. Freeze both allowances, the chunk size, queue bounds and platform before candidate runs. Compare open samples to the 20k checkpoint of the same pipeline depth, and idle samples to the same worker's idle baseline. Record the 20k-to-80k slope in bytes per delivered chunk. Repeat each candidate path three times. An out-of-envelope run requires investigation and a fresh reproducible result before sign-off.

Prove sensitivity with a test-only control that deliberately retains one small object per delivered chunk until EOF. The open-stream gate must fail and the post-EOF check must pass after the control releases the objects. If the harness cannot separate that control from the manual pump, improve the measurement before setting a verdict. Keep process-memory trends as a second signal: allocator page reuse can keep RSS elevated after live objects are released. Record `reproduced and fixed`, `within the tested envelope` or `inconclusive` for Capsid, with the raw samples. Change stream implementation only for a reproduced cause.

## 6. Execution order and release evidence

Keep one scorecard row per observable rule. Attach each required entry-point and platform run to that row, with the expected result and its source, the v0.4.2 observation, candidate build, test name and command, result after failure or cleanup, and a link to the raw output. Use **verified**, **failed**, **pending evidence**, or **documented product boundary** for each run. For a product boundary, cite the decision and its application impact. For a memory result, include the predeclared allowance and the open-stream and post-termination samples. Count the rule as verified only when all required paths have evidence.

| When | Run and retain |
| --- | --- |
| First change | Capture released counterexamples, add deterministic assertions for the Fetch objects and CLI, and calibrate the long-stream controls. Prioritize loss of an unread body and contradictory response metadata. Commit each regression with its verified fix. |
| Each PR | Run the affected first-party constructor, native/Binding fetch, Host and stream tests plus bounded seeded sequences. Include a shortened open-stream smoke scenario with at least two in-flight checkpoints. List selected CTest registrations and fail on a missing case. |
| Nightly or release candidate | Run the 80k-chunk and paced SSE scenarios, multiple seeds, backpressure, cancellation, disconnect and same-worker recovery. Exercise cleanup under ASan/LSan/UBSan and concurrency under TSan. Evaluate numerical footprint gates on ordinary Release builds. |
| Before tagging | Run pinned WPT and the existing v0.4.2 platform gates. Pair baseline and candidate binaries on the same OS and build type. Verify native Windows, macOS and both Linux enforcement environments for the relevant claims. Archive the controls, reduced traces, raw checkpoint samples, actual OS readbacks, package digests and a pass/fail per deliverable. Report unavailable evidence explicitly. |

Start from the [build and test guide](../../guides/run-tests.md). Existing focused registrations include `worker_p1_platform_contract`, `headers_fastpath_boundaries_actual_vm`, `native_fetch_arguments_contract_controls`, `binding_fetch_arguments_contract_controls`, `host_policy_compiler`, `host_bytecode_attestation`, `worker_response_stream_adversarial` and `host_managed_executable_binding_v2_silent_stream_drain`. Register the new sequence and long-stream checks alongside the corresponding suites. Publish the measured open-stream bound separately from short-request throughput benchmarks.

For the first local pass, run the existing checks from a configured Linux Host build. Compare the listed registrations with the eight names above; record individual results before adding the new cases.

```sh
checks='^(worker_p1_platform_contract|headers_fastpath_boundaries_actual_vm|native_fetch_arguments_contract_controls|binding_fetch_arguments_contract_controls|host_policy_compiler|host_bytecode_attestation|worker_response_stream_adversarial|host_managed_executable_binding_v2_silent_stream_drain)$'
ctest --test-dir build-dev -N -R "$checks"
ctest --test-dir build-dev --no-tests=error --output-on-failure -R "$checks"
```

## 7. Independent review of the v0.4.3 candidate

This section preserves the first candidate's measurements. Section 8 supersedes its sign-off decision.

**Disposition: hold release sign-off.** The Linux x64 RelWithDebInfo and Windows x64 MinSizeRel candidates agree on all 24 application rules. The original 14 repairs pass. After adding seven rules, standards alignment is 20/23, design fidelity is 21/24, and regression protection is 17/20. The baseline receipt preserves the original 14 probe digests and observations and adds six counterexamples from the same v0.4.2 Windows package. The seventh new rule checks successful ordered streaming. [Executable inventory](../../../tools/public-api-contracts.mjs) · [Released observations](../../../tools/public-api-baselines/v0.4.2.json)

| Rule | Observed on both candidates | Required outcome and passing neighbor |
| --- | --- | --- |
| REQ-09 | Constructing a streaming POST with `duplex: "half"` and `keepalive: true` succeeds. | Throw `TypeError` for the stream. Accept a fixed string body. |
| REQ-10 | Constructing the same streaming POST with `mode: "no-cors"` succeeds. | Throw `TypeError` for this mode. Accept stream bodies in `cors` and `same-origin`. |
| BODY-05 | An absent body advertised as multipart with a boundary resolves to an empty FormData. | Reject `formData()` with `TypeError`. An absent URL-encoded body resolves to an empty form. Both retain `bodyUsed === false`. |

Run `node tools/check-public-api.mjs BUILD --release v0.4.3` to reproduce all three findings without an external HTTP origin. Each rule has an exact v0.4.2 witness and blocks this tag until its expected behavior passes on all required paths. The other additions cover URL preservation, the same-origin requirement for `only-if-cached`, immutable cloned error headers and ordered `pipeTo` completion. [Request construction](https://fetch.spec.whatwg.org/#dom-request) · [Body conversion](https://fetch.spec.whatwg.org/#body-mixin)

**Independent WPT replay.** On the Windows candidate, the seven files listed in section 2 ran 55 subtests with the original release adapter: 50 passed, two differed and three lacked `assert_object_equals`. Five of the seven original differences now pass. The remaining two are in `response-consume-empty.any.js`. The absent multipart parse is BODY-05. The other subtest expects zero serialized bytes for `new FormData()`; the candidate emits 44 bytes. Keep that serialization expectation under separate standards review. Providing the pinned comparator with positive and negative controls in a diagnostic replay made all four Streams subtests pass. The 54-file Fetch inventory still requires individual coverage decisions.

**Long-stream evidence and limits.** In the Linux candidate rerun, each of five SDK pipelines delivered 80,000 numbered chunks three times with the expected digest and the same worker PID within each run. Across all 15 runs the largest sampled heap increase above the 20k open checkpoint was 0 B. The largest post-EOF increase above warmed idle was 20,096 B. The deliberate retention control rose by 32,460,000 B while open and settled to 5,016 B above idle. The recorded v0.4.2 direct and manual controls had open excursions of 173,568 B and 867,840 B respectively. Both exceed the 65,536 B open allowance used for these comparisons. Treat 65,536 B open and 262,144 B idle as regression thresholds; section 5.3 still requires a separately documented calibration on the ordinary Release build.

The HTTP run delivered 80,000 ordered events on one local Host worker. The slow-reader fixture paused Node reads for 300 ms and subsequently verified all 4,000 events. Its producer had already emitted all 4,000 at the pause sample. A managed deployment with a demonstrably stalled producer, separate Host and Worker memory samples, and a 30-minute paced run remain open. The SDK's withheld-credit test exercises a separate transport boundary. The Binding realm fixture directly checks selected metadata and read-only status. The application scorecard exercises GET and POST in the User Runtime.

**Ongoing qualification.** Ordinary optimized Linux x64 CTest runs now apply both numerical allowances to the 4,000-chunk smoke. The Linux Release job on manual or tag-triggered validation runs the 80,000-chunk SDK suite and the local HTTP SSE suite and archives `stream-memory-80k.jsonl` and `sse-80k.json`. Retain the separate WebSocket, Host lifecycle, Binding, CLI/OS-limit and seeded suites for their own surfaces. Before signing this candidate, also collect macOS, delegated cgroup readback, sanitizer and clean Release/package evidence as required by section 6. [Testing validity workflow](../../../.github/workflows/testing-validity.yml)

The candidate's Windows build has `BUILD_TESTING=OFF`. Its executable evidence comes from directly running the constructor/Binding, seeded Fetch, CLI/resource and SSE drivers. Linux registered and passed those four suites plus the SDK memory smoke and the seeded managed lifecycle suite. The documentation content audit passes. The source qualification check still stops at the version comparison: the manifest declares a `docs-successor` of the published runtime while CMake declares v0.4.3. The release receipt requires a source manifest bound to the final runtime changes.

## 8. R2 sign-off review

**Hold sign-off for two Request copy regressions.** The original 24-rule R2 reports reproduced exactly on Linux x64 RelWithDebInfo and Windows x64 MinSizeRel. REQ-09, REQ-10 and BODY-05 pass on every registered path. Two new rules pass on the released v0.4.2 Windows binaries and fail on both R2 candidates in GET, body-bearing POST and both init paths. The extended inventory scores 23/25 for standards alignment, 24/26 for design fidelity and 20/20 for previously due repairs. Run `node tools/check-public-api.mjs BUILD --release v0.4.3` on the candidate. [Rule inventory](../../../tools/public-api-contracts.mjs)

| Rule | Application-visible regression | Acceptance |
| --- | --- | --- |
| REQ-11 | Copying an unread streaming Request with only `{keepalive: true}` now throws. The submitted fixture expected this rejection; its corrected assertion fails on R2. | An explicit stream in `init.body` with keepalive still throws. When the copy inherits the body in `cors` mode, it succeeds, transfers the source and delivers its bytes. The separate rejected `no-cors` copy uses a fresh source that remains readable. |
| REQ-12 | Copying a fixed string POST in `no-cors` mode succeeds until code merely accesses `source.body`. Copying a Blob POST in that mode fails even before accessing the getter. | Preserve the Fetch body's original source when its stream is materialized. A fixed string or Blob must copy and deliver identical bytes before and after accessing the getter. A body originally supplied as a ReadableStream must still reject the `no-cors` copy. |

Fetch applies the keepalive body-extraction check only when the caller supplies a non-null `init.body`. Its subsequent mode check applies to the selected body's internal source, which remains a byte sequence or Blob for a fixed body. A stream returned by the public getter does not identify that source. [Pinned Fetch constructor algorithm](https://github.com/whatwg/fetch/blob/d6b1dec85d149401525a3b0f16fe1022a8733218/fetch.bs#L8260-L8313)

**Managed SSE evidence accepted for the measured workload.** The independent Linux run delivered all 80,000 ordered events with one Worker PID. Worker PSS was 7,812 KiB at 20k and 7,818 KiB at 80k. Host PSS was 11,598 KiB at both 60k and 80k. In the separate slow-reader scenario, producer counts were 412 and 412 across the 250 ms observation interval, below the 3,000-event total. All 3,000 events then arrived in order. These counts depend on socket buffering; equality during the stall and complete delivery after resume are the assertions. Manual and tag Linux Release validation archives the local and managed reports separately. The managed run requires both processes' memory samples at every checkpoint. Use `--managed` to select the Host and `--mode` to select a scenario. [SSE driver](../../../tests/test_long_stream_sse_managed.mjs)

**WPT and qualification.** Replaying the seven pinned files on Windows yielded 51/55 with the stock adapter. Three Streams cases lacked the object comparator and passed when supplied with the pinned comparator and its controls. The single remaining difference is the serialized empty FormData expectation. Direct inspection on both candidates found the generated closing delimiter with no trailing CRLF; the exact length depends on the generated boundary. The WPT comparison and BODY-05 (parsing an absent multipart body) are independent. Release calibration against five warmed controls, the 30-minute paced SSE run, macOS, delegated cgroup v2, sanitizers, the 54 unselected Fetch-file classifications, source qualification and five platform packages remain outstanding.

BODY-05 establishes rejection of an absent multipart body. A separate single-field check also rejected a missing final marker and accepted a legal epilogue on the next line. R2 accepts extra text immediately after the closing hyphens on the same line. Record that parser tolerance separately when reviewing the delimiter grammar; these observations do not establish strict validation of every closing line. [Multipart grammar](https://datatracker.ietf.org/doc/html/rfc2046#section-5.1.1)

## 9. R3 sign-off review

Linux x64 RelWithDebInfo and Windows x64 MinSizeRel independently reproduced the submitted 26-rule reports, including the binary digests and every observation. Both REQ-11 and REQ-12 pass across GET, body-bearing POST and both Request init paths. The expanded inventory exposes two additional failures on both candidates. The release command exits 1 with 25/27 standards matches, 26/28 design matches and 20/21 protected v0.4.2 repairs. [Executable rules](../../../tools/public-api-contracts.mjs) · [Released observations](../../../tools/public-api-baselines/v0.4.2.json)

| Rule | Released v0.4.2 | R3 | Required behavior |
| --- | --- | --- | --- |
| REQ-13, independent construction during a clone | The independent Blob request delivers `invoice`. | Both cloned stream branches deliver `outer`. A separate Blob request created while the clone reads the application's URL getter later throws `TypeError` when copied with `mode: "no-cors"`. | Keep body-source information local to the request being constructed. The independent copy delivers `invoice` whether the implementation consults the getter or reads internal slots directly. |
| REQ-14, ownership of a previously exposed body stream | The old stream remains unlocked and equals the copy's stream. | For an explicit stream, a string and a Blob, the source reports `bodyUsed === true`, yet a saved reference can still acquire a reader on the copy's body. | Immediately lock and disturb the original stream. The copy exposes a distinct stream and delivers the original bytes. |

To verify a repair, run `node tools/check-public-api.mjs BUILD --release v0.4.3` on both candidates. Retain the released observations for REQ-14 when closing its repair entry. Assert both streams' observable state before consuming the copy. The Fetch constructor and the Streams proxy algorithm specify this ownership transfer. [Fetch constructor](https://fetch.spec.whatwg.org/#dom-request) · [Streams proxy](https://streams.spec.whatwg.org/#readablestream-create-a-proxy)

Three independent Linux Managed Host runs each delivered 80,000 ordered SSE events on one Worker. Between the 20k and 80k open-stream checkpoints, Worker PSS increased by 6, 4 and 0 KiB. Host PSS increased by 2,047, 2,094 and 1,860 KiB over the same intervals. These process measurements leave the cause of the Host increase open pending calibrated Release controls. In the slow-reader test the producer stayed at 638 of 3,000 chunks across two samples 250 ms apart, then delivered all 3,000 in order. The FIN, RST and short paced scenarios also passed. The release qualification items listed in section 8 remain open.

## 10. R4 sign-off review

R4 closes REQ-13 and REQ-14 as originally asserted. Independent Linux x64 and Windows x64 runs reproduced all 28 submitted results, including both binary digests on each platform. The separate zero-Binding and Binding Fetch drivers passed. The expanded release gate exits 1 on both builds with 27/31 standards matches, 28/32 design matches and 21/23 protected v0.4.2 repairs. [Executable inventory](../../../tools/public-api-contracts.mjs) · [Released observations](../../../tools/public-api-baselines/v0.4.2.json)

| Finding | Observation on both R4 builds | Required outcome |
| --- | --- | --- |
| P2. Exposed stream transfer (REQ-15, REQ-16, REQ-18) | The copy delivers the bytes, propagates the source error, and forwards cancellation once with the original reason. The original stream stays locked after all three terminal paths. Immediately after construction, a second wrapper of the same stream still reports `bodyUsed === false`. A stream subclass observes one call to its public `getReader()` during transfer. | Acquire the reader internally and disturb the source before the constructor returns. After the pipe finishes closing, erroring or cancelling, release its reader. The existing Streams identity transform provides a working control on both platforms. |
| P2. First access to inline text after transfer (REQ-17) | Construct a POST with `"AB"`, copy it, then read `source.body` for the first time. Despite `source.bodyUsed === true`, a reader obtains both bytes from the source and `copy.text()` also returns `"AB"`. | Reading the original immediately after transfer must encounter the locked stream. The copy delivers `"AB"` once. Preserve this result whether or not application code touched `.body` before copying. |

On released v0.4.2 the terminal lock and public-method observations pass independently (REQ-15 and REQ-18). Its stream also misses immediate disturbance (REQ-16). Its inline source can still be read, after which the copy rejects (REQ-17). The recaptured Windows baseline preserves all previous 21 probe digests and 62 observations and adds two digests and eight observations. Both released-platform binaries reproduced the same outcomes. [Fetch constructor](https://fetch.spec.whatwg.org/#dom-request) · [Streams proxy](https://streams.spec.whatwg.org/#readablestream-create-a-proxy) · [Pipe finalization](https://streams.spec.whatwg.org/#readable-stream-pipe-to)

Re-run `node tools/check-public-api.mjs BUILD --release v0.4.3` on each candidate and close the two baseline repair entries after verifying the expected outcomes. The clean Release memory calibration, platform and packaging evidence in section 8 remains outstanding.

## 11. R5 sign-off review

Independent Linux x64 and Windows x64 runs reproduced all 32 submitted rules, including both binary digests and every observation. REQ-15 through REQ-18 close the R4 findings. Two successive copies delivered the exact bytes from inline text, empty text, a typed-array slice, a Blob and URLSearchParams with and without prior body access. A two-copy stream stalled under backpressure and resumed to deliver all 48 chunks in order. These controls passed in a zero-Binding worker, a Binding-enabled user runtime and the Binding runtime on both platforms.

**P2, REQ-19.** An application can return a pending Promise from the original stream's cancellation callback while it releases an upstream resource. R5 unlocks the source while that callback is still pending. The Request proxy goes through the paired-transform failure path, which releases the pipe locks before invoking source cancellation. The standard releases the reader when the cancellation action fulfills or rejects. The released v0.4.2 Request also exposed an unlocked source at this checkpoint. [Streams shutdown and finalization](https://streams.spec.whatwg.org/#readable-stream-pipe-to) · [Maintained Streams patch](../../../patches/web-streams/0001-workerd-byte-profile.patch)

| Source lock checkpoint | Fetch and Streams requirement | Capsid R5 | Locked workerd v1.20261010.1 |
| --- | --- | --- | --- |
| Source cancellation callback has started and its cleanup Promise is pending | Locked | Unlocked | Locked |
| Cleanup has fulfilled or rejected and the pipe has had a task turn to finalize | Unlocked | Unlocked | Still locked at this checkpoint |

The permanent assertion drives fulfillment and rejection independently. It also checks the delivered byte, one cancellation, and reason identity. Run `node tools/check-public-api.mjs BUILD --release v0.4.3` on each candidate. R5 exits 1 with REQ-19 as the sole failing rule, giving 31/32 standards matches, 32/33 design matches and 23/24 protected historical repairs. The baseline preserves the original 23 probe digests and 70 observations and adds one digest and four observations. The platform, calibration and package items in section 8 remain open. [Rule inventory](../../../tools/public-api-contracts.mjs) · [Released observations](../../../tools/public-api-baselines/v0.4.2.json)

## 12. R6 sign-off review

REQ-19 passes on both candidates. Independent replays of `node tools/check-public-api.mjs BUILD --release v0.4.3` reproduced every submitted observation and both binary digests on each platform. The gate exits 0 with 32/32 standards matches, 33/33 design matches and 24/24 protected v0.4.2 repairs. The original 32 rules retained their R5 results. [Executable rules](../../../tools/public-api-contracts.mjs) · [Released witnesses](../../../tools/public-api-baselines/v0.4.2.json)

A separate probe cancelled the body after one and two consecutive Request copies. An upstream cleanup Promise stayed pending until the probe explicitly fulfilled or rejected it. In every case the source rejected a new reader with `TypeError` during cleanup, released the lock after settlement and allowed a new reader. The source received the same reason exactly once. The probe ran under GET and POST in a zero-Binding user runtime, a Binding-enabled user runtime and a Binding provider on both platforms.

All 34 focused Linux CTest registrations passed on independent replay. The submitted Linux WPT result is **84/85**. In `worker_wpt_hr_time_basic_any_js`, the high-resolution clock advanced 1,992.96 ms while the wall clock advanced 2,416 ms, outside the 30 ms tolerance. CAPSID-D004 records an earlier, independently measured clock jump. This run supplied no contemporaneous offset trace to establish the cause of its 423 ms discrepancy. A separate native Windows run passed all five subtests using the identical generated bundle. The Linux failure remains recorded. [Performance verification gap](../../reference/web-conformance.md)

The Request body transfer review is complete. GA qualification still requires the runtime source manifest, clean Release memory calibration, the 30-minute SSE run, native macOS, delegated Linux cgroup v2, sanitizer evidence, the remaining Fetch WPT classifications and empty FormData decision, and five-platform release package verification.

## 13. Unselected Fetch WPT classification, empty FormData disposition, and local GA evidence

### Empty `FormData` serialization disposition

`response-consume-empty.any.js` (`Consume empty FormData response body as text`) and `request-consume-empty.any.js` (`Consume empty FormData request body as text`) at pinned WPT commit `1985b47aa8972a970f005957f2bfa036da1787c6` assert `bodyAsString.length === 0`. Under WHATWG Fetch body extraction (`FormData` -> `multipart/form-data` encoding) and RFC 7578 §4.1 / RFC 2046 §5.1.1, an empty `FormData` serializes a closing multipart boundary delimiter rather than zero bytes; an empty zero-byte body with a `multipart/form-data` `Content-Type` is unparseable and must reject `formData()` per `BODY-05`. Independent verification on Node.js v24.18.0 (`undici`) likewise returned a non-empty closing delimiter (`"------formdata-undici-...--\r\n"`, 38 bytes). Capsid emits `--<boundary>--` (variable length from the generated boundary; RFC 2046 §5.1.1 treats `[CRLF epilogue]` after `close-delimiter` as optional) and round-trips `new Response(new FormData()).formData()` as an empty `FormData`. **Disposition:** retain multipart closing-delimiter serialization and classify the two zero-length WPT subtests as an upstream WPT expectation discrepancy rather than a Capsid defect.

### 54/54 unselected `fetch/api/{request,response,headers}` `.any.js` classification

Against pinned WPT commit `1985b47aa8972a970f005957f2bfa036da1787c6`, `fetch/api/{request,response,headers}` contains **59** standalone `.any.js` files (**5** already in `tests/wpt/manifest.json`: `headers-basic`, `headers-errors`, `request-init-002`, `response-init-001`, `response-static-json`; **54** unselected). All **25** self-contained standalone files (no WPT HTTP server, DOM, or external helper script) were executed directly on the Linux x64 R6 Worker (`2dd00e205c87d73589a25fb7273458088ab2a88384c6a648d13c1627f490a04a`) via Capsid's WPT adapter; **13/25 passed 100%** and **12/25** produced classified observations below. The remaining **29** files require a WPT HTTP origin server, DOM realm, or external WPT helper scripts.

#### A. Exercised pure standalone files (25/54)

| File | Measured R6 result | Classification / Equivalent first-party gate |
| --- | --- | --- |
| `fetch/api/headers/headers-casing.any.js` | **4/4 pass** | Covered by `headers_compatibility_actual_vms` & `headers-basic`; candidate for future WPT manifest expansion. |
| `fetch/api/headers/headers-combine.any.js` | **6/6 pass** | Covered by `headers_compatibility_actual_vms`; candidate for future WPT manifest expansion. |
| `fetch/api/headers/headers-normalize.any.js` | **3/3 pass** | Covered by `headers_fastpath_boundaries_actual_vm`; candidate for future WPT manifest expansion. |
| `fetch/api/headers/headers-structure.any.js` | **8/8 pass** | Covered by `headers_compatibility_actual_vms`; candidate for future WPT manifest expansion. |
| `fetch/api/request/forbidden-method.any.js` | **6/6 pass** | Covered by `REQ-01` & `v043_fetch_and_api_contracts`; candidate for future WPT manifest expansion. |
| `fetch/api/request/request-clone-readable-stream-body.any.js` | **1/1 pass** | Covered by `REQ-14`–`REQ-19` & `v043_fetch_and_api_contracts`. |
| `fetch/api/request/request-constructor-init-body-override.any.js` | **2/2 pass** | Previously 1/2 on v0.4.2; now passes after v0.4.3 Request init/body fixes. |
| `fetch/api/request/request-init-contenttype.any.js` | **18/18 pass** | Covered by `v043_fetch_and_api_contracts` & `worker_zero_binding_regression`. |
| `fetch/api/response/response-init-contenttype.any.js` | **18/18 pass** | Covered by `v043_fetch_and_api_contracts` & `worker_zero_binding_regression`. |
| `fetch/api/response/response-static-error.any.js` | **2/2 pass** | Previously 1/2 on v0.4.2; fixed by `RES-04` / `HDR-02`. |
| `fetch/api/response/response-static-redirect.any.js` | **11/11 pass** | Previously 10/11 on v0.4.2; fixed by `RES-01`–`RES-03`. |
| `fetch/api/response/response-stream-disturbed-6.any.js` | **5/5 pass** | Covered by `BODY-02` / `BODY-03`. |
| `fetch/api/response/response-stream-disturbed-by-pipe.any.js` | **2/2 pass** | Covered by `BODY-03` & `REQ-15`–`REQ-19`. |
| `fetch/api/headers/header-setcookie.any.js` | **23/24** (1 diff) | Server-runtime product boundary: browser `response` guard strips `Set-Cookie`; Capsid preserves `Set-Cookie` on `Response` objects. |
| `fetch/api/headers/headers-forbidden-override.any.js` | **0/2** (ESM strict `ReferenceError`) | Classic-script undeclared loop variable (`for (forbiddenMethod of ...)`) under strict ESM adapter + browser forbidden request-header guard (not applied to server runtimes). |
| `fetch/api/headers/headers-record.any.js` | **3/13** (10 diffs) | Proxy trap count differs by 1 (`getOwnPropertyDescriptor` + property get in JS wrapper vs C++ WebIDL); functional `record<>` semantics covered by `CAPSID-D013` / `headers_compatibility_actual_vms`. |
| `fetch/api/request/request-consume-empty.any.js` | **13/14** (1 diff) | Sole failure is empty `FormData` text length (`0` vs `45`); see empty `FormData` disposition above. |
| `fetch/api/response/response-consume-empty.any.js` | **13/14** (1 diff) | Sole failure is empty `FormData` text length (`0` vs `44`); see empty `FormData` disposition above (`BODY-01` and `BODY-05` subtests pass). |
| `fetch/api/request/request-headers.any.js` | **33/61** (28 diffs) | Browser forbidden request-header guard (`Accept-Charset`, `Accept-Encoding`, `Host`, `Origin`, `Referer`, `Sec-*`, `Proxy-*`) intentionally omitted in server-side runtime; `no-cors` guard passes (`HDR-01`). |
| `fetch/api/request/request-init-stream.any.js` | **20/23** (3 diffs) | Tracked follow-up (`v0.5.0`): synchronous rejection when constructing `new Request(url, { body: lockedOrDisturbedStream })` directly (all 20 other streaming subtests pass). |
| `fetch/api/response/response-from-stream.any.js` | **0/3** (3 diffs) | Tracked follow-up (`v0.5.0`): synchronous rejection when constructing `new Response(lockedOrDisturbedStream)` directly. |
| `fetch/api/request/request-structure.any.js` | **9/24** (15 diffs) | Browser-only Fetch attributes (`destination`, `isReloadNavigation`, `isHistoryNavigation`) and strict-mode read-only getter assignment assertions. |
| `fetch/api/response/response-error-from-stream.any.js` | **12/14** (2 diffs) | All 12 `arrayBuffer`/`blob`/`formData`/`json`/`text` subtests pass; only 2 `Response.prototype.bytes()` subtests fail (`bytes()` outside `CAPSID-MIN-2025-subset-v0`, planned follow-up). |
| `fetch/api/response/response-error.any.js` | **9/10** (1 diff) | Tracked follow-up: `ResponseInit.statusText` `\n` rejection (RFC 9110 `reason-phrase` vs `ByteString`). |
| `fetch/api/response/response-stream-bad-chunk.any.js` | **0/6** (6 diffs) | Tracked follow-up: non-`Uint8Array` stream chunk during `Body` consumption throws `RangeError` instead of `TypeError`, plus missing `bytes()`. |

#### B. Non-standalone files requiring WPT HTTP server, DOM realm, or external helpers (29/54)

| Group | Count | Files | Classification / First-party coverage |
| --- | ---: | --- | --- |
| **HTTP cache & conditional server fixtures** | 7 | `request-cache-default.any.js`, `request-cache-default-conditional.any.js`, `request-cache-force-cache.any.js`, `request-cache-no-cache.any.js`, `request-cache-no-store.any.js`, `request-cache-only-if-cached.any.js`, `request-cache-reload.any.js` | Require WPT Python HTTP server (`cache.py`, `get-host-info.sub.js`, `request-cache.js`) and browser HTTP cache store; Capsid documents non-cached transport boundary and verifies URL preservation & `only-if-cached` mode checks via `REQ-07`, `REQ-08`, and `v043_fetch_and_api_contracts`. |
| **WPT origin server `fetch()` fixtures** | 9 | `header-values-normalize.any.js`, `header-values.any.js`, `headers-no-cors.any.js`, `request-bad-port.any.js`, `request-init-priority.any.js`, `request-keepalive.any.js`, `json.any.js`, `response-cancel-stream.any.js`, `response-headers-guard.any.js` | Require live WPT Python origin endpoints (`inspect-headers.py`, `trickle.py`, `echo-content.py`, `get_host_info()`) or browser CORS/bad-port rules; applicable server-runtime semantics covered by `HDR-01`, `REQ-09`–`REQ-11`, `RES-04`, `v043_fetch_and_api_contracts`, and `websocket_ordinary_fetch_core_*`. |
| **WPT `../resources/utils.js` + server/helper fixtures** | 12 | `request-consume.any.js`, `request-disturbed.any.js`, `request-error.any.js`, `response-clone.any.js`, `response-consume-stream.any.js`, `response-init-002.any.js`, `response-stream-disturbed-1.any.js` through `response-stream-disturbed-5.any.js`, `response-stream-with-broken-then.any.js` | Depend on external WPT classic scripts (`../resources/utils.js`, `request-error.js`, `./response-stream-disturbed-util.js`) and in `response-clone.any.js` live `fetch()`; core disturbed/clone/body semantics verified by `BODY-01`–`BODY-05`, `REQ-01`–`REQ-19`, `worker_zero_binding_regression`, and `worker_response_stream_adversarial`. |
| **DOM / cross-realm iframe fixture** | 1 | `response-blob-realm.any.js` | Out-of-profile: requires browser `document`/`iframe` multi-realm DOM (`Response.prototype.bytes()` realm check). |

### Additional local Linux GA evidence (post-R6)

- **Linux delegated cgroup v2 (`memory.max`)**: Verified on Managed Host under `/sys/fs/cgroup/capsid-v043-delegated/workers` with `isolation.required: ["cgroup-v2"]` for both all-omitted (`memory.max = 1073741824`) and `512MiB`/`384MiB` (`memory.max = 536870912`, `jsHeap = 402653184`); `fields.resourceLimits` reported `osMemoryMechanism: "cgroup-v2-memory-max"` matching live kernel `memory.max` and `cgroup.procs` readback.
- **Linux contemporaneous clock-sampled HR-Time WPT**: Ran the identical `test-wpt-hr_time_basic_any_js.js` bundle with 30 ms `CLOCK_REALTIME` vs `CLOCK_MONOTONIC` sampling (`68` samples, `externalOffsetRangeMs = 0.0027 ms`); passed `5/5` (`exit 0`). The earlier unsampled R6 `84/85` failure remains preserved in the release receipt.
- **Linux ASan + LSan + UBSan (`Clang 18.1.3`)**: Passed `check-public-api.mjs --release v0.4.3` (`32/32` standards, `33/33` design, `24/24` repairs) and `10/10` targeted v0.4.3/Streams/Binding/Host CTests (`worker_long_stream_memory_smoke`, `worker_long_stream_sse_smoke`, `v043_fetch_and_api_contracts`, `fetch_seeded_sequences`, `host_lifecycle_seeded`, `host_cli_and_resource_diagnostics`, `worker_response_stream_adversarial`, `worker_zero_binding_regression`, `worker_binding_v2`, `host_policy_compiler`) with zero sanitizer or leak findings.
- **Linux TSan (`Clang 18.1.3`)**: Passed `9/9` Managed Host, SSE, and v0.4.3 contract CTests (`host_lifecycle_seeded`, `host_cli_and_resource_diagnostics`, `host_managed_trusted_bytecode`, `host_managed_compatibility_fallback`, `host_managed_fallback_records_reason`, `host_managed_deploy_fail_closed`, `host_managed_executable_binding_v2_silent_stream_drain`, `worker_long_stream_sse_smoke`, `v043_fetch_and_api_contracts`) with zero data races.
