#!/usr/bin/env python3
"""Fake network peer for the end-to-end tests. Runs only inside a private
network namespace; it never touches host interfaces.

It serves:
  * DHCPv4 on IFACE (DISCOVER->OFFER, REQUEST->ACK, renewals)
  * DNS on SERVER_IP:53 (echoes each query back as a successful response)

Usage: fake_net_peer.py IFACE SERVER_IP LEASE_SECONDS LOGFILE
"""
import select
import socket
import struct
import sys
import time

IFACE, SERVER_IP, LEASE, LOGPATH = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
CLIENT_IP = "10.99.0.50"
NETMASK = "255.255.255.0"
MAGIC = b"\x63\x82\x53\x63"
SO_BINDTODEVICE = 25

log = open(LOGPATH, "a", buffering=1)


def note(msg):
    log.write(f"{time.monotonic():.2f} {msg}\n")


def parse_options(msg):
    opts, i = {}, 240
    while i < len(msg):
        code = msg[i]
        i += 1
        if code == 0:
            continue
        if code == 255:
            break
        length = msg[i]
        i += 1
        opts[code] = msg[i:i + length]
        i += length
    return opts


def build_reply(req, mtype, yiaddr):
    srv = socket.inet_aton(SERVER_IP)
    out = bytearray(240)
    out[0] = 2                       # BOOTREPLY
    out[1] = 1
    out[2] = 6
    out[4:8] = req[4:8]              # xid
    out[10:12] = req[10:12]          # flags
    out[16:20] = socket.inet_aton(yiaddr)
    out[20:24] = srv
    out[28:44] = req[28:44]          # client hardware address
    out[236:240] = MAGIC
    out += bytes([53, 1, mtype])
    out += bytes([54, 4]) + srv
    out += bytes([1, 4]) + socket.inet_aton(NETMASK)
    out += bytes([3, 4]) + srv
    out += bytes([6, 4]) + srv
    out += bytes([51, 4]) + struct.pack("!I", LEASE)
    out += bytes([58, 4]) + struct.pack("!I", LEASE // 2)
    out += bytes([59, 4]) + struct.pack("!I", LEASE * 7 // 8)
    out += bytes([255])
    return bytes(out)


def serve_dhcp(sock):
    data, _ = sock.recvfrom(1500)
    if len(data) < 240 or data[0] != 1 or data[236:240] != MAGIC:
        return
    opts = parse_options(data)
    mtype = opts.get(53, b"\0")[0]
    ciaddr = socket.inet_ntoa(data[12:16])
    if mtype == 1:                                  # DISCOVER
        note("DHCP DISCOVER")
        reply = build_reply(data, 2, CLIENT_IP)     # OFFER
        sock.sendto(reply, ("255.255.255.255", 68))
        note("DHCP OFFER sent")
    elif mtype == 3:                                # REQUEST
        if ciaddr != "0.0.0.0":
            note(f"DHCP REQUEST renew {ciaddr}")
            yiaddr = ciaddr
        else:
            requested = socket.inet_ntoa(opts.get(50, b"\0\0\0\0"))
            note(f"DHCP REQUEST select {requested}")
            yiaddr = requested
        reply = build_reply(data, 5, yiaddr)        # ACK
        sock.sendto(reply, ("255.255.255.255", 68))


def serve_dns(sock):
    query, peer = sock.recvfrom(4096)
    if len(query) < 12:
        return
    qname_end = 12
    while qname_end < len(query) and query[qname_end] != 0:
        qname_end += query[qname_end] + 1
    name = query[12:qname_end].replace(b"\x03", b".")
    note(f"DNS query {name!r} from {peer[0]}")
    resp = bytearray(query)
    flags = struct.unpack("!H", query[2:4])[0]
    flags = (flags | 0x8000 | 0x0080) & ~0x000F   # QR, RA, NOERROR
    resp[2:4] = struct.pack("!H", flags)
    sock.sendto(bytes(resp), peer)


def main():
    dhcp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dhcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    dhcp.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    dhcp.setsockopt(socket.SOL_SOCKET, SO_BINDTODEVICE, IFACE.encode() + b"\0")
    dhcp.bind(("0.0.0.0", 67))

    dns = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dns.bind((SERVER_IP, 53))

    note("peer ready")
    while True:
        ready, _, _ = select.select([dhcp, dns], [], [], 0.5)
        for s in ready:
            try:
                if s is dhcp:
                    serve_dhcp(dhcp)
                else:
                    serve_dns(dns)
            except OSError as exc:
                # Keep serving: a transient send error must not end the peer.
                note(f"peer error: {exc!r}")


if __name__ == "__main__":
    main()
