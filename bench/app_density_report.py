"""Replay application density records and separate measurements from projections."""

import hashlib
import json
import math
import statistics

from app_density_workload import (
    HISTORICAL_STACKS,
    SECOND,
    STACKS,
    WARM,
    app_id,
    app_order,
    duration,
    request_spec,
    schedule,
    trials,
)
from density_evidence import identity, integer, require
from perf_evidence import read_json, sha256

PHASES = ("firstMiB", "warmMiB", "activeMiB", "highestSampleMiB")
BUDGET_MIB = 2048


def trial_name(count, number, position, stack):
    return f"{count}-{number}-{position}-{stack}"


def percentile(values, p):
    return sorted(values)[math.ceil(len(values) * p / 100) - 1]


def verify_responses(row, count, number, seconds, *, legacy=False):
    trace = row["responses"]
    end = WARM + seconds + 1
    start = integer(row["beginNs"], "window start")
    require(len(trace) == count * end, "missing or extra responses")
    durations = [[] for _ in range(count)]
    lag = []

    def check(i, turn, slot, due=None):
        recorded = trace[(turn - 1) * count + slot]
        _, body, fee = request_spec(i, turn, legacy=legacy)
        expected = [turn, i, app_id(i), str(turn), str(fee), 200, hashlib.sha256(body).hexdigest()]
        require(
            recorded[:-3] == expected, f"wrong response, routing or counter at turn {turn}, app {i}"
        )
        planned, sent, done = recorded[-3:]
        require(0 < planned <= sent < done, "invalid request times")
        if due is not None:
            require(planned == due, "changed active schedule")
            durations[i].append((done - due) / 1e6)
            lag.append((sent - due) / 1e6)
        elif turn == end:
            require(sent >= start + seconds * SECOND, "early continuity check")
        else:
            require(done < start, "conditioning overlaps traffic")

    for turn in [*range(1, WARM + 1), end]:
        for slot, i in enumerate(app_order(count, number, turn)):
            check(i, turn, slot)
    for j, (i, turn, due) in enumerate(schedule(count, number, seconds, start)):
        check(i, turn, j % count, due)
    times = [v for app in durations for v in app]
    return {
        "responses": len(trace),
        "scheduled": len(times),
        "p95Ms": percentile(times, 95),
        "p99Ms": percentile(times, 99),
        "worstAppP95Ms": max(percentile(app, 95) for app in durations),
        "dispatchP99Ms": percentile(lag, 99),
    }


