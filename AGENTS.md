# Project development principles

1. Remove obsolete interfaces and behavior outright. Do not add compatibility layers, migration scripts or fallback paths.
2. Choose the simplest implementation that meets the current requirements. Add abstractions and configuration only when a concrete requirement calls for them.
3. Build the system in layers. Get the smallest end-to-end implementation working first, then extend it. Keep working components in place until an actual requirement justifies replacing them.
4. Keep components modular and give each one a clear responsibility.
5. Prefer mature, actively maintained third-party libraries. Reimplement their functionality only for a compelling reason.
6. Check what the project's existing dependencies can do before adding a package or writing custom code. Verify their capabilities directly.
7. Make architectural decisions that will hold up over time. Reject temporary designs that defer a known problem.
8. Study how established products solve the same problem and use patterns that have proved effective in practice.
9. Write project documentation, READMEs, code comments, and user-facing messages in English. Preserve the original text of test vectors, encoding tables, and historical evidence. Provide English translations when documenting that evidence.
10. Follow applicable standards for workerlet's default API behavior. When workerd diverges from a standard, discuss the difference and its impact on applications during design review. Match workerd's API capabilities within the project's scope. When an existing workerlet API serves the same use case better, keep it and document the trade-off.
11. For every change to observable public behavior, name the affected contract, its standard or workerlet design reference, and the permanent assertion that distinguishes the expected outcome. Verify repairs on the prior release and the candidate. Include confirmed differences, approved deviations and missing evidence in the release review. Follow the [public API qualification process](docs/reference/web-conformance.md#qualifying-public-api-changes).
