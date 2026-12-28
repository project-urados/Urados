#!/usr/bin/env python3
"""Fake wpa_supplicant for uinit-wirelessd tests.

Speaks just enough of the wpa_supplicant control interface (Unix
datagram sockets, wpa_ctrl protocol) for wirelessd's backend:

  - creates <ctrl_dir>/<ifname> datagram socket (like the real
    supplicant with -C <ctrl_dir> -i <ifname>)
  - STATUS      -> wpa_state=COMPLETED + ssid/bssid/frequency lines
  - SCAN        -> OK, then CTRL-EVENT-SCAN-RESULTS to monitors
  - REASSOCIATE -> OK, then CTRL-EVENT-CONNECTED to monitors
  - SIGNAL_POLL -> RSSI=-52 line
  - ATTACH/DETACH -> OK (registers/unregisters the sender as monitor)
  - DISCONNECT  -> OK, then CTRL-EVENT-DISCONNECTED to monitors

Usage: fake_supplicant.py CTRL_DIR IFNAME LOGFILE [SSID]
Run as the `supplicant =` binary in wirelessd.conf during tests, or
standalone. The log records every command received, one per line.
"""
import os
import socket
import sys
import threading
import time

CTRL_DIR = sys.argv[1]
IFNAME = sys.argv[2]
LOGFILE = sys.argv[3]
SSID = sys.argv[4] if len(sys.argv) > 4 else "TestNet"
BSSID = "aa:bb:cc:dd:ee:ff"

monitors = []
lock = threading.Lock()
log_lock = threading.Lock()


def log(msg):
    with log_lock:
        with open(LOGFILE, "a") as f:
            f.write(msg + "\n")


def broadcast(text):
    with lock:
        addrs = list(monitors)
    for addr in addrs:
        try:
            srv.sendto(text.encode(), addr)
        except OSError:
            pass


srv = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
path = os.path.join(CTRL_DIR, IFNAME)
try:
    os.unlink(path)
except FileNotFoundError:
    pass
srv.bind(path)
log("ready")

STATUS = (
    "bssid=%s\n"
    "freq=2437\n"
    "frequency=2437\n"
    "ssid=%s\n"
    "id=0\n"
    "mode=station\n"
    "wifi_generation=4\n"
    "wpa_state=COMPLETED\n"
    "p2p_device_address=02:00:00:00:00:01\n"
    "address=02:00:00:00:00:02\n" % (BSSID, SSID)
)

while True:
    try:
        data, addr = srv.recvfrom(8192)
    except OSError:
        break
    cmd = data.decode("utf-8", "replace").strip()
    log("cmd: " + cmd.split(" ")[0] if cmd else "cmd: <empty>")
    reply = "FAIL\n"
    if cmd == "STATUS":
        reply = STATUS
    elif cmd == "SCAN":
        reply = "OK\n"

        def later_scan():
            time.sleep(0.2)
            broadcast("CTRL-EVENT-SCAN-RESULTS\n")

        threading.Thread(target=later_scan, daemon=True).start()
    elif cmd == "REASSOCIATE" or cmd.startswith("SELECT_NETWORK"):
        reply = "OK\n"

        def later_conn():
            time.sleep(0.2)
            broadcast("CTRL-EVENT-CONNECTED Connection to %s completed [id=0]\n" % BSSID)

        threading.Thread(target=later_conn, daemon=True).start()
    elif cmd == "DISCONNECT":
        reply = "OK\n"

        def later_disc():
            time.sleep(0.1)
            broadcast("CTRL-EVENT-DISCONNECTED bssid=%s reason=3\n" % BSSID)

        threading.Thread(target=later_disc, daemon=True).start()
    elif cmd == "SIGNAL_POLL":
        reply = "RSSI=-52\nLINKSPEED=72\nFREQUENCY=2437\n"
    elif cmd == "ATTACH":
        with lock:
            if addr not in monitors:
                monitors.append(addr)
        reply = "OK\n"
    elif cmd == "DETACH":
        with lock:
            if addr in monitors:
                monitors.remove(addr)
        reply = "OK\n"
    elif cmd == "PING":
        reply = "PONG\n"
    srv.sendto(reply.encode(), addr)
