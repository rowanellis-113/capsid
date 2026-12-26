"""Deterministic four-application mix shared by the live run and offline replay."""

import os
import random
import subprocess
from functools import cache
from pathlib import Path

from qps_control import DYNAMIC_API_QUERY, HONO_API_PATH, HONO_API_QUERY, WORKLOADS, expected_body

REPO = Path(__file__).resolve().parents[1]
ESBUILD = REPO / "node_modules/.bin" / ("esbuild.cmd" if os.name == "nt" else "esbuild")
GROUPS = 20
RULES = 21
FAMILIES = ("hono", "itty", "orders", "pricing")
HEADERS = {
    "Host": "bench.invalid",
    "User-Agent": "workerlet-loadgen/1.0",
    "Accept": "application/octet-stream",
    "X-Trace": "benchmark-fixed",
    "Accept-Encoding": "identity",
    "Cache-Control": "no-cache",
}
ROUTER = """export default {
  fetch(req, env) {
    const url = new URL(req.url);
    const [, prefix, app, ...path] = url.pathname.split('/');
    if (prefix !== '@workerlet' || !env[app]) return new Response('unknown', {status:404});
    url.pathname = '/' + path.join('/');
    return env[app].fetch(new Request(url, req));
  }
};
"""

WRAPPER = """
let visits = 0;
export default {
  async fetch(request, env) {
    const amount = Number(new URL(request.url).searchParams.get('amount') ?? '0');
    const fee = Math.floor(amount * RATE / 1000) + OFFSET;
    const response = await handler.fetch(request, env);
    const h = new Headers(response.headers);
    h.set('x-app', env.APP_ID);
    h.set('x-count', String(++visits));
    h.set('x-fee', String(fee));
    return new Response(response.body, {status: response.status, headers: h});
  }
};
"""


def app_id(index):
    return f"a{index:04d}"


def build_templates():
    if not ESBUILD.is_file():
        raise RuntimeError("Run npm ci at the repository root before building the workload")
    templates = []
    for project, entry in (("hono", "entry-default"), ("itty-router", "entry-router")):
        root = Path("examples", f"{project}-reference")
        if not (REPO / root / "node_modules" / project).is_dir():
            raise RuntimeError(f"Run npm ci --prefix {root} before building the workload")
        bundle = subprocess.check_output(
            [
                ESBUILD,
                root / "src" / f"{entry}.js",
                "--log-level=error",
                "--bundle",
                "--minify",
                "--keep-names",
                "--tree-shaking=true",
                "--format=iife",
                "--global-name=appBundle",
                "--platform=neutral",
                "--target=esnext",
            ],
            cwd=REPO,
        )
        templates.append(bundle.decode() + "\nconst handler = appBundle.default;\n")
    source = (REPO / "bench/bench-apps/qps-worker.mjs").read_text(encoding="utf-8")
    export = "export { qps_worker_src_default as default };"
    if source.count(export) != 1:
        raise ValueError("Update the density wrapper for the new orders entry point")
    templates.append(source.replace(export, "const handler = qps_worker_src_default;"))
    return templates


@cache
def price_rules(index):
    rng = random.Random(2026122400 + index)
    return tuple(
        tuple(
            (rng.randrange(3000, 8000), rng.randrange(10, 36), rng.randrange(100, 500))
            for _ in range(RULES)
        )
        for _ in range(GROUPS)
    )


def pricing_app(index):
    parts = []
    for g, group in enumerate(price_rules(index)):
        for j, (threshold, discount, fee) in enumerate(group):
            i = g * RULES + j
            parts.append(
                f"function price{i:05d}(amount) {{\n"
                f"  const discount = amount >= {threshold} ? Math.floor(amount * {discount} / 100) : 0;\n"
                f"  const payable = amount - discount + {fee};\n"
                f"  return payable + Math.floor(payable * 7 / 100);\n"
                "}\n"
            )
    parts.append("function quote(group, amount) {\n  switch (group) {\n")
    parts.extend(f"    case {g}: return calc{g:02d}(amount);\n" for g in range(GROUPS))
    parts.append("  }\n  throw Error('unknown group');\n}\n")
    for g in range(GROUPS):
        parts.append(f"function calc{g:02d}(amount) {{\n  let total = 0;\n")
        parts.extend(
            f"  total += price{j:05d}(amount);\n" for j in range(RULES * g, RULES * (g + 1))
        )
        parts.append("  return total;\n}\n")
    return (
        "".join(parts)
        + """let count = 0;
const handler = {
  async fetch(req, env) {
    const url = new URL(req.url);
    if (url.pathname !== '/quote') return new Response('ready');
    const group = Number(url.searchParams.get('g'));
    const amount = Number(url.searchParams.get('amount'));
    const total = quote(group, amount);
    return new Response([env.APP_ID, ++count, group, total].join('/'));
  }
};
"""
    )