def verify_memory(row, count, stack, seconds):
    pinned = sorted(identity(p) for p in row["cleanup"]["processes"])
    required = count + 1 if stack in ("workerlet", "capsid") else 1
    require(row["cleanup"]["ownedPidsRemaining"] == 0, "incomplete cleanup")
    require(
        len(pinned) == len(set(pinned)) == required == row["processCount"],
        "unexpected process count",
    )

    def reading(sample):
        parts = sample["processes"]
        require(sorted(identity(p) for p in parts) == pinned, "changed process identity")
        total = sum(integer(p["pss_kb"], "individual PSS") for p in parts)
        require(total == sample["pss_kb"], "incorrect service PSS")
        return total / 1024

    def samples(tag, n):
        require(len(row[tag]) == n, f"wrong number of {tag} samples")
        values = []
        previous = 0
        for pos, s in enumerate(row[tag]):
            due = s["due"]
            if tag == "active":
                require(due == row["beginNs"] + pos * SECOND + SECOND // 2, "shifted active sample")
            elif pos:
                require(due >= previous + SECOND, "early idle sample")
            require(due <= s["before"] <= s["after"] < due + SECOND, "missed memory sample")
            previous = s["after"]
            values.append(reading(s))
        return values

    first, warm, active = samples("first", 5), samples("warm", 5), samples("active", seconds)
    reading(row["postCheck"])
    for phase, turn in (("first", 1), ("warm", WARM)):
        require(
            row[phase][0]["due"] >= row["responses"][turn * count - 1][-1] + SECOND,
            "early snapshot",
        )
        require(
            row[phase][-1]["after"] <= row["responses"][turn * count][-2],
            "snapshot overlaps requests",
        )
    return {
        "firstMiB": statistics.median(first),
        "warmMiB": statistics.median(warm),
        "activeMiB": statistics.median(active),
        "highestSampleMiB": max(active),
    }


def validate(row, count, number, position, stack, seconds, *, legacy=None):
    key = (count, number, position, stack)
    require(
        tuple(row[k] for k in ("count", "round", "position", "stack")) == key, "misplaced trial"
    )
    use_legacy = (stack == "capsid") if legacy is None else legacy
    addr = f"127.0.0.1:{row['port']}"
    if stack in ("workerlet", "capsid"):
        config = json.loads(row["config"])
        listeners = config["listeners"]
        require(
            config["capacity"] == {"workersTotal": count}
            and len(listeners) == 1
            and listeners[0]["tcp"] == addr
            and listeners[0]["routing"] == {"mode": "path"},
            "invalid Host layout",
        )
    else:
        config = row["config"]
        require(
            config.count("address=") == 1
            and f'address="{addr}",http=(),service="gateway"' in config
            and config.count("worker=(") == count + 1,
            "invalid workerd layout",
        )
        for i in range(count):
            key_id = app_id(i)
            require(
                f'(name="{key_id}",service="{key_id}")' in config
                and f'embed "{key_id}.mjs"' in config
                and f'APP_ID",text="{key_id}"' in config,
                "missing workerd deployment",
            )
    return {
        "trial": trial_name(*key),
        "apps": count,
        "stack": stack,
        "round": number,
        **verify_responses(row, count, number, seconds, legacy=use_legacy),
        **verify_memory(row, count, stack, seconds),
    }


def fit(points):
    counts, values = zip(*points, strict=True)
    slope, fixed = statistics.linear_regression(counts, values)
    require(slope > 0 and fixed < BUDGET_MIB, "no increasing memory model")
    last = (values[-1] - values[-2]) / (counts[-1] - counts[-2])
    require(last > 0, "non-increasing final interval")
    return {
        "fixedMiB": fixed,
        "perAppMiB": slope,
        "estimatedApps": (BUDGET_MIB - fixed) / slope,
        "lastTwoPointsApps": counts[-1] + (BUDGET_MIB - values[-1]) / last,
        "maxResidualMiB": max(abs(v - fixed - slope * n) for n, v in points),
    }


def summarize(records, smoke):
    counts = sorted({item["apps"] for item in records})
    result = {"publicationEligible": False, "smoke": smoke, "trials": records, "observed": []}
    stacks = tuple(dict.fromkeys(r["stack"] for r in records)) or STACKS
    for stack in stacks:
        rows = []
        for n in counts:
            group = [r for r in records if r["apps"] == n and r["stack"] == stack]
            stats = {
                k: statistics.median(r[k] for r in group)
                for k in (*PHASES, "p99Ms", "p95Ms", "worstAppP95Ms")
            }
            rows.append({"stack": stack, "apps": n, "rounds": len(group), **stats})
        result["observed"].extend(rows)
        if not smoke:
            require(
                max(r["dispatchP99Ms"] for r in records) <= 5,
                "client missed its schedule (p99 > 5 ms)",
            )
            result.setdefault("linearEstimate", {})[stack] = {
                metric: fit([(b["apps"], b[metric]) for b in rows]) for metric in PHASES
            }
            result["modelBudgetMiB"] = BUDGET_MIB
    return result


def replay(root, smoke):
    records = []
    legacy = any(
        (root / trial_name(*key) / "observations.json").is_file()
        for key in trials(smoke, HISTORICAL_STACKS)
        if key[3] == "capsid"
    )
    active_stacks = HISTORICAL_STACKS if legacy else STACKS
    for key in trials(smoke, active_stacks):
        path = root / trial_name(*key) / "observations.json"
        row = validate(read_json(path), *key, duration(smoke), legacy=legacy)
        row["sha256"] = sha256(path)
        records.append(row)
    return summarize(records, smoke)


def markdown(summary):
    lines = [
        "# Independent application density",
        "",
        "Values are medians across fresh launches. PSS covers the whole service. Latency includes client dispatch delay.",
        "",
        "| Runtime | Apps | Rounds | First MiB | Warm MiB | Active MiB | Highest sample MiB | Active p99 ms |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for b in summary["observed"]:
        values = " | ".join(f"{b[k]:.2f}" for k in (*PHASES, "p99Ms"))
        lines.append(f"| {b['stack']} | {b['apps']} | {b['rounds']} | {values} |")
    if summary["smoke"]:
        lines.extend(["", "Smoke run only. No capacity estimate."])
    else:
        lines.extend(
            [
                "",
                "## Estimated apps at 2 GiB of active PSS",
                "",
                "The model fits one line per runtime to the three active medians. The last column uses only the two largest counts. No memory limit was enforced.",
                "",
                "| Runtime | Fixed MiB | MiB per app | Estimate | Last two points |",
                "| --- | ---: | ---: | ---: | ---: |",
            ]
        )
        for stack, models in summary["linearEstimate"].items():
            m = models["activeMiB"]
            lines.append(
                f"| {stack} | {m['fixedMiB']:.2f} | {m['perAppMiB']:.3f} | {m['estimatedApps']:.0f} | {m['lastTwoPointsApps']:.0f} |"
            )
    return "\n".join(lines) + "\n"
