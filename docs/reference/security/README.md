# Security and Sandbox Reference

Capability policy, built-in module grants, Trusted Binding permissions, and Linux kernel sandboxing boundaries.

| Document | Scope |
| --- | --- |
| [Capability policy](capability-policy.md) | Deny-by-default egress, built-in module allowlists, filesystem/storage/env policies, and runtime identity |
| [Module permissions](module-permissions.md) | Per-module permission rules, `capsid:*` capability gates, and permanently disabled `tjs:*` modules |
| [Binding permissions](binding-permissions.md) | Grantable Binding capabilities, origin isolation, and native operation gates |
| [Linux sandbox](linux-sandbox.md) | Namespaces, Landlock, seccomp-bpf, `PR_SET_NO_NEW_PRIVS`, `RLIMIT`, and `cgroup v2` enforcement |

Back to [Reference index](../README.md) · [Documentation index](../../README.md) · [Security policy](../../../SECURITY.md).
