"""PyApp entry point for the native System UI compositor control service."""

import argparse
import signal
import threading

from compositor import Compositor, DisplayCapabilities
from ipc import IPCServer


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
    args = parser.parse_args(argv)
    if args.no_tcp and not args.unix_socket:
        parser.error("--no-tcp requires --unix-socket")
    return args


def main(argv=None):
    args = _arguments(argv)
    host = None if args.no_tcp else args.host
    with Compositor(DisplayCapabilities(gpu_available=True)) as compositor:
        with IPCServer(compositor, host=host, port=args.port,
                       unix_socket=args.unix_socket) as server:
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


if __name__ == "__main__":
    main()
