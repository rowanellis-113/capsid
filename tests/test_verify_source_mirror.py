#!/usr/bin/env python3
"""Permanent negative-control tests for [G-P3-ReadOnlyVerify].

Verifies that `tools/sync-source-mirror.py` and `tools/verify-source-mirror.py`
are cleanly separated, and that the read-only verifier rejects divergent copies,
CRLF injections, wrong SHA-256 digests, and missing/extra files while producing
strictly 0 file mutations.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parent.parent
SYNC = ROOT / "tools" / "sync-source-mirror.py"
VERIFY = ROOT / "tools" / "verify-source-mirror.py"


def snapshot_tree(directory: Path) -> dict[str, tuple[str, int]]:
    snap: dict[str, tuple[str, int]] = {}
    for path in sorted(directory.rglob("*")):
        if path.is_file():
            rel = path.relative_to(directory).as_posix()
            st = path.stat()
            snap[rel] = (hashlib.sha256(path.read_bytes()).hexdigest(), st.st_mtime_ns)
    return snap


def run_tool(script: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-B", str(script), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )


def assert_verify_fails_readonly(
    source: Path, mirror: Path, manifest: Path, expected_substring: str
) -> None:
    before_src = snapshot_tree(source)
    before_mir = snapshot_tree(mirror)
    before_man = hashlib.sha256(manifest.read_bytes()).hexdigest()

    proc = run_tool(
        VERIFY, "--mirror", str(mirror), "--manifest", str(manifest), "--source", str(source)
    )
    assert proc.returncode != 0, f"expected verifier failure, got rc=0: {proc.stdout}"
    payload = json.loads(proc.stdout)
    assert payload["ok"] is False
    assert any(expected_substring in err for err in payload["errors"]), (
        f"expected {expected_substring!r} in {payload['errors']}"
    )

    assert snapshot_tree(source) == before_src, "read-only verifier mutated source"
    assert snapshot_tree(mirror) == before_mir, "read-only verifier mutated mirror"
    assert hashlib.sha256(manifest.read_bytes()).hexdigest() == before_man, (
        "read-only verifier mutated manifest"
    )


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="capsid-ro-verify-") as tmp:
        base = Path(tmp)
        source = base / "source"
        mirror = base / "mirror"
        manifest = base / "manifest.json"
        (source / "src").mkdir(parents=True)
        # Include a Windows CRLF text file and a binary file in source.
        (source / "src" / "hello.cc").write_bytes(b"int main() {\r\n    return 0;\r\n}\r\n")
        (source / "src" / "blob.bin").write_bytes(b"\x00\x01\r\n\xff")

        # 1. Explicit sync normalizes text to LF and writes manifest.
        sync_proc = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(mirror),
            "--manifest",
            str(manifest),
            "--no-git",
            "--clean-extra",
        )
        assert sync_proc.returncode == 0, sync_proc.stderr

        # 2. Read-only verify passes with 0 file mutations.
        before_src = snapshot_tree(source)
        before_mir = snapshot_tree(mirror)
        ok_proc = run_tool(
            VERIFY, "--mirror", str(mirror), "--manifest", str(manifest), "--source", str(source)
        )
        assert ok_proc.returncode == 0, ok_proc.stdout + ok_proc.stderr
        assert json.loads(ok_proc.stdout)["ok"] is True
        assert snapshot_tree(source) == before_src
        assert snapshot_tree(mirror) == before_mir

        # 3. Divergent copy rejected with 0 mutations.
        (mirror / "src" / "hello.cc").write_bytes(b"int main() {\n    return 1;\n}\n")
        assert_verify_fails_readonly(source, mirror, manifest, "divergent copy")

        # 4. CRLF injection rejected with 0 mutations.
        (mirror / "src" / "hello.cc").write_bytes(b"int main() {\r\n    return 0;\r\n}\r\n")
        assert_verify_fails_readonly(source, mirror, manifest, "unexpected CRLF")

        # Restore mirror clean state.
        (mirror / "src" / "hello.cc").write_bytes(b"int main() {\n    return 0;\n}\n")

        # 5. Wrong SHA-256 in manifest rejected with 0 mutations.
        bad_manifest = base / "bad-manifest.json"
        data = json.loads(manifest.read_text(encoding="utf-8"))
        data["files"]["src/hello.cc"]["sha256"] = "0" * 64
        bad_manifest.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        assert_verify_fails_readonly(source, mirror, bad_manifest, "sha256/size mismatch")

        # 6. Extra unexpected file in mirror rejected with 0 mutations.
        (mirror / "src" / "extra.txt").write_bytes(b"stray\n")
        assert_verify_fails_readonly(source, mirror, manifest, "unexpected extra file")
        (mirror / "src" / "extra.txt").unlink()

        # 7. Missing file in mirror rejected with 0 mutations.
        (mirror / "src" / "blob.bin").unlink()
        assert_verify_fails_readonly(source, mirror, manifest, "missing file")

    print("source_mirror_read_only_verify: PASSED (all 7 contracts)")


if __name__ == "__main__":
    main()
