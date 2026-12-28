#!/usr/bin/env python3
"""Fake network peer for the end-to-end tests. Runs only inside a private
network namespace; it never touches host interfaces.

It serves:
  * DHCPv4 on IFACE (DISCOVER->OFFER, REQUEST->ACK, renewals)
  * DNS on SERVER_IP:53 (echoes each query back as a successful response)
  * IPv6 Router Advertisements on IFACE (SLAAC prefix + RDNSS), sent in
    reply to Router Solicitations and periodically thereafter

Usage: fake_net_peer.py IFACE SERVER_IP LEASE_SECONDS LOGFILE

The peer's IPv6 router address and prefix are derived from its link-local
address on IFACE: prefix 2001:db8:1::/64, RDNSS 2001:db8:1::53, and the
router itself at the interface's link-local address.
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
ETH_P_IPV6 = 0x86DD
ETH_P_IP = 0x0800

PREFIX = bytes.fromhex("20010db8000100000000000000000000")  # 2001:db8:1::
RDNSS = bytes.fromhex("20010db8000100000000000000000053")   # 2001:db8:1::53
ROUTER_LIFETIME = 1800
PREFERRED_LIFETIME = 3600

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
    qtype = struct.unpack("!H", query[qname_end + 1:qname_end + 3])[0] \
        if len(query) >= qname_end + 3 else 0
    if qtype == 1:                                  # A: one real answer, TTL 300
        qend = qname_end + 5
        resp = bytearray(query[:qend])
        flags = struct.unpack("!H", query[2:4])[0]
        flags = (flags | 0x8000 | 0x0080) & ~0x000F   # QR, RA, NOERROR
        resp[2:4] = struct.pack("!H", flags)
        struct.pack_into("!H", resp, 6, 1)          # ANCOUNT
        struct.pack_into("!H", resp, 10, 0)         # ARCOUNT (drop query OPT)
        resp += b"\xc0\x0c" + struct.pack("!HHIH", 1, 1, 300, 4)
        resp += socket.inet_aton("1.2.3.4")
        sock.sendto(bytes(resp), peer)
        return
    resp = bytearray(query)
    flags = struct.unpack("!H", query[2:4])[0]
    flags = (flags | 0x8000 | 0x0080) & ~0x000F   # QR, RA, NOERROR
    resp[2:4] = struct.pack("!H", flags)
    sock.sendto(bytes(resp), peer)


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    total = 0
    for i in range(0, len(data), 2):
        total += (data[i] << 8) | data[i + 1]
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def link_local(iface):
    import subprocess
    out = subprocess.check_output(
        ["ip", "-6", "addr", "show", "dev", iface], text=True)
    for line in out.splitlines():
        line = line.strip()
        if line.startswith("inet6 fe80:"):
            return line.split()[1].split("/")[0]
    raise RuntimeError(f"no link-local address on {iface}")


def build_ra(router_ip):
    # ICMPv6 Router Advertisement: type 134, hop limit 64, router lifetime,
    # one autonomous prefix option and one RDNSS option.
    body = bytearray()
    body += bytes([134, 0, 0, 0])                  # type, code, checksum
    body += bytes([64, 0])                         # hop limit, flags
    body += struct.pack("!H", ROUTER_LIFETIME)
    body += struct.pack("!I", 0)                   # reachable time
    body += struct.pack("!I", 0)                   # retrans timer
    # Prefix Information: type 3, length 4, /64, flags A|L, lifetimes, prefix.
    # RFC 4861 order is prefix length, then flags.
    body += bytes([3, 4, 64, 0xC0])
    body += struct.pack("!I", 86400)               # valid lifetime
    body += struct.pack("!I", PREFERRED_LIFETIME)  # preferred lifetime
    body += bytes(4)                               # reserved
    body += PREFIX
    # RDNSS: type 25, length 3, lifetime, server.
    # RFC 8106 layout: type, length, reserved(2), lifetime, addresses.
    body += bytes([25, 3]) + bytes(2) + struct.pack("!I", 3600) + RDNSS

    src = socket.inet_pton(socket.AF_INET6, router_ip)
    dst = socket.inet_pton(socket.AF_INET6, "ff02::1")
    pseudo = src + dst + struct.pack("!I", len(body)) + bytes(3) + bytes([58])
    csum = checksum(pseudo + bytes(body))
    body[2:4] = struct.pack("!H", csum)

    ip6 = bytearray(40)
    ip6[0] = 0x60                                  # version 6
    ip6[4:6] = struct.pack("!H", len(body))        # payload length
    ip6[6] = 58                                    # next header ICMPv6
    ip6[7] = 255                                   # hop limit
    ip6[8:24] = src
    ip6[24:40] = dst
    eth = bytearray(14)
    eth[0:6] = bytes.fromhex("333300000001")       # ff02::1 multicast MAC
    eth[6:12] = bytes(6)                           # filled with iface MAC below
    eth[12:14] = struct.pack("!H", ETH_P_IPV6)
    return bytes(eth), bytes(ip6), bytes(body)


def iface_mac(iface):
    # /sys may be absent inside the test namespace; ask the kernel instead.
    import array
    import fcntl
    buf = array.array("B", bytes(40))
    struct.pack_into("16s", buf, 0, iface.encode()[:15])
    fcntl.ioctl(socket.socket(socket.AF_INET, socket.SOCK_DGRAM), 0x8927, buf, True)
    return bytes(buf[18:24])


def serve_ra(sock, router_ip):
    frame = sock.recv(2048)
    if len(frame) < 14 + 40 + 1:
        return
    if struct.unpack("!H", frame[12:14])[0] != ETH_P_IPV6:
        return
    ip6 = frame[14:54]
    if ip6[6] != 58 or frame[54] != 133:           # ICMPv6 Router Solicitation
        return
    note("RA solicited; sending advertisement")
    send_ra(sock, router_ip)


def send_ra(sock, router_ip):
    eth, ip6, body = build_ra(router_ip)
    eth = bytearray(eth)
    eth[6:12] = iface_mac(IFACE)
    sock.send(eth + ip6 + body)
    note("RA sent")


def main():
    dhcp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dhcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    dhcp.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    dhcp.setsockopt(socket.SOL_SOCKET, SO_BINDTODEVICE, IFACE.encode() + b"\0")
    dhcp.bind(("0.0.0.0", 67))

    dns = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dns.bind((SERVER_IP, 53))

    router_ip = link_local(IFACE)
    pkt = socket.socket(socket.AF_PACKET, socket.SOCK_RAW,
                        socket.htons(ETH_P_IPV6))
    pkt.bind((IFACE, ETH_P_IPV6))
    pkt.setblocking(False)

    note("peer ready")
    last_ra = 0.0
    while True:
        ready, _, _ = select.select([dhcp, dns, pkt], [], [], 0.5)
        for s in ready:
            try:
                if s is dhcp:
                    serve_dhcp(dhcp)
                elif s is dns:
                    serve_dns(dns)
                else:
                    serve_ra(pkt, router_ip)
            except Exception as exc:
                # Keep serving: a transient send error must not end the peer.
                note(f"peer error: {exc!r}")
        now = time.monotonic()
        if now - last_ra >= 10:
            try:
                send_ra(pkt, router_ip)
            except Exception as exc:
                note(f"peer error: {exc!r}")
            last_ra = now


if __name__ == "__main__":
    main()
