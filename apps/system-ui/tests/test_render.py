import base64
import json
import os
import socket
import struct
import tempfile
import unittest
import zlib

from compositor import Compositor, DisplayCapabilities
from display import Display
from ipc import IPCServer

try:
    from render import Renderer, RenderError
    RENDER_IMPORT_ERROR = None
except (RuntimeError, OSError) as exc:  # pragma: no cover - library not built
    Renderer = None
    RenderError = RuntimeError
    RENDER_IMPORT_ERROR = str(exc)

import png


def solid_xr24(width, height, rgb):
    """XR24 bytes for a solid color; rgb is (r, g, b)."""
    r, g, b = rgb
    return bytes([b, g, r, 0]) * (width * height)


def pixel(rgba, width, x, y):
    offset = (y * width + x) * 4
    return tuple(rgba[offset:offset + 4])


@unittest.skipIf(Renderer is None, "liburados_render.so unavailable: {}".format(RENDER_IMPORT_ERROR))
class OffscreenRenderTests(unittest.TestCase):
    def setUp(self):
        self.renderer = Renderer.offscreen(8, 4)

    def tearDown(self):
        self.renderer.close()

    def read(self):
        return self.renderer.read_pixels()

    def test_reports_offscreen_info(self):
        info = self.renderer.info()
        self.assertEqual(info["backend"], "offscreen")
        self.assertEqual((info["width"], info["height"]), (8, 4))
        self.assertEqual(info["textures"], 0)

    def test_rejects_invalid_size(self):
        with self.assertRaises(ValueError):
            Renderer.offscreen(0, 4)
        with self.assertRaises(ValueError):
            Renderer.offscreen(8193, 4)

    def test_solid_layer_fills_only_its_rectangle(self):
        self.renderer.upload_texture(10, 4, 2, "XR24", 16, solid_xr24(4, 2, (255, 0, 0)))
        drawn = self.renderer.render([(10, 2, 1, 4, 2, 0, 1.0)])
        self.assertEqual(drawn, 1)
        rgba = self.read()
        self.assertEqual(pixel(rgba, 8, 2, 1), (255, 0, 0, 255))
        self.assertEqual(pixel(rgba, 8, 5, 2), (255, 0, 0, 255))
        # Outside the rectangle the cleared background (black) remains.
        self.assertEqual(pixel(rgba, 8, 0, 0), (0, 0, 0, 255))
        self.assertEqual(pixel(rgba, 8, 6, 1), (0, 0, 0, 255))

    def test_row_order_is_top_first(self):
        # Top row red, bottom row blue; top of output must show red.
        data = solid_xr24(2, 1, (255, 0, 0)) + solid_xr24(2, 1, (0, 0, 255))
        self.renderer.upload_texture(1, 2, 2, "XR24", 8, data)
        self.renderer.render([(1, 0, 0, 8, 4, 0, 1.0)])
        rgba = self.read()
        self.assertEqual(pixel(rgba, 8, 0, 0), (255, 0, 0, 255))
        self.assertEqual(pixel(rgba, 8, 0, 3), (0, 0, 255, 255))

    def test_xr24_and_xb24_channel_order(self):
        # XR24 stores B,G,R; XB24 stores R,G,B. Same bytes, different colors.
        raw = bytes([10, 20, 200, 0])  # first byte 10, third byte 200
        self.renderer.upload_texture(1, 1, 1, "XR24", 4, raw)
        self.renderer.upload_texture(2, 1, 1, "XB24", 4, raw)
        self.renderer.render([(1, 0, 0, 4, 4, 0, 1.0)])
        self.assertEqual(pixel(self.read(), 8, 0, 0)[:3], (200, 20, 10))
        self.renderer.render([(2, 0, 0, 4, 4, 0, 1.0)])
        self.assertEqual(pixel(self.read(), 8, 0, 0)[:3], (10, 20, 200))

    def test_x_format_ignores_alpha_byte_and_a_format_keeps_it(self):
        raw = bytes([0, 0, 255, 0])  # red with alpha byte 0
        self.renderer.upload_texture(1, 1, 1, "XR24", 4, raw)
        self.renderer.render([(1, 0, 0, 1, 1, 0, 1.0)])
        self.assertEqual(pixel(self.read(), 8, 0, 0), (255, 0, 0, 255))
        # ARGB with alpha 0 is fully transparent, so the black background shows.
        self.renderer.upload_texture(2, 1, 1, "AR24", 4, raw)
        self.renderer.render([(2, 0, 0, 1, 1, 0, 1.0)])
        self.assertEqual(pixel(self.read(), 8, 0, 0), (0, 0, 0, 255))

    def test_layer_alpha_blends_over_background(self):
        self.renderer.upload_texture(1, 1, 1, "XR24", 4, solid_xr24(1, 1, (255, 255, 255)))
        self.renderer.render([(1, 0, 0, 1, 1, 0, 0.5)])
        r, g, b, a = pixel(self.read(), 8, 0, 0)
        self.assertEqual(a, 255)
        self.assertAlmostEqual(r, 128, delta=2)
        self.assertAlmostEqual(g, 128, delta=2)

    def test_layers_stack_bottom_to_top(self):
        self.renderer.upload_texture(1, 1, 1, "XR24", 4, solid_xr24(1, 1, (255, 0, 0)))
        self.renderer.upload_texture(2, 1, 1, "XR24", 4, solid_xr24(1, 1, (0, 255, 0)))
        self.renderer.render([(1, 0, 0, 8, 4, 0, 1.0), (2, 0, 0, 8, 4, 0, 1.0)])
        self.assertEqual(pixel(self.read(), 8, 3, 2), (0, 255, 0, 255))

    def test_missing_texture_is_skipped(self):
        self.renderer.upload_texture(1, 1, 1, "XR24", 4, solid_xr24(1, 1, (255, 0, 0)))
        drawn = self.renderer.render([(99, 0, 0, 8, 4, 0, 1.0), (1, 0, 0, 8, 4, 0, 1.0)])
        self.assertEqual(drawn, 1)
        self.assertEqual(pixel(self.read(), 8, 4, 2), (255, 0, 0, 255))

    def test_rotation_turns_texture_clockwise(self):
        # 2x1 texture: left pixel red, right pixel green.
        data = solid_xr24(1, 1, (255, 0, 0)) + solid_xr24(1, 1, (0, 255, 0))
        self.renderer.upload_texture(1, 2, 1, "XR24", 8, data)
        # Rotate 90 degrees clockwise into a 1x2 rectangle at the left edge:
        # the original left pixel moves to the top, the right pixel to the bottom.
        self.renderer.render([(1, 0, 0, 1, 2, 90, 1.0)])
        rgba = self.read()
        self.assertEqual(pixel(rgba, 8, 0, 0), (255, 0, 0, 255))
        self.assertEqual(pixel(rgba, 8, 0, 1), (0, 255, 0, 255))

    def test_rotation_180_flips_both_axes(self):
        data = solid_xr24(1, 1, (255, 0, 0)) + solid_xr24(1, 1, (0, 255, 0))
        self.renderer.upload_texture(1, 2, 1, "XR24", 8, data)
        self.renderer.render([(1, 0, 0, 2, 1, 180, 1.0)])
        rgba = self.read()
        self.assertEqual(pixel(rgba, 8, 0, 0), (0, 255, 0, 255))
        self.assertEqual(pixel(rgba, 8, 1, 0), (255, 0, 0, 255))

    def test_zero_sized_layer_is_not_counted(self):
        self.renderer.upload_texture(1, 1, 1, "XR24", 4, solid_xr24(1, 1, (255, 0, 0)))
        self.assertEqual(self.renderer.render([(1, 0, 0, 0, 4, 0, 1.0)]), 0)

    def test_upload_replaces_texture_and_remove_reports_presence(self):
        self.renderer.upload_texture(5, 1, 1, "XR24", 4, solid_xr24(1, 1, (255, 0, 0)))
        self.renderer.upload_texture(5, 1, 1, "XR24", 4, solid_xr24(1, 1, (0, 0, 255)))
        self.renderer.render([(5, 0, 0, 8, 4, 0, 1.0)])
        self.assertEqual(pixel(self.read(), 8, 0, 0), (0, 0, 255, 255))
        self.assertTrue(self.renderer.remove_texture(5))
        self.assertFalse(self.renderer.remove_texture(5))
        self.assertFalse(self.renderer.has_texture(5))

    def test_upload_with_stride_padding(self):
        # Two visible pixels per row, plus 8 bytes of padding per row.
        row = solid_xr24(2, 1, (255, 0, 0)) + b"\xaa" * 8
        data = row + solid_xr24(2, 1, (0, 255, 0)) + b"\xaa" * 8
        self.renderer.upload_texture(1, 2, 2, "XR24", 16, data)
        self.renderer.render([(1, 0, 0, 8, 4, 0, 1.0)])
        rgba = self.read()
        self.assertEqual(pixel(rgba, 8, 0, 0), (255, 0, 0, 255))
        self.assertEqual(pixel(rgba, 8, 0, 3), (0, 255, 0, 255))

    def test_rejects_bad_uploads(self):
        with self.assertRaises(ValueError):
            self.renderer.upload_texture(1, 1, 1, "RGB3", 4, b"\0\0\0\0")
        with self.assertRaises(ValueError):
            self.renderer.upload_texture(1, 2, 1, "XR24", 4, b"\0" * 8)
        with self.assertRaises(ValueError):
            self.renderer.upload_texture(1, 2, 2, "XR24", 8, b"\0" * 15)
        # The native layer independently rejects a buffer shorter than declared.
        lib = self.renderer._lib
        result = lib.urr_texture_upload(self.renderer._handle, 2, 2, 2,
                                        0x34325258, 8, b"\0" * 4, 4)  # XR24
        self.assertEqual(result, -1)
        self.assertIn(b"too small", lib.urr_last_error())

    def test_rejects_bad_layers(self):
        with self.assertRaises(RenderError):
            self.renderer.render([(1, 0, 0, 1, 1, 45, 1.0)])
        with self.assertRaises(RenderError):
            self.renderer.render([(1, 0, 0, 1, 1, 0, 2.0)])

    def test_screenshot_is_valid_png_of_frame(self):
        self.renderer.upload_texture(1, 1, 1, "XR24", 4, solid_xr24(1, 1, (255, 0, 0)))
        self.renderer.render([(1, 0, 0, 8, 4, 0, 1.0)])
        rgba = self.read()
        data = png.encode_rgba_png(8, 4, rgba)
        self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"))
        decoded = _decode_png_rgba(data)
        self.assertEqual(decoded, (8, 4, rgba))