def programs(templates, count):
    sources = {}
    for i in range(count):
        family = i % len(FAMILIES)
        source = pricing_app(i) if family == 3 else templates[family]
        sources[app_id(i)] = source + WRAPPER.replace("RATE", str(100 + i)).replace(
            "OFFSET", str(300 + 3 * i)
        )
    return sources


BODIES = {w: expected_body(w) for w in WORKLOADS}
BODIES_LEGACY = {w: expected_body(w, schema=4) for w in WORKLOADS}


def request_spec(i, turn, *, legacy=False):
    key = app_id(i)
    x = (turn - 1 + i) % 5
    amount = 1000 + (193 * i + 831 * turn) % 8000
    slug = str(amount)
    fee = amount * (100 + i) // 1000 + 300 + 3 * i
    bodies = BODIES_LEGACY if legacy else BODIES
    if i % 4 == 0:
        route, body = [
            ("/routing/users/" + slug, ('{"id":"' + slug + '"}').encode()),
            ("/bench/json", b'{"status":"ok","app":"hono","item":"benchmark","value":42}'),
            ("/bench/bytes", b"a" * 1024),
            ("/bench/stream", bodies["stream"]),
            ("/routing/assets/" + slug, ("/routing/assets/" + slug).encode()),
        ][x]
    elif i % 4 == 1:
        route, body = [
            ("/entry", b"itty-entry-ok"),
            ("/methods/get", b"GET"),
            ("/patterns/fixed", b'{"pattern":"fixed"}'),
            ("/patterns/optional/" + slug, ('{"id":"' + slug + '"}').encode()),
            ("/variant/name", b'{"variant":"router"}'),
        ][x]
    elif i % 4 == 2:
        workload = WORKLOADS[x]
        route = "/bench/" + workload
        if workload == "dynamic-api":
            route += "?" + DYNAMIC_API_QUERY
        if workload == "hono-api":
            route = HONO_API_PATH.removeprefix("/@workerlet/orders") + "?" + HONO_API_QUERY
        body = bodies[workload]
    else:
        x = (turn - 1 + i) % GROUPS
        route = f"/quote?g={x}"
        total = 0
        for threshold, rate, extra in price_rules(i)[x]:
            cost = amount + extra - (amount * rate // 100 if amount >= threshold else 0)
            total += cost * 107 // 100
        body = f"{key}/{turn}/{x}/{total}".encode()
    prefix = "/@capsid/" if legacy else "/@workerlet/"
    target = f"{prefix}{key}" + route + ("&" if "?" in route else "?") + "amount=" + slug
    return target, body, fee


SECOND = 1_000_000_000
WARM = 100
STACKS = ("workerlet", "workerd")
HISTORICAL_STACKS = ("capsid", "workerd")
FULL = ((32, 4), (128, 2), (256, 2))
SMOKE = ((4, 1),)


def trials(smoke, stacks=STACKS):
    for count, rounds in SMOKE if smoke else FULL:
        for number in range(1, rounds + 1):
            order = stacks if number % 2 else stacks[::-1]
            for position, stack in enumerate(order, 1):
                yield count, number, position, stack


def app_order(count, number, turn):
    order = list(range(count))
    random.Random(10000 * number + turn).shuffle(order)
    return order


def duration(smoke):
    return 2 if smoke else 60


def schedule(count, number, seconds, start):
    # Stagger one request per app per second, independent of service speed.
    order = app_order(count, number, 0)
    for second in range(seconds):
        for slot, i in enumerate(order):
            yield i, WARM + 1 + second, start + second * SECOND + slot * SECOND // count
