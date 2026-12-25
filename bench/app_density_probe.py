"""Managed Host and workerd adapters for the independent application benchmark."""

import hashlib
import http.client
import json
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from app_density_workload import (
    HEADERS,
    ROUTER,
    SECOND,
    WARM,
    app_id,
    app_order,
    request_spec,
    schedule,
)
from density_control import WorkerdReadyLog
from density_probe import (
    admin_listener_ready,
    admin_request,
    deployment_operation_id,
    deployment_operation_ready,
    write_json,
)
from measurement_runtime import OwnedProcess, PortAllocator


def prepare(base, stack, port, bundles, bins):
    if stack == "workerlet":
        for key in ["run", "state", "apps", "secrets"]:
            (base / key).mkdir()
        for app, src in bundles.items():
            path = base / "apps" / app / "v1"
            path.mkdir(parents=True)
            (base / "secrets" / app).mkdir()
            (path / "bundle.mjs").write_text(src, encoding="utf-8")
            write_json(
                path / "workerlet.json",
                {
                    "apiVersion": "workerlet/app-v3",
                    "pool": {"workers": 1},
                    "permissions": {"env": {"APP_ID": {"value": app}}},
                },
            )
        cfg = {
            "apiVersion": "workerlet/host-v2",
            "capacity": {"workersTotal": len(bundles)},
            "permissions": {"environmentNames": ["APP_ID"]},
            "paths": {
                "applications": str(base / "apps"),
                "state": str(base / "state"),
                "secrets": str(base / "secrets" / "{application}"),
            },
            "admin": {"unix": str(base / "run/admin.sock")},
            "listeners": [
                {
                    "name": "density",
                    "tcp": f"127.0.0.1:{port}",
                    "publicOrigin": "http://bench.invalid",
                    "trusted": False,
                    "routing": {"mode": "path"},
                }
            ],
        }
        write_json(base / "host.json", cfg)
        return [
            str(bins["workerlet"]),
            "--mode",
            "managed",
            "--host-config",
            str(base / "host.json"),
            "--worker",
            str(bins["workerlet-core"]),
        ]
    (base / "router.mjs").write_text(ROUTER, encoding="utf-8")
    targets = []
    services = []
    for app, src in bundles.items():
        leaf = app + ".mjs"
        (base / leaf).write_text(src, encoding="utf-8")
        targets.append(f'(name="{app}",service="{app}")')
        services.append(
            f'(name="{app}",worker=(compatibilityDate="2026-08-20",modules=[(name="main",esModule=embed "{leaf}")],bindings=[(name="APP_ID",text="{app}")]))'
        )
    services.append(
        '(name="gateway",worker=(compatibilityDate="2026-08-20",modules=[(name="main",esModule=embed "router.mjs")],bindings=['
        + ",".join(targets)
        + "]))"
    )
    config = (
        'using Workerd = import "/workerd/workerd.capnp";\n'
        + "const config :Workerd.Config = (services=["
        + ",\n".join(services)
        + "], sockets=["
        + f'(name="s0",address="127.0.0.1:{port}",http=(),service="gateway")]);\n'
    )
    (base / "config.capnp").write_text(config, encoding="utf-8")
    return [str(bins["workerd"]), "serve", str(base / "config.capnp"), "--control-fd=1"]


def wait_ready(tree, base, stack, port, log, deadline, apps):
    def wait_for(fn):
        while time.monotonic() < deadline and tree.alive():
            if fn():
                return
            time.sleep(0.01)
        raise RuntimeError("service readiness failed")

    if stack == "workerlet":
        admin = base / "run/admin.sock"
        wait_for(lambda: admin_listener_ready(admin, deadline))
        for app in apps:
            op = deployment_operation_id(
                admin_request(
                    admin,
                    "POST",
                    "/v1/deploy",
                    json.dumps({"app": app, "version": "v1"}).encode(),
                    accepted=(202,),
                )
            )
            wait_for(lambda op=op: deployment_operation_ready(admin, op))
            if json.loads(admin_request(admin, "GET", "/v1/apps/" + app)).get("active") is not True:
                raise RuntimeError("app not active")
    else:
        ctl = WorkerdReadyLog(log, [port])
        wait_for(ctl.poll)
    wait_for(lambda: tree.listeners_owned([port]))
    members = tree.pin_members()
    if len(members) != (len(apps) + 1 if stack == "workerlet" else 1):
        raise RuntimeError(f"unexpected service tree {len(members)}")
    return len(members)


