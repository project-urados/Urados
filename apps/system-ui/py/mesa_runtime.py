"""Locate an optional app-local Mesa runtime and report DRM device readiness.

The bundle is installed under the PyApp payload's lib/mesa-runtime directory.
This module configures Mesa before the native renderer is dlopen()'d; it does
not change LD_LIBRARY_PATH because glibc reads that at process startup. The
native render library instead carries an $ORIGIN-relative RUNPATH.
"""

import json
import os
from pathlib import Path
import re
import sys


_BUNDLE_RELATIVE = Path("mesa-runtime")
_CARD_RE = re.compile(r"^card[0-9]+$")
_RENDER_RE = re.compile(r"^renderD[0-9]+$")


def _bundle_candidates():
    seen = set()
    # PyApp's native libraries and copied app-local assets share one lib/ dir.
    # Resolve this from the native library itself rather than the .pyz path.
    try:
        from native import find_library
        candidate = Path(find_library("liburados_compositor.so")).resolve().parent / _BUNDLE_RELATIVE
        key = str(candidate)
        if key not in seen:
            seen.add(key)
            yield candidate
    except (ImportError, OSError, RuntimeError):
        pass
    for entry in sys.path:
        if not entry:
            continue
        candidate = Path(entry) / _BUNDLE_RELATIVE
        key = str(candidate)
        if key not in seen:
            seen.add(key)
            yield candidate
    # Source-tree development fallback; packaged PyApps normally use sys.path.
    try:
        candidate = Path(__file__).resolve().parents[1] / "lib" / _BUNDLE_RELATIVE
        key = str(candidate)
        if key not in seen:
            yield candidate
    except (IndexError, OSError):
        pass


def locate_bundle():
    """Return (root, manifest, error) for the first valid staged bundle."""
    for root in _bundle_candidates():
        manifest_path = root / "manifest.json"
        if not manifest_path.is_file():
            continue
        try:
            with manifest_path.open("r", encoding="utf-8") as stream:
                manifest = json.load(stream)
            if not isinstance(manifest, dict) or manifest.get("schema_version") != 1:
                return root, None, "unsupported Mesa runtime manifest schema"
            return root, manifest, None
        except (OSError, ValueError) as exc:
            return root, None, "cannot read Mesa runtime manifest: {}".format(exc)
    return None, None, None


def configure_mesa_runtime():
    """Set app-private Mesa driver/EGL paths before loading libEGL."""
    root, manifest, error = locate_bundle()
    if root is None or manifest is None:
        return diagnostics()

    library_dir = root / "lib"
    dri_dir = library_dir / "dri"
    # The staging tool currently flattens DRI modules into lib/; accept both
    # layouts to keep the manifest format stable if packaging changes later.
    if not dri_dir.is_dir():
        dri_dir = library_dir
    if dri_dir.is_dir():
        os.environ["LIBGL_DRIVERS_PATH"] = str(dri_dir)

    vendor_json = manifest.get("egl_vendor_json")
    if isinstance(vendor_json, str):
        vendor_path = root / vendor_json
        if vendor_path.is_file():
            os.environ["__EGL_VENDOR_LIBRARY_FILENAMES"] = str(vendor_path)

    return diagnostics()


def _read_text(path):
    try:
        return Path(path).read_text(encoding="ascii", errors="replace").strip()
    except (OSError, ValueError):
        return None


def drm_devices(dev_root="/dev/dri", sysfs_root="/sys/class/drm"):
    """Return bounded card/render-node metadata; never opens a DRM device."""
    root = Path(dev_root)
    try:
        names = sorted(os.listdir(root))
    except OSError:
        return []

    devices = []
    for name in names:
        kind = "card" if _CARD_RE.match(name) else "render" if _RENDER_RE.match(name) else None
        if kind is None:
            continue
        path = root / name
        sysfs_device = Path(sysfs_root) / name / "device"
        try:
            driver = (sysfs_device / "driver").resolve().name
        except OSError:
            driver = None
        vendor = _read_text(sysfs_device / "vendor")
        device = _read_text(sysfs_device / "device")
        devices.append({
            "node": str(path),
            "kind": kind,
            "readable": os.access(path, os.R_OK),
            "writable": os.access(path, os.W_OK),
            "kernel_driver": driver,
            "vendor_id": vendor,
            "device_id": device,
        })
    return devices


def diagnostics():
    """Report bundle provenance and required artifacts without loading Mesa."""
    root, manifest, error = locate_bundle()
    if root is None:
        bundle = {"available": False, "error": "no app-local Mesa runtime bundle"}
    elif manifest is None:
        bundle = {"available": False, "error": error, "path": str(root)}
    else:
        required = manifest.get("required_libraries", [])
        missing = []
        if isinstance(required, list):
            for relative in required:
                if not isinstance(relative, str) or not (root / relative).is_file():
                    missing.append(relative)
        license_dir = manifest.get("license_dir")
        third_party_license_dir = manifest.get("third_party_license_dir")
        mesa_licenses_present = bool(license_dir and (root / license_dir).is_dir())
        third_party_licenses_present = bool(
            third_party_license_dir and (root / third_party_license_dir).is_dir()
        )
        bundle = {
            "available": True,
            "path": str(root),
            "mesa_version": manifest.get("mesa_version"),
            "source_commit": manifest.get("source_commit"),
            "architecture": manifest.get("architecture"),
            "drivers": manifest.get("drivers", []),
            "libraries": manifest.get("libraries", []),
            "system_dependencies": manifest.get("system_dependencies", []),
            "licenses_present": mesa_licenses_present and third_party_licenses_present,
            "mesa_licenses_present": mesa_licenses_present,
            "third_party_licenses_present": third_party_licenses_present,
            "license_review_required": manifest.get("license_review_required", True),
            "missing_required_files": missing,
            "ready": not missing and mesa_licenses_present and third_party_licenses_present,
        }
    return {
        "bundle": bundle,
        "drm_devices": drm_devices(),
    }
