"""Transport controls only; a successful unpack is never performance acceptance."""

import gzip
import hashlib
import io
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))
import perf_archive as packed
from perf_evidence import EvidenceError

PREFIX = "bench/results/test-session-cold"
RELEASE = "v0.4.3"
ASSET = "test-session-cold.tar.gz"
URL = f"{packed.RELEASE_URL_PREFIX}{RELEASE}/{ASSET}"
BODY = b"original sealed evidence bytes\n"


class PackedArchiveTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="capsid-packed-control-")
        self.root = Path(self.temp.name)
        (self.root / "perf-site").mkdir(parents=True)
        self.archives = self.root / "local-archives"
        self.archives.mkdir(parents=True)

    def tearDown(self):
        self.temp.cleanup()

    def fixture(self, members=None, files=1, total=None, trailer=b""):
        members = members or [(PREFIX + "/sample.json", BODY, tarfile.REGTYPE)]
        raw = io.BytesIO()
        with tarfile.open(fileobj=raw, mode="w") as archive:
            for name, content, kind in members:
                member = tarfile.TarInfo(name)
                member.type = kind
                member.size = len(content) if kind == tarfile.REGTYPE else 0
                if kind == tarfile.SYMTYPE:
                    member.linkname = "../../escape"
                archive.addfile(member, io.BytesIO(content) if member.size else None)
        data = gzip.compress(raw.getvalue() + trailer, mtime=0)
        (self.archives / ASSET).write_bytes(data)
        bundle = {
            "asset": ASSET,
            "bytes": len(data),
            "files": files,
            "lane": "cold-start",
            "prefix": PREFIX,
            "release": RELEASE,
            "sha256": hashlib.sha256(data).hexdigest(),
            "uncompressedBytes": total
            if total is not None
            else sum(len(body) for _, body, kind in members if kind == tarfile.REGTYPE) or 1,
            "url": URL,
        }
        index = {"schema": 2, "contract": "capsid-perf-packed-archives-v2", "bundles": [bundle]}
        self.write_index(index)
        return index

    def write_index(self, value):
        (self.root / "perf-site/archive-index.json").write_text(json.dumps(value), encoding="utf-8")

    def test_bundle_limit_allows_growth_and_rejects_overflow(self):
        index = self.fixture()
        first = index["bundles"][0]
        for n in range(1, packed.MAX_BUNDLES):
            asset = f"{n}-{ASSET}"
            index["bundles"].append(
                dict(
                    first,
                    prefix=f"{PREFIX}-{n}",
                    asset=asset,
                    url=f"{packed.RELEASE_URL_PREFIX}{RELEASE}/{asset}",
                )
            )
        self.write_index(index)
        self.assertEqual(packed.load_index(self.root), index)
        index["bundles"].append(first)
        self.write_index(index)
        with self.assertRaisesRegex(EvidenceError, "invalid packed performance bundle list"):
            packed.load_index(self.root)

    def test_restores_archive_dir_and_cache_hit_without_changing_input(self):
        index = self.fixture()
        source_bytes = (self.archives / ASSET).read_bytes()
        target = self.root / "restored"
        report = packed.materialize(self.root, target, [PREFIX], archive_dir=self.archives)
        self.assertEqual((target / PREFIX / "sample.json").read_bytes(), BODY)
        self.assertEqual(
            report["files"], {PREFIX + "/sample.json": hashlib.sha256(BODY).hexdigest()}
        )
        self.assertEqual(source_bytes, (self.archives / ASSET).read_bytes())
        with self.assertRaisesRegex(EvidenceError, "must be new"):
            packed.materialize(self.root, target, archive_dir=self.archives)

        # Pre-populated cache_dir must verify and restore with zero network calls.
        cache = self.root / "cache"
        cache.mkdir()
        bundle = index["bundles"][0]
        cached_file = cache / f"{bundle['sha256']}-{bundle['asset']}"
        cached_file.write_bytes(source_bytes)
        cached_target = self.root / "restored-from-cache"
        cached_report = packed.materialize(self.root, cached_target, [PREFIX], cache_dir=cache)
        self.assertEqual((cached_target / PREFIX / "sample.json").read_bytes(), BODY)
        self.assertEqual(cached_report["files"], report["files"])

    def test_restores_bounded_pax_long_names(self):
        name = PREFIX + "/" + "long-directory-" * 10 + "/sample.json"
        self.fixture([(name, BODY, tarfile.REGTYPE)])
        target = self.root / "long-path"
        packed.materialize(self.root, target, archive_dir=self.archives)
        self.assertEqual((target / name).read_bytes(), BODY)

    def test_rejects_metadata_allocations_before_processing(self):
        for number, size in enumerate([8193, 2**30]):
            index = self.fixture()
            header = tarfile.TarInfo("pax-metadata")
            header.type, header.size = tarfile.XHDTYPE, size
            data = gzip.compress(header.tobuf(format=tarfile.USTAR_FORMAT) + b"\0" * 1024, mtime=0)
            (self.archives / ASSET).write_bytes(data)
            index["bundles"][0].update(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
            self.write_index(index)
            with self.subTest(size=size), self.assertRaisesRegex(EvidenceError, "metadata header"):
                packed.materialize(
                    self.root, self.root / ("metadata-" + str(number)), archive_dir=self.archives
                )
            self.assertFalse((self.root / ("metadata-" + str(number)) / PREFIX).exists())

    def test_rejects_chained_pax_metadata_before_recursion(self):
        index = self.fixture()
        original = gzip.decompress((self.archives / ASSET).read_bytes())
        header = tarfile.TarInfo("pax-metadata")
        header.type = tarfile.XHDTYPE
        block = header.tobuf(format=tarfile.USTAR_FORMAT)
        data = gzip.compress(block + block + original, mtime=0)
        (self.archives / ASSET).write_bytes(data)
        index["bundles"][0].update(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
        self.write_index(index)
        with self.assertRaisesRegex(EvidenceError, "metadata header"):
            packed.materialize(self.root, self.root / "chained-pax", archive_dir=self.archives)

    def test_rejects_coherently_rehashed_bad_gzip_crc(self):
        index = self.fixture()
        data = bytearray((self.archives / ASSET).read_bytes())
        data[-8] ^= 1
        (self.archives / ASSET).write_bytes(data)
        index["bundles"][0]["sha256"] = hashlib.sha256(data).hexdigest()
        self.write_index(index)
        with self.assertRaisesRegex(EvidenceError, "invalid packed archive stream"):
            packed.materialize(self.root, self.root / "bad-crc", archive_dir=self.archives)

    def test_rejects_changed_transport_before_unpacking(self):
        self.fixture()
        path = self.archives / ASSET
        data = bytearray(path.read_bytes())
        data[12] ^= 1
        path.write_bytes(data)
        with self.assertRaisesRegex(EvidenceError, "digest mismatch"):
            packed.materialize(self.root, self.root / "bad", archive_dir=self.archives)
        self.assertFalse((self.root / "bad" / PREFIX).exists())

    def test_rejects_unsafe_members_and_links(self):
        members = [
            PREFIX + "/../../escape",
            "/absolute",
            "C:/drive",
            PREFIX + "/name:ads",
            PREFIX + "/../escape",
            PREFIX + "/back\\slash",
        ]
        for number, name in enumerate(members):
            self.fixture([(name, BODY, tarfile.REGTYPE)])
            with self.subTest(name=name), self.assertRaises(EvidenceError):
                packed.materialize(
                    self.root, self.root / ("unsafe-" + str(number)), archive_dir=self.archives
                )
        for number, kind in enumerate([tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.FIFOTYPE]):
            self.fixture([(PREFIX + "/special", b"", kind)])
            with self.subTest(kind=kind), self.assertRaisesRegex(EvidenceError, "non-regular"):
                packed.materialize(
                    self.root, self.root / ("link-" + str(number)), archive_dir=self.archives
                )
        self.assertFalse((self.root / "escape").exists())

    def test_rejects_duplicate_case_alias_and_wrong_prefix(self):
        for number, names in enumerate(
            [
                (PREFIX + "/one", PREFIX + "/one"),
                (PREFIX + "/one", PREFIX + "/ONE"),
                (PREFIX + "/one", "bench/results/other/two"),
            ]
        ):
            self.fixture([(n, BODY, tarfile.REGTYPE) for n in names], files=2)
            with self.subTest(names=names), self.assertRaises(EvidenceError):
                packed.materialize(
                    self.root, self.root / ("alias-" + str(number)), archive_dir=self.archives
                )

    def test_rejects_declared_file_and_byte_count_lies(self):
        for number, (files, total) in enumerate(
            [(2, len(BODY)), (1, len(BODY) + 1), (1, len(BODY) - 1)]
        ):
            self.fixture(files=files, total=total)
            with self.subTest(files=files, total=total), self.assertRaises(EvidenceError):
                packed.materialize(
                    self.root, self.root / ("bounds-" + str(number)), archive_dir=self.archives
                )

    def test_rejects_extra_files_and_decompression_bomb_padding(self):
        self.fixture(
            [(PREFIX + "/one", BODY, tarfile.REGTYPE), (PREFIX + "/two", BODY, tarfile.REGTYPE)],
            files=1,
        )
        with self.assertRaisesRegex(EvidenceError, "declared bounds"):
            packed.materialize(self.root, self.root / "extra", archive_dir=self.archives)
        self.fixture(trailer=b"\0" * (2 * 1024 * 1024))
        with self.assertRaisesRegex(EvidenceError, "decompressed transport exceeds bound"):
            packed.materialize(self.root, self.root / "bomb", archive_dir=self.archives)

    def test_rejects_untrusted_url_bad_release_and_unexpected_scope(self):
        index = self.fixture()
        with self.assertRaisesRegex(EvidenceError, "match verified points"):
            packed.materialize(
                self.root, self.root / "scope", ["bench/results/another"], archive_dir=self.archives
            )
        self.assertFalse((self.root / "scope").exists())

        index["bundles"][0]["url"] = "https://evil.example/payload.tar.gz"
        self.write_index(index)
        with self.assertRaisesRegex(EvidenceError, "release transport URL"):
            packed.materialize(self.root, self.root / "bad-url", archive_dir=self.archives)

        index = self.fixture()
        index["bundles"][0]["release"] = "perf-archives"
        index["bundles"][0]["url"] = f"{packed.RELEASE_URL_PREFIX}perf-archives/{ASSET}"
        self.write_index(index)
        perf_target = self.root / "perf-archives-release"
        perf_report = packed.materialize(
            self.root, perf_target, [PREFIX], archive_dir=self.archives
        )
        self.assertEqual(
            perf_report["files"], {PREFIX + "/sample.json": hashlib.sha256(BODY).hexdigest()}
        )

        index = self.fixture()
        index["bundles"][0]["release"] = "../bad"
        self.write_index(index)
        with self.assertRaisesRegex(EvidenceError, "release tag"):
            packed.materialize(self.root, self.root / "bad-tag", archive_dir=self.archives)

        (self.root / "perf-site/archive-index.json").write_text(
            '{"schema":2,"schema":2}', encoding="utf-8"
        )
        with self.assertRaises(EvidenceError):
            packed.materialize(self.root, self.root / "duplicate-json", archive_dir=self.archives)


if __name__ == "__main__":
    unittest.main()