def until(due):
    delay = due - time.monotonic_ns()
    if delay > 0:
        time.sleep(delay / SECOND)


def request(port, i, turn, spec, due=None):
    target, expected, fee = spec
    start = time.monotonic_ns()
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    try:
        conn.request("GET", target, headers=HEADERS)
        reply = conn.getresponse()
        body = reply.read(len(expected) + 1)
        done = time.monotonic_ns()
        headers = [reply.getheader(k) for k in ("x-app", "x-count", "x-fee")]
        if headers != [app_id(i), str(turn), str(fee)] or reply.status != 200 or body != expected:
            raise RuntimeError(f"Invalid response for {target}, turn {turn}, status {reply.status}")
        return [
            turn,
            i,
            *headers,
            reply.status,
            hashlib.sha256(body).hexdigest(),
            due if due is not None else start,
            start,
            done,
        ]
    finally:
        conn.close()


def capture(tree, due):
    until(due)
    before = time.monotonic_ns()
    sample = tree.sample()
    return dict(sample, due=due, before=before, after=time.monotonic_ns())


def drive(tree, port, row, seconds):
    count, number = row["count"], row["round"]
    trace = row["responses"]
    stop = time.monotonic() + 300 + seconds

    def wave(turn):
        for i in app_order(count, number, turn):
            if time.monotonic() > stop:
                raise RuntimeError("Application conditioning timed out")
            trace.append(request(port, i, turn, request_spec(i, turn)))

    for turn in range(1, WARM + 1):
        wave(turn)
        if turn in (1, WARM):
            key = "first" if turn == 1 else "warm"
            row[key] = [capture(tree, time.monotonic_ns() + SECOND) for _ in range(5)]

    # Compute expected payloads outside the timed window.
    plan = {(i, t): request_spec(i, t) for i, t, _ in schedule(count, number, seconds, 0)}
    with ThreadPoolExecutor(max_workers=8) as client, ThreadPoolExecutor(max_workers=1) as observer:
        start = time.monotonic_ns() + 200_000_000
        row["beginNs"] = start

        def monitor():
            return [capture(tree, start + s * SECOND + SECOND // 2) for s in range(seconds)]

        samples = observer.submit(monitor)
        jobs = []
        for i, turn, due in schedule(count, number, seconds, start):
            until(due)
            jobs.append(client.submit(request, port, i, turn, plan[i, turn], due))
        trace.extend(job.result() for job in jobs)
        row["active"] = samples.result()
        until(start + seconds * SECOND)
    wave(WARM + seconds + 1)
    row["postCheck"] = tree.sample()
    if not tree.listeners_owned([port]):
        raise RuntimeError("Service listener changed")


def run_trial(folder, bins, cpus, bundles, seconds, number, position, stack):
    folder.mkdir()
    log = folder / "service.log"
    row = {
        "count": len(bundles),
        "stack": stack,
        "round": number,
        "position": position,
        "responses": [],
        "columns": [
            "turn",
            "index",
            "app",
            "count",
            "fee",
            "status",
            "bodySHA256",
            "dueNs",
            "startNs",
            "doneNs",
        ],
    }
    with (
        tempfile.TemporaryDirectory(prefix="apps-") as temp,
        PortAllocator().allocate(1) as lease,
        log.open("wb") as output,
    ):
        root = Path(temp)
        port = lease.ports[0]
        cmd = prepare(root, stack, port, bundles, bins)
        row["port"] = port
        row["config"] = (
            root / ("host.json" if stack == "workerlet" else "config.capnp")
        ).read_text(encoding="utf-8")
        lease.release()
        start = time.monotonic()
        tree = OwnedProcess(["taskset", "-c", cpus, *cmd], stdout=output)
        try:
            row["processCount"] = wait_ready(tree, root, stack, port, log, start + 120, bundles)
            row["readySeconds"] = time.monotonic() - start
            drive(tree, port, row, seconds)
        finally:
            row["cleanup"] = tree.close()
            write_json(folder / "observations.json", row, compact=True)
    return row
