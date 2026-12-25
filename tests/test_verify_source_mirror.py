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
import shutil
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
    for dirpath, dirnames, filenames in os.walk(directory, topdown=True, followlinks=False):
        current = Path(dirpath)
        kept: list[str] = []
        for d in sorted(dirnames):
            cand = current / d
            is_junc = getattr(cand, "is_junction", lambda: False)()
            if cand.is_symlink() or is_junc:
                rel = cand.relative_to(directory).as_posix()
                st = cand.lstat()
                snap[f"link:{rel}"] = ("dirlink", st.st_mtime_ns)
            else:
                kept.append(d)
        dirnames[:] = kept
        for f in sorted(filenames):
            cand = current / f
            rel = cand.relative_to(directory).as_posix()
            if cand.is_symlink():
                st = cand.lstat()
                snap[f"link:{rel}"] = (os.readlink(cand), st.st_mtime_ns)
            elif cand.is_file():
                st = cand.stat()
                snap[rel] = (hashlib.sha256(cand.read_bytes()).hexdigest(), st.st_mtime_ns)
    return snap


def snapshot_tree_with_dirs(
    directory: Path,
) -> tuple[dict[str, tuple[str, int]], dict[str, tuple[tuple[str, ...], int]]]:
    files = snapshot_tree(directory)
    dirs: dict[str, tuple[tuple[str, ...], int]] = {}
    if not directory.exists():
        return files, dirs
    for dirpath, dirnames, filenames in os.walk(directory, topdown=True, followlinks=False):
        current = Path(dirpath)
        rel = "." if current == directory else current.relative_to(directory).as_posix()
        children = tuple(sorted([*dirnames, *filenames]))
        dirs[rel] = (children, current.stat().st_mtime_ns)
        dirnames[:] = [
            d
            for d in sorted(dirnames)
            if not (current / d).is_symlink()
            and not getattr(current / d, "is_junction", lambda: False)()
        ]
    return files, dirs


