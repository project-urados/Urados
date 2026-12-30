"""Python surface API backed by the native Urados compositor shared library."""

from dataclasses import dataclass
import math
import threading
from typing import Iterable, Optional, Tuple

import native


_INT32_MIN = -(2 ** 31)
_INT32_MAX = (2 ** 31) - 1
_UINT32_MAX = (2 ** 32) - 1
_UINT64_MAX = (2 ** 64) - 1


@dataclass(frozen=True)
class Transform:
    x: float = 0.0
    y: float = 0.0
    scale_x: float = 1.0
    scale_y: float = 1.0
    rotation: int = 0

    def __post_init__(self):
        values = (self.x, self.y, self.scale_x, self.scale_y)
        if not all(math.isfinite(value) for value in values):
            raise ValueError("transform values must be finite")
        if self.scale_x <= 0 or self.scale_y <= 0:
            raise ValueError("transform scale must be positive")
        if self.rotation not in (0, 90, 180, 270):
            raise ValueError("rotation must be 0, 90, 180, or 270")


@dataclass(frozen=True)
class Surface:
    """Metadata for a client buffer; the display backend owns buffer_handle."""

    surface_id: int
    buffer_handle: int
    width: int
    height: int
    pixel_format: str
    z: int = 0
    transform: Transform = Transform()
    alpha: float = 1.0
    opaque: bool = True

    def __post_init__(self):
        if not 0 < self.surface_id <= _UINT64_MAX:
            raise ValueError("surface_id must be a nonzero uint64")
        if not 0 <= self.buffer_handle <= _UINT64_MAX:
            raise ValueError("buffer_handle must fit uint64")
        if not 0 < self.width <= _INT32_MAX or not 0 < self.height <= _INT32_MAX:
            raise ValueError("surface dimensions must be positive int32 values")
        if not _INT32_MIN <= self.z <= _INT32_MAX:
            raise ValueError("z must fit int32")
        native.fourcc_code(self.pixel_format)
        if not math.isfinite(self.alpha) or not 0.0 <= self.alpha <= 1.0:
            raise ValueError("alpha must be between 0 and 1")

    @property
    def bounds(self) -> Tuple[float, float, float, float]:
        """Return transformed output bounds as (x, y, width, height), via C."""
        width, height = native.transform_bounds(
            self.width, self.height, self.transform.scale_x,
            self.transform.scale_y, self.transform.rotation,
        )
        return (self.transform.x, self.transform.y, width, height)


@dataclass(frozen=True)
class HardwarePlane:
    """Capabilities discovered by a future DRM/KMS display backend."""

    plane_id: int
    formats: Tuple[str, ...]
    rotations: Tuple[int, ...] = (0,)
    min_scale: float = 1.0
    max_scale: float = 1.0
    min_z: int = _INT32_MIN
    max_z: int = _INT32_MAX
    blending: bool = False

    def __post_init__(self):
        if not 0 < self.plane_id <= _UINT32_MAX:
            raise ValueError("plane_id must be a nonzero uint32")
        if not self.formats or len(self.formats) > 8:
            raise ValueError("a plane must support between 1 and 8 formats")
        for pixel_format in self.formats:
            native.fourcc_code(pixel_format)
        if (not math.isfinite(self.min_scale) or not math.isfinite(self.max_scale)
                or self.min_scale <= 0 or self.max_scale < self.min_scale):
            raise ValueError("invalid plane scale range")
        if any(rotation not in (0, 90, 180, 270) for rotation in self.rotations):
            raise ValueError("plane rotations must be 0, 90, 180, or 270")
        if not _INT32_MIN <= self.min_z <= self.max_z <= _INT32_MAX:
            raise ValueError("invalid plane z range")


@dataclass(frozen=True)
class DisplayCapabilities:
    overlay_planes: Tuple[HardwarePlane, ...] = ()
    gpu_available: bool = True


@dataclass(frozen=True)
class LayerDecision:
    surface: Surface
    path: str
    plane_id: Optional[int]
    bounds: Tuple[float, float, float, float]


@dataclass(frozen=True)
class FramePlan:
    # Bottom-to-top order. CPU layers are left in this order for the renderer.
    layers: Tuple[LayerDecision, ...]

    @property
    def gpu_layers(self) -> Tuple[Surface, ...]:
        return tuple(item.surface for item in self.layers if item.path == "gpu")

    @property
    def cpu_layers(self) -> Tuple[Surface, ...]:
        return tuple(item.surface for item in self.layers if item.path == "cpu")

    @property
    def unavailable_layers(self) -> Tuple[Surface, ...]:
        # Keep the historical accessor useful to callers that treated the
        # no-GPU fallback as unavailable; new callers should use cpu_layers.
        return tuple(item.surface for item in self.layers
                     if item.path in ("cpu", "unavailable"))


class Compositor:
    """Own a native compositor instance and serialize calls into its C ABI."""

    def __init__(self, display: DisplayCapabilities):
        self.display = display
        self._lock = threading.RLock()
        self._surfaces = {}
        self._native = native.NativeCompositor(
            display.overlay_planes, display.gpu_available
        )

    def submit(self, surface: Surface) -> None:
        """Add or update a surface; updates retain the native tie-break order."""
        with self._lock:
            self._native.submit(surface)
            self._surfaces[surface.surface_id] = surface

    def remove(self, surface_id: int) -> bool:
        """Remove a surface. Return False if it was not present."""
        with self._lock:
            removed = self._native.remove(surface_id)
            self._surfaces.pop(surface_id, None)
            return removed

    @property
    def surface_count(self) -> int:
        """Return the number of currently submitted surfaces."""
        with self._lock:
            return len(self._surfaces)

    def collect(self) -> Tuple[Surface, ...]:
        """Snapshot surfaces in native-computed bottom-to-top z-order."""
        return tuple(layer.surface for layer in self.build_frame().layers)

    def build_frame(self) -> FramePlan:
        """Return the native layer order and hardware/GPU assignment plan."""
        with self._lock:
            decisions = []
            for item in self._native.build_plan():
                surface = self._surfaces[item.surface_id]
                path = {
                    native.URC_PATH_HARDWARE: "hardware",
                    native.URC_PATH_GPU: "gpu",
                    native.URC_PATH_UNAVAILABLE: "unavailable",
                    native.URC_PATH_CPU: "cpu",
                }.get(item.path)
                if path is None:
                    raise RuntimeError("native compositor returned an unknown path")
                decisions.append(LayerDecision(
                    surface=surface,
                    path=path,
                    plane_id=item.plane_id or None,
                    bounds=(item.x, item.y, item.width, item.height),
                ))
            return FramePlan(tuple(decisions))

    def close(self):
        with self._lock:
            self._native.close()

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        self.close()


def plan_frame(surfaces: Iterable[Surface], display: DisplayCapabilities) -> FramePlan:
    """Convenience function for callers that already have a layer snapshot."""
    with Compositor(display) as compositor:
        for surface in surfaces:
            compositor.submit(surface)
        return compositor.build_frame()
