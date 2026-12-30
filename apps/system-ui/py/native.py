"""ctypes bridge to liburados_compositor.so shipped beside the PyApp."""

import ctypes
import os
from pathlib import Path
import sys


_LIBRARY_NAME = "liburados_compositor.so"
_MAX_PLANE_FORMATS = 8
URC_PATH_HARDWARE = 0
URC_PATH_GPU = 1
URC_PATH_UNAVAILABLE = 2
URC_PATH_CPU = 3
_ROTATION_BITS = {0: 1, 90: 2, 180: 4, 270: 8}


class _Plane(ctypes.Structure):
    _fields_ = [
        ("plane_id", ctypes.c_uint32),
        ("formats", ctypes.c_uint32 * _MAX_PLANE_FORMATS),
        ("format_count", ctypes.c_uint32),
        ("rotation_mask", ctypes.c_uint32),
        ("min_scale", ctypes.c_float),
        ("max_scale", ctypes.c_float),
        ("min_z", ctypes.c_int32),
        ("max_z", ctypes.c_int32),
        ("blending", ctypes.c_uint32),
    ]


class _Surface(ctypes.Structure):
    _fields_ = [
        ("surface_id", ctypes.c_uint64),
        ("buffer_handle", ctypes.c_uint64),
        ("width", ctypes.c_int32),
        ("height", ctypes.c_int32),
        ("z", ctypes.c_int32),
        ("format", ctypes.c_uint32),
        ("x", ctypes.c_double),
        ("y", ctypes.c_double),
        ("scale_x", ctypes.c_double),
        ("scale_y", ctypes.c_double),
        ("alpha", ctypes.c_float),
        ("rotation", ctypes.c_uint32),
        ("opaque", ctypes.c_uint32),
    ]


class _PlanEntry(ctypes.Structure):
    _fields_ = [
        ("surface_id", ctypes.c_uint64),
        ("buffer_handle", ctypes.c_uint64),
        ("plane_id", ctypes.c_uint32),
        ("z", ctypes.c_int32),
        ("path", ctypes.c_uint32),
        ("rotation", ctypes.c_uint32),
        ("x", ctypes.c_double),
        ("y", ctypes.c_double),
        ("width", ctypes.c_double),
        ("height", ctypes.c_double),
    ]


def fourcc_code(value):
    """Encode a four-character DRM-style FourCC as its uint32 ABI value."""
    if not isinstance(value, str) or len(value) != 4 or not value.isascii():
        raise ValueError("pixel format must be exactly four ASCII characters")
    return sum(ord(char) << (8 * index) for index, char in enumerate(value))


def find_library(name):
    """Return the path of a native library shipped beside the PyApp."""
    candidates = []
    # The PyApp bootstrap prepends <runtime-payload>/lib to sys.path.
    candidates.extend(Path(entry) / name for entry in sys.path if entry)
    # Source-tree development and tests use apps/system-ui/lib directly.
    candidates.append(Path(__file__).resolve().parents[1] / "lib" / name)
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise OSError(
        "{} not found; run `make -C apps/system-ui` before building the PyApp".format(name)
    )


def _load_library():
    try:
        path = find_library(_LIBRARY_NAME)
    except OSError as exc:
        raise RuntimeError(str(exc)) from None
    return ctypes.CDLL(str(path), use_errno=True)


_lib = _load_library()
_lib.urc_create.argtypes = [ctypes.POINTER(_Plane), ctypes.c_size_t, ctypes.c_uint32]
_lib.urc_create.restype = ctypes.c_void_p
_lib.urc_destroy.argtypes = [ctypes.c_void_p]
_lib.urc_destroy.restype = None
_lib.urc_submit.argtypes = [ctypes.c_void_p, ctypes.POINTER(_Surface)]
_lib.urc_submit.restype = ctypes.c_int
_lib.urc_remove.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint32)]
_lib.urc_remove.restype = ctypes.c_int
_lib.urc_surface_count.argtypes = [ctypes.c_void_p]
_lib.urc_surface_count.restype = ctypes.c_size_t
_lib.urc_build_plan.argtypes = [
    ctypes.c_void_p,
    ctypes.POINTER(_PlanEntry),
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t),
]
_lib.urc_build_plan.restype = ctypes.c_int
_lib.urc_transform_bounds.argtypes = [
    ctypes.c_int32, ctypes.c_int32, ctypes.c_double, ctypes.c_double,
    ctypes.c_uint32, ctypes.POINTER(ctypes.c_double), ctypes.POINTER(ctypes.c_double),
]
_lib.urc_transform_bounds.restype = ctypes.c_int


