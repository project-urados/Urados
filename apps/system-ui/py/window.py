"""Basic System UI window and login/session management.

This is intentionally small: windows own surface metadata and are moved or
resized by explicit pointer events. Pixel transport remains the surface IPC
API, while this module supplies the policy needed for a first usable desktop.
"""

from dataclasses import dataclass
import grp
import logging
import pwd
import threading

from compositor import Surface, Transform


LOG = logging.getLogger("urados.system_ui.login")


@dataclass
class Window:
    window_id: int
    surface_id: int
    title: str
    x: float
    y: float
    width: int
    height: int
    z: int
    fullscreen: bool = False
    resizable: bool = True
    min_width: int = 64
    min_height: int = 48


class LoginError(ValueError):
    """The requested login could not be completed."""


class WindowManager:
    """Manage basic windows and select a logged-in user from the owners group."""

    def __init__(self, compositor, output_size=(1280, 720), logger=None):
        self.compositor = compositor
        self.output_width, self.output_height = output_size
        self.windows = {}
        self.logged_in_user = None
        self._lock = threading.RLock()
        self.logger = logger or LOG

    def _owner_users(self):
        try:
            owners = grp.getgrnam("owners")
        except KeyError:
            return []
        member_names = set(owners.gr_mem)
        for record in pwd.getpwall():
            if record.pw_gid == owners.gr_gid:
                member_names.add(record.pw_name)
        users = []
        for name in sorted(member_names):
            try:
                users.append(pwd.getpwnam(name))
            except KeyError:
                continue
        return users

    def owner_users(self):
        return [{"username": user.pw_name, "uid": user.pw_uid}
                for user in self._owner_users()]

    def login(self, username, password):
        if not isinstance(username, str) or not username:
            raise LoginError("username must be a non-empty string")
        if not isinstance(password, str):
            raise LoginError("password must be a string")
        owner_names = {user["username"] for user in self.owner_users()}
        # Dummy authentication for the first display implementation. A real
        # credential verifier can replace this function without changing IPC.
        correct = username in owner_names and password == username
        self.logger.info("LOGIN_ATTEMPT user=%s result=%s", username,
                         "correct" if correct else "incorrect")
        if not correct:
            return {"authenticated": False, "username": username}
        with self._lock:
            self.logged_in_user = username
        return {"authenticated": True, "username": username}

    def _window(self, window_id):
        try:
            return self.windows[window_id]
        except KeyError:
            raise LookupError("window {} does not exist".format(window_id))

    def _surface_for(self, window, request):
        values = {
            "surface_id": window.surface_id,
            "buffer_handle": request["buffer_handle"],
            "width": window.width,
            "height": window.height,
            "pixel_format": request.get("pixel_format", "XR24"),
            "z": window.z,
            "alpha": request.get("alpha", 1.0),
            "opaque": request.get("opaque", True),
            "transform": Transform(x=window.x, y=window.y),
        }
        return Surface(**values)

    def create(self, request):
        required = ("window_id", "surface_id", "buffer_handle", "width", "height")
        for name in required:
            if name not in request:
                raise KeyError(name)
        window_id = request["window_id"]
        if isinstance(window_id, bool) or not isinstance(window_id, int) or window_id <= 0:
            raise ValueError("window_id must be a positive integer")
        if window_id in self.windows:
            raise ValueError("window {} already exists".format(window_id))
        width, height = request["width"], request["height"]
        if not isinstance(width, int) or not isinstance(height, int) or width <= 0 or height <= 0:
            raise ValueError("window dimensions must be positive integers")
        fullscreen = bool(request.get("fullscreen", False))
        if fullscreen:
            width, height, x, y = self.output_width, self.output_height, 0.0, 0.0
        else:
            x, y = float(request.get("x", 0)), float(request.get("y", 0))
        window = Window(window_id, request["surface_id"], str(request.get("title", "")),
                        x, y, width, height, int(request.get("z", 0)), fullscreen,
                        bool(request.get("resizable", True)))
        with self._lock:
            self.windows[window_id] = window
            try:
                self.compositor.submit(self._surface_for(window, request))
            except Exception:
                del self.windows[window_id]
                raise
        return self.describe(window)

    def update(self, request):
        window = self._window(request["window_id"])
        with self._lock:
            if "fullscreen" in request:
                window.fullscreen = bool(request["fullscreen"])
            if window.fullscreen:
                window.x, window.y = 0.0, 0.0
                window.width, window.height = self.output_width, self.output_height
            else:
                if "x" in request: window.x = float(request["x"])
                if "y" in request: window.y = float(request["y"])
                if "width" in request:
                    if not window.resizable: raise ValueError("window is not resizable")
                    window.width = max(window.min_width, int(request["width"]))
                if "height" in request:
                    if not window.resizable: raise ValueError("window is not resizable")
                    window.height = max(window.min_height, int(request["height"]))
            if "title" in request: window.title = str(request["title"])
            surface = self.compositor.collect()
            current = next((item for item in surface if item.surface_id == window.surface_id), None)
            if current is None: raise LookupError("window surface does not exist")
            values = {"buffer_handle": current.buffer_handle, "pixel_format": current.pixel_format,
                      "alpha": current.alpha, "opaque": current.opaque}
            self.compositor.submit(self._surface_for(window, values))
        return self.describe(window)

    def pointer(self, request):
        window = self._window(request["window_id"])
        if window.fullscreen:
            raise ValueError("fullscreen windows cannot be moved or resized")
        action = request.get("action", "move")
        if action == "move":
            return self.update({"window_id": window.window_id,
                                "x": window.x + float(request.get("dx", 0)),
                                "y": window.y + float(request.get("dy", 0))})
        if action == "resize":
            return self.update({"window_id": window.window_id,
                                "width": window.width + int(request.get("dw", 0)),
                                "height": window.height + int(request.get("dh", 0))})
        raise ValueError("action must be move or resize")

    def destroy(self, window_id):
        window = self._window(window_id)
        with self._lock:
            removed = self.compositor.remove(window.surface_id)
            del self.windows[window_id]
        return {"window_id": window_id, "removed": removed}

    @staticmethod
    def describe(window):
        return {"window_id": window.window_id, "surface_id": window.surface_id,
                "title": window.title, "x": window.x, "y": window.y,
                "width": window.width, "height": window.height, "z": window.z,
                "fullscreen": window.fullscreen, "resizable": window.resizable}

    def list_windows(self):
        with self._lock:
            return [self.describe(self.windows[key]) for key in sorted(self.windows)]
