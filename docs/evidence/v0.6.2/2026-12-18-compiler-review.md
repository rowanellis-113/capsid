# Compiler and sandbox review for v0.6.2

This review compares the v0.6.1 source tag (`372b2987`), the parent of PR #12 (`6902733e`), the merge (`4d540c25`) and the [development snapshot](../../data/runtime-source-manifest.json). It covers local x86-64 builds on Linux under WSL2 and Windows. The [sandbox design](../../design/runtime/worker-sunk-cross-platform-sandbox.md) and [local Host policy](../../reference/host-configuration.md#local-bytecode-compilation-in-v062) define the native contracts. No application JavaScript interface or workerd comparison changed.

## Native observations and permanent checks

| Contract | Baseline observation | Candidate observation and permanent assertion |
| --- | --- | --- |
| Linux compile descriptor ownership | An inheritable descriptor was open at compiler entry on all three baselines. The real worker closed it before reading source. | [Embedded worker test](../../../tests/test_embedded_worker_sandbox.cc) checks the descriptor at entry before Worker initialization and verifies the parent still owns it. The child must receive only the three redirected streams. |
| POSIX compilation deadline and cancellation | A child closed its streams and slept for 500 ms. With a 100 ms deadline the release and PR parent timed out in 100–101 ms. The merge returned a generic error after 501 ms. | The same probe timed out in 100–101 ms. The [embedded test](../../../tests/test_embedded_worker_sandbox.cc) rejects partial bytecode after early EOF. The [Host cache test](../../../tests/test_host_local_bytecode_cache.cc) cancels a running compiler. Both check for an unreaped child. |
| Windows effective write label | This check first appeared after v0.6.1. At the merge on code page 936, a valid Low label failed on a Unicode directory and a Unicode ancestor. An inherit-only Low label passed on an ASCII directory. | The candidate accepted both valid paths and rejected the inherit-only label. The [sandbox test](../../../tests/test_sandbox.cc) checks an existing directory and a new file under it against both labels. See the [Windows ACE flag rules](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-ace_header). |
| Local cache selection and diagnostics | v0.6.1 passed through the worker setting. The merge always required strict compilation. Both lacked a cache warning. | The [local cache integration test](../../../tests/test_local_bytecode_cache_e2e.mjs) observes the compiler arguments for omitted, on and off settings on Linux, forces compilation failure, checks a single warning without compiler stderr and compares the served response to raw source. Omission keeps strict compilation. |
| SDK packaging | The merge documented an unavailable in-tree target. v0.6.1 lacks the public compilation API and worker embedding entry points. | The [in-tree test target](../../../cmake/build_tests.cmake) links `capsid::runtime` and `Capsid::capsid_worker_core`. The [installed SDK consumer](../../../tests/package_consumer/CMakeLists.txt) links `Capsid::capsid_runtime`. Both C and C++ consumers completed a request with the installed Linux worker. |

## Verification scope

The candidate passed 11 targeted Linux tests and four Windows tests. The [public API driver](../../../tools/check-public-api.mjs) ran against the Linux candidate using inventory SHA-256 `efc67289b11caaec942e01561a76d94b4330af5f7c84a4af7709f28c7e92c496`. The table counts rules once across GET and POST. A dash means the family has no applicable rule. There were no approved deviations.

| Family | Standard | Capsid design | Prior repairs protected |
| --- | ---: | ---: | ---: |
| Request | 19/19 | 19/19 | 13/13 |
| Headers | 2/2 | 2/2 | 2/2 |
| Response | 5/5 | 5/5 | 5/5 |
| Body | 7/7 | 7/7 | 6/6 |
| Streams | 1/1 | 1/1 | — |
| Handler | — | 1/1 | — |
| Performance | 2/2 | 2/2 | 2/2 |
| Scheduler | — | 2/2 | 2/2 |
| AbortSignal | 3/3 | 3/3 | 3/3 |
| Blob | 1/1 | 1/1 | 1/1 |
| FormData | 2/2 | 2/2 | 2/2 |
| Total | 42/42 | 45/45 | 36/36 |

The release comparison used the prior Host helper built from tagged source. The public compiler entry point did not exist in that SDK. Published archive verification, native macOS, arm64, static musl, Windows Host shutdown and full release qualification remain outside the local evidence. Linux requires a working [close_range syscall](https://man7.org/linux/man-pages/man2/close_range.2.html) to start the compiler. The local Host can still serve source if compilation fails.
