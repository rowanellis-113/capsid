# Worker resource limits (`v0.4.2`)

> **Status**: Delivered in `v0.4.2` (signed off across Linux, Windows, and macOS x86_64; applies to `capsid/app-v2`, `capsid/app-v3`, `capsid/host-v2`, and C ABI v8).

Operators can determine which limit a worker will hit directly from its effective
policy and the enforcement available on its deployment.

## Gaps resolved from `v0.4.1`

| Configuration | Previous (`v0.4.1`) behavior | Delivered (`v0.4.2`) behavior |
| --- | --- | --- |
| Only Host `maximums.worker` sets `memoryMax = 96MiB`, `jsHeap = 32MiB` and `fileDescriptors = 16` | The policy compiler emits three zeros. Spawn applies the SDK's 64 MiB heap and 64 descriptors. Managed Linux skips the per-worker memory setting. | Use the 96 MiB ceiling as the worker budget, a 32 MiB heap and 16 descriptors. With delegation, apply 96 MiB to the worker's cgroup. |
| `memoryMax = 32MiB`, heap omitted everywhere | The compiler accepts the budget and spawn supplies a 64 MiB heap. | Reject the configuration before starting a worker. Identify the 32 MiB budget and the inherited 64 MiB heap. |
| `memoryMax = 512MiB`, `jsHeap = 384MiB`, managed Linux with delegation | The SDK initializes `process_memory_limit` to 256 MiB in an ordinary build. Spawn rejects a heap larger than that nonzero limit. | Start the worker with a 512 MiB cgroup limit and a 384 MiB heap. Verify that it can use more than 256 MiB. |
| `fileDescriptors = 3`, or `jsHeap = 2GiB` with `memoryMax = 4GiB` | Policy compilation accepts values that the spawn API rejects. | Report the offending field during policy validation. |

The compiler resolves the worker fields in `src/host/policy_compiler.cc`.
Managed and local launches translate the result in `src/host/managed_host.cc`
and `src/host/local_dev_host.cc`. The SDK defaults and spawn checks are in
`src/client.cc`. The operating-system controls are in `src/sandbox.cc`.

## Resolve once before launch

1. Honor explicit application values within the Host maximums. Reject a Host
   default above its maximum. For an omitted heap or descriptor count, use the
   Host default when present, otherwise clamp the built-in value (64 MiB or
   64 descriptors) to its field's Host maximum.
2. Honor an explicit application or Host default memory budget. When only a
   Host memory maximum supplies the budget, enforce it even if the application
   omits every worker field. Preserve the existing behavior when no memory
   budget or ceiling is configured. Check the resolved heap against every
   finite worker memory budget, including when a memory ceiling is the only
   configured field. Validate the heap against the spawn ABI's
   `INT_MAX` and descriptor counts against its inclusive `4..UINT32_MAX` range.
3. Use the same resolved limits for admission and spawn. Preserve the v2
   canonical field layout and the existing bytes for inputs whose effective
   limits are unchanged, including the all-omitted baseline. An existing
   zero sentinel may still represent an unchanged built-in default in the
   serialized policy. Resolve its numeric value for validation. For corrected
   inputs, serialize the corrected effective values and recompute dependent
   digests. The digest of the unchanged application configuration stays stable.

## Apply the limit the platform can enforce

| Deployment | v0.4.2 policy |
| --- | --- |
| Managed Linux with a delegated worker cgroup | Apply the finite budget to the leaf's `memory.max` before admitting traffic. For a configured or inherited budget above 256 MiB, remove the SDK's implicit 256 MiB address-space cap from this managed launch. Preserve administrator-imposed limits. If the requested leaf limit cannot be installed, fail the launch. |
| Linux without a delegated leaf, including local development | Keep the independent address-space guard. Report an incompatible heap and guard before spawn. Identify which guard applies and whether per-worker cgroup enforcement is available. Admission estimates and RSS samples cannot enforce a hard resident-memory ceiling. |
| Windows | For a configured finite worker memory budget on a first-party, non-instrumented Host launch, use the corresponding Job Object process commit limit. Preserve the SDK default when no budget is configured. Apply the worker handle quota at resource admission, including an internal reserve. |
| macOS | For a configured finite memory budget, sample the worker physical footprint and exit when it exceeds the budget. Sampling can overshoot between checks. Enforce the JS heap and POSIX descriptor limit separately. |
| ASan or TSan builds | Preserve the instrumented SDK's zero default process limit for shadow mappings. Verify heap enforcement separately. Qualify production OS limits with an ordinary build. |

For example, a delegated Linux worker at `64MiB / 32MiB` has a 64 MiB
cgroup budget and a 32 MiB JS heap. Its independent 256 MiB virtual-address
guard need not change. Physical memory charged to the cgroup, process virtual
address space, Windows committed memory and the QuickJS heap measure different
resources. The public C API continues to honor explicit embedder choices.

## Release acceptance

- **Policy and identity.** Cover all four configurations above, explicit values
  above a Host ceiling, and valid boundary values. Assert the compiled fields,
  the spawn inputs and the canonical bytes or digest for each affected case.
  Compare the all-omitted case to the existing v2 golden output.
- **Delegated Linux.** For the 512/384 MiB case, record the leaf path,
  `memory.max = 536870912` and the child's address-space limit from
  `/proc/<pid>/limits`. Touch and retain pages until the leaf's
  `memory.current` exceeds 256 MiB and complete another request while they are
  retained. For the Host-only case, read back `memory.max = 100663296` and
  `Max open files = 16`. Independently exercise the heap ceiling. With a
  disposable worker, exceed the leaf budget and confirm that the Host and a
  sibling worker still serve requests.
- **Other deployments.** Exercise Linux without delegation, Windows and macOS.
  Check the active OS control and the diagnostic on each. On Windows record
  the worker's Job Object limit. On macOS read back the descriptor limit.
  Cover an explicit SDK process limit and the sanitizer defaults separately.
  Record missing platform evidence before signing off the patch.

For current Host configuration and platform guarantees, see
[Config v2](config-v2-schema.md) and [platform support](../../reference/platform-support.md).
