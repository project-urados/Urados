#!/usr/bin/env python3
"""Send an image to the System UI service on port 3264 and present it.

Examples:
    # Built-in test pattern, shown on the default output
    python3 tools/draw_image.py --host 127.0.0.1

    # A binary PPM (P6) image placed at (100, 50), rotated 90 degrees
    python3 tools/draw_image.py photo.ppm --x 100 --y 50 --rotation 90

    # Also save what the service rendered (offscreen renderer only)
    python3 tools/draw_image.py --screenshot out.png

Only the standard library is used. PPM (P6) is the built-in input format;
convert other formats first, for example: ffmpeg -i in.jpg out.ppm
"""

import argparse
import base64
import json
import socket
import sys


def read_ppm(path):
    """Read a binary PPM (P6, maxval 255) and return (width, height, rgb bytes)."""
    with open(path, "rb") as handle:
        data = handle.read()

    pos = 0

    def token():
        nonlocal pos
        while True:
            while pos < len(data) and data[pos:pos + 1].isspace():
                pos += 1
            if data[pos:pos + 1] == b"#":
                while pos < len(data) and data[pos:pos + 1] not in (b"\n", b"\r"):
                    pos += 1
                continue
            break
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        return data[start:pos]

    if token() != b"P6":
        raise ValueError("{}: only binary PPM (P6) is supported".format(path))
    width = int(token())
    height = int(token())
    maxval = int(token())
    pos += 1  # exactly one whitespace byte separates the header from pixels
    if maxval != 255:
        raise ValueError("{}: only maxval 255 is supported".format(path))
    rgb = data[pos:pos + width * height * 3]
    if width <= 0 or height <= 0 or len(rgb) != width * height * 3:
        raise ValueError("{}: pixel data is truncated".format(path))
    return width, height, rgb


def test_pattern(width=256, height=144):
    """Four colored quadrants with a white border, as RGB bytes."""
    rows = bytearray()
    for y in range(height):
        for x in range(width):
            if x < 4 or y < 4 or x >= width - 4 or y >= height - 4:
                rows += b"\xff\xff\xff"
            elif x < width // 2 and y < height // 2:
                rows += b"\xe0\x30\x30"
            elif x >= width // 2 and y < height // 2:
                rows += b"\x30\xc0\x40"
            elif x < width // 2:
                rows += b"\x30\x60\xe0"
            else:
                rows += b"\xf0\xd0\x30"
    return width, height, bytes(rows)


def to_xrgb(width, height, rgb):
    """Convert RGB to XR24 (bytes B,G,R,0) rows."""
    out = bytearray(width * height * 4)
    out[0::4] = rgb[2::3]
    out[1::4] = rgb[1::3]
    out[2::4] = rgb[0::3]
    return bytes(out)


class Client:
    def __init__(self, host, port, timeout):
        self.host = host
        self.port = port
        self.timeout = timeout

    def call(self, request):
        payload = json.dumps(request, separators=(",", ":")).encode("utf-8") + b"\n"
        with socket.create_connection((self.host, self.port), timeout=self.timeout) as sock:
            sock.sendall(payload)
            reader = sock.makefile("rb")
            try:
                line = reader.readline()
            finally:
                reader.close()
        if not line:
            raise RuntimeError("no response from {}:{}".format(self.host, self.port))
        response = json.loads(line)
        if not response.get("ok"):
            raise RuntimeError("{}: {}".format(response.get("error"), response.get("message")))
        return response["result"]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", nargs="?", help="binary PPM (P6) file; default: test pattern")
    parser.add_argument("--host", default="127.0.0.1", help="System UI address (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=3264, help="System UI port (default: 3264)")
    parser.add_argument("--timeout", type=float, default=10.0, help="socket timeout in seconds")
    parser.add_argument("--surface-id", type=int, default=1, help="surface id (default: 1)")
    parser.add_argument("--buffer-handle", type=int, default=1, help="texture handle (default: 1)")
    parser.add_argument("--z", type=int, default=0, help="stacking order; higher is on top")
    parser.add_argument("--x", type=float, default=0.0, help="output x position")
    parser.add_argument("--y", type=float, default=0.0, help="output y position")
    parser.add_argument("--scale", type=float, default=1.0, help="uniform scale factor")
    parser.add_argument("--rotation", type=int, choices=(0, 90, 180, 270), default=0,
                        help="clockwise rotation in degrees")
    parser.add_argument("--screenshot", metavar="PATH",
                        help="save the rendered frame as PNG (offscreen renderer only)")
    parser.add_argument("--remove", action="store_true",
                        help="remove the surface and its texture instead of drawing")
    args = parser.parse_args(argv)

    client = Client(args.host, args.port, args.timeout)
    try:
        if args.remove:
            client.call({"op": "remove", "surface_id": args.surface_id})
            client.call({"op": "texture_remove", "buffer_handle": args.buffer_handle})
            client.call({"op": "present"})
            print("removed surface {}".format(args.surface_id))
            return 0

        if args.image:
            width, height, rgb = read_ppm(args.image)
        else:
            width, height, rgb = test_pattern()

        upload = client.call({
            "op": "texture_upload",
            "buffer_handle": args.buffer_handle,
            "width": width,
            "height": height,
            "pixel_format": "XR24",
            "data_base64": base64.b64encode(to_xrgb(width, height, rgb)).decode("ascii"),
        })
        client.call({"op": "submit", "surface": {
            "surface_id": args.surface_id,
            "buffer_handle": args.buffer_handle,
            "width": width,
            "height": height,
            "pixel_format": "XR24",
            "z": args.z,
            "transform": {"x": args.x, "y": args.y, "scale_x": args.scale,
                          "scale_y": args.scale, "rotation": args.rotation},
        }})
        frame = client.call({"op": "present"})
        print("uploaded {}x{} ({} bytes); drawn {} layer(s), frame {}".format(
            width, height, upload["bytes"], frame["drawn"], frame["frame"]))

        if args.screenshot:
            shot = client.call({"op": "screenshot"})
            with open(args.screenshot, "wb") as handle:
                handle.write(base64.b64decode(shot["data_base64"]))
            print("screenshot {}x{} saved to {}".format(shot["width"], shot["height"],
                                                        args.screenshot))
        return 0
    except (OSError, RuntimeError, ValueError) as exc:
        print("error: {}".format(exc), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
