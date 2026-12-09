#!/usr/bin/env python3
"""Zero-dependency end-to-end verifier for examples/module-worker (capsid/app-v3)."""

import argparse
import base64
import hashlib
import http.server
import json
import os
import socket
import struct
import sys
import threading
import time
import urllib.parse
import urllib.request

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def ws_accept(key: str) -> str:
    return base64.b64encode(hashlib.sha1((key + WS_GUID).encode("ascii")).digest()).decode("ascii")


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("socket closed unexpectedly")
        buf.extend(chunk)
    return bytes(buf)


def send_ws_frame(sock: socket.socket, opcode: int, payload: bytes) -> None:
    header = bytearray([0x80 | (opcode & 0x0F)])
    length = len(payload)
    if length < 126:
        header.append(0x80 | length)
    elif length < 65536:
        header.append(0x80 | 126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(0x80 | 127)
        header.extend(struct.pack("!Q", length))
    mask = os.urandom(4)
    header.extend(mask)
    body = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
    sock.sendall(bytes(header) + body)


def recv_ws_message(sock: socket.socket):
    while True:
        first_two = recv_exact(sock, 2)
        opcode = first_two[0] & 0x0F
        masked = bool(first_two[1] & 0x80)
        length = first_two[1] & 0x7F
        if length == 126:
            length = struct.unpack("!H", recv_exact(sock, 2))[0]
        elif length == 127:
            length = struct.unpack("!Q", recv_exact(sock, 8))[0]
        mask = recv_exact(sock, 4) if masked else b""
        payload = recv_exact(sock, length)
        if masked:
            payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        if opcode == 0x9:
            send_ws_frame(sock, 0xA, payload)
            continue
        if opcode == 0xA:
            continue
        return opcode, payload


def ws_connect(host: str, port: int, path: str) -> socket.socket:
    sock = socket.create_connection((host, port), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode("ascii")
    req = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: {host}:{port}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    ).encode("ascii")
    sock.sendall(req)
    raw = bytearray()
    while b"\r\n\r\n" not in raw:
        chunk = sock.recv(4096)
        if not chunk:
            raise EOFError("handshake closed before headers")
        raw.extend(chunk)
    head = bytes(raw).split(b"\r\n\r\n", 1)[0].decode("iso-8859-1")
    lines = head.split("\r\n")
    assert " 101 " in lines[0], f"expected 101, got {lines[0]}"
    headers = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip()
    assert headers.get("sec-websocket-accept") == ws_accept(key), headers
    return sock


class LocalWebhookServer:
    """Loopback HTTP server on 127.0.0.1:18109 capturing ctx.waitUntil() webhooks."""

    def __init__(self, port=18109):
        self.events = []
        self._lock = threading.Lock()
        self._event = threading.Event()
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(length).decode("utf-8") if length else "{}"
                with parent._lock:
                    parent.events.append(json.loads(body))
                    parent._event.set()
                reply = b'{"received":true}'
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(reply)))
                self.end_headers()
                self.wfile.write(reply)

            def log_message(self, format, *args):
                pass

        class ReusableHTTPServer(http.server.ThreadingHTTPServer):
            allow_reuse_address = True

        self._server = ReusableHTTPServer(("127.0.0.1", port), Handler)
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)

    def start(self):
        self._thread.start()

    def stop(self):
        self._server.shutdown()
        self._server.server_close()
        self._thread.join(timeout=2)

    def wait_for_event(self, event_id: str, timeout: float = 5.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self._lock:
                for ev in self.events:
                    if ev.get("eventId") == event_id:
                        return ev
                self._event.clear()
            self._event.wait(timeout=0.05)
        return None


def http_request_json(url: str, method: str = "GET", body=None, timeout: float = 10.0):
    data = None
    headers = {}
    if body is not None:
        if isinstance(body, str):
            data = body.encode("utf-8")
            headers["Content-Type"] = "text/plain"
        else:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.status, json.loads(resp.read().decode("utf-8"))


def poll_audit_entry(base: str, event_id: str, timeout: float = 5.0):
    deadline = time.monotonic() + timeout
    q = urllib.parse.urlencode({"id": event_id})
    while time.monotonic() < deadline:
        status, data = http_request_json(f"{base}/wait-until/status?{q}")
        if status == 200 and data.get("found") is True:
            return data["entry"]
        time.sleep(0.05)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--url",
        default="http://127.0.0.1:8080",
        help="Base URL of the running capsid-host (default: http://127.0.0.1:8080)",
    )
    args = parser.parse_args()
    parsed = urllib.parse.urlparse(args.url)
    host = parsed.hostname or "127.0.0.1"
    port = parsed.port or 8080
    base = f"http://{host}:{port}"

    webhook = LocalWebhookServer(18109)
    webhook.start()
    try:
        # 1. Index + navigator.userAgent
        status, idx = http_request_json(f"{base}/")
        assert status == 200 and idx.get("userAgent") == "capsid-runtime", idx
        assert len(idx.get("routes", [])) == 5, idx
        print("[PASS] GET / (route index & navigator.userAgent)")

        # 2. GET /env (C++ bodyless fast path) + POST /env (JS bodied slow path)
        status, env_get = http_request_json(f"{base}/env", method="GET")
        assert status == 200 and env_get.get("ok") is True, env_get
        status, env_post = http_request_json(f"{base}/env", method="POST", body="bodied-slow-path")
        assert (
            status == 200
            and env_post.get("ok") is True
            and env_post["checks"]["sameEnvAsPrevious"] is True
        ), env_post
        print("[PASS] GET /env + POST /env (stable frozen env, secrets, envName & hyphenated ID)")

        # 3. GET /ctx twice to verify fresh per-request ctx + stale cross-request rejection
        status, ctx1 = http_request_json(f"{base}/ctx")
        assert status == 200 and ctx1.get("ok") is True, ctx1
        status, ctx2 = http_request_json(f"{base}/ctx")
        assert (
            status == 200
            and ctx2.get("ok") is True
            and ctx2.get("hadPreviousCtx") is True
            and ctx2["checks"]["staleCtxRejected"] is True
        ), ctx2
        print("[PASS] GET /ctx x2 (ExecutionContext lifecycle, brand checks, stale rejection)")

        # 4. POST /wait-until: returns 202 before background work finishes, then webhook + audit complete
        event_id = "tail-demo-1"
        t0 = time.monotonic()
        status, accepted = http_request_json(
            f"{base}/wait-until",
            method="POST",
            body={
                "id": event_id,
                "delayMs": 180,
                "webhook": "http://127.0.0.1:18109/webhook",
            },
        )
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        assert status == 202 and accepted.get("accepted") is True, (status, accepted)
        assert elapsed_ms < 150.0, f"POST /wait-until waited for tail ({elapsed_ms:.1f} ms)"

        hook_ev = webhook.wait_for_event(event_id, timeout=5.0)
        assert (
            hook_ev is not None
            and hook_ev.get("origin") == "https://api.capsid.example"
            and hook_ev.get("kind") == "waitUntil-tail"
        ), hook_ev

        audit_entry = poll_audit_entry(base, event_id, timeout=5.0)
        assert (
            audit_entry is not None
            and audit_entry.get("kind") == "http-tail"
            and audit_entry.get("webhookStatus") == 200
            and len(audit_entry.get("digest", "")) == 64
        ), audit_entry
        print(
            f"[PASS] POST /wait-until ({elapsed_ms:.1f} ms immediate 202 + background webhook & signed audit)"
        )

        # 5. WS /ws-tail: dual-branch 101 WebSocketPair + ctx.waitUntil() owner split
        ws_event_id = "ws-tail-demo-1"
        sock = ws_connect(host, port, f"/ws-tail?id={ws_event_id}")
        try:
            send_ws_frame(sock, 0x1, b"hello-module-worker")
            op, data = recv_ws_message(sock)
            assert op == 0x1 and data == f"ws-tail:{ws_event_id}:hello-module-worker".encode(
                "utf-8"
            ), (op, data)
            ws_audit = poll_audit_entry(base, ws_event_id, timeout=5.0)
            assert (
                ws_audit is not None
                and ws_audit.get("kind") == "ws-upgrade-tail"
                and len(ws_audit.get("digest", "")) == 64
            ), ws_audit
            send_ws_frame(sock, 0x8, struct.pack("!H", 1000))
        finally:
            sock.close()
        print("[PASS] WS /ws-tail (101 WebSocketPair + independent ctx.waitUntil() audit tail)")

        print("ALL MODULE WORKER SHOWCASE CHECKS PASSED (5/5)")
    finally:
        webhook.stop()


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
