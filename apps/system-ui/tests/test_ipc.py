import json
import os
import socket
import tempfile
import unittest

from compositor import Compositor, DisplayCapabilities, HardwarePlane
from ipc import IPCServer


class IPCTests(unittest.TestCase):
    def setUp(self):
        self.tempdir = tempfile.TemporaryDirectory()
        self.socket_path = os.path.join(self.tempdir.name, "system-ui.sock")
        self.compositor = Compositor(DisplayCapabilities(
            overlay_planes=(HardwarePlane(7, formats=("XR24",), rotations=(0, 90),
                                          max_scale=2.0),),
            gpu_available=True,
        ))
        self.server = IPCServer(
            self.compositor, host="127.0.0.1", port=0,
            unix_socket=self.socket_path,
        ).start()

    def tearDown(self):
        self.server.close()
        self.compositor.close()
        self.tempdir.cleanup()

    def request(self, message, unix=False):
        if unix:
            client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            client.connect(self.socket_path)
        else:
            client = socket.create_connection(self.server.tcp_address, timeout=2)
        with client:
            client.sendall(json.dumps(message).encode("utf-8") + b"\n")
            reader = client.makefile("rb")
            try:
                return json.loads(reader.readline())
            finally:
                reader.close()

    def test_tcp_ping_and_status(self):
        ping = self.request({"op": "ping"})
        self.assertTrue(ping["ok"])
        self.assertEqual(ping["result"]["api_version"], 1)
        status = self.request({"op": "status"})["result"]
        self.assertEqual(status["hardware_planes"], [7])
        self.assertEqual(status["surface_count"], 0)

    def test_diagnostics_available_without_renderer(self):
        result = self.request({"op": "diagnostics"})
        self.assertTrue(result["ok"])
        diagnostics = result["result"]
        self.assertIsNone(diagnostics["renderer"])
        self.assertIsNone(diagnostics["startup"])
        self.assertIn("bundle", diagnostics["mesa"])
        self.assertIn("drm_devices", diagnostics["mesa"])

    def test_unix_socket_submit_plan_list_and_remove(self):
        surface = {
            "surface_id": 12,
            "buffer_handle": 1200,
            "width": 640,
            "height": 480,
            "pixel_format": "XR24",
            "z": 3,
            "transform": {"x": 4, "y": 9, "scale_x": 1.5,
                          "scale_y": 1.0, "rotation": 90},
        }
        result = self.request({"op": "submit", "surface": surface}, unix=True)
        self.assertEqual(result["result"], {"surface_id": 12, "submitted": True})

        plan = self.request({"op": "plan"}, unix=True)["result"]
        layer = plan["layers"][0]
        self.assertEqual(layer["surface"]["surface_id"], 12)
        self.assertEqual(layer["path"], "hardware")
        self.assertEqual(layer["plane_id"], 7)
        self.assertEqual(layer["bounds"], [4.0, 9.0, 480.0, 960.0])
        listing = self.request({"op": "list"}, unix=True)["result"]
        self.assertEqual(listing["surfaces"][0]["surface_id"], 12)

        removed = self.request({"op": "remove", "surface_id": 12}, unix=True)
        self.assertTrue(removed["result"]["removed"])
        self.assertEqual(self.request({"op": "status"})["result"]["surface_count"], 0)
        self.assertFalse(self.request({"op": "remove", "surface_id": 12})["result"]["removed"])

    def test_rejects_invalid_surface_and_unknown_operation(self):
        bad = self.request({"op": "submit", "surface": {"surface_id": 0}})
        self.assertFalse(bad["ok"])
        self.assertEqual(bad["error"], "invalid_argument")
        unknown = self.request({"op": "launch_arbitrary_process"})
        self.assertFalse(unknown["ok"])
        self.assertIn("unsupported op", unknown["message"])

    def test_requires_newline_delimited_json(self):
        client = socket.create_connection(self.server.tcp_address, timeout=2)
        with client:
            client.sendall(b'{"op":"ping"}')
            client.shutdown(socket.SHUT_WR)
            reader = client.makefile("rb")
            try:
                response = json.loads(reader.readline())
            finally:
                reader.close()
        self.assertFalse(response["ok"])
        self.assertEqual(response["error"], "invalid_request")
        self.assertTrue(os.path.exists(self.socket_path))


if __name__ == "__main__":
    unittest.main()
