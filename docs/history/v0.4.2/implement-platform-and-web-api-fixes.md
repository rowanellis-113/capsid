# Verify the `v0.4.2` platform and Web API fixes

Use this maintainer verification runbook to reproduce and re-verify the
`v0.4.2` platform resource-limit and Web API standards fixes delivered on top of
the published `v0.4.1` baseline. The release uses `capsid/app-v2`, `capsid/host-v2`,
C ABI v8, and FetchRPC v4. The `v0.5.0` Module Worker work builds on these
qualified `v0.4.2` limits independently.
[Worker resource limits](../../design/host/platform-resource-limits.md) ·
[Web API standards](../../design/runtime/web-api-standards.md)

## 1. Capture the baseline

Record the product commit, build type, operating system, and Host and Worker
binary identities. The published source tag is `v0.4.1` at `e639a3cc`.
Use the same input and environment on the candidate. For configuration, save
the Host and App fragments and the generated effective policy. For a Web API,
save the public JS result or wire bytes, the expected result and the governing
specification section. Keep secret values out of the capture.
[Release baseline](../../reference/release-status.md) · [Build and test setup](../../guides/run-tests.md#local-development-tests)

## 2. Follow each resource setting to the worker

Start in `compile_policy` in `src/host/policy_compiler.cc`. Resolve App values,
Host defaults, built-ins and Host maximums before validating combinations.
Follow those values through `src/host/managed_host.cc` and
`src/host/local_dev_host.cc`, the SDK defaults and validation in `src/client.cc`,
and the OS controls in `src/sandbox.cc`. Compare the effective JSON, spawn
arguments and the running child's limits for the same deployment.

If only Host maximums are configured, clamp the built-in heap and descriptor
defaults to their respective ceilings and apply the Host memory ceiling.
For a managed Linux budget above 256 MiB, relax the SDK's implicit address-space
cap only when the delegated leaf enforces the budget. Preserve inherited OS
limits and explicit C embedder choices.

| Input | What the reviewer should observe |
| --- | --- |
| Host fragment `{"maximums":{"worker":{"memoryMax":"96MiB","jsHeap":"32MiB","fileDescriptors":16}}}`. Omit all three fields in the App and omit Host defaults. | Effective budget 96 MiB, QuickJS heap 32 MiB, descriptor count 16. On delegated Linux the worker leaf reads `100663296` and the child's soft and hard open-file limits both read 16. Exercise the heap independently. |
| App worker fragment `{"memoryMax":"512MiB","jsHeap":"384MiB"}` on delegated Linux | The worker starts with `memory.max = 536870912`. Touch and retain pages until its leaf exceeds 256 MiB, then complete another request on the same worker while the pages are retained. |
| App `memoryMax = 32MiB` with the inherited 64 MiB heap, `fileDescriptors = 3`, or `jsHeap = 2GiB` with `memoryMax = 4GiB` | Try each separately. The policy error identifies the field before a worker starts. Also exercise an explicit App value above the Host ceiling and a Host default above its ceiling. |
| All three fields omitted everywhere | Compare canonical v2 bytes against the baseline golden case. For inputs whose effective limits change, compare old and new effective digests and verify the raw application-config digest stays stable for identical App input. |

On Linux, set `worker_pid` to the actual child PID and `worker_leaf` to its
delegated cgroup directory. Match the process membership before recording the
following values. Read `memory.current` during the hold. In a separate
over-budget run, capture the leaf's memory events and show that the Host and
a sibling still answer requests.

```sh
cat "/proc/${worker_pid:?}/cgroup" "/proc/$worker_pid/limits"
cat "${worker_leaf:?}/memory.max" "$worker_leaf/memory.current" "$worker_leaf/memory.events"
```

| Platform | Required check |
| --- | --- |
| Linux without delegation | Keep the independent virtual-address guard. Reject a heap that cannot fit it and report the active protection. With delegation, a requested leaf limit that cannot be installed must fail the launch. |
| Windows | Query the actual worker Job Object's process commit limit for an explicit budget and for the default. The POSIX file-descriptor count has no enforcement here. |
| macOS | Read back the POSIX file-descriptor limit and exercise the heap ceiling. The SDK default process limit is zero and an explicit nonzero process limit is rejected. |
| Explicit SDK configuration and instrumented builds | Exercise a caller-supplied process limit on a supported platform. Verify the ASan and TSan zero process-limit defaults in their own builds. Use an ordinary production build for kernel enforcement evidence. |

A delegated Linux `64MiB / 32MiB` worker illustrates the distinction. The
cgroup bounds charged memory at 64 MiB, QuickJS bounds its heap at 32 MiB,
and the independent virtual-address guard can remain at 256 MiB.
[Platform enforcement matrix](../../design/host/platform-resource-limits.md#apply-the-limit-the-platform-can-enforce)

## 3. Correct observable Web API behavior

Implement the WebSocket wire cases first because they affect existing clients.
For each row, run an independent expectation on Capsid, then compare the same
input with the pinned workerd result. Record the user-visible difference.
Where Capsid already provides an equivalent capability, retain its design and
document the trade-off. The specification links each case to its normative
source. [Web API corrections](../../design/runtime/web-api-standards.md)

| Start here | Acceptance case |
| --- | --- |
| WebSocket text and binary in `src/worker_runtime.cc`, `src/host/ws_stream.cc` and `js/websocket.js` | A strict peer receives `EF BF BD` for a lone surrogate and accepts the next message. In both network roles it accepts a valid code point split across fragments and fails an invalid text message without delivering it. Check Blob bytes and send order, client close codes, close reason length, state transitions and `bufferedAmount`. |
| Fetch Headers, `RequestInit`, `ResponseInit`, and `Response.json` in `src/fetch_helpers.cc`, `src/fetch_http_objects.cc`, and `js/fetch.js` | Mutate during iteration and `forEach`, honor a custom iterator across `Headers`/`Request`/`Response`, cover `U+00FF` and `U+0100` at ByteString conversion, verify all 15 `RequestInit` members (incl. `duplex` and `priority`) in lexicographical Web IDL order, verify `ResponseInit.status` (`ToUint16`) and `statusText` (`ByteString`), verify mutable `HeadersInit` snapshot isolation, deferred HTTP field-name fill, and `Response.json` stage order (`ResponseInit` conversion → `JSON.stringify` → status range → header fill). Check immutable headers and distinct `Set-Cookie` entries in User and Binding runtimes. |
| URL records and Request metadata in `js/url-search-params.js`, `src/fetch_http_objects.cc`, and the Binding RPC bridge | When getter `a` deletes later key `b`, the result is exactly `a=1`. Exercise the descriptor changes in the specification for both URL and Headers records. Check default `about:client`, empty (enumerable and non-enumerable) and permitted URL referrers through construction, clone, and both Binding directions. |
| DOM dispatch, MessagePort, and rejection reporting in `patches/txiki/0081-standards-events-and-rejection.patch` and `js/message-channel.js` | First allow listener registration with capture and passive options. Then prove the port stays silent before `start()`, delivers a cloned value after `start()`, and preserves transfer and task ordering. Verify post-dispatch `currentTarget`, listener exceptions, the public rejection-event constructor, and original rejection reason on delayed handling (36/36 `promise-rejection-events.js` pass with zero timeouts). |
| Ownership diagnostics in the WebSocket, Fetch and native paths | Exercise same-owner success, a foreign request, an ended owner and an invalid receiver. Check the exception class, the resource named, and denial before any I/O. Keep the existing request and Binding isolation boundaries. |

## 4. Run the checks and record the verdict

From the repository root, use a candidate build with the Host enabled and a
second build configured with the pinned WPT checkout. The following POSIX
shell commands use the directories from the testing guide. Check the selected
registrations against the expected cases. A partial match can succeed when
one registration is missing. [Pinned WPT setup](../../guides/run-tests.md#pinned-web-platform-tests)

```sh
ctest --test-dir build-dev --no-tests=error --output-on-failure \
  -R '^(host_policy_compiler|host_config_model|host_config_model_memory_inheritance_(compatible|conflict))$'
ctest --test-dir build-dev --no-tests=error --output-on-failure \
  -R '^(ws_incremental_stream|host_websocket_session_lifecycle|binding_rpc|worker_p1_platform_contract)$'
ctest --test-dir build-wpt --no-tests=error --output-on-failure \
  -R '^(wpt_source_integrity|worker_wpt_.*)$'
```

Run the Headers comparison (`headers_compatibility_actual_vms`) and the
strict Node/Python WebSocket clients on the configured interop build. Keep
the original WPT assertions, raw reports, and the 99-case Headers comparison.
Compare both original Headers files, MessagePort initial-disabled, the
PromiseRejectionEvent constructor and the rejection support source. The four
nested-task timeouts in that last file need individual outcomes. Check that
each intended assertion actually runs. Preserve skips and timeouts in the
report. [Interop setup](../../guides/run-tests.md#websocket-and-independent-clients) ·
[Existing WPT failure inventory](../../../tests/wpt/workerd-default-profile-v2.json)

When a standards correction changes the workerd comparison, identify the exact
case, the old reference result and the new Capsid result. Require a passing
normative assertion for that case and preserve the existing verdict for other
cases. For the resource changes, the existing `worker_sandbox_cgroup_v2`
and `host_managed_tenant_hard_memory_cgroup` checks provide additional Linux
coverage. The per-worker readbacks and same-worker follow-up request in step 2
are the acceptance evidence for the 512 MiB case.

For each correction, record the build identity, input, expected result,
v0.4.1 observation, candidate observation, and path to the raw evidence.
Mark unavailable platforms or skipped delegated-cgroup runs as pending.
Document visible changes in the release notes and update the affected
configuration, platform and Web API references. Run the repository checks
after updating the documentation inventory.

```sh
node tests/audit-current-docs.mjs .
python3 tools/refresh-documentation-data.py --check
```
