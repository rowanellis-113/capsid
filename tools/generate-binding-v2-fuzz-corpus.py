#!/usr/bin/env python3
"""Generate or verify the Binding RPC v2 state-machine fuzz corpus seeds."""

from pathlib import Path
import argparse
import hashlib
import json

parser = argparse.ArgumentParser(description=__doc__)
mode = parser.add_mutually_exclusive_group(required=True)
mode.add_argument("--check", action="store_true")
mode.add_argument("--write", action="store_true")
parser.add_argument("--output-root", type=Path)
args = parser.parse_args()
root = args.output_root or Path(__file__).resolve().parents[1]
generated = {}


def seed(family, name, value):
    assert value and len(value) <= 65536
    generated["tests/fuzz/corpus/" + family + "/" + name] = value


def rec(op, sel=0, arg_a=0, arg_b=0, arg_c=0, arg_d=0):
    return bytes([op, sel, arg_a, arg_b, arg_c, arg_d])


def covered_ops(family, modulo):
    prefix = "tests/fuzz/corpus/" + family + "/"
    ops = set()
    for name, data in generated.items():
        if not name.startswith(prefix):
            continue
        for step, offset in enumerate(range(0, len(data) - 5, 6)):
            if step >= 96:
                break
            ops.add(data[offset] % modulo)
    return ops


# BindingStreamTable seeds: cover all 15 op selectors (0..14) including open, enqueue,
# partial/final admit, pop, credit, end, fail, cancel, close, collect_for_request, and clear.
stream_lifecycle = b"".join(
    [
        rec(0, 0, 1, 1, 16, 1),  # open readable stream req=1 bnd=kv credit=4096
        rec(1, 0, 16, 0x41, 0, 0),  # enqueue_bytes 512B
        rec(3, 0, 8, 2, 0, 0),  # stage_pending 1024B / 2 frames
        rec(5, 0, 7, 0, 4, 0),  # admit_staged_shared_bytes intermediate slice
        rec(5, 0, 7, 4, 4, 3),  # admit_staged_shared_bytes final slice
        rec(7, 0, 0, 0, 0, 0),  # pop_frame
        rec(8, 0, 16, 0, 0, 0),  # grant_credit
        rec(2, 0, 2, 8, 0, 0),  # enqueue_value
        rec(6, 0, 2, 1, 0, 0),  # admit_staged_value
        rec(9, 0, 0, 0, 0, 0),  # enqueue_end
        rec(10, 0, 1, 0, 0, 0),  # fail_from_producer
        rec(11, 0, 0, 0, 0, 0),  # cancel_from_consumer
        rec(12, 0, 0, 0, 0, 0),  # close_and_erase
    ]
)
stream_limits_and_rollback = b"".join(
    [
        rec(0, 0, 1, 1, 16, 1),  # open readable stream req=1 bnd=kv credit=4096
        rec(1, 0, 255, 0x7F, 0, 0),  # >64 KiB chunk rejection
        rec(2, 0, 255, 10, 0, 0),  # >64 KiB value rejection
        rec(3, 0, 8, 5, 0, 0),  # stage_pending 1024B / 5 frames (total 5)
        rec(3, 0, 8, 5, 0, 0),  # stage_pending 1024B / 5 frames (total 10)
        rec(3, 0, 8, 5, 0, 0),  # stage_pending 1024B / 5 frames (total 15)
        rec(3, 0, 8, 2, 0, 0),  # stage_pending +2 frames -> 17 > 16 cap (real rollback!)
        rec(4, 0, 8, 5, 0, 0),  # release_staged 1024B / 5 frames
        rec(13, 0, 1, 0, 0, 0),  # collect_for_request teardown req=1
        rec(0, 0, 2, 2, 8, 1),  # open second stream req=2 bnd=db
        rec(14, 0, 0, 0, 0, 0),  # clear active table
    ]
)
stream_all_ops = b"".join([rec(0, 0, 1, 1, 16, 1)] + [rec(op, 0, 1, 1, 4, 1) for op in range(15)])
for name, value in {
    "single-op": rec(0, 0, 1, 1, 4, 0),
    "stream-lifecycle": stream_lifecycle,
    "stream-limits-rollback": stream_limits_and_rollback,
    "all-op-selectors": stream_all_ops,
    "overflow-fields": b"\xff" * 240,
}.items():
    seed("binding_stream_table", name, value)

