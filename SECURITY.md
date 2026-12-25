# Security policy

[Report a vulnerability privately](https://github.com/rowanellis-113/workerlet/security/advisories/new).
Keep technical details out of public issues, pull requests and benchmark logs.
If private reporting is unavailable, open an issue requesting a private contact
without describing the defect.

## Privately Reporting Vulnerabilities

Include the affected revision, platform, build options, prerequisites, minimal
steps and impact. Describe any required grants or Host settings. Remove secrets
from logs and traces. Mention mitigations and your preferred disclosure timeline.

Maintainers coordinate reproduction, repair, regression tests and disclosure.
There is no fixed response time. Allow time for users to deploy the fix before
publishing technical details.

## Supported Scope

Security fixes target the current workerlet v0.7 code line (C ABI v8, FetchRPC v4).
Older versions have no long-term maintenance commitment.

Report defects in IPC, worker lifetime, permission checks, network policy,
sandbox integration, artifact verification, Host configuration, credentials,
the Admin API or release recovery. Operators manage TLS, gateways, firewalls,
secret rotation and OS hardening. Reports about how workerlet interacts with
those systems are welcome.

## Minimum Requirements for Deployers

Use a managed Linux Host for untrusted multi-tenant workloads. Local
`--app-dir` runs and debugging require trusted code. Check the
[platform matrix](docs/reference/platform-support.md) for native strict
mode on Linux, macOS and Windows.

- Enable `strict_sandbox` explicitly. Verify `WORKERLET_EVENT_READY.flags`
  before scheduling work. Replace a worker after a protocol error, exit
  or synchronous CPU timeout.
- Limit grants in both `workerlet/host-v2` and `workerlet/app-v3`. Restrict outbound
  hostnames, resolved addresses, redirects and network access at the OS level.
- Enforce Linux cgroup v2 worker and tenant memory budgets. Set the PID limit
  through `cgroup_pids_max` in the SDK or a delegated parent's `pids.max`.
- Load only Host-verified bytecode from a trusted compiler with the matching
  build identity.
- Keep `WORKERLET_ENABLE_DEBUGGER`, `--inspect*` and
  `WORKERLET_CONTAINER_INSPECT_BRIDGE` off in production. CDP gives the attached
  client access to code and memory. Restrict it to a trusted local environment.

[Capability policy](docs/reference/security/capability-policy.md) · [Linux sandbox](docs/reference/security/linux-sandbox.md)
