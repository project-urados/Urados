"""ctypes wrapper for the GPU renderer (liburados_render.so).

The renderer is loaded lazily so that compositor-only builds and tests keep
working when EGL, GBM or libdrm are not installed.
"""

import ctypes
import os
import threading

import native


_LIBRARY_NAME = "liburados_render.so"

URR_BACKEND_OFFSCREEN = 0
URR_BACKEND_KMS = 1
URR_MAX_DIMENSION = 8192

FORMAT_XR24 = native.fourcc_code("XR24")
FORMAT_AR24 = native.fourcc_code("AR24")
FORMAT_XB24 = native.fourcc_code("XB24")
FORMAT_AB24 = native.fourcc_code("AB24")
SUPPORTED_FORMATS = {
    "XR24": FORMAT_XR24, "AR24": FORMAT_AR24,
    "XB24": FORMAT_XB24, "AB24": FORMAT_AB24,
}


class RenderError(RuntimeError):
    """A GPU renderer call failed; the message comes from the native library."""


class _Info(ctypes.Structure):
    _fields_ = [
        ("backend", ctypes.c_uint32),
        ("width", ctypes.c_uint32),
        ("height", ctypes.c_uint32),
        ("frames", ctypes.c_uint64),
        ("texture_count", ctypes.c_size_t),
    ]


class _GraphicsInfo(ctypes.Structure):
    _fields_ = [
        ("egl_vendor", ctypes.c_char * 128),
        ("egl_version", ctypes.c_char * 128),
        ("gl_vendor", ctypes.c_char * 128),
        ("gl_renderer", ctypes.c_char * 256),
        ("gl_version", ctypes.c_char * 256),
        ("glsl_version", ctypes.c_char * 128),
        ("drm_device", ctypes.c_char * 128),
        ("mode_name", ctypes.c_char * 32),
        ("connector_id", ctypes.c_uint32),
        ("mode_width", ctypes.c_uint32),
        ("mode_height", ctypes.c_uint32),
    ]


class _Layer(ctypes.Structure):
    _fields_ = [
        ("buffer_handle", ctypes.c_uint64),
        ("x", ctypes.c_double),
        ("y", ctypes.c_double),
        ("width", ctypes.c_double),
        ("height", ctypes.c_double),
        ("rotation", ctypes.c_uint32),
        ("alpha", ctypes.c_float),
    ]


_lib = None
_lib_lock = threading.Lock()


def _load():
    """Load and configure liburados_render.so once per process."""
    global _lib
    with _lib_lock:
        if _lib is not None:
            return _lib
        try:
            path = native.find_library(_LIBRARY_NAME)
        except OSError as exc:
            raise RenderError(str(exc)) from None
        lib = ctypes.CDLL(str(path), use_errno=True)
        lib.urr_create_offscreen.argtypes = [ctypes.c_uint32, ctypes.c_uint32]
        lib.urr_create_offscreen.restype = ctypes.c_void_p
        lib.urr_create_kms.argtypes = [ctypes.c_char_p]
        lib.urr_create_kms.restype = ctypes.c_void_p
        lib.urr_destroy.argtypes = [ctypes.c_void_p]
        lib.urr_destroy.restype = None
        lib.urr_last_error.argtypes = []
        lib.urr_last_error.restype = ctypes.c_char_p
        lib.urr_get_info.argtypes = [ctypes.c_void_p, ctypes.POINTER(_Info)]
        lib.urr_get_info.restype = ctypes.c_int
        lib.urr_get_graphics_info.argtypes = [
            ctypes.c_void_p, ctypes.POINTER(_GraphicsInfo),
        ]
        lib.urr_get_graphics_info.restype = ctypes.c_int
        lib.urr_texture_upload.argtypes = [
            ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint32, ctypes.c_uint32,
            ctypes.c_uint32, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
        ]
        lib.urr_texture_upload.restype = ctypes.c_int
        lib.urr_texture_remove.argtypes = [
            ctypes.c_void_p, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint32),
        ]
        lib.urr_texture_remove.restype = ctypes.c_int
        lib.urr_render_frame.argtypes = [
            ctypes.c_void_p, ctypes.POINTER(_Layer), ctypes.c_size_t,
            ctypes.POINTER(ctypes.c_size_t),
        ]
        lib.urr_render_frame.restype = ctypes.c_int
        lib.urr_read_pixels.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
        lib.urr_read_pixels.restype = ctypes.c_int
        _lib = lib
        return _lib


def _error(operation):
    message = _lib.urr_last_error()
    text = message.decode("utf-8", "replace") if message else "unknown error"
    return RenderError("{}: {}".format(operation, text))


