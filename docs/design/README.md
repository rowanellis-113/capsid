# Design

Choose a subsystem to see how it works and which tests cover it.
For setup instructions, use the [guides](../guides/README.md).

| Subsystem | Key decisions |
| --- | --- |
| [Runtime](runtime/README.md) | Worker startup, JavaScript engine, Web APIs, Node.js compatibility and native sandboxing |
| [Host](host/README.md) | Routing, configuration, process pools and resource limits |
| [Trusted Bindings](bindings/README.md) | Which runtime holds a resource and how applications call it |
| [Debugger](debugger/README.md) | How DevTools attaches to one local worker |

[Documentation](../README.md) · [Planned work](../../ROADMAP.md)
