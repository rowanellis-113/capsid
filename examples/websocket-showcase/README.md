# WebSocket example

Try inbound upgrades, outbound connections and HTTP fallback. Run the
commands from the repository root. On Linux and WSL use a directory you
own with regular files for the app and its manifest.

## Run locally

```sh
workerlet \
  --app-dir ./examples/websocket-showcase \
  --listen 127.0.0.1:8080 \
  --ready-fd 1
```

In a second terminal, run the zero-dependency Python 3 verifier (which starts a
local RFC 6455 echo & gzip fallback peer on `127.0.0.1:18099`, matching
`workerlet.json`'s `permissions.fetch.allow`):

```sh
python3 ./examples/websocket-showcase/verify.py --url http://127.0.0.1:8080
```

## Routes

| Route | What to check |
| --- | --- |
| `GET /` | List the available routes. |
| `WS /ws/echo` | Send text and binary frames, then close with code 4001. |
| `WS /ws/subprotocol` | Verify the negotiated protocol in the 101 response. |
| `WS /ws/half-open` | Read the last message after the client sends Close. |
| `WS /ws/delayed-accept` | Check the order of messages queued before `accept()`. |
| `WS /ws/blob-mode` | Read a Blob and verify its digest. |
| `GET /ws/outbound` | Connect to the allowed peer and check the denied port. |
| `GET /ws/upgrade-fallback` | Decode a gzip HTTP 200 response to an Upgrade request. |
| `GET /ws/error-cases` | Check invalid response bodies, close codes and binary modes. |

[WebSocket guide](../../docs/guides/use-websockets.md) ·
[Echo with a background task](../module-worker/README.md)
