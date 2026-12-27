#!/usr/bin/env python3
"""Sends one A query to HOST:PORT and reports the response.

Usage: dns_query.py HOST PORT NAME
Prints "rcode=N id=ok|bad qr=yes|no" and exits 0 when a matching response
arrives within the timeout, 1 otherwise.
"""
import random
import socket
import struct
import sys


def build_query(name, qid):
    header = struct.pack("!HHHHHH", qid, 0x0100, 1, 0, 0, 0)
    labels = b"".join(bytes([len(p)]) + p.encode() for p in name.split("."))
    return header + labels + b"\0" + struct.pack("!HH", 1, 1)


def main():
    host, port, name = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    qid = random.randint(1, 0xFFFE)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(5)
    sock.sendto(build_query(name, qid), (host, port))
    try:
        resp, _ = sock.recvfrom(4096)
    except socket.timeout:
        print("timeout")
        return 1
    rid, flags = struct.unpack("!HH", resp[:4])
    print(f"rcode={flags & 0xF} id={'ok' if rid == qid else 'bad'} "
          f"qr={'yes' if flags & 0x8000 else 'no'}")
    return 0 if rid == qid and flags & 0x8000 else 1


if __name__ == "__main__":
    sys.exit(main())
