# Verify the owned CPack archive before prerelease artifact upload/publication.
from pathlib import Path, PurePosixPath
import hashlib, json, os, re, subprocess, tarfile, tempfile, zipfile

from release_package_architecture import (
    native_release_platform,
    verify_linux_binary,
    verify_linux_manylinux_binary,
    verify_macos_binary,
)
from release_package_providers import verify_release_providers

source = Path.cwd()
expected_platform = os.environ.get("WORKERLET_PACKAGE_PLATFORM", native_release_platform())
expected_libc = "gnu" if expected_platform.startswith("linux-gnu-") else "musl"
assert expected_platform == native_release_platform(libc=expected_libc), (
    "package target differs from native runner"
)
records = []
for archive in sorted(
    [
        *source.glob("build/workerlet-*.tar.gz"),
        *source.glob("build/workerlet-*.zip"),
        *source.glob("build-musl/workerlet-*.tar.gz"),
        *source.glob("build-manylinux/workerlet-*.tar.gz"),
    ]
):
    extension = ".zip" if expected_platform.startswith("windows-") else ".tar.gz"
    assert archive.name.endswith("-" + expected_platform + extension), archive.name
    raw = archive.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    sidecar = Path(str(archive) + ".sha256")
    fields = sidecar.read_text().split()
    assert fields[0].lower() == digest and fields[-1].lstrip("*") == archive.name
    scratch = Path(
        tempfile.mkdtemp(prefix="workerlet-beta-package-", dir=os.environ["RUNNER_TEMP"])
    )
    stem = archive.name[:-7] if archive.name.endswith(".tar.gz") else archive.stem
    if archive.suffix == ".zip":
        with zipfile.ZipFile(archive) as z:
            for info in z.infolist():
                n = PurePosixPath(info.filename)
                assert not n.is_absolute() and ".." not in n.parts and "\\" not in info.filename
                assert (info.external_attr >> 16) & 0o170000 != 0o120000
            z.extractall(scratch)
    else:
        with tarfile.open(archive, "r:gz") as t:
            for info in t.getmembers():
                n = PurePosixPath(info.name)
                assert not n.is_absolute() and ".." not in n.parts and "\\" not in info.name
                assert info.isfile() or info.isdir(), info.name
            t.extractall(scratch)
    roots = [p for p in scratch.iterdir() if p.is_dir()]
    assert len(roots) == 1
    root = roots[0]
    expected_version = re.search(
        r"project\(workerlet_runtime\s+VERSION\s+([^\s)]+)",
        (source / "CMakeLists.txt").read_text(encoding="utf-8"),
    )[1]
    info = (root / "share/workerlet/build-info.txt").read_text()
    assert (
        "commit=" + os.environ["PRODUCT_SHA"] in info
        and "treeClean=true" in info
        and "version=" + expected_version in info
    )
    script = scratch / "verify.cmake"
    script.write_text(
        'cmake_minimum_required(VERSION 3.20)\ninclude("'
        + (source / "cmake/ValidatePackageMetadata.cmake").as_posix()
        + '")\nworkerlet_validate_package_metadata("'
        + root.as_posix()
        + '" "'
        + source.as_posix()
        + '" "'
        + stem
        + '")\n'
    )
    subprocess.run(["cmake", "-P", str(script)], check=True)
    facts = dict(line.split("=", 1) for line in info.splitlines() if "=" in line)
    compat = facts["compatibilityId"]
    assert compat.startswith("sha256:") and len(compat) == 71
    binaries = {}
    architecture_checks = {}
    suffix = ".exe" if os.name == "nt" else ""
    for name in ["workerlet", "workerlet-core", "workerlet-compile"]:
        p = root / "bin" / (name + suffix)
        assert p.is_file()
        data = p.read_bytes()
        if expected_platform.startswith("linux-musl-"):
            architecture_checks[name] = verify_linux_binary(
                p, data, expected_platform.removeprefix("linux-musl-")
            )
        elif expected_platform.startswith("linux-gnu-"):
            architecture_checks[name] = verify_linux_manylinux_binary(
                p, data, expected_platform.removeprefix("linux-gnu-")
            )
        elif expected_platform.startswith("darwin-"):
            architecture_checks[name] = verify_macos_binary(
                data, expected_platform.removeprefix("darwin-")
            )
        assert compat.encode() in data, (name, "embedded compatibility identity")
        binaries[name] = hashlib.sha256(data).hexdigest()
        if name == "workerlet-compile":
            v = subprocess.run(
                [str(p), "--print-compatibility-id"], capture_output=True, timeout=20
            )
            assert v.returncode == 0 and v.stdout.decode().strip() == compat
    sbom = root / "share/workerlet/SBOM.spdx.json"
    openssl_report = os.environ.get("WORKERLET_OPENSSL_PROVIDER_REPORT", "").strip()
    cares_report = os.environ.get("WORKERLET_CARES_PROVIDER_REPORT", "").strip()
    assert openssl_report and cares_report, (
        "WORKERLET_OPENSSL_PROVIDER_REPORT and WORKERLET_CARES_PROVIDER_REPORT are required"
    )
    provider_evidence = verify_release_providers(
        root,
        source,
        expected_platform,
        openssl_install_report=Path(openssl_report),
        cares_install_report=Path(cares_report),
    )
    records.append(
        dict(
            archive=str(archive.relative_to(source)),
            sha256=digest,
            bytes=len(raw),
            sbomSHA256=hashlib.sha256(sbom.read_bytes()).hexdigest(),
            nativeProvidersSHA256=provider_evidence["nativeProvidersSHA256"],
            nativeProviders=provider_evidence["nativeProviders"],
            sourceCommit=os.environ["PRODUCT_SHA"],
            platform=expected_platform,
            binaryArchitectureChecks=architecture_checks,
            binaries=binaries,
            metadataValidatorPassed=True,
        )
    )
assert len(records) == 1, records
Path(os.environ.get("WORKERLET_PACKAGE_REVIEW_OUT", "beta-package-review.json")).write_text(
    json.dumps(dict(complete=True, records=records, publicationPerformed=False), indent=2) + "\n"
)
print(json.dumps(records, indent=2))
