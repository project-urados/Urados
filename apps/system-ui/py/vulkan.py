"""ctypes wrapper for liburados_vulkan.so.

The native library performs discovery only: it loads the Vulkan loader,
creates and destroys a VkInstance, and never creates a VkDevice. This keeps
Python independent of Mesa-private ABIs while leaving kernel drivers and
firmware to the target OS.
"""

import ctypes
from dataclasses import dataclass
from pathlib import Path
import sys


_LIBRARY_NAME = "liburados_vulkan.so"
_MAX_DEVICES = 16
_MAX_NAME = 256
_MAX_DRIVER = 256
_MAX_VERSION = 64
_AMD = 0x1002
_INTEL = 0x8086


class _Device(ctypes.Structure):
    _fields_ = [
        ("vendor_id", ctypes.c_uint32),
        ("device_id", ctypes.c_uint32),
        ("api_version", ctypes.c_uint32),
        ("driver_version", ctypes.c_uint32),
        ("device_type", ctypes.c_uint32),
        ("device_name", ctypes.c_char * _MAX_NAME),
        ("driver_name", ctypes.c_char * _MAX_DRIVER),
        ("driver_info", ctypes.c_char * _MAX_VERSION),
    ]


@dataclass(frozen=True)
class Device:
    vendor_id: int
    device_id: int
    api_version: int
    driver_version: int
    device_type: int
    device_name: str

    @property
    def vendor(self):
        return {_AMD: "amd", _INTEL: "intel"}.get(self.vendor_id, "other")

    @property
    def is_supported_vendor(self):
        return self.vendor_id in (_AMD, _INTEL)


def _text(value):
    return bytes(value).split(b"\0", 1)[0].decode("utf-8", "replace")


def _load():
    try:
        candidates = [Path(entry) / _LIBRARY_NAME for entry in sys.path if entry]
        candidates.append(Path(__file__).resolve().parents[1] / "lib" / _LIBRARY_NAME)
        path = next(candidate for candidate in candidates if candidate.is_file())
    except OSError as exc:
        raise RuntimeError(str(exc)) from None
    except StopIteration:
        raise RuntimeError(
            "{} not found; run `make -C apps/system-ui` before building the PyApp".format(
                _LIBRARY_NAME)
        ) from None
    lib = ctypes.CDLL(str(path), use_errno=True)
    lib.urv_enumerate_devices.argtypes = [
        ctypes.POINTER(_Device), ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t),
    ]
    lib.urv_enumerate_devices.restype = ctypes.c_int
    lib.urv_last_error.argtypes = []
    lib.urv_last_error.restype = ctypes.c_char_p
    return lib


def enumerate_devices(vendors=("amd", "intel")):
    """Return Vulkan physical devices for AMD and/or Intel.

    ``vendors`` may contain ``"amd"``, ``"intel"`` or ``"all"``. The
    function reports physical devices only; it does not initialize a logical
    device or submit work to a GPU.
    """
    allowed = {str(item).lower() for item in vendors}
    if "all" in allowed:
        allowed = {"amd", "intel"}
    if not allowed <= {"amd", "intel"}:
        raise ValueError("vendors must contain amd, intel, or all")
    lib = _load()
    values = (_Device * _MAX_DEVICES)()
    count = ctypes.c_size_t()
    if lib.urv_enumerate_devices(values, _MAX_DEVICES, ctypes.byref(count)) != 0:
        message = lib.urv_last_error()
        reason = message.decode("utf-8", "replace") if message else "unknown Vulkan error"
        raise RuntimeError(reason)
    result = []
    for item in values[:min(count.value, _MAX_DEVICES)]:
        device = Device(
            item.vendor_id, item.device_id, item.api_version,
            item.driver_version, item.device_type, _text(item.device_name),
        )
        if device.vendor in allowed:
            result.append(device)
    return tuple(result)
