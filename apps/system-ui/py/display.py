"""Couples the compositor frame plan to the GPU renderer.

The compositor decides stacking order and output bounds; the renderer owns
the textures and draws the layers. Every call is serialized because the
renderer is a single EGL context.
"""

import threading

import png


class Display:
    def __init__(self, compositor, renderer):
        self.compositor = compositor
        self.renderer = renderer
        self._lock = threading.RLock()

    @property
    def backend(self):
        return self.renderer.backend

    def info(self):
        with self._lock:
            info = self.renderer.info()
        info["surface_count"] = self.compositor.surface_count
        return info

    def diagnostics(self):
        """Return bounded renderer and EGL/GL implementation details."""
        with self._lock:
            info = self.renderer.info()
            try:
                info["graphics"] = self.renderer.graphics_info()
            except Exception as exc:
                # Keep diagnostics available even if a secondary GL query fails.
                info["graphics_error"] = str(exc)
        info["surface_count"] = self.compositor.surface_count
        return info

    def upload_texture(self, buffer_handle, width, height, pixel_format, stride, data):
        with self._lock:
            self.renderer.upload_texture(buffer_handle, width, height,
                                         pixel_format, stride, data)

    def remove_texture(self, buffer_handle):
        with self._lock:
            return self.renderer.remove_texture(buffer_handle)

    def present(self):
        """Compose the current surfaces bottom-to-top and show the result.

        Hardware overlay planes are planned but not yet scanned out, so every
        layer is composited on the GPU. Layers without uploaded pixels are
        skipped and counted in "missing_texture".
        """
        with self._lock:
            frame = self.compositor.build_frame()
            layers = []
            missing = 0
            skipped = 0
            for layer in frame.layers:
                if layer.path == "unavailable":
                    skipped += 1
                    continue
                surface = layer.surface
                x, y, width, height = layer.bounds
                if not self.renderer.has_texture(surface.buffer_handle):
                    missing += 1
                    continue
                layers.append((surface.buffer_handle, x, y, width, height,
                               surface.transform.rotation, surface.alpha))
            drawn = self.renderer.render(layers)
            paths = {}
            for layer in frame.layers:
                paths[layer.path] = paths.get(layer.path, 0) + 1
            return {
                "drawn": drawn,
                "missing_texture": missing,
                "unavailable": skipped,
                "paths": paths,
                "frame": self.renderer.info()["frames"],
            }

    def screenshot(self):
        """Present the current scene and return it as PNG bytes (offscreen only)."""
        with self._lock:
            self.present()
            width = self.renderer.width
            height = self.renderer.height
            rgba = self.renderer.read_pixels()
            return width, height, png.encode_rgba_png(width, height, rgba)

    def close(self):
        with self._lock:
            self.renderer.close()
