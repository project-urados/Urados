#!/usr/bin/env python3
"""Stage a native x86_64 Mesa GLES2/KMS runtime into the System UI payload.

Input is an installed Mesa prefix from a target-matching build. The staging
step copies the required EGL/GLES/GBM entry libraries, selected Intel/AMD DRI
modules, their non-glibc dynamic dependency closure, selected GLVND metadata,
and license notices. It never downloads or builds Mesa itself.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
from datetime import datetime, timezone


PROJECT_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_OUTPUT = PROJECT_ROOT / "apps" / "system-ui" / "lib" / "mesa-runtime"
REQUIRED_ROOTS = ("libEGL.so.1", "libGLESv2.so.2", "libgbm.so.1")
REQUIRED_STAGED_BASE = ("libEGL.so.1", "libGLESv2.so.2", "libgbm.so.1", "libdrm.so.2")
DRIVER_MODULES = {
    "iris": "iris_dri.so",
    "radeonsi": "radeonsi_dri.so",
    "r600": "r600_dri.so",
    "i965": "i965_dri.so",
    "swrast": "swrast_dri.so",
}
SYSTEM_ABI_RE = re.compile(
    r"^(?:libc\.so(?:\.|$)|libm\.so(?:\.|$)|libpthread\.so(?:\.|$)|"
    r"libdl\.so(?:\.|$)|librt\.so(?:\.|$)|libresolv\.so(?:\.|$)|"
    r"libnss_[^.]+\.so(?:\.|$)|libthread_db\.so(?:\.|$)|"
    r"ld-linux[^/]*\.so(?:\.|$))"
)


def die(message):
    raise SystemExit("stage_mesa_runtime: error: " + message)


def elf_machine(path):
    with open(path, "rb") as stream:
        header = stream.read(20)
    if len(header) < 20 or header[:4] != b"\x7fELF" or header[4] != 2:
        return None
    byte_order = header[5]
    if byte_order == 1:
        return int.from_bytes(header[18:20], "little")
    if byte_order == 2:
        return int.from_bytes(header[18:20], "big")
    return None


def is_x86_64_elf(path):
    return elf_machine(path) == 62


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def find_prefix_file(prefix, name):
    candidates = []
    for root_name in ("lib", "lib64", "lib/x86_64-linux-gnu", "lib64/x86_64-linux-gnu"):
        root = prefix / root_name
        candidate = root / name
        if candidate.exists():
            candidates.append(candidate)
    if candidates:
        return candidates[0]
    matches = sorted(path for path in prefix.rglob(name) if path.is_file() or path.is_symlink())
    return matches[0] if matches else None


def parse_driver_list(value):
    drivers = tuple(item.strip() for item in value.split(",") if item.strip())
    if not drivers:
        raise argparse.ArgumentTypeError("select at least one driver")
    if len(set(drivers)) != len(drivers):
        raise argparse.ArgumentTypeError("driver names must not be repeated")
    unknown = [driver for driver in drivers if driver not in DRIVER_MODULES]
    if unknown:
        raise argparse.ArgumentTypeError(
            "unsupported driver(s): {}; choose from {}".format(
                ", ".join(unknown), ", ".join(DRIVER_MODULES)))
    return drivers


def find_gallium_module(prefix):
    for name in ("gallium_dri.so", "libgallium_dri.so"):
        module = find_prefix_file(prefix, name)
        if module is not None:
            return module
    versioned = sorted(path for path in prefix.rglob("libgallium-*.so")
                       if path.is_file() or path.is_symlink())
    return versioned[0] if versioned else None


def select_driver_modules(prefix, drivers):
    """Resolve per-driver DRI modules, allowing shared Gallium megadrivers."""
    selected = []
    for driver in drivers:
        module_name = DRIVER_MODULES[driver]
        module = find_prefix_file(prefix, module_name)
        if module is None and driver != "i965":
            # Some Mesa builds install one Gallium DRI ELF plus driver-name
            # aliases. Materialize the requested alias if the install omitted it.
            module = find_gallium_module(prefix)
        if module is None:
            die("requested {} driver module not found under prefix (looked for {})"
                .format(driver, module_name))
        selected.append((module, module_name))
    return selected


def copy_library(source, destination_dir, alias_name=None):
    """Copy a library and materialize its SONAME alias as a regular file."""
    source = Path(source)
    try:
        resolved = source.resolve(strict=True)
    except OSError as exc:
        die("cannot resolve {}: {}".format(source, exc))
    if not resolved.is_file():
        die("not a regular library file: {}".format(resolved))
    if not is_x86_64_elf(resolved):
        die("{} is not an x86_64 ELF shared object".format(resolved))

    destination_dir.mkdir(parents=True, exist_ok=True)
    def materialize(name):
        destination = destination_dir / name
        if destination.exists():
            if not destination.is_file() or sha256(destination) != sha256(resolved):
                die("library filename collision for {}".format(name))
        else:
            shutil.copy2(resolved, destination)
        return destination

    real_destination = materialize(resolved.name)
    for name in (source.name, alias_name):
        if name and name != resolved.name:
            materialize(name)
    return real_destination


def parse_ldd(path, library_dir):
    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(library_dir)
    result = subprocess.run(["ldd", str(path)], env=env, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            check=False)
    if result.returncode != 0:
        die("ldd failed for {}: {}".format(path, result.stdout.strip()))
    dependencies = []
    for line in result.stdout.splitlines():
        text = line.strip()
        if "=> not found" in text:
            die("unresolved dependency for {}: {}".format(path, text))
        match = re.match(r"^(\S+)\s+=>\s+(\S+)", text)
        if match:
            soname, resolved = match.groups()
            if resolved.startswith("/"):
                dependencies.append((soname, Path(resolved)))
            continue
        match = re.match(r"^(/\S+)\s+\(0x[0-9a-fA-F]+\)$", text)
        if match:
            resolved = Path(match.group(1))
            dependencies.append((resolved.name, resolved))
    return dependencies


def copy_license_material(source, staged_root):
    licenses = source / "licenses"
    if not licenses.is_dir():
        die("Mesa source tree has no licenses/ directory; refusing to bundle without notices")
    out = staged_root / "licenses" / "mesa"
    shutil.copytree(licenses, out, symlinks=False)
    for candidate in (source / "LICENSE", source / "docs" / "license.html"):
        if candidate.is_file():
            shutil.copy2(candidate, out / candidate.name)
    return "licenses/mesa"


def find_vendor_json(prefix):
    for path in sorted(prefix.rglob("*.json")):
        if "egl_vendor.d" not in str(path):
            continue
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        library = data.get("ICD", {}).get("library_path") if isinstance(data, dict) else None
        if isinstance(library, str) and "mesa" in library.lower():
            return path, data, library
    return None, None, None


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path,
                        help="installed Mesa/runtime prefix built for x86_64")
    parser.add_argument("--source", required=True, type=Path,
                        help="matching Mesa source tree (provides licenses/ and commit id)")
    parser.add_argument("--third-party-notices", required=True, type=Path,
                        help="directory with notices/licenses for bundled non-glibc dependencies")
    parser.add_argument("--drivers", type=parse_driver_list, default="iris",
                        help="comma-separated DRI drivers to stage (default: iris); "
                             "available: {}".format(", ".join(DRIVER_MODULES)))
    parser.add_argument("--version", required=True,
                        help="Mesa release/version string used to build this prefix")
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT,
                        help="destination (default: apps/system-ui/lib/mesa-runtime)")
    args = parser.parse_args(argv)

    if platform.machine().lower() not in ("x86_64", "amd64"):
        die("run this staging step on an x86_64 Linux build host; current host is {}"
            .format(platform.machine()))
    prefix = args.prefix.resolve()
    source = args.source.resolve()
    third_party_notices = args.third_party_notices.resolve()
    output = args.output.resolve()
    if not prefix.is_dir():
        die("Mesa prefix does not exist: {}".format(prefix))
    if not source.is_dir():
        die("Mesa source tree does not exist: {}".format(source))
    if not third_party_notices.is_dir():
        die("third-party notices directory does not exist: {}".format(third_party_notices))
    if not any(path.is_file() for path in third_party_notices.rglob("*")):
        die("third-party notices directory is empty")
    if (output == prefix or output == source or output == third_party_notices or
            prefix in output.parents or source in output.parents or
            third_party_notices in output.parents):
        die("output must be outside the input prefix and source tree")
    patchelf = shutil.which("patchelf")
    if not patchelf:
        die("patchelf is required to set app-local $ORIGIN RUNPATHs")
    if not shutil.which("ldd"):
        die("ldd is required to collect and verify the shared-library closure")

    root_sources = []
    for name in REQUIRED_ROOTS:
        found = find_prefix_file(prefix, name)
        if not found:
            die("required runtime file not found under prefix: {}".format(name))
        root_sources.append((found, None))
    root_sources.extend(select_driver_modules(prefix, args.drivers))

    vendor_json_source, vendor_json_data, vendor_library = find_vendor_json(prefix)
    if vendor_json_source:
        vendor_library_name = Path(vendor_library).name
        vendor_library_source = find_prefix_file(prefix, vendor_library_name)
        if not vendor_library_source:
            die("Mesa EGL vendor manifest refers to missing library {}".format(vendor_library))
        root_sources.append((vendor_library_source, None))

    output.parent.mkdir(parents=True, exist_ok=True)
    temp_path = Path(tempfile.mkdtemp(prefix=".mesa-runtime-stage-", dir=output.parent))
    try:
        library_dir = temp_path / "lib"
        staged_paths = {}
        for path, alias_name in root_sources:
            real = copy_library(path, library_dir, alias_name=alias_name)
            staged_paths[real.name] = real
            staged_paths[path.name] = library_dir / path.name
            if alias_name:
                staged_paths[alias_name] = library_dir / alias_name

        pending = list(dict.fromkeys(path for path in staged_paths.values() if path.is_file()))
        visited = set()
        system_dependencies = set()
        while pending:
            current = pending.pop()
            try:
                current_key = str(current.resolve(strict=True))
            except OSError as exc:
                die("staged library disappeared: {} ({})".format(current, exc))
            if current_key in visited:
                continue
            visited.add(current_key)
            for soname, resolved in parse_ldd(current, library_dir):
                if str(resolved).startswith(str(library_dir.resolve()) + os.sep):
                    continue
                if SYSTEM_ABI_RE.match(soname):
                    system_dependencies.add(soname)
                    continue
                if not resolved.is_file():
                    die("dependency path does not exist: {}".format(resolved))
                copied = copy_library(resolved, library_dir, alias_name=soname)
                staged_paths[copied.name] = copied
                pending.append(copied)

        # Same-directory RUNPATH lets both ELF dependencies and DRI dlopen()
        # modules resolve only against this bundle before falling back to libc.
        real_libraries = sorted({path.resolve() for path in library_dir.iterdir()
                                 if path.is_file() and not path.is_symlink()})
        for library in real_libraries:
            if not is_x86_64_elf(library):
                die("staged non-x86_64 artifact: {}".format(library.name))
            subprocess.run([patchelf, "--set-rpath", "$ORIGIN", str(library)],
                           check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        # Recheck after RUNPATH patching, without LD_LIBRARY_PATH, so a staged
        # runtime cannot accidentally depend on the builder's non-system libs.
        for library in real_libraries:
            result = subprocess.run(["ldd", str(library)], text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    check=False)
            if result.returncode != 0 or "not found" in result.stdout:
                die("final dependency check failed for {}: {}".format(
                    library.name, result.stdout.strip()))

        required_staged = REQUIRED_STAGED_BASE + tuple(
            DRIVER_MODULES[driver] for driver in args.drivers
        )
        for name in required_staged:
            if not (library_dir / name).exists():
                die("runtime closure is missing required staged library {}".format(name))

        vendor_json_relative = None
        if vendor_json_source:
            vendor_dir = temp_path / "share" / "glvnd" / "egl_vendor.d"
            vendor_dir.mkdir(parents=True, exist_ok=True)
            vendor_json_relative = "share/glvnd/egl_vendor.d/50_mesa.json"
            vendor_json_data.setdefault("ICD", {})["library_path"] = vendor_library_name
            (temp_path / vendor_json_relative).write_text(
                json.dumps(vendor_json_data, indent=2, sort_keys=True) + "\n",
                encoding="utf-8")

        license_dir = copy_license_material(source, temp_path)
        third_party_license_dir = temp_path / "licenses" / "third-party"
        shutil.copytree(third_party_notices, third_party_license_dir, symlinks=False)
        try:
            source_commit = subprocess.check_output(
                ["git", "-C", str(source), "rev-parse", "HEAD"],
                text=True, stderr=subprocess.DEVNULL).strip()
        except (OSError, subprocess.CalledProcessError):
            source_commit = None

        libraries = sorted(path.name for path in library_dir.iterdir()
                           if path.is_file() or path.is_symlink())
        drivers = list(args.drivers)
        manifest = {
            "schema_version": 1,
            "mesa_version": args.version,
            "source_commit": source_commit,
            "architecture": "x86_64",
            "built_at_utc": datetime.now(timezone.utc).replace(microsecond=0).isoformat(),
            "renderer": "EGL + OpenGL ES 2.0 + GBM/DRM-KMS",
            "drivers": drivers,
            "driver_modules": [DRIVER_MODULES[driver] for driver in drivers],
            "libraries": libraries,
            "required_libraries": ["lib/" + name for name in required_staged],
            "system_dependencies": sorted(system_dependencies),
            "egl_vendor_json": vendor_json_relative,
            "license_dir": license_dir,
            "third_party_license_dir": "licenses/third-party",
            "license_review_required": True,
            "rpath_policy": "$ORIGIN for all bundled ELF shared objects",
            "not_in_bundle": ["glibc dynamic loader and libc", "Linux kernel DRM driver", "GPU firmware"],
        }
        (temp_path / "manifest.json").write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")

        if output.exists():
            shutil.rmtree(output)
        temp_path.rename(output)
        print("Staged Mesa {} runtime at {}".format(args.version, output))
        print("Drivers: {}".format(", ".join(drivers)))
        print("Shared-library dependencies intentionally left to the OS: {}".format(
            ", ".join(sorted(system_dependencies)) or "none"))
        print("License notices: {}/".format(output / license_dir))
        print("Third-party notices: {}/ (verify coverage for all staged non-glibc libraries)"
              .format(output / "licenses" / "third-party"))
    except BaseException:
        shutil.rmtree(temp_path, ignore_errors=True)
        raise


if __name__ == "__main__":
    main()