class Renderer:
    """One GPU renderer instance. Calls are not thread-safe; hold a lock."""

    def __init__(self, handle, lib):
        self._lib = lib
        self._handle = handle
        self.backend = None
        self.width = 0
        self.height = 0
        self._textures = set()
        self._info()

    @classmethod
    def offscreen(cls, width, height):
        """Render into an offscreen target (Mesa surfaceless EGL)."""
        if not (0 < width <= URR_MAX_DIMENSION and 0 < height <= URR_MAX_DIMENSION):
            raise ValueError("offscreen size must be 1..{} per side".format(URR_MAX_DIMENSION))
        lib = _load()
        handle = lib.urr_create_offscreen(width, height)
        if not handle:
            raise _error("urr_create_offscreen")
        return cls(handle, lib)

    @classmethod
    def kms(cls, device_path=None):
        """Scan out through DRM/KMS on device_path, or the first connected card."""
        lib = _load()
        encoded = os.fsencode(device_path) if device_path else None
        handle = lib.urr_create_kms(encoded)
        if not handle:
            raise _error("urr_create_kms")
        return cls(handle, lib)

    def _info(self):
        info = _Info()
        if self._lib.urr_get_info(self._handle, ctypes.byref(info)) != 0:
            raise _error("urr_get_info")
        self.backend = "kms" if info.backend == URR_BACKEND_KMS else "offscreen"
        self.width = info.width
        self.height = info.height
        return info

    def info(self):
        info = self._info()
        return {
            "backend": self.backend,
            "width": info.width,
            "height": info.height,
            "frames": info.frames,
            "textures": info.texture_count,
        }

    @staticmethod
    def _decode(value):
        return bytes(value).split(b"\0", 1)[0].decode("utf-8", "replace")

    def graphics_info(self):
        """Return EGL/GL implementation strings and selected DRM output."""
        info = _GraphicsInfo()
        if self._lib.urr_get_graphics_info(self._handle, ctypes.byref(info)) != 0:
            raise _error("urr_get_graphics_info")
        result = {
            "egl_vendor": self._decode(info.egl_vendor),
            "egl_version": self._decode(info.egl_version),
            "gl_vendor": self._decode(info.gl_vendor),
            "gl_renderer": self._decode(info.gl_renderer),
            "gl_version": self._decode(info.gl_version),
            "glsl_version": self._decode(info.glsl_version),
            "drm_device": self._decode(info.drm_device) or None,
        }
        if self.backend == "kms":
            result["kms_output"] = {
                "connector_id": info.connector_id,
                "mode": self._decode(info.mode_name) or None,
                "width": info.mode_width,
                "height": info.mode_height,
            }
        else:
            result["kms_output"] = None
        return result

    def upload_texture(self, buffer_handle, width, height, pixel_format, stride, data):
        """Upload or replace a texture; data must hold stride * height bytes."""
        if pixel_format not in SUPPORTED_FORMATS:
            raise ValueError("unsupported pixel format: {}".format(pixel_format))
        if not 0 < width <= URR_MAX_DIMENSION or not 0 < height <= URR_MAX_DIMENSION:
            raise ValueError("texture size must be 1..{} per side".format(URR_MAX_DIMENSION))
        if stride < width * 4:
            raise ValueError("stride must be at least width * 4")
        if len(data) != stride * height:
            raise ValueError("pixel data must be exactly stride * height bytes")
        result = self._lib.urr_texture_upload(
            self._handle, buffer_handle, width, height,
            SUPPORTED_FORMATS[pixel_format], stride,
            bytes(data), len(data),
        )
        if result != 0:
            raise _error("urr_texture_upload")
        self._textures.add(buffer_handle)

    def has_texture(self, buffer_handle):
        return buffer_handle in self._textures

    def remove_texture(self, buffer_handle):
        removed = ctypes.c_uint32()
        if self._lib.urr_texture_remove(self._handle, buffer_handle, ctypes.byref(removed)) != 0:
            raise _error("urr_texture_remove")
        self._textures.discard(buffer_handle)
        return bool(removed.value)

    def render(self, layers):
        """Draw layers bottom-to-top; each is a tuple of
        (buffer_handle, x, y, width, height, rotation, alpha).
        Returns the number of layers that had a texture and were drawn.
        """
        items = (_Layer * len(layers))()
        for index, (handle, x, y, width, height, rotation, alpha) in enumerate(layers):
            item = items[index]
            item.buffer_handle = handle
            item.x = x
            item.y = y
            item.width = width
            item.height = height
            item.rotation = rotation
            item.alpha = alpha
        drawn = ctypes.c_size_t()
        pointer = items if layers else None
        if self._lib.urr_render_frame(self._handle, pointer, len(layers),
                                      ctypes.byref(drawn)) != 0:
            raise _error("urr_render_frame")
        return drawn.value

    def read_pixels(self):
        """Return the offscreen target as top-first RGBA bytes."""
        if self.backend != "offscreen":
            raise RenderError("screenshots are only available for the offscreen backend")
        size = self.width * self.height * 4
        buf = ctypes.create_string_buffer(size)
        if self._lib.urr_read_pixels(self._handle, buf, size) != 0:
            raise _error("urr_read_pixels")
        return buf.raw

    def close(self):
        if self._handle:
            self._lib.urr_destroy(self._handle)
            self._handle = None

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        self.close()
