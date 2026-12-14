"""Unit tests for scripts/pack_installer_payload.py payload-version gating.

Run: py -3 scripts/test_pack_installer_payload.py
Verifies the installer packer refuses development builds and any DLL whose version does not
match repo VERSION, so a stale or dev CSP-Turbo.dll can never ship inside CSP-Turbo-Setup.exe.
"""
from __future__ import annotations

import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / "pack_installer_payload.py"
_spec = importlib.util.spec_from_file_location("pack_installer_payload", SCRIPT)
assert _spec is not None and _spec.loader is not None
pack = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(pack)


class ResolvePayloadVersionTests(unittest.TestCase):
    def test_clean_matching_release_is_accepted(self) -> None:
        self.assertEqual(pack.resolve_payload_version("1.2.3", None, "1.2.3"), "1.2.3")

    def test_dev_build_is_rejected(self) -> None:
        with self.assertRaisesRegex(pack.PayloadVersionError, "development build"):
            pack.resolve_payload_version("1.2.3_dev_45", None, "1.2.3")

    def test_dev_build_is_rejected_even_with_allow_mismatch(self) -> None:
        with self.assertRaises(pack.PayloadVersionError):
            pack.resolve_payload_version("1.2.3_dev_45", None, "1.2.3", allow_mismatch=True)

    def test_dev_override_is_rejected(self) -> None:
        with self.assertRaises(pack.PayloadVersionError):
            pack.resolve_payload_version("1.2.3", "1.2.3_dev_1", "1.2.3")

    def test_mismatched_version_is_rejected(self) -> None:
        with self.assertRaisesRegex(pack.PayloadVersionError, "does not match repo VERSION"):
            pack.resolve_payload_version("1.2.2", None, "1.2.3")

    def test_mismatch_allowed_only_with_test_flag(self) -> None:
        self.assertEqual(pack.resolve_payload_version("1.2.2", None, "1.2.3", allow_mismatch=True), "1.2.2")

    def test_suffix_after_xyz_is_rejected(self) -> None:
        for bad in ("1.2.3.4", "1.2.3-rc1", "1.2.3+build", "v1.2.3", "1.2"):
            with self.subTest(bad=bad), self.assertRaises(pack.PayloadVersionError):
                pack.resolve_payload_version(bad, None, "1.2.3")

    def test_missing_versioninfo_is_rejected(self) -> None:
        with self.assertRaisesRegex(pack.PayloadVersionError, "VERSIONINFO"):
            pack.resolve_payload_version(None, None, "1.2.3")

    def test_override_must_match_dll(self) -> None:
        with self.assertRaisesRegex(pack.PayloadVersionError, "does not match the DLL"):
            pack.resolve_payload_version("1.2.2", "1.2.3", "1.2.3")

    def test_override_used_when_dll_has_no_versioninfo_only_in_test_mode(self) -> None:
        self.assertEqual(pack.resolve_payload_version(None, "1.2.3", "1.2.3", allow_mismatch=True), "1.2.3")


class ReadRepoVersionTests(unittest.TestCase):
    def test_reads_and_validates(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "VERSION").write_text("2.0.1\n", encoding="utf-8")
            self.assertEqual(pack.read_repo_version(root), "2.0.1")
            (root / "VERSION").write_text("2.0.1_dev_3\n", encoding="utf-8")
            with self.assertRaises(pack.PayloadVersionError):
                pack.read_repo_version(root)

    def test_missing_version_file(self) -> None:
        with tempfile.TemporaryDirectory() as td, self.assertRaises(pack.PayloadVersionError):
            pack.read_repo_version(Path(td))


class MainEndToEndTests(unittest.TestCase):
    """Runs the real CLI against a system DLL whose FileVersion is not a clean X.Y.Z release."""

    def test_cli_refuses_non_release_dll(self) -> None:
        sys_dll = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "version.dll"
        if not sys_dll.exists():
            self.skipTest("system version.dll not found")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "VERSION").write_text("1.2.3\n", encoding="utf-8")
            build = root / "build"
            proc = subprocess.run(
                [sys.executable, "-I", str(SCRIPT), "--repo-root", str(root), "--build-dir", str(build), "--dll", str(sys_dll)],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("[PACK] ERROR", proc.stderr)
            self.assertFalse((build / "installer_payload_meta.hpp").exists(), "no payload metadata may be written")


if __name__ == "__main__":
    unittest.main(verbosity=2)