def _decode_png_rgba(data):
    """Minimal decoder for the encoder's own output, to round-trip pixels."""
    assert data.startswith(b"\x89PNG\r\n\x1a\n")
    pos = 8
    idat = b""
    width = height = 0
    while pos < len(data):
        length, = struct.unpack(">I", data[pos:pos + 4])
        kind = data[pos + 4:pos + 8]
        payload = data[pos + 8:pos + 8 + length]
        crc, = struct.unpack(">I", data[pos + 8 + length:pos + 12 + length])
        assert crc == zlib.crc32(kind + payload) & 0xFFFFFFFF, "bad CRC"
        if kind == b"IHDR":
            width, height, depth, color, _, _, _ = struct.unpack(">IIBBBBB", payload)
            assert (depth, color) == (8, 6)
        elif kind == b"IDAT":
            idat += payload
        pos += 12 + length
    raw = zlib.decompress(idat)
    row_bytes = width * 4
    out = bytearray()
    for row in range(height):
        start = row * (row_bytes + 1)
        assert raw[start] == 0
        out += raw[start + 1:start + 1 + row_bytes]
    return width, height, bytes(out)


@unittest.skipIf(Renderer is None, "liburados_render.so unavailable")
class DisplayAndIPCTests(unittest.TestCase):
    """End-to-end: JSON-over-TCP upload, present, and screenshot."""

    def setUp(self):
        self.tempdir = tempfile.TemporaryDirectory()
        self.socket_path = os.path.join(self.tempdir.name, "system-ui.sock")
        self.compositor = Compositor(DisplayCapabilities(gpu_available=True))
        self.renderer = Renderer.offscreen(16, 16)
        self.display = Display(self.compositor, self.renderer)
        self.server = IPCServer(self.compositor, host="127.0.0.1", port=0,
                                unix_socket=self.socket_path,
                                display=self.display).start()

    def tearDown(self):
        self.server.close()
        self.display.close()
        self.compositor.close()
        self.tempdir.cleanup()

    def request(self, message):
        client = socket.create_connection(self.server.tcp_address, timeout=5)
        with client:
            client.sendall(json.dumps(message).encode("utf-8") + b"\n")
            reader = client.makefile("rb")
            try:
                return json.loads(reader.readline())
            finally:
                reader.close()

    def submit(self, surface_id, buffer_handle, width, height, z=0, **transform):
        return self.request({"op": "submit", "surface": {
            "surface_id": surface_id, "buffer_handle": buffer_handle,
            "width": width, "height": height, "pixel_format": "XR24", "z": z,
            "transform": dict({"x": 0, "y": 0, "scale_x": 1, "scale_y": 1,
                               "rotation": 0}, **transform)}})

    def upload(self, buffer_handle, width, height, rgb):
        data = solid_xr24(width, height, rgb)
        return self.request({"op": "texture_upload", "buffer_handle": buffer_handle,
                             "width": width, "height": height, "pixel_format": "XR24",
                             "data_base64": base64.b64encode(data).decode("ascii")})

    def test_status_reports_renderer(self):
        status = self.request({"op": "status"})["result"]
        self.assertEqual(status["renderer"], "offscreen")
        display = self.request({"op": "display"})["result"]
        self.assertEqual((display["width"], display["height"]), (16, 16))

    def test_upload_present_and_screenshot(self):
        self.assertTrue(self.upload(1001, 4, 4, (255, 0, 0))["ok"])
        self.assertTrue(self.submit(1, 1001, 16, 16)["ok"])
        present = self.request({"op": "present"})
        self.assertTrue(present["ok"])
        self.assertEqual(present["result"]["drawn"], 1)
        self.assertEqual(present["result"]["missing_texture"], 0)

        shot = self.request({"op": "screenshot"})
        self.assertTrue(shot["ok"])
        result = shot["result"]
        self.assertEqual(result["format"], "image/png")
        data = base64.b64decode(result["data_base64"])
        width, height, rgba = _decode_png_rgba(data)
        self.assertEqual((width, height), (16, 16))
        self.assertEqual(pixel(rgba, 16, 8, 8), (255, 0, 0, 255))

    def test_surface_z_order_controls_final_pixels(self):
        self.upload(1, 1, 1, (255, 0, 0))
        self.upload(2, 1, 1, (0, 255, 0))
        # Submit the top surface first; z, not submission order, must decide.
        self.submit(20, 2, 16, 16, z=5)
        self.submit(10, 1, 16, 16, z=1)
        self.request({"op": "present"})
        rgba = _decode_png_rgba(base64.b64decode(
            self.request({"op": "screenshot"})["result"]["data_base64"]))[2]
        self.assertEqual(pixel(rgba, 16, 3, 3), (0, 255, 0, 255))

    def test_missing_texture_is_reported_not_fatal(self):
        self.submit(1, 77, 16, 16)
        present = self.request({"op": "present"})["result"]
        self.assertEqual(present["drawn"], 0)
        self.assertEqual(present["missing_texture"], 1)

    def test_texture_remove(self):
        self.upload(3, 1, 1, (1, 2, 3))
        self.assertTrue(self.request({"op": "texture_remove", "buffer_handle": 3})["result"]["removed"])
        self.assertFalse(self.request({"op": "texture_remove", "buffer_handle": 3})["result"]["removed"])

    def test_bad_texture_requests_are_rejected(self):
        bad_base64 = self.request({"op": "texture_upload", "buffer_handle": 1, "width": 1,
                                   "height": 1, "pixel_format": "XR24",
                                   "data_base64": "!!!"})
        self.assertFalse(bad_base64["ok"])
        self.assertEqual(bad_base64["error"], "invalid_argument")
        short = self.request({"op": "texture_upload", "buffer_handle": 1, "width": 2,
                              "height": 2, "pixel_format": "XR24",
                              "data_base64": base64.b64encode(b"\0" * 4).decode()})
        self.assertFalse(short["ok"])
        self.assertEqual(short["error"], "invalid_argument")

    def test_large_upload_is_accepted_but_large_control_request_is_not(self):
        # 256x256 XR24 = 256 KiB of pixels, well over the 64 KiB control limit.
        self.assertTrue(self.upload(4, 256, 256, (9, 9, 9))["ok"])
        padded = {"op": "ping", "pad": "x" * (70 * 1024)}
        response = self.request(padded)
        self.assertFalse(response["ok"])
        self.assertEqual(response["error"], "request_too_large")


class NoRendererTests(unittest.TestCase):
    def test_texture_ops_report_renderer_unavailable(self):
        compositor = Compositor(DisplayCapabilities(gpu_available=True))
        server = IPCServer(compositor, host="127.0.0.1", port=0).start()
        try:
            client = socket.create_connection(server.tcp_address, timeout=5)
            with client:
                client.sendall(b'{"op":"present"}\n')
                response = json.loads(client.makefile("rb").readline())
            self.assertFalse(response["ok"])
            self.assertEqual(response["error"], "renderer_unavailable")
        finally:
            server.close()
            compositor.close()


if __name__ == "__main__":
    unittest.main()
