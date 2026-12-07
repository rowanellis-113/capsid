#!/usr/bin/env python3
"""Permanent negative-control tests for [G-P3-ReadOnlyVerify] (F1 & F2).

Verifies that:
1. `tools/sync-source-mirror.py` rejects absent/non-directory sources,
   identical/nested roots (including ancestor destinations with `--clean-extra`),
   and destinations containing `.git` metadata while preserving all bytes on disk.
2. `tools/verify-source-mirror.py` is strictly read-only (0 file/timestamp
   mutations), rejects absent/non-directory roots, compares source, manifest,
   and mirror three-way inventories (catching newly added source files against
   stale manifests), respects recorded prefix selections, and rejects divergent
   copies, CRLF injections, wrong SHA-256 digests, and missing/extra files.
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parent.parent
SYNC = ROOT / "tools" / "sync-source-mirror.py"
VERIFY = ROOT / "tools" / "verify-source-mirror.py"


def snapshot_tree(directory: Path) -> dict[str, tuple[str, int]]:
    snap: dict[str, tuple[str, int]] = {}
    if not directory.exists():
        return snap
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
    source: Path | None,
    mirror: Path,
    manifest: Path | None,
    expected_substring: str,
) -> None:
    before_src = snapshot_tree(source) if source is not None else {}
    before_mir = snapshot_tree(mirror)
    before_man = (
        (hashlib.sha256(manifest.read_bytes()).hexdigest(), manifest.stat().st_mtime_ns)
        if manifest is not None and manifest.is_file()
        else None
    )

    args = ["--mirror", str(mirror)]
    if manifest is not None:
        args.extend(["--manifest", str(manifest)])
    if source is not None:
        args.extend(["--source", str(source)])
    proc = run_tool(VERIFY, *args)
    assert proc.returncode != 0, f"expected verifier failure, got rc=0: {proc.stdout}"
    payload = json.loads(proc.stdout)
    assert payload["ok"] is False
    assert any(expected_substring in err for err in payload["errors"]), (
        f"expected {expected_substring!r} in {payload['errors']}"
    )

    if source is not None:
        assert snapshot_tree(source) == before_src, "read-only verifier mutated source"
    assert snapshot_tree(mirror) == before_mir, "read-only verifier mutated mirror"
    if manifest is not None and manifest.is_file():
        after_man = (hashlib.sha256(manifest.read_bytes()).hexdigest(), manifest.stat().st_mtime_ns)
        assert after_man == before_man, "read-only verifier mutated manifest"


def test_sync_root_safety() -> None:
    with tempfile.TemporaryDirectory(prefix="capsid-sync-safety-") as tmp:
        base = Path(tmp)
        workspace = base / "workspace"
        source = workspace / "repo"
        (source / "src").mkdir(parents=True)
        (source / "src" / "keep.cc").write_bytes(b"int keep() { return 1; }\n")
        (workspace / "sibling.txt").write_bytes(b"preserve me\n")

        # F1.1: Absent source rejected with 0 mutations.
        absent_src = base / "does-not-exist"
        fresh_dest = base / "fresh-dest"
        proc = run_tool(
            SYNC,
            "--source",
            str(absent_src),
            "--dest",
            str(fresh_dest),
            "--no-git",
            "--clean-extra",
        )
        assert proc.returncode != 0, "absent source must fail"
        assert not fresh_dest.exists(), "absent source must not create destination"

        # F1.2: Ancestor destination with --clean-extra rejected; source & sibling preserved!
        before_ws = snapshot_tree(workspace)
        proc = run_tool(
            SYNC, "--source", str(source), "--dest", str(workspace), "--no-git", "--clean-extra"
        )
        assert proc.returncode != 0, "ancestor destination must be rejected"
        assert snapshot_tree(workspace) == before_ws, "ancestor rejection mutated workspace/source"

        # F1.3: Descendant destination rejected; source preserved!
        nested_dest = source / "nested-mirror"
        before_src = snapshot_tree(source)
        proc = run_tool(
            SYNC, "--source", str(source), "--dest", str(nested_dest), "--no-git", "--clean-extra"
        )
        assert proc.returncode != 0, "descendant destination must be rejected"
        assert not nested_dest.exists()
        assert snapshot_tree(source) == before_src

        # F1.4: Identical source and destination rejected.
        proc = run_tool(
            SYNC, "--source", str(source), "--dest", str(source), "--no-git", "--clean-extra"
        )
        assert proc.returncode != 0, "identical roots must be rejected"
        assert snapshot_tree(source) == before_src

        # F1.5: Destination containing root .git directory rejected with 0 mutations.
        git_dest = base / "unrelated-git-dest"
        (git_dest / ".git").mkdir(parents=True)
        (git_dest / ".git" / "HEAD").write_bytes(b"ref: refs/heads/main\n")
        (git_dest / "other.txt").write_bytes(b"keep git checkout\n")
        before_git_dest = snapshot_tree(git_dest)
        proc = run_tool(
            SYNC, "--source", str(source), "--dest", str(git_dest), "--no-git", "--clean-extra"
        )
        assert proc.returncode != 0, "destination containing .git must be rejected"
        assert snapshot_tree(git_dest) == before_git_dest

        # F1.6a: Destination containing a nested Git repository (.git directory) must be
        #        rejected before first mutation; nested checkout and neighboring files stay intact.
        nested_git_dir_dest = base / "staging-nested-git-dir"
        (nested_git_dir_dest / "component" / ".git").mkdir(parents=True)
        (nested_git_dir_dest / "component" / ".git" / "HEAD").write_bytes(b"ref: refs/heads/main\n")
        (nested_git_dir_dest / "component" / "tracked.txt").write_bytes(b"preserve nested repo\n")
        (nested_git_dir_dest / "neighbor.txt").write_bytes(b"preserve neighbor\n")
        before_nested_dir = snapshot_tree(nested_git_dir_dest)
        proc = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(nested_git_dir_dest),
            "--no-git",
            "--clean-extra",
        )
        assert proc.returncode != 0, "destination with nested .git directory must be rejected"
        assert snapshot_tree(nested_git_dir_dest) == before_nested_dir, (
            "nested .git directory rejection mutated destination or timestamps"
        )

        # F1.6b: Destination containing a nested worktree/submodule .git FILE must also be
        #        rejected before first mutation, preserving worktree and neighboring files/mtimes.
        nested_git_file_dest = base / "staging-nested-git-file"
        (nested_git_file_dest / "worktree").mkdir(parents=True)
        (nested_git_file_dest / "worktree" / ".git").write_bytes(
            b"gitdir: /tmp/external-worktree-admin\n"
        )
        (nested_git_file_dest / "worktree" / "tracked.txt").write_bytes(b"preserve worktree\n")
        (nested_git_file_dest / "neighbor.txt").write_bytes(b"preserve neighbor\n")
        before_nested_file = snapshot_tree(nested_git_file_dest)
        proc = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(nested_git_file_dest),
            "--no-git",
            "--clean-extra",
        )
        assert proc.returncode != 0, "destination with nested .git file must be rejected"
        assert snapshot_tree(nested_git_file_dest) == before_nested_file, (
            "nested .git file rejection mutated destination or timestamps"
        )

        # F1.7a: Mixed-case nested .GiT DIRECTORY must be rejected consistently across filesystems,
        #        preserving the protected tree and neighboring files/timestamps.
        mixed_git_dir_dest = base / "staging-mixed-git-dir"
        (mixed_git_dir_dest / "component" / ".GiT").mkdir(parents=True)
        (mixed_git_dir_dest / "component" / ".GiT" / "HEAD").write_bytes(b"ref: refs/heads/main\n")
        (mixed_git_dir_dest / "component" / "tracked.txt").write_bytes(b"preserve mixed dir\n")
        (mixed_git_dir_dest / "neighbor.txt").write_bytes(b"preserve neighbor\n")
        before_mixed_dir = snapshot_tree(mixed_git_dir_dest)
        proc = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(mixed_git_dir_dest),
            "--no-git",
            "--clean-extra",
        )
        assert proc.returncode != 0, "destination with nested .GiT directory must be rejected"
        assert snapshot_tree(mixed_git_dir_dest) == before_mixed_dir, (
            "nested .GiT directory rejection mutated destination or timestamps"
        )

        # F1.7b: Mixed-case nested .GiT FILE (worktree marker) must also be rejected with 0
        #        mutations to the protected tree and neighboring files/timestamps.
        mixed_git_file_dest = base / "staging-mixed-git-file"
        (mixed_git_file_dest / "worktree").mkdir(parents=True)
        (mixed_git_file_dest / "worktree" / ".GiT").write_bytes(
            b"gitdir: /tmp/external-mixed-worktree\n"
        )
        (mixed_git_file_dest / "worktree" / "tracked.txt").write_bytes(b"preserve mixed file\n")
        (mixed_git_file_dest / "neighbor.txt").write_bytes(b"preserve neighbor\n")
        before_mixed_file = snapshot_tree(mixed_git_file_dest)
        proc = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(mixed_git_file_dest),
            "--no-git",
            "--clean-extra",
        )
        assert proc.returncode != 0, "destination with nested .GiT file must be rejected"
        assert snapshot_tree(mixed_git_file_dest) == before_mixed_file, (
            "nested .GiT file rejection mutated destination or timestamps"
        )

        # F1.8: Destination containing a directory symlink (POSIX) or junction (Windows) on a
        #       write path must be rejected before first mutation, leaving the external target
        #       completely untouched.
        outside_target = base / "outside-target"
        outside_target.mkdir()
        (outside_target / "sentinel.txt").write_bytes(b"do not overwrite or prune\n")
        link_dest = base / "staging-dir-link"
        link_dest.mkdir()
        (link_dest / "neighbor.txt").write_bytes(b"preserve link neighbor\n")
        link_path = link_dest / "src"
        link_created = False
        if os.name == "nt":
            mk = subprocess.run(
                ["cmd", "/c", "mklink", "/J", str(link_path), str(outside_target)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=False,
            )
            link_created = mk.returncode == 0
        else:
            os.symlink(outside_target, link_path, target_is_directory=True)
            link_created = True
        assert link_created, "expected directory link/junction fixture to be created"
        before_outside = snapshot_tree(outside_target)
        before_neighbor = (
            hashlib.sha256((link_dest / "neighbor.txt").read_bytes()).hexdigest(),
            (link_dest / "neighbor.txt").stat().st_mtime_ns,
        )
        proc = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(link_dest),
            "--no-git",
            "--clean-extra",
        )
        assert proc.returncode != 0, "destination with directory symlink/junction must be rejected"
        assert snapshot_tree(outside_target) == before_outside, (
            "directory link/junction rejection mutated external target"
        )
        after_neighbor = (
            hashlib.sha256((link_dest / "neighbor.txt").read_bytes()).hexdigest(),
            (link_dest / "neighbor.txt").stat().st_mtime_ns,
        )
        assert after_neighbor == before_neighbor, (
            "directory link/junction rejection mutated destination neighbor"
        )


def test_verify_contracts() -> None:
    with tempfile.TemporaryDirectory(prefix="capsid-ro-verify-") as tmp:
        base = Path(tmp)
        source = base / "source"
        mirror = base / "mirror"
        manifest = base / "manifest.json"
        (source / "src").mkdir(parents=True)
        (source / "docs").mkdir(parents=True)
        # Include a Windows CRLF text file and a binary file in source.
        (source / "src" / "hello.cc").write_bytes(b"int main() {\r\n    return 0;\r\n}\r\n")
        (source / "src" / "blob.bin").write_bytes(b"\x00\x01\r\n\xff")
        (source / "docs" / "note.md").write_bytes(b"# Note\r\n")

        # 1. Explicit full-tree sync normalizes text to LF and writes manifest with selection.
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
        manifest_data = json.loads(manifest.read_text(encoding="utf-8"))
        assert manifest_data["selection"] == {"mode": "directory", "prefixes": []}

        # 2. Read-only verify passes with 0 file/timestamp mutations.
        before_src = snapshot_tree(source)
        before_mir = snapshot_tree(mirror)
        ok_proc = run_tool(
            VERIFY, "--mirror", str(mirror), "--manifest", str(manifest), "--source", str(source)
        )
        assert ok_proc.returncode == 0, ok_proc.stdout + ok_proc.stderr
        assert json.loads(ok_proc.stdout)["ok"] is True
        assert snapshot_tree(source) == before_src
        assert snapshot_tree(mirror) == before_mir

        # 3. F2 regression: Adding a new file to source after sync MUST fail when BOTH
        #    --source and the old --manifest are supplied, with 0 mutations.
        new_src_file = source / "src" / "b.cc"
        new_src_file.write_bytes(b"int b() { return 2; }\n")
        assert_verify_fails_readonly(source, mirror, manifest, "source file missing from manifest")
        new_src_file.unlink()

        # 4. F2 regression: Passing two absent directories in source-only mode MUST fail.
        absent_a = base / "absent-src"
        absent_b = base / "absent-mirror"
        assert_verify_fails_readonly(absent_a, absent_b, None, "does not exist")
        assert not absent_a.exists() and not absent_b.exists()

        # 5. F2 regression: Non-directory file passed as mirror or source MUST fail.
        not_a_dir = base / "plain-file"
        not_a_dir.write_bytes(b"not a dir\n")
        assert_verify_fails_readonly(source, not_a_dir, None, "not a directory")
        assert_verify_fails_readonly(not_a_dir, mirror, None, "not a directory")

        # 6. Divergent copy rejected with 0 mutations.
        (mirror / "src" / "hello.cc").write_bytes(b"int main() {\n    return 1;\n}\n")
        assert_verify_fails_readonly(source, mirror, manifest, "divergent copy")

        # 7. CRLF injection rejected with 0 mutations.
        (mirror / "src" / "hello.cc").write_bytes(b"int main() {\r\n    return 0;\r\n}\r\n")
        assert_verify_fails_readonly(source, mirror, manifest, "unexpected CRLF")
        (mirror / "src" / "hello.cc").write_bytes(b"int main() {\n    return 0;\n}\n")

        # 8. Wrong SHA-256 in manifest rejected with 0 mutations.
        bad_manifest = base / "bad-manifest.json"
        data = json.loads(manifest.read_text(encoding="utf-8"))
        data["files"]["src/hello.cc"]["sha256"] = "0" * 64
        bad_manifest.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        assert_verify_fails_readonly(source, mirror, bad_manifest, "sha256/size mismatch")

        # 9. Extra unexpected file in mirror rejected with 0 mutations.
        (mirror / "src" / "extra.txt").write_bytes(b"stray\n")
        assert_verify_fails_readonly(source, mirror, manifest, "unexpected extra file")
        (mirror / "src" / "extra.txt").unlink()

        # 10. Missing file in mirror rejected with 0 mutations.
        (mirror / "src" / "blob.bin").unlink()
        assert_verify_fails_readonly(source, mirror, manifest, "missing file")

        # 11. F2 prefix-scoped selection: manifest records prefix, so adding a file OUTSIDE
        #     the prefix still passes, while adding a file INSIDE the prefix fails (0 mutations).
        scoped_mirror = base / "scoped-mirror"
        scoped_manifest = base / "scoped-manifest.json"
        sync_scoped = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(scoped_mirror),
            "--manifest",
            str(scoped_manifest),
            "--no-git",
            "--prefix",
            "src",
        )
        assert sync_scoped.returncode == 0, sync_scoped.stderr
        (source / "docs" / "outside.md").write_bytes(b"outside prefix\n")
        before_scoped_src = snapshot_tree(source)
        before_scoped_mir = snapshot_tree(scoped_mirror)
        ok_scoped = run_tool(
            VERIFY,
            "--mirror",
            str(scoped_mirror),
            "--manifest",
            str(scoped_manifest),
            "--source",
            str(source),
        )
        assert ok_scoped.returncode == 0, ok_scoped.stdout + ok_scoped.stderr
        assert snapshot_tree(source) == before_scoped_src
        assert snapshot_tree(scoped_mirror) == before_scoped_mir

        (source / "src" / "inside.cc").write_bytes(b"int inside() { return 3; }\n")
        assert_verify_fails_readonly(
            source, scoped_mirror, scoped_manifest, "source file missing from manifest"
        )


def test_directory_mode_nested_git_sync_and_verify() -> None:
    """P2 regression: directory-mode sync and verify agree when source has nested Git metadata."""
    with tempfile.TemporaryDirectory(prefix="capsid-nested-git-roundtrip-") as tmp:
        base = Path(tmp)
        source = base / "source"
        mirror = base / "mirror"
        manifest = base / "manifest.json"

        # Nested Git repository directory (.git/), mixed-case (.GiT/), and worktree marker (.git).
        (source / "component" / ".git").mkdir(parents=True)
        (source / "component" / ".git" / "HEAD").write_bytes(b"ref: refs/heads/main\n")
        (source / "component" / "app.cc").write_bytes(b"int app() {\r\n    return 42;\r\n}\r\n")

        (source / "mixed" / ".GiT").mkdir(parents=True)
        (source / "mixed" / ".GiT" / "HEAD").write_bytes(b"ref: refs/heads/main\n")
        (source / "mixed" / "mod.cc").write_bytes(b"int mod() { return 7; }\n")

        (source / "wt").mkdir(parents=True)
        (source / "wt" / ".git").write_bytes(b"gitdir: /tmp/worktree-admin\n")
        (source / "wt" / "lib.cc").write_bytes(b"int lib() { return 9; }\n")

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
        manifest_data = json.loads(manifest.read_text(encoding="utf-8"))
        assert sorted(manifest_data["files"].keys()) == [
            "component/app.cc",
            "mixed/mod.cc",
            "wt/lib.cc",
        ]

        # Immediate read-only verify with BOTH --manifest and --source must pass with 0 mutations.
        before_src = snapshot_tree(source)
        before_mir = snapshot_tree(mirror)
        ok_proc = run_tool(
            VERIFY, "--mirror", str(mirror), "--manifest", str(manifest), "--source", str(source)
        )
        assert ok_proc.returncode == 0, ok_proc.stdout + ok_proc.stderr
        assert json.loads(ok_proc.stdout)["ok"] is True
        assert snapshot_tree(source) == before_src
        assert snapshot_tree(mirror) == before_mir

        # Source-only read-only verify must also pass with 0 mutations.
        ok_src_only = run_tool(VERIFY, "--mirror", str(mirror), "--source", str(source))
        assert ok_src_only.returncode == 0, ok_src_only.stdout + ok_src_only.stderr
        assert json.loads(ok_src_only.stdout)["ok"] is True
        assert snapshot_tree(source) == before_src
        assert snapshot_tree(mirror) == before_mir

        # Adding an ordinary source file after sync must still fail verification.
        extra_src = source / "component" / "new_file.cc"
        extra_src.write_bytes(b"int extra() { return 1; }\n")
        assert_verify_fails_readonly(source, mirror, manifest, "source file missing from manifest")
        extra_src.unlink()

        # Unexpected Git metadata inside the mirror must be explicitly rejected (0 mutations).
        (mirror / "component" / ".GiT").mkdir(parents=True)
        (mirror / "component" / ".GiT" / "HEAD").write_bytes(b"ref: refs/heads/main\n")
        assert_verify_fails_readonly(source, mirror, manifest, "unexpected Git metadata in mirror")


def main() -> None:
    test_sync_root_safety()
    test_verify_contracts()
    test_directory_mode_nested_git_sync_and_verify()
    print("source_mirror_read_only_verify: PASSED (all F1/F2 contracts)")


if __name__ == "__main__":
    main()
