"""Temporary fixtures for both manifests, including unexpected files."""

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import verify_delivery as release


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        paths = set(release.RUNTIME) | set(release.SOURCE_FILES) | {release.SDK}
        paths.update(sub + "/example" for sub in release.SOURCE_TREES)
        for name in paths | {"userdata/a", "#ignored", "paths.local.json"}:
            file = self.root / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(b"fixture")
        for src, filename in [(True, release.SOURCE_SUMS), (False, release.INSTALL_SUMS)]:
            (self.root / filename).write_text(
                release.manifest(release.inventory(self.root, src)), encoding="utf-8"
            )

    def test_libraries_are_local_and_media_excluded(self):
        n = release.verify(self.root, True)
        (self.root / "userdata/a").unlink()
        (self.root / "paths.local.json").unlink()
        self.assertEqual(release.verify(self.root), n + len(release.RUNTIME) + 2)
        (self.root / release.SDK).unlink()
        self.assertEqual(release.verify(self.root, True), n)
        with self.assertRaises(OSError):
            release.verify(self.root)

    def test_malicious_and_duplicate_manifest_entries(self):
        manifest = self.root / release.INSTALL_SUMS
        old = manifest.read_text()
        for path in ("../test", "host/../x", r"D:\foo", "//server", "host//example", "README.MD"):
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, "Duplicate|Malformed"):
                manifest.write_text(old + "f" * 64 + "  " + path + "\n")
                release.verify(self.root)

    def test_unexpected_runtime_and_changed_code(self):
        extra = self.root / "engine/surplus.dll"
        extra.touch()
        with self.assertRaisesRegex(ValueError, "runtime"):
            release.verify(self.root)
        extra.unlink()
        (self.root / "src/example").write_bytes(b"update")
        for src in (True, False):
            with self.assertRaisesRegex(ValueError, "modified"):
                release.verify(self.root, src)


if __name__ == "__main__":
    unittest.main()
