"""Negative controls against the real upload verifier and the runner's own release archive."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    verifier = Path(__file__).resolve().parents[1] / "tools/verify-release-package.py"
    with tempfile.TemporaryDirectory(prefix="workerlet-upload-controls-") as name:
        scratch = Path(name)
        output = scratch / "review.json"
        base = {**os.environ, "RUNNER_TEMP": name, "WORKERLET_PACKAGE_REVIEW_OUT": str(output)}

        def reject(env, reason):
            run = subprocess.run(
                [sys.executable, str(verifier)],
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )
            if run.returncode == 0 or reason not in run.stderr or output.exists():
                raise AssertionError(f"expected verifier rejection for {reason}: {run.stderr}")

        for key in ("WORKERLET_OPENSSL_PROVIDER_REPORT", "WORKERLET_CARES_PROVIDER_REPORT"):
            incomplete = base.copy()
            del incomplete[key]
            reject(
                incomplete,
                "WORKERLET_OPENSSL_PROVIDER_REPORT and WORKERLET_CARES_PROVIDER_REPORT are required",
            )

        key = "WORKERLET_CARES_PROVIDER_REPORT"
        drift = json.loads(Path(base[key]).read_text(encoding="utf-8"))
        (library,) = drift["libraries"]
        digest = library["sha256"]
        library["sha256"] = ("1" if digest[0] == "0" else "0") + digest[1:]
        changed = scratch / "changed-cares.json"
        changed.write_text(json.dumps(drift), encoding="utf-8")
        reject({**base, key: str(changed)}, "differs from built provider digest")
    print("upload verifier rejected both missing reports and changed c-ares digest")


if __name__ == "__main__":
    main()
