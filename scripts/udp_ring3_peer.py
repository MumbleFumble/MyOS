#!/usr/bin/env python3
"""Ring-3 UDP peer for scripts/test_udpring3.sh (socket
backend, TCP stream mode).

Plays the network for user/udptest.c at 192.168.77.1:9999:
answers ARP, validates the guest's datagrams, and replies
according to the trigger payload:
  "udp-hello-19" -> "udp-reply-19"
  "flood"        -> "f0".."f7" back to back (overflow)
  "next"         -> "after"
  "big"          -> 200 bytes of 'A'+(i%26) (truncation)
Replies carry a real UDP checksum (the guest verifies it)
and go to the datagram's source ip/port. Prints PEER OK
once every trigger has been served; PEER FAIL otherwise.
"""
import socket
import struct
import sys
import time

GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
GUEST_MAC = bytes.fromhex("525400123456")
PEER_MAC = bytes.fromhex("020000000099")
DEADLINE = time.time() + 150
SERVED = set()


def cksum(data):
    if len(data) % 2:
        data += b"\x00"
    s = sum(struct.unpack(">%dH" % (len(data) // 2), data))
    s = (s >> 16) + (s & 0xFFFF)
    s += s >> 16
    return (~s) & 0xFFFF


def fail(msg):
    print(f"PEER FAIL: {msg}", flush=True)
    sys.exit(1)


srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", 10000))
srv.listen(1)
conn, _ = srv.accept()
conn.settimeout(5)
buf = b""


def poll_frames():
    global buf
    try:
        data = conn.recv(65536)
        if data:
            buf += data
    except (socket.timeout, TimeoutError):
        pass
    frames = []
    while len(buf) >= 4:
        (ln,) = struct.unpack(">I", buf[:4])
        if len(buf) < 4 + ln:
            break
        frames.append(buf[4:4 + ln])
        buf = buf[4 + ln:]
    return frames


def send_frame(fr):
    conn.sendall(struct.pack(">I", len(fr)) + fr)


def udp_packet(dst_mac, src_ip, dst_ip, sport, dport, payload):
    ulen = 8 + len(payload)
    udp = struct.pack(">HHHH", sport, dport, ulen, 0) + payload
    pseudo = src_ip + dst_ip + struct.pack(">BBH", 0, 17, ulen)
    uc = cksum(pseudo + udp)
    if uc == 0:
        uc = 0xFFFF
    udp = struct.pack(">HHHH", sport, dport, ulen, uc) + payload
    total = 20 + ulen
    ip = struct.pack(">BBHHH", 0x45, 0, total, 0x4444, 0) \
        + struct.pack(">BB", 64, 17) + b"\x00\x00" + src_ip + dst_ip
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    return dst_mac + PEER_MAC + b"\x08\x00" + ip + udp


def reply(src_mac, src_ip, src_port, payload):
    send_frame(udp_packet(src_mac, PEER_IP, src_ip, 9999, src_port, payload))


def handle(fr):
    if len(fr) < 14:
        return
    etype = fr[12:14]
    if etype == b"\x08\x06" and len(fr) >= 42:
        arp = fr[14:42]
        if arp[6:8] == b"\x00\x01" and arp[24:28] == PEER_IP:
            rep = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2) \
                + PEER_MAC + PEER_IP + arp[8:14] + arp[14:18]
            send_frame((arp[8:14] + PEER_MAC + b"\x08\x06" + rep).ljust(60, b"\x00"))
        return
    if etype != b"\x08\x00" or len(fr) < 14 + 20 + 8:
        return
    pkt = fr[14:]
    ihl = (pkt[0] & 0x0F) * 4
    tot = struct.unpack(">H", pkt[2:4])[0]
    if pkt[9] != 17 or pkt[16:20] != PEER_IP:
        return
    udp = pkt[ihl:tot]
    sport, dport = struct.unpack(">HH", udp[:4])
    if dport != 9999:
        return
    payload = udp[8:]
    src_mac = fr[6:12]
    src_ip = pkt[12:16]
    if payload == b"udp-hello-19":
        reply(src_mac, src_ip, sport, b"udp-reply-19")
        SERVED.add("hello")
    elif payload == b"flood":
        for k in range(8):
            reply(src_mac, src_ip, sport, b"f%d" % k)
        SERVED.add("flood")
    elif payload == b"next":
        reply(src_mac, src_ip, sport, b"after")
        SERVED.add("next")
    elif payload == b"big":
        reply(src_mac, src_ip, sport,
              bytes(ord('A') + (i % 26) for i in range(200)))
        SERVED.add("big")
    else:
        fail(f"unexpected payload {payload!r}")
    if SERVED == {"hello", "flood", "next", "big"} and "done" not in SERVED:
        SERVED.add("done")
        print("PEER OK", flush=True)
        # Keep serving: the harness exercises the shell's
        # udpecho builtin against the hello trigger next.


while time.time() < DEADLINE:
    for fr in poll_frames():
        handle(fr)
    time.sleep(0.05)
fail(f"timed out; served={sorted(SERVED)}")
