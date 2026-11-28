#!/usr/bin/env python3
"""CNAME peer for scripts/test_dnscname.sh (socket backend,
TCP stream mode).

Serves the Phase 19 inc.4 cases, keyed by query name:
  www.example.com    one response: a DECOY A for
                     other.example.org (203.0.113.99, must
                     NOT be returned), CNAME www ->
                     web.example.net, CNAME web ->
                     srv.example.net, A srv = 203.0.113.10
  alias.example.com  CNAME only -> target.example.com;
                     the re-query for target.example.com
                     gets A 203.0.113.20 (owner via the
                     0xC00C compression pointer)
  hop.example.com    CNAME -> mid.example.com, then
                     CNAME -> final.example.com, then
                     A 203.0.113.30 (two-hop re-query chain)
  gone.example.com   NXDOMAIN (rcode 3)
  empty.example.com  rcode 0, no answers (NODATA)
  silent.example.com never answered (timeout case)
  loop.example.com   CNAME loop.example.com -> itself
Also answers ARP. Prints PEER OK once every expected
query name has been seen; PEER FAIL on timeout.
"""
import socket
import struct
import sys
import time

GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
PEER_MAC = bytes.fromhex("020000000099")
DEADLINE = time.time() + 240
EXPECT = {"www.example.com", "alias.example.com",
          "target.example.com", "hop.example.com",
          "mid.example.com", "final.example.com",
          "gone.example.com", "empty.example.com",
          "silent.example.com", "loop.example.com"}
SEEN = set()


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
    total = 20 + ulen
    ip = struct.pack(">BBHHH", 0x45, 0, total, 0x4444, 0) \
        + struct.pack(">BB", 64, 17) + b"\x00\x00" + src_ip + dst_ip
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    return dst_mac + PEER_MAC + b"\x08\x00" + ip + udp


def enc(name):
    out = b""
    for lab in name.split("."):
        out += bytes([len(lab)]) + lab.encode()
    return out + b"\x00"


def rr(owner, rtype, rdata, ttl=60):
    return enc(owner) + struct.pack(">HHIH", rtype, 1, ttl, len(rdata)) + rdata


def a_rr(owner, ip):
    return rr(owner, 1, bytes(int(x) for x in ip.split(".")))


def cname_rr(owner, target):
    return rr(owner, 5, enc(target))


def respond(src_mac, sport, qid, question, answers, rcode=0):
    flags = 0x8180 | rcode
    resp = struct.pack(">HHHHHH", qid, flags, 1, len(answers), 0, 0)
    resp += question + b"".join(answers)
    send_frame(udp_packet(src_mac, PEER_IP, GUEST_IP, 53, sport, resp))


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
    if dport != 53:
        return
    q = udp[8:]
    if len(q) < 13:
        return
    qid = struct.unpack(">H", q[:2])[0]
    labels = []
    i = 12
    while i < len(q) and q[i] != 0:
        labels.append(q[i + 1:i + 1 + q[i]].decode())
        i += 1 + q[i]
    name = ".".join(labels)
    question = q[12:i + 1 + 4]
    SEEN.add(name)
    src_mac = fr[6:12]
    if name == "www.example.com":
        respond(src_mac, sport, qid, question, [
            a_rr("other.example.org", "203.0.113.99"),
            cname_rr("www.example.com", "web.example.net"),
            cname_rr("web.example.net", "srv.example.net"),
            a_rr("srv.example.net", "203.0.113.10"),
        ])
    elif name == "alias.example.com":
        respond(src_mac, sport, qid, question, [
            cname_rr("alias.example.com", "target.example.com"),
        ])
    elif name == "target.example.com":
        ans = b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) \
            + bytes([203, 0, 113, 20])
        respond(src_mac, sport, qid, question, [ans])
    elif name == "hop.example.com":
        respond(src_mac, sport, qid, question, [
            cname_rr("hop.example.com", "mid.example.com"),
        ])
    elif name == "mid.example.com":
        respond(src_mac, sport, qid, question, [
            cname_rr("mid.example.com", "final.example.com"),
        ])
    elif name == "final.example.com":
        respond(src_mac, sport, qid, question, [
            a_rr("final.example.com", "203.0.113.30"),
        ])
    elif name == "gone.example.com":
        respond(src_mac, sport, qid, question, [], rcode=3)
    elif name == "empty.example.com":
        respond(src_mac, sport, qid, question, [])
    elif name == "silent.example.com":
        pass   # never answered: the timeout case
    elif name == "loop.example.com":
        respond(src_mac, sport, qid, question, [
            cname_rr("loop.example.com", "loop.example.com"),
        ])
    if EXPECT <= SEEN:
        print("PEER OK", flush=True)
        sys.exit(0)


while time.time() < DEADLINE:
    for fr in poll_frames():
        handle(fr)
    time.sleep(0.05)
fail(f"timed out; missing={sorted(EXPECT - SEEN)}")