# BindingHandleTable seeds: cover all 10 op selectors (0..9) including open, lookup,
# idempotent mark_disposed, explicit close_and_erase, expiry sweep, request teardown,
# interleaved ledger calls/bytes, quota error lookup, and full collect_all drain.
handle_lifecycle = b"".join(
    [
        rec(0, 0, 1, 1, 5, 2),  # open handle #1 req=1 bnd=kv deadline=+50ns 2 methods
        rec(0, 0, 1, 1, 0, 3),  # open handle #2 infinite-lease req=1 bnd=kv
        rec(0, 0, 1, 2, 0, 2),  # open handle #3 infinite-lease req=1 bnd=db (for close_and_erase)
        rec(0, 0, 2, 2, 10, 255),  # >128 methods rejection
        rec(1, 0, 0, 0, 0, 0),  # find/has_method/is_active_at on handle #1
        rec(2, 0, 0, 0, 0, 0),  # mark_disposed on handle #1 (+ idempotency)
        rec(3, 2, 0, 0, 0, 0),  # close_and_erase live handle #3 (+ idempotent second erase)
        rec(4, 0, 10, 0, 0, 0),  # advance time & collect_expired (reaps handle #1)
        rec(6, 0, 1, 1, 16, 0),  # interleaved ledger reserve_call + reserve_bytes
        rec(7, 0, 0, 0, 0, 0),  # release_call
        rec(5, 0, 0, 0, 0, 0),  # collect_for_request teardown req=1 (reaps handle #2)
        rec(0, 0, 2, 1, 0, 2),  # open handle #4 req=2 bnd=kv
        rec(8, 0, 7, 0, 0, 0),  # quota error message lookup
        rec(9, 0, 0, 0, 0, 0),  # full collect_all drain (reaps handle #4)
    ]
)
handle_all_ops = b"".join(
    [rec(0, 0, 1, 1, 5, 2), rec(0, 0, 2, 2, 0, 2)] + [rec(op, 0, 1, 1, 2, 2) for op in range(10)]
)
for name, value in {
    "single-op": rec(0, 0, 1, 1, 5, 2),
    "handle-lifecycle": handle_lifecycle,
    "all-op-selectors": handle_all_ops,
    "overflow-fields": b"\xff" * 240,
}.items():
    seed("binding_handle_table", name, value)

assert covered_ops("binding_stream_table", 15) == set(range(15)), "missing stream op selector"
assert covered_ops("binding_handle_table", 10) == set(range(10)), "missing handle op selector"

index = dict(
    schema="workerlet-binding-v2-fuzz-corpus-v1",
    maxInputBytes=65536,
    seeds={
        name: dict(bytes=len(value), sha256=hashlib.sha256(value).hexdigest())
        for name, value in sorted(generated.items())
    },
)
generated["tests/fuzz/binding-v2-corpus.json"] = (json.dumps(index, indent=2) + "\n").encode()

if args.write:
    for name, value in generated.items():
        file = root / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(value)
else:
    problems = []
    for name, value in generated.items():
        file = root / name
        if not file.is_file() or file.read_bytes() != value:
            problems.append("missing or stale: " + name)
    expected = set(generated)
    for family in ["binding_stream_table", "binding_handle_table"]:
        directory = root / "tests/fuzz/corpus" / family
        if directory.exists():
            for file in directory.rglob("*"):
                if file.is_file() and file.relative_to(root).as_posix() not in expected:
                    problems.append("unexpected seed: " + file.relative_to(root).as_posix())
    if problems:
        raise SystemExit("\n".join(problems))
print(
    json.dumps(
        dict(
            schema=index["schema"],
            mode="check" if args.check else "write",
            seeds=len(index["seeds"]),
        )
    )
)
