"""PyApp entry point for the Urados System UI compositor service."""

import argparse
import signal
import sys
import threading

from compositor import Compositor, DisplayCapabilities
from ipc import IPCServer
from mesa_runtime import configure_mesa_runtime


def _arguments(argv=None):
    parser = argparse.ArgumentParser(description="Urados System UI compositor service")
    parser.add_argument("--host", default="127.0.0.1",
                        help="TCP listen address (default: 127.0.0.1; use 0.0.0.0 to expose all interfaces)")
    parser.add_argument("--port", type=int, default=3264,
                        help="TCP port (default: 3264; use 0 to select an ephemeral port)")
    parser.add_argument("--unix-socket", metavar="PATH",
                        help="also listen on this Unix-domain stream socket")
    parser.add_argument("--no-tcp", action="store_true",
                        help="disable TCP and use only --unix-socket")
    parser.add_argument("--renderer", choices=("auto", "kms", "offscreen", "none"),
                        default="auto",
                        help="GPU backend: kms scans out via DRM/KMS, offscreen renders "
                             "into memory (screenshots only), none disables drawing, "
                             "auto tries kms then offscreen (default: auto)")
    parser.add_argument("--drm-device", metavar="PATH",
                        help="DRM card for --renderer kms (default: first connected card)")
    parser.add_argument("--size", metavar="WxH", default="1280x720",
                        help="offscreen render size (default: 1280x720); ignored for kms")
    args = parser.parse_args(argv)
    if args.no_tcp and not args.unix_socket:
        parser.error("--no-tcp requires --unix-socket")
    try:
        width, height = (int(v) for v in args.size.lower().split("x", 1))
    except ValueError:
        parser.error("--size must look like WIDTHxHEIGHT")
    args.width, args.height = width, height
    return args


def _open_renderer(args):
    """Return (renderer, None) or (None, reason). Never raises for missing GPU."""
    from render import Renderer, RenderError

    if args.renderer == "none":
        return None, "disabled by --renderer none"
    errors = []
    if args.renderer in ("auto", "kms"):
        try:
            return Renderer.kms(args.drm_device), None
        except RenderError as exc:
            errors.append(str(exc))
            if args.renderer == "kms":
                return None, errors[-1]
    if args.renderer in ("auto", "offscreen"):
        try:
            return Renderer.offscreen(args.width, args.height), "; ".join(errors) or None
        except (RenderError, ValueError) as exc:
            errors.append(str(exc))
    return None, "; ".join(errors)


def main(argv=None):
    args = _arguments(argv)
    host = None if args.no_tcp else args.host

    mesa_info = configure_mesa_runtime()
    renderer, reason = _open_renderer(args)
    startup_info = {
        "requested": args.renderer,
        "selected": renderer.backend if renderer is not None else None,
        "fallback_reason": reason if renderer is not None else None,
        "failure_reason": reason if renderer is None else None,
        "drm_device_override": args.drm_device,
        "mesa_bundle_available": mesa_info["bundle"]["available"],
    }
    if renderer is None:
        print("System UI renderer unavailable: {}".format(reason), file=sys.stderr, flush=True)
    else:
        print("System UI renderer: {} ({}x{})".format(
            renderer.backend, renderer.width, renderer.height), flush=True)
        if reason:
            print("System UI renderer fallback: {}".format(reason), flush=True)

    display = None
    try:
        with Compositor(DisplayCapabilities(gpu_available=True)) as compositor:
            if renderer is not None:
                from display import Display
                display = Display(compositor, renderer)
            try:
                with IPCServer(compositor, host=host, port=args.port,
                               unix_socket=args.unix_socket, display=display,
                               startup_info=startup_info) as server:
                    if server.tcp_address:
                        print("System UI IPC listening on {}:{}".format(*server.tcp_address),
                              flush=True)
                    if args.unix_socket:
                        print("System UI IPC listening on Unix socket {}".format(
                            args.unix_socket), flush=True)
                    if host == "0.0.0.0":
                        print("WARNING: TCP control API is unauthenticated and exposed on all IPv4 interfaces.",
                              flush=True)
                    stop_event = threading.Event()
                    previous_sigterm = signal.signal(
                        signal.SIGTERM, lambda _signum, _frame: stop_event.set()
                    )
                    try:
                        stop_event.wait()
                    except KeyboardInterrupt:
                        pass
                    finally:
                        signal.signal(signal.SIGTERM, previous_sigterm)
            finally:
                if display is not None:
                    display.close()
    finally:
        if renderer is not None and display is None:
            renderer.close()


if __name__ == "__main__":
    main()
