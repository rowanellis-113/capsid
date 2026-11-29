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


# BindingStreamTable seeds: cover open/enqueue/stage/admit-partial/pop/credit/end/fail/cancel/clear.
stream_lifecycle = bytes(
    [
        0,
        0,
        1,
        1,
        16,
        1,  # open readable stream req=1 bnd=kv credit=4096
        1,
        0,
        16,
        0x41,
        0,
        0,  # enqueue_bytes 512B
        3,
        0,
        8,
        2,
        0,
        0,  # stage_pending 1024B / 2 frames
        5,
        0,
        7,
        0,
        4,
        0,  # admit_staged_shared_bytes intermediate slice
        5,
        0,
        7,
        4,
        4,
        3,  # admit_staged_shared_bytes final slice
        7,
        0,
        0,
        0,
        0,
        0,  # pop_frame
        8,
        0,
        16,
        0,
        0,
        0,  # grant_credit
        2,
        0,
        2,
        8,
        0,
        0,  # enqueue_value
        6,
        0,
        2,
        1,
        0,
        0,  # admit_staged_value
        9,
        0,
        0,
        0,
        0,
        0,  # enqueue_end
        10,
        0,
        1,
        0,
        0,
        0,  # fail_from_producer
        11,
        0,
        0,
        0,
        0,
        0,  # cancel_from_consumer
        12,
        0,
        0,
        0,
        0,
        0,  # close_and_erase
    ]
)
stream_limits_and_rollback = bytes(
    [
        0,
        0,
        1,
        1,
        4,
        0,  # open req=1 bnd=kv credit=1024
        1,
        0,
        255,
        0x7F,
        0,
        0,  # >64 KiB chunk rejection
        2,
        0,
        255,
        10,
        0,
        0,  # >64 KiB value rejection
        3,
        0,
        255,
        5,
        0,
        0,  # stage_pending rollback / over-quota
        4,
        0,
        4,
        1,
        0,
        0,  # release_staged
        13,
        0,
        0,
        0,
        0,
        0,  # collect_for_request teardown
        14,
        0,
        0,
        0,
        0,
        0,  # clear
    ]
)
for name, value in {
    "single-op": b"\x00\x00\x01\x01\x04\x00",
    "stream-lifecycle": stream_lifecycle,
    "stream-limits-rollback": stream_limits_and_rollback,
    "all-op-selectors": bytes(range(96)),
    "overflow-fields": b"\xff" * 240,
}.items():
    seed("binding_stream_table", name, value)

# BindingHandleTable seeds: cover open/leases/method-limits/dispose/expiry/request-teardown/ledger.
handle_lifecycle = bytes(
    [
        0,
        0,
        1,
        1,
        5,
        2,  # open handle req=1 bnd=kv deadline=+50ns 2 methods
        0,
        0,
        1,
        1,
        0,
        3,  # open infinite-lease handle
        0,
        0,
        2,
        2,
        10,
        255,  # >128 methods rejection
        1,
        0,
        0,
        0,
        0,
        0,  # find/has_method/is_active_at
        2,
        0,
        0,
        0,
        0,
        0,  # mark_disposed (and idempotency)
        4,
        0,
        10,
        0,
        0,
        0,  # advance time & collect_expired
        6,
        0,
        1,
        1,
        16,
        0,  # interleaved ledger call + bytes
        7,
        0,
        0,
        0,
        0,
        0,  # release call
        5,
        0,
        0,
        0,
        0,
        0,  # collect_for_request teardown
        8,
        0,
        7,
        0,
        0,
        0,  # quota error message lookup
        9,
        0,
        0,
        0,
        0,
        0,  # full collect_all drain
    ]
)
for name, value in {
    "single-op": b"\x00\x00\x01\x01\x05\x02",
    "handle-lifecycle": handle_lifecycle,
    "all-op-selectors": bytes(range(96)),
    "overflow-fields": b"\xff" * 240,
}.items():
    seed("binding_handle_table", name, value)

index = dict(
    schema="capsid-binding-v2-fuzz-corpus-v1",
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