def run_tool(script: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-B", str(script), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )


def run_default_cli(script: Path, *args: str) -> subprocess.CompletedProcess[str]:
    """Invoke a CLI script with default Python settings (no `-B`, no env override)."""
    env = dict(os.environ)
    env.pop("PYTHONDONTWRITEBYTECODE", None)
    return subprocess.run(
        [sys.executable, str(script), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
        check=False,
    )


def create_dir_link(link_path: Path, target: Path) -> bool:
    if os.name == "nt":
        mk = subprocess.run(
            ["cmd", "/c", "mklink", "/J", str(link_path), str(target)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        return mk.returncode == 0
    os.symlink(target, link_path, target_is_directory=True)
    return True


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
    with tempfile.TemporaryDirectory(prefix="workerlet-sync-safety-") as tmp:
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
        # F1.9: Destination is an ordinary checkout, its Git admin root (`.git`), a descendant
        #       of `.git` (existing or not-yet-created), or a detached/bare Git admin directory
        #       -> all rejected before creation/write/prune with 0 mutations; independent ordinary
        #       mirror succeeds as positive control.
        checkout = base / "ordinary-checkout"
        (checkout / ".git" / "objects").mkdir(parents=True)
        (checkout / ".git" / "refs" / "heads").mkdir(parents=True)
        (checkout / ".git" / "HEAD").write_bytes(b"ref: refs/heads/main\n")
        (checkout / ".git" / "config").write_bytes(b"[core]\n\trepositoryformatversion = 0\n")
        (checkout / ".git" / "objects" / "marker.bin").write_bytes(b"obj-data\n")
        (checkout / "tracked.txt").write_bytes(b"checkout file\n")
        before_checkout = snapshot_tree_with_dirs(checkout)

        for rejected_dest in (
            checkout,
            checkout / ".git",
            checkout / ".git" / "objects",
            checkout / ".git" / "refs" / "heads",
            checkout / ".git" / "new-subdir",
        ):
            proc = run_tool(
                SYNC,
                "--source",
                str(source),
                "--dest",
                str(rejected_dest),
                "--no-git",
                "--clean-extra",
            )
            assert proc.returncode != 0, f"Git admin dest must be rejected: {rejected_dest}"
            assert snapshot_tree_with_dirs(checkout) == before_checkout, (
                f"rejected Git admin dest mutated checkout: {rejected_dest}"
            )
        assert not (checkout / ".git" / "new-subdir").exists()

        bare_admin = base / "detached-git-dir"
        (bare_admin / "objects").mkdir(parents=True)
        (bare_admin / "refs").mkdir(parents=True)
        (bare_admin / "HEAD").write_bytes(b"ref: refs/heads/main\n")
        (bare_admin / "objects" / "pack.idx").write_bytes(b"pack\n")
        before_bare = snapshot_tree_with_dirs(bare_admin)
        for rejected_bare in (bare_admin, bare_admin / "objects", bare_admin / "new-sub"):
            proc = run_tool(
                SYNC,
                "--source",
                str(source),
                "--dest",
                str(rejected_bare),
                "--no-git",
                "--clean-extra",
            )
            assert proc.returncode != 0, f"bare Git admin dest must be rejected: {rejected_bare}"
            assert snapshot_tree_with_dirs(bare_admin) == before_bare

        ordinary_mirror = base / "ordinary-mirror-positive"
        ok_ordinary = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(ordinary_mirror),
            "--no-git",
            "--clean-extra",
        )
        assert ok_ordinary.returncode == 0, ok_ordinary.stderr
        assert (ordinary_mirror / "src" / "keep.cc").is_file()

        # F1.10: Real bare Git repository (direct, descendant, and enclosing staging directory)
        #        must be rejected before any writes/pruning, preserving all contents and mtimes.
        #        An ordinary directory whose name merely ends in `.git` must still succeed.
        bare_stage = base / "bare-staging"
        bare_repo = bare_stage / "service.git"
        bare_stage.mkdir()
        subprocess.run(
            ["git", "init", "--bare", "-q", str(bare_repo)],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        (bare_stage / "neighbor.txt").write_bytes(b"preserve bare neighbor\n")
        before_bare_stage = snapshot_tree_with_dirs(bare_stage)

        for rejected_bare_target in (
            bare_repo,
            bare_repo / "objects",
            bare_stage,
        ):
            proc = run_tool(
                SYNC,
                "--source",
                str(source),
                "--dest",
                str(rejected_bare_target),
                "--no-git",
                "--clean-extra",
            )
            assert proc.returncode != 0, (
                f"real bare repo target must be rejected: {rejected_bare_target}"
            )
            assert snapshot_tree_with_dirs(bare_stage) == before_bare_stage, (
                f"rejected bare repo target mutated staging tree: {rejected_bare_target}"
            )

        # Positive control: ordinary directory whose name ends in `.git` (not a bare Git repo).
        dotgit_suffix_dest = base / "ordinary-docs.git"
        dotgit_suffix_dest.mkdir()
        (dotgit_suffix_dest / "old.txt").write_bytes(b"clean me\n")
        manifest_suffix = base / "suffix-manifest.json"
        ok_suffix = run_tool(
            SYNC,
            "--source",
            str(source),
            "--dest",
            str(dotgit_suffix_dest),
            "--manifest",
            str(manifest_suffix),
            "--no-git",
            "--clean-extra",
        )
        assert ok_suffix.returncode == 0, ok_suffix.stderr
        assert (dotgit_suffix_dest / "src" / "keep.cc").is_file()
        assert not (dotgit_suffix_dest / "old.txt").exists()
        ok_suffix_verify = run_tool(
            VERIFY,
            "--mirror",
            str(dotgit_suffix_dest),
            "--manifest",
            str(manifest_suffix),
            "--source",
            str(source),
        )
        assert ok_suffix_verify.returncode == 0, ok_suffix_verify.stdout + ok_suffix_verify.stderr
        assert json.loads(ok_suffix_verify.stdout)["ok"] is True


def test_default_cli_no_bytecode_writes() -> None:
    """P2 regression: default CLI (no `-B`) writes zero `__pycache__` into source or mirror."""
    with tempfile.TemporaryDirectory(prefix="workerlet-no-pyc-cli-") as tmp:
        base = Path(tmp)
        for mode in ("directory", "git"):
            case_dir = base / f"case-{mode}"
            src = case_dir / "source"
            mirror = case_dir / "mirror"
            manifest = case_dir / "manifest.json"
            (src / "tools").mkdir(parents=True)
            (src / "app").mkdir(parents=True)
            for tool_name in (
                "source_mirror_common.py",
                "sync-source-mirror.py",
                "verify-source-mirror.py",
            ):
                shutil.copy2(ROOT / "tools" / tool_name, src / "tools" / tool_name)
            (src / "app" / "main.cc").write_bytes(b"int main() { return 0; }\n")

            if mode == "git":
                subprocess.run(
                    ["git", "-C", str(src), "init", "-q"], check=True, stdout=subprocess.PIPE
                )
                subprocess.run(
                    ["git", "-C", str(src), "config", "user.email", "test@workerlet.invalid"],
                    check=True,
                )
                subprocess.run(
                    ["git", "-C", str(src), "config", "user.name", "workerlet Test"],
                    check=True,
                )
                subprocess.run(["git", "-C", str(src), "add", "-A"], check=True)
                subprocess.run(
                    ["git", "-C", str(src), "commit", "-q", "-m", "initial"],
                    check=True,
                    stdout=subprocess.PIPE,
                )

            before_src = snapshot_tree_with_dirs(src)
            sync_args = [
                "--source",
                str(src),
                "--dest",
                str(mirror),
                "--manifest",
                str(manifest),
                "--clean-extra",
            ]
            if mode == "directory":
                sync_args.append("--no-git")

            # 1. Default CLI sync invoked from inside source must not write __pycache__ into source.
            sync_proc = run_default_cli(src / "tools" / "sync-source-mirror.py", *sync_args)
            assert sync_proc.returncode == 0, sync_proc.stdout + sync_proc.stderr
            assert not (src / "tools" / "__pycache__").exists(), (
                f"sync created __pycache__ in source ({mode})"
            )
            assert snapshot_tree_with_dirs(src) == before_src, (
                f"default CLI sync mutated source tree/mtimes ({mode})"
            )

            before_mir = snapshot_tree_with_dirs(mirror)

            # 2. Default CLI verify invoked from source (positive) leaves both trees untouched.
            v_src = run_default_cli(
                src / "tools" / "verify-source-mirror.py",
                "--mirror",
                str(mirror),
                "--manifest",
                str(manifest),
                "--source",
                str(src),
            )
            assert v_src.returncode == 0, v_src.stdout + v_src.stderr
            assert json.loads(v_src.stdout)["ok"] is True
            assert not (src / "tools" / "__pycache__").exists()
            assert snapshot_tree_with_dirs(src) == before_src
            assert snapshot_tree_with_dirs(mirror) == before_mir

            # 3. Default CLI verify invoked directly from mirror (positive) leaves both untouched.
            v_mir = run_default_cli(
                mirror / "tools" / "verify-source-mirror.py",
                "--mirror",
                str(mirror),
                "--manifest",
                str(manifest),
                "--source",
                str(src),
            )
            assert v_mir.returncode == 0, v_mir.stdout + v_mir.stderr
            assert json.loads(v_mir.stdout)["ok"] is True
            assert not (mirror / "tools" / "__pycache__").exists()
            assert snapshot_tree_with_dirs(src) == before_src
            assert snapshot_tree_with_dirs(mirror) == before_mir

            # 4. Negative check via default CLI from mirror also leaves both trees untouched.
            (mirror / "app" / "main.cc").write_bytes(b"int main() { return 1; }\n")
            before_bad_mir = snapshot_tree_with_dirs(mirror)
            v_bad = run_default_cli(
                mirror / "tools" / "verify-source-mirror.py",
                "--mirror",
                str(mirror),
                "--manifest",
                str(manifest),
                "--source",
                str(src),
            )
            assert v_bad.returncode != 0
            assert json.loads(v_bad.stdout)["ok"] is False
            assert not (mirror / "tools" / "__pycache__").exists()
            assert snapshot_tree_with_dirs(src) == before_src
            assert snapshot_tree_with_dirs(mirror) == before_bad_mir


def test_verify_rejects_links() -> None:
    """P2 regression: verifier rejects root symlink/junction and unlisted link entries in mirror."""
    with tempfile.TemporaryDirectory(prefix="workerlet-verify-links-") as tmp:
        base = Path(tmp)
        source = base / "source"
        mirror = base / "mirror"
        manifest = base / "manifest.json"
        (source / "src").mkdir(parents=True)
        (source / "src" / "hello.cc").write_bytes(b"int hello() { return 1; }\n")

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

        # Positive control: ordinary mirror passes.
        ok = run_tool(
            VERIFY, "--mirror", str(mirror), "--manifest", str(manifest), "--source", str(source)
        )
        assert ok.returncode == 0, ok.stdout + ok.stderr
        assert json.loads(ok.stdout)["ok"] is True

        # 1. Root symlink (POSIX) or directory junction (Windows) must fail with 0 mutations.
        root_alias = base / "mirror-root-alias"
        assert create_dir_link(root_alias, mirror), "expected root alias link/junction"
        before_mir = snapshot_tree_with_dirs(mirror)
        before_src = snapshot_tree_with_dirs(source)
        bad_root = run_tool(
            VERIFY,
            "--mirror",
            str(root_alias),
            "--manifest",
            str(manifest),
            "--source",
            str(source),
        )
        assert bad_root.returncode != 0, "root symlink/junction mirror must be rejected"
        payload = json.loads(bad_root.stdout)
        assert payload["ok"] is False
        assert any("symlink or junction" in e for e in payload["errors"]), payload["errors"]
        assert snapshot_tree_with_dirs(mirror) == before_mir
        assert snapshot_tree_with_dirs(source) == before_src

        # 2. Unlisted directory symlink/junction inside the mirror must fail with 0 mutations.
        outside = base / "outside"
        outside.mkdir()
        (outside / "x.txt").write_bytes(b"outside\n")
        nested_dir_link = mirror / "extra_dir_link"
        assert create_dir_link(nested_dir_link, outside)
        assert_verify_fails_readonly(
            source, mirror, manifest, "unexpected symlink/junction in mirror"
        )
        if os.name == "nt":
            os.rmdir(nested_dir_link)
        else:
            nested_dir_link.unlink()

        # 3. Unlisted file symlink pointing to another file inside the mirror must fail.
        file_link = mirror / "src" / "alias.cc"
        file_link_created = False
        try:
            os.symlink(mirror / "src" / "hello.cc", file_link)
            file_link_created = True
        except OSError:
            # Windows non-elevated shells without Developer Mode may disallow file symlinks.
            assert os.name == "nt"
        if file_link_created:
            assert_verify_fails_readonly(
                source, mirror, manifest, "unexpected symlink/junction in mirror"
            )
            file_link.unlink()


def test_verify_contracts() -> None:
    with tempfile.TemporaryDirectory(prefix="workerlet-ro-verify-") as tmp:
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
    with tempfile.TemporaryDirectory(prefix="workerlet-nested-git-roundtrip-") as tmp:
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


def test_unreadable_directory_errors_propagate() -> None:
    """P2 regression: unreadable source or mirror dirs fail verify and preflight sync."""
    if os.name == "nt":
        return
    if hasattr(os, "geteuid") and os.geteuid() == 0:
        return

    with tempfile.TemporaryDirectory(prefix="workerlet-unreadable-dir-") as tmp:
        base = Path(tmp)
        source = base / "source"
        mirror = base / "mirror"
        manifest = base / "manifest.json"
        (source / "src").mkdir(parents=True)
        (source / "src" / "hello.cc").write_bytes(b"int hello() { return 1; }\n")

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

        # Positive control: readable mirror passes.
        ok = run_tool(
            VERIFY, "--mirror", str(mirror), "--manifest", str(manifest), "--source", str(source)
        )
        assert ok.returncode == 0, ok.stdout + ok.stderr
        assert json.loads(ok.stdout)["ok"] is True

        # 1. Unreadable directory inside mirror containing an extra file must fail verify AND
        #    reject sync preflight before mutating anything; restoring permissions exposes extra.
        locked_mir = mirror / "locked_mirror"
        locked_mir.mkdir()
        (locked_mir / "extra.txt").write_bytes(b"hidden extra\n")
        os.chmod(locked_mir, 0o000)
        try:
            bad_mir = run_tool(
                VERIFY,
                "--mirror",
                str(mirror),
                "--manifest",
                str(manifest),
                "--source",
                str(source),
            )
            assert bad_mir.returncode != 0, "unreadable mirror dir must fail verification"
            payload = json.loads(bad_mir.stdout)
            assert payload["ok"] is False
            assert any("locked_mirror" in e for e in payload["errors"]), payload["errors"]

            # Sync targeting mirror with unreadable subdir must fail preflight with 0 mutations.
            hello_before = (
                hashlib.sha256((mirror / "src" / "hello.cc").read_bytes()).hexdigest(),
                (mirror / "src" / "hello.cc").stat().st_mtime_ns,
            )
            (source / "src" / "hello.cc").write_bytes(b"int hello() { return 999; }\n")
            bad_sync_dest = run_tool(
                SYNC,
                "--source",
                str(source),
                "--dest",
                str(mirror),
                "--no-git",
                "--clean-extra",
            )
            assert bad_sync_dest.returncode != 0, "unreadable dest dir must fail sync preflight"
            hello_after = (
                hashlib.sha256((mirror / "src" / "hello.cc").read_bytes()).hexdigest(),
                (mirror / "src" / "hello.cc").stat().st_mtime_ns,
            )
            assert hello_after == hello_before, "unreadable dest preflight mutated mirror"
            (source / "src" / "hello.cc").write_bytes(b"int hello() { return 1; }\n")
        finally:
            os.chmod(locked_mir, 0o755)

        # Restored permissions now reveal the extra file.
        assert_verify_fails_readonly(
            source, mirror, manifest, "unexpected extra file in mirror: locked_mirror/extra.txt"
        )
        shutil.rmtree(locked_mir)

        # 2. Unreadable directory inside source must fail verify AND reject sync before creating
        #    destination; restoring permissions exposes the missing source file.
        locked_src = source / "locked_source"
        locked_src.mkdir()
        (locked_src / "missing.cc").write_bytes(b"int m() { return 2; }\n")
        os.chmod(locked_src, 0o000)
        fresh_dest = base / "fresh-dest"
        try:
            bad_src = run_tool(
                VERIFY,
                "--mirror",
                str(mirror),
                "--manifest",
                str(manifest),
                "--source",
                str(source),
            )
            assert bad_src.returncode != 0, "unreadable source dir must fail verification"
            payload = json.loads(bad_src.stdout)
            assert payload["ok"] is False
            assert any("locked_source" in e for e in payload["errors"]), payload["errors"]

            bad_sync_src = run_tool(
                SYNC,
                "--source",
                str(source),
                "--dest",
                str(fresh_dest),
                "--no-git",
                "--clean-extra",
            )
            assert bad_sync_src.returncode != 0, "unreadable source dir must fail sync preflight"
            assert not fresh_dest.exists(), "unreadable source preflight must not create dest"
        finally:
            os.chmod(locked_src, 0o755)

        # Restored permissions now reveal the missing source file.
        assert_verify_fails_readonly(
            source, mirror, manifest, "source file missing from manifest: locked_source/missing.cc"
        )
        shutil.rmtree(locked_src)

        # Restored clean state passes again.
        ok_again = run_tool(
            VERIFY, "--mirror", str(mirror), "--manifest", str(manifest), "--source", str(source)
        )
        assert ok_again.returncode == 0, ok_again.stdout + ok_again.stderr
        assert json.loads(ok_again.stdout)["ok"] is True


def main() -> None:
    test_sync_root_safety()
    test_verify_contracts()
    test_directory_mode_nested_git_sync_and_verify()
    test_default_cli_no_bytecode_writes()
    test_verify_rejects_links()
    test_unreadable_directory_errors_propagate()
    print("source_mirror_read_only_verify: PASSED (all F1/F2 contracts)")


if __name__ == "__main__":
    main()
