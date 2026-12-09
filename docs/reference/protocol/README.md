# Wire Protocol and WebSocket Reference

Normative IPC wire contract between `capsid-host` and `capsid-worker`, plus WebSocket compatibility semantics.

| Document | Scope |
| --- | --- |
| [FetchRPC v4 contract](fetchrpc-v4.md) | Frame layout, Hello v4 negotiation (A2 & Module Worker extensions), Upgrade handshake, CDP inspector (`29..31`) & tail lifecycle (`32`) frames, Ping/Pong, test vectors, and preserved anchors |
| [FetchRPC v4 duplex channels (A2)](fetchrpc-v4-channels.md) | Channel identity and lifecycle, A2 frame table, credits/buffering, sequencing, confirmation amendment, close codes, and error table |
| [WebSocket semantics](websocket-semantics.md) | Inbound/outbound WebSocket behavior, handshake gates, framing ownership, and compatibility evidence |

Back to [Reference index](../README.md) · [Documentation index](../../README.md).
