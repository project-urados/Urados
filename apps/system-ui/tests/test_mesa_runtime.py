import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

import mesa_runtime


class MesaRuntimeTests(unittest.TestCase):
    def test_bundle_discovery_and_diagnostics(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "mesa-runtime"
            (root / "lib").mkdir(parents=True)
            (root / "licenses" / "mesa").mkdir(parents=True)
            (root / "licenses" / "third-party").mkdir(parents=True)
            (root / "lib" / "libEGL.so.1").write_bytes(b"placeholder")
            manifest = {
                "schema_version": 1,
                "mesa_version": "test-version",
                "source_commit": "abc123",
                "architecture": "x86_64",
                "drivers": ["iris_dri.so"],
                "libraries": ["libEGL.so.1"],
                "required_libraries": ["lib/libEGL.so.1"],
                "license_dir": "licenses/mesa",
                "third_party_license_dir": "licenses/third-party",
                "license_review_required": True,
            }
            (root / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
            with mock.patch.object(mesa_runtime.sys, "path", [temp]):
                located, loaded, error = mesa_runtime.locate_bundle()
                report = mesa_runtime.diagnostics()
            self.assertEqual(located, root)
            self.assertEqual(loaded["mesa_version"], "test-version")
            self.assertIsNone(error)
            self.assertTrue(report["bundle"]["ready"])
            self.assertTrue(report["bundle"]["licenses_present"])
            self.assertEqual(report["bundle"]["missing_required_files"], [])

    def test_configure_sets_private_driver_and_vendor_paths(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "mesa-runtime"
            libdir = root / "lib"
            libdir.mkdir(parents=True)
            (libdir / "iris_dri.so").write_bytes(b"placeholder")
            vendor = root / "share" / "glvnd" / "egl_vendor.d" / "50_mesa.json"
            vendor.parent.mkdir(parents=True)
            vendor.write_text("{}", encoding="utf-8")
            (root / "manifest.json").write_text(json.dumps({
                "schema_version": 1,
                "egl_vendor_json": "share/glvnd/egl_vendor.d/50_mesa.json",
            }), encoding="utf-8")
            with mock.patch.object(mesa_runtime.sys, "path", [temp]), \
                    mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("LIBGL_DRIVERS_PATH", None)
                os.environ.pop("__EGL_VENDOR_LIBRARY_FILENAMES", None)
                mesa_runtime.configure_mesa_runtime()
                self.assertEqual(os.environ["LIBGL_DRIVERS_PATH"], str(libdir))
                self.assertEqual(os.environ["__EGL_VENDOR_LIBRARY_FILENAMES"], str(vendor))

    def test_missing_bundle_and_no_drm_devices_are_reported(self):
        with tempfile.TemporaryDirectory() as temp:
            with mock.patch.object(mesa_runtime.sys, "path", [temp]):
                self.assertEqual(mesa_runtime.drm_devices(temp, Path(temp) / "sys"), [])
                report = mesa_runtime.diagnostics()
            self.assertFalse(report["bundle"]["available"])
            self.assertEqual(report["drm_devices"], [])

    def test_drm_node_inventory_includes_permissions_and_sysfs_ids(self):
        with tempfile.TemporaryDirectory() as temp:
            dev = Path(temp) / "dev-dri"
            sysfs = Path(temp) / "sys-class-drm"
            dev.mkdir()
            (dev / "card2").touch()
            (dev / "renderD128").touch()
            device = sysfs / "card2" / "device"
            device.mkdir(parents=True)
            driver = Path(temp) / "sys-bus-drivers" / "i915"
            driver.mkdir(parents=True)
            (device / "driver").symlink_to(driver, target_is_directory=True)
            (device / "vendor").write_text("0x8086\n", encoding="ascii")
            (device / "device").write_text("0x1234\n", encoding="ascii")
            nodes = mesa_runtime.drm_devices(str(dev), str(sysfs))
            self.assertEqual([item["kind"] for item in nodes], ["card", "render"])
            card = nodes[0]
            self.assertEqual(card["kernel_driver"], "i915")
            self.assertEqual(card["vendor_id"], "0x8086")
            self.assertEqual(card["device_id"], "0x1234")
            self.assertIn("readable", card)
            self.assertIn("writable", card)


class MesaStagingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        script = Path(__file__).resolve().parents[1] / "tools" / "stage_mesa_runtime.py"
        spec = importlib.util.spec_from_file_location("stage_mesa_runtime", script)
        cls.stager = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.stager)

    def test_rejects_non_x86_64_host(self):
        with mock.patch.object(self.stager.platform, "machine", return_value="aarch64"):
            with self.assertRaisesRegex(SystemExit, "x86_64 Linux build host"):
                self.stager.main([
                    "--prefix", "/missing-prefix", "--source", "/missing-source",
                    "--version", "test", "--third-party-notices", "/missing-notices",
                ])

    def test_driver_list_validation_and_amd_selections(self):
        self.assertEqual(
            self.stager.parse_driver_list("iris, radeonsi,r600"),
            ("iris", "radeonsi", "r600"),
        )
        with self.assertRaisesRegex(Exception, "unsupported driver"):
            self.stager.parse_driver_list("vulkan")
        with self.assertRaisesRegex(Exception, "must not be repeated"):
            self.stager.parse_driver_list("radeonsi,radeonsi")
        with self.assertRaisesRegex(Exception, "at least one driver"):
            self.stager.parse_driver_list(" , ")

    def test_driver_module_selection_uses_exact_or_shared_gallium_module(self):
        with tempfile.TemporaryDirectory() as temp:
            prefix = Path(temp)
            dri = prefix / "lib" / "dri"
            dri.mkdir(parents=True)
            exact = dri / "radeonsi_dri.so"
            exact.write_bytes(b"exact module")
            generic = dri / "libgallium-26.0.so"
            generic.write_bytes(b"shared module")
            selected = self.stager.select_driver_modules(
                prefix, ("radeonsi", "r600"))
            self.assertEqual(selected, [
                (exact, "radeonsi_dri.so"),
                (generic, "r600_dri.so"),
            ])

    def test_requested_driver_without_module_or_megadriver_fails_clearly(self):
        with tempfile.TemporaryDirectory() as temp:
            with self.assertRaisesRegex(SystemExit, "requested radeonsi driver module not found"):
                self.stager.select_driver_modules(Path(temp), ("radeonsi",))

    def test_reports_missing_prefix_and_source(self):
        with mock.patch.object(self.stager.platform, "machine", return_value="x86_64"):
            with self.assertRaisesRegex(SystemExit, "Mesa prefix does not exist"):
                self.stager.main([
                    "--prefix", "/missing-prefix", "--source", "/missing-source",
                    "--version", "test", "--third-party-notices", "/missing-notices",
                ])
            with tempfile.TemporaryDirectory() as temp:
                prefix = Path(temp) / "prefix"
                prefix.mkdir()
                with self.assertRaisesRegex(SystemExit, "Mesa source tree does not exist"):
                    self.stager.main([
                        "--prefix", str(prefix), "--source", str(prefix / "source"),
                        "--version", "test", "--third-party-notices", str(prefix),
                    ])

    def test_rejects_missing_or_empty_third_party_notices(self):
        with tempfile.TemporaryDirectory() as temp:
            prefix = Path(temp) / "prefix"
            source = Path(temp) / "source"
            notices = Path(temp) / "notices"
            prefix.mkdir()
            source.mkdir()
            notices.mkdir()
            with mock.patch.object(self.stager.platform, "machine", return_value="x86_64"):
                with self.assertRaisesRegex(SystemExit, "third-party notices directory does not exist"):
                    self.stager.main([
                        "--prefix", str(prefix), "--source", str(source),
                        "--version", "test", "--third-party-notices", str(notices / "missing"),
                    ])
                with self.assertRaisesRegex(SystemExit, "third-party notices directory is empty"):
                    self.stager.main([
                        "--prefix", str(prefix), "--source", str(source),
                        "--version", "test", "--third-party-notices", str(notices),
                    ])

    def test_library_alias_is_materialized_without_symlink(self):
        with tempfile.TemporaryDirectory() as temp:
            source_dir = Path(temp) / "source"
            output_dir = Path(temp) / "output"
            source_dir.mkdir()
            output_dir.mkdir()
            real = source_dir / "libexample.so.1.2"
            header = bytearray(20)
            header[:4] = b"\x7fELF"
            header[4] = 2
            header[5] = 1
            header[18:20] = (62).to_bytes(2, "little")
            real.write_bytes(header + b"payload")
            alias = source_dir / "libexample.so.1"
            alias.symlink_to(real.name)
            self.stager.copy_library(real, output_dir, alias_name=alias.name)
            self.stager.copy_library(alias, output_dir)
            self.assertTrue((output_dir / real.name).is_file())
            self.assertTrue((output_dir / alias.name).is_file())
            self.assertFalse((output_dir / alias.name).is_symlink())


if __name__ == "__main__":
    unittest.main()
