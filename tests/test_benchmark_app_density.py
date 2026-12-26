"""Permanent checks for the standalone application-density observation contract."""

import copy
import hashlib
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))

import app_density_report as report
import app_density_workload as work
from app_density_probe import prepare


def smoke_record():
    count = 4
    second = work.SECOND
    span = work.duration(True)
    members = [{"pid": 10 + i, "start": 10 + i, "pss_kb": 1024} for i in range(5)]

    def sample(due):
        return {
            "processes": copy.deepcopy(members),
            "pss_kb": 5120,
            "due": due,
            "before": due,
            "after": due,
        }

    start = 20 * second
    row = {
        "stack": "workerlet",
        "count": count,
        "round": 1,
        "position": 1,
        "port": 8080,
        "processCount": 5,
        "cleanup": {"processes": members, "ownedPidsRemaining": 0},
        "config": json.dumps(
            {
                "capacity": {"workersTotal": 4},
                "listeners": [{"tcp": "127.0.0.1:8080", "routing": {"mode": "path"}}],
            }
        ),
        "first": [sample(s * second) for s in range(2, 7)],
        "warm": [sample(s * second) for s in range(9, 14)],
        "beginNs": start,
        "active": [sample(start + s * second + second // 2) for s in range(span)],
        "postCheck": sample(start + (span + 1) * second),
        "responses": [],
    }

    def append(i, turn, due):
        _, body, fee = work.request_spec(i, turn)
        row["responses"].append(
            [
                turn,
                i,
                work.app_id(i),
                str(turn),
                str(fee),
                200,
                hashlib.sha256(body).hexdigest(),
                due,
                due,
                due + 1_000_000,
            ]
        )

    for turn in range(1, 101):
        for i in work.app_order(count, 1, turn):
            append(i, turn, second // 2 if turn == 1 else 7 * second)
    for args in work.schedule(count, 1, span, start):
        append(*args)
    for i in work.app_order(count, 1, 103):
        append(i, 103, start + 2 * second)
    return row


class AppDensity(unittest.TestCase):
    def test_protocol(self):
        keys = list(work.trials(False))
        self.assertEqual(len(keys), 16)
        self.assertEqual(sum(n * (101 + 60) for n, *_ in keys), 288512)
        for n, rounds in [(32, 4), (128, 2), (256, 2)]:
            for stack in ("workerlet", "workerd"):
                roles = [p for count, _, p, s in keys if count == n and s == stack]
                self.assertEqual(roles.count(1), rounds // 2)
                self.assertEqual(roles.count(2), rounds // 2)

    def test_route_coverage(self):
        first = work.programs(["hono", "itty", "orders"], 4)
        larger = work.programs(["hono", "itty", "orders"], 8)
        self.assertEqual(len(set(larger.values())), 8)
        self.assertTrue(first.items() <= larger.items())
        self.assertEqual(first["a0003"].count("function price"), 420)
        for i in range(4):
            routes = [work.request_spec(i, t)[0].split("amount=")[0] for t in range(1, 101)]
            if i == 3:
                self.assertEqual(len(set(routes)), 20)
            else:
                self.assertGreaterEqual(len(set(routes)), 5)
        self.assertEqual(work.request_spec(0, 1)[1], b'{"id":"1831"}')
        self.assertEqual(work.request_spec(1, 1)[1], b"GET")
        self.assertEqual(work.request_spec(2, 1)[1], b"b" * 341 + b"c" * 341 + b"d" * 342)

    def test_identical_sources_and_ingress(self):
        sources = work.programs(["a", "b", "c"], 4)
        bins = {s: s for s in ("workerlet", "workerlet-core", "workerd")}
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for name in work.STACKS:
                base = root / name
                base.mkdir()
                prepare(base, name, 8080, sources, bins)
            config = json.loads((root / "workerlet/host.json").read_bytes())
            self.assertEqual(len(config["listeners"]), 1)
            server = (root / "workerd/config.capnp").read_text()
            self.assertEqual(server.count("address="), 1)
            self.assertEqual(server.count("worker=("), 5)
            for app, source in sources.items():
                deployment = root / "workerlet/apps" / app / "v1"
                self.assertEqual((deployment / "bundle.mjs").read_text(), source)
                self.assertEqual((root / "workerd" / (app + ".mjs")).read_text(), source)
                self.assertIn(f'name="APP_ID",text="{app}"', server)
                config = json.loads((deployment / "workerlet.json").read_bytes())
                self.assertEqual(config["permissions"]["env"]["APP_ID"]["value"], app)
                self.assertEqual(config["pool"], {"workers": 1})

    def test_staggered_sends(self):
        wave = list(work.schedule(128, 1, 2, 0))
        self.assertEqual(len(wave), 256)
        self.assertEqual([v[2] for v in wave], [j * work.SECOND // 128 for j in range(256)])
        self.assertEqual({v[0] for v in wave[:128]}, set(range(128)))
        self.assertEqual([v[0] for v in wave[:128]], [v[0] for v in wave[128:]])

    def test_replay(self):
        def validate(row):
            return report.validate(row, 4, 1, 1, "workerlet", 2)

        row = smoke_record()
        stats = validate(row)
        self.assertEqual(stats["scheduled"], 8)
        self.assertEqual(stats["activeMiB"], 5)
        self.assertEqual(stats["p99Ms"], 1)
        for name, alter in [
            ("missing continuity", lambda v: v["responses"].pop()),
            ("wrong body", lambda v: v["responses"][1].__setitem__(6, "wrong")),
            ("wrong application", lambda v: v["responses"][4].__setitem__(2, "a0009")),
            ("reset counter", lambda v: v["responses"][-1].__setitem__(3, "1")),
            ("send gap", lambda v: v["responses"][400].__setitem__(7, 1)),
            ("missing sample", lambda v: v["active"].pop()),
            ("replaced process", lambda v: v["first"][0]["processes"][0].update(start=999)),
            ("incorrect PSS", lambda v: v["warm"][4].update(pss_kb=1)),
            ("wrong round", lambda v: v.update(round=2)),
            ("cleanup", lambda v: v["cleanup"].update(ownedPidsRemaining=1)),
        ]:
            with self.subTest(name=name):
                bad = copy.deepcopy(row)
                alter(bad)
                self.assertRaises(ValueError, validate, bad)
        data = report.summarize([stats, dict(stats, stack="workerd")], True)
        self.assertNotIn("linearEstimate", data)
        self.assertFalse(data["publicationEligible"])

    def test_fixed_cost_and_slope(self):
        model = report.fit([(32, 144), (128, 336), (256, 592)])
        self.assertAlmostEqual(model["fixedMiB"], 80)
        self.assertAlmostEqual(model["perAppMiB"], 2)
        self.assertAlmostEqual(model["estimatedApps"], 984)
        self.assertAlmostEqual(model["lastTwoPointsApps"], 984)
        self.assertRaises(ValueError, report.fit, [(32, 50), (128, 45), (256, 40)])


if __name__ == "__main__":
    unittest.main()