def _raise_native_error(operation):
    error_number = ctypes.get_errno()
    reason = os.strerror(error_number) if error_number else "native call failed"
    raise RuntimeError("{}: {}".format(operation, reason))


def _make_planes(planes):
    if len(planes) > 0x7fffffff:
        raise ValueError("too many hardware planes")
    result = (_Plane * len(planes))()
    for index, plane in enumerate(planes):
        formats = tuple(fourcc_code(fmt) for fmt in plane.formats)
        if not plane.plane_id or len(formats) > _MAX_PLANE_FORMATS:
            raise ValueError("plane id must be nonzero and at most 8 formats are supported")
        rotation_mask = 0
        for rotation in plane.rotations:
            try:
                rotation_mask |= _ROTATION_BITS[rotation]
            except KeyError:
                raise ValueError("rotation must be 0, 90, 180, or 270")
        item = result[index]
        item.plane_id = plane.plane_id
        item.format_count = len(formats)
        for format_index, code in enumerate(formats):
            item.formats[format_index] = code
        item.rotation_mask = rotation_mask
        item.min_scale = plane.min_scale
        item.max_scale = plane.max_scale
        item.min_z = plane.min_z
        item.max_z = plane.max_z
        item.blending = int(plane.blending)
    return result


def _make_surface(surface):
    item = _Surface()
    item.surface_id = surface.surface_id
    item.buffer_handle = surface.buffer_handle
    item.width = surface.width
    item.height = surface.height
    item.z = surface.z
    item.format = fourcc_code(surface.pixel_format)
    item.x = surface.transform.x
    item.y = surface.transform.y
    item.scale_x = surface.transform.scale_x
    item.scale_y = surface.transform.scale_y
    item.alpha = surface.alpha
    item.rotation = surface.transform.rotation
    item.opaque = int(surface.opaque)
    return item


class NativeCompositor:
    """Own one native compositor instance; serialize access through Python."""

    def __init__(self, planes, gpu_available=True):
        self._handle = None
        self._closed = False
        plane_array = _make_planes(tuple(planes))
        pointer = plane_array if len(plane_array) else None
        self._handle = _lib.urc_create(pointer, len(plane_array), int(bool(gpu_available)))
        if not self._handle:
            _raise_native_error("urc_create")

    def close(self):
        if not self._closed:
            _lib.urc_destroy(self._handle)
            self._handle = None
            self._closed = True

    def submit(self, surface):
        item = _make_surface(surface)
        if _lib.urc_submit(self._handle, ctypes.byref(item)) != 0:
            _raise_native_error("urc_submit")

    def remove(self, surface_id):
        removed = ctypes.c_uint32()
        if _lib.urc_remove(self._handle, surface_id, ctypes.byref(removed)) != 0:
            _raise_native_error("urc_remove")
        return bool(removed.value)

    def surface_count(self):
        return _lib.urc_surface_count(self._handle)

    def build_plan(self):
        count = self.surface_count()
        while True:
            entries = (_PlanEntry * count)() if count else None
            actual_count = ctypes.c_size_t()
            pointer = entries if entries is not None else None
            result = _lib.urc_build_plan(
                self._handle, pointer, count, ctypes.byref(actual_count)
            )
            if result == -2:
                count = actual_count.value
                continue
            if result != 0:
                _raise_native_error("urc_build_plan")
            return tuple(entries[index] for index in range(actual_count.value)) if entries else ()

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass


def transform_bounds(width, height, scale_x, scale_y, rotation):
    out_width = ctypes.c_double()
    out_height = ctypes.c_double()
    result = _lib.urc_transform_bounds(
        width, height, scale_x, scale_y, rotation,
        ctypes.byref(out_width), ctypes.byref(out_height),
    )
    if result != 0:
        _raise_native_error("urc_transform_bounds")
    return out_width.value, out_height.value
