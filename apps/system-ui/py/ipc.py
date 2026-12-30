"""Small JSON-lines control API for the Urados System UI compositor.

Each connection sends one newline-terminated JSON object and receives one
newline-terminated JSON response. This is a prototype control plane, not a
pixel-buffer transport or a secure remote administration protocol.
"""

import json
import os
import socket
import socketserver
import threading

from compositor import Surface, Transform


API_VERSION = 1
MAX_REQUEST_BYTES = 64 * 1024


class _ThreadingTCPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True
    block_on_close = False


if hasattr(socket, "AF_UNIX"):
    class _ThreadingUnixServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
        daemon_threads = True
        block_on_close = False
else:  # pragma: no cover - Unix-like Urados targets provide AF_UNIX
    _ThreadingUnixServer = None


class _RequestHandler(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(5.0)
        reader = self.request.makefile("rb")
        try:
            try:
                raw = reader.readline(MAX_REQUEST_BYTES + 1)
            except (socket.timeout, TimeoutError):
                self._send({"ok": False, "error": "request_timeout",
                            "message": "request was not received within 5 seconds"})
                return
        finally:
            reader.close()

        if not raw:
            return
        if len(raw) > MAX_REQUEST_BYTES:
            self._send({"ok": False, "error": "request_too_large",
                        "message": "request exceeds 65536 bytes"})
            return
        if not raw.endswith(b"\n"):
            self._send({"ok": False, "error": "invalid_request",
                        "message": "request must end with a newline"})
            return
        try:
            request = json.loads(raw.decode("utf-8"))
            if not isinstance(request, dict):
                raise ValueError("request must be a JSON object")
            result = self.server.dispatch(request)
            response = {"ok": True, "result": result}
        except json.JSONDecodeError as exc:
            response = {"ok": False, "error": "invalid_json",
                        "message": "invalid JSON at character {}".format(exc.pos)}
        except (TypeError, ValueError) as exc:
            response = {"ok": False, "error": "invalid_argument",
                        "message": str(exc)}
        except KeyError as exc:
            response = {"ok": False, "error": "missing_field",
                        "message": "missing required field: {}".format(exc.args[0])}
        except LookupError as exc:
            response = {"ok": False, "error": "not_found", "message": str(exc)}
        except Exception:
            # Keep implementation details and tracebacks off the control socket.
            response = {"ok": False, "error": "internal_error",
                        "message": "compositor operation failed"}
        self._send(response)

    def _send(self, value):
        data = json.dumps(value, separators=(",", ":"), allow_nan=False).encode("utf-8")
        try:
            self.request.sendall(data + b"\n")
        except OSError:
            pass


class _IPCServerMixin:
    def dispatch(self, request):
        operation = request.get("op")
        if not isinstance(operation, str):
            raise ValueError("op must be a string")
        compositor = self.compositor

        if operation == "ping":
            return {"api_version": API_VERSION, "service": "urados-system-ui"}
        if operation == "status":
            display = compositor.display
            return {
                "api_version": API_VERSION,
                "surface_count": compositor.surface_count,
                "gpu_available": display.gpu_available,
                "hardware_planes": [plane.plane_id for plane in display.overlay_planes],
            }
        if operation == "submit":
            surface = _surface_from_json(request.get("surface"))
            compositor.submit(surface)
            return {"surface_id": surface.surface_id, "submitted": True}
        if operation == "remove":
            surface_id = request.get("surface_id")
            if isinstance(surface_id, bool) or not isinstance(surface_id, int):
                raise ValueError("surface_id must be an integer")
            return {"surface_id": surface_id, "removed": compositor.remove(surface_id)}
        if operation in ("list", "plan"):
            frame = compositor.build_frame()
            layers = [_layer_to_json(layer) for layer in frame.layers]
            if operation == "list":
                return {"surfaces": [layer["surface"] for layer in layers]}
            return {"layers": layers,
                    "gpu_surface_ids": [s.surface_id for s in frame.gpu_layers],
                    "unavailable_surface_ids": [s.surface_id
                                                  for s in frame.unavailable_layers]}
        raise ValueError("unsupported op: {}".format(operation))


def _surface_from_json(value):
    if not isinstance(value, dict):
        raise ValueError("surface must be a JSON object")
    fields = dict(value)
    transform_data = fields.pop("transform", {})
    if not isinstance(transform_data, dict):
        raise ValueError("transform must be a JSON object")
    transform = Transform(**transform_data)
    return Surface(transform=transform, **fields)


def _surface_to_json(surface):
    return {
        "surface_id": surface.surface_id,
        "buffer_handle": surface.buffer_handle,
        "width": surface.width,
        "height": surface.height,
        "pixel_format": surface.pixel_format,
        "z": surface.z,
        "alpha": surface.alpha,
        "opaque": surface.opaque,
        "transform": {
            "x": surface.transform.x,
            "y": surface.transform.y,
            "scale_x": surface.transform.scale_x,
            "scale_y": surface.transform.scale_y,
            "rotation": surface.transform.rotation,
        },
        "bounds": list(surface.bounds),
    }


def _layer_to_json(layer):
    return {
        "surface": _surface_to_json(layer.surface),
        "path": layer.path,
        "plane_id": layer.plane_id,
        "bounds": list(layer.bounds),
    }


class IPCServer:
    """Serve the compositor over optional TCP and/or Unix stream sockets.

    The TCP default is 127.0.0.1:3264. Passing host="0.0.0.0" exposes this
    unauthenticated prototype API on every IPv4 interface; use only on a
    trusted, isolated network. Unix socket permissions default to 0660.
    """

    def __init__(self, compositor, host="127.0.0.1", port=3264,
                 unix_socket=None):
        if host is None and unix_socket is None:
            raise ValueError("at least one IPC endpoint must be configured")
        if isinstance(port, bool) or not isinstance(port, int) or not 0 <= port <= 65535:
            raise ValueError("port must be an integer between 0 and 65535")
        self.compositor = compositor
        self._servers = []
        self._threads = []
        self._unix_path = None
        self._started = False
        try:
            if host is not None:
                server = _ThreadingTCPServer((host, port), _RequestHandler)
                server.compositor = compositor
                server.dispatch = _IPCServerMixin.dispatch.__get__(server)
                self._servers.append(server)
                self.tcp_address = server.server_address
            else:
                self.tcp_address = None
            if unix_socket is not None:
                if _ThreadingUnixServer is None:
                    raise RuntimeError("Unix sockets are not supported on this platform")
                path = os.fspath(unix_socket)
                parent = os.path.dirname(os.path.abspath(path))
                os.makedirs(parent, exist_ok=True)
                server = _ThreadingUnixServer(path, _RequestHandler)
                server.compositor = compositor
                server.dispatch = _IPCServerMixin.dispatch.__get__(server)
                self._unix_path = path
                os.chmod(path, 0o660)
                self._servers.append(server)
        except Exception:
            self._close_sockets()
            raise

    def start(self):
        if self._started:
            raise RuntimeError("IPC server has already been started")
        for server in self._servers:
            thread = threading.Thread(target=server.serve_forever,
                                      name="system-ui-ipc", daemon=True)
            thread.start()
            self._threads.append(thread)
        self._started = True
        return self

    def close(self):
        if self._started:
            for server in self._servers:
                server.shutdown()
            for server in self._servers:
                server.server_close()
            for thread in self._threads:
                thread.join(timeout=2)
            self._started = False
        else:
            self._close_sockets()
        if self._unix_path and os.path.exists(self._unix_path):
            os.unlink(self._unix_path)
            self._unix_path = None

    def _close_sockets(self):
        for server in self._servers:
            try:
                server.server_close()
            except OSError:
                pass
        self._servers.clear()
        if self._unix_path and os.path.exists(self._unix_path):
            os.unlink(self._unix_path)
            self._unix_path = None

    def __enter__(self):
        return self.start()

    def __exit__(self, exc_type, exc_value, traceback):
        self.close()
