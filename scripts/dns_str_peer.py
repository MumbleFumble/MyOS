#!/usr/bin/env python3
"""String-record peer for scripts/test_dnsstr.sh
(socket backend, TCP stream mode).

Serves the Phase 19 inc.5 cases, keyed by
(query name, qtype):
  text.example.com TXT   two character-strings
                         "Hello, " + "world!" (must
                         concatenate byte-exact)
  mail.example.com MX    10 mail.example.org
  alias2.example.com CNAME -> real.example.com
  txtalias.example.com TXT  CNAME only ->
                         text.example.com (the
                         re-query returns the TXT)
  multi.example.com TXT  a DECOY TXT owned by
                         other.example.org first,
                         then the real TXT owned by
                         multi.example.com
  cap.example.com TXT    "a-longer-probe-string"
                         (dnsqtest.elf's cap cases)
  gone.example.com       NXDOMAIN, any qtype
  nodata.example.com     an A record only, any
                         qtype (NODATA for strings)
  silent.example.com     never answered
Any query with a qtype outside {5, 15, 16}, or for
quad.example.com (dnsqtest's refused-qtype name),
is a VIOLATION: the syscall must refuse those
before sending. Also answers ARP. Prints PEER OK
once every expected query has been seen with no
violations; PEER FAIL on timeout or violation.
"""
import socket
import struct
import sys
import time

GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
PEER_MAC = bytes.fromhex("020000000099")
DEADLINE = time.time() + 240
EXPECT = {("text.example.com", 16), ("mail.example.com", 15),
          ("alias2.example.com", 5), ("txtalias.example.com", 16),
          ("multi.example.com", 16), ("cap.example.com", 16),
          ("gone.example.com", 16), ("nodata.example.com", 16),
          ("silent.example.com", 16),
          ("done.example.com", 16)}
SEEN = set()
VIOLATIONS = []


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


def txt_rr(owner, strings):
    rdata = b"".join(bytes([len(s)]) + s.encode() for s in strings)
    return rr(owner, 16, rdata)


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
    qtype = struct.unpack(">H", q[i + 1:i + 3])[0]
    question = q[12:i + 1 + 4]
    src_mac = fr[6:12]

    def respond(answers, rcode=0):
        flags = 0x8180 | rcode
        resp = struct.pack(">HHHHHH", qid, flags, 1, len(answers), 0, 0)
        resp += question + b"".join(answers)
        send_frame(udp_packet(src_mac, PEER_IP, GUEST_IP, 53, sport, resp))

    if qtype not in (5, 15, 16) or name == "quad.example.com":
        VIOLATIONS.append(f"{name}/{qtype}")
        return
    print(f"QUERY {name}/{qtype} id={qid}", flush=True)
    SEEN.add((name, qtype))
    if name == "text.example.com" and qtype == 16:
        respond([txt_rr("text.example.com", ["Hello, ", "world!"])])
    elif name == "mail.example.com" and qtype == 15:
        respond([rr("mail.example.com", 15,
                    struct.pack(">H", 10) + enc("mail.example.org"))])
    elif name == "alias2.example.com" and qtype == 5:
        respond([rr("alias2.example.com", 5, enc("real.example.com"))])
    elif name == "txtalias.example.com" and qtype == 16:
        respond([rr("txtalias.example.com", 5, enc("text.example.com"))])
    elif name == "multi.example.com" and qtype == 16:
        respond([txt_rr("other.example.org", ["DECOY-TEXT"]),
                 txt_rr("multi.example.com", ["real-text"])])
    elif name == "cap.example.com" and qtype == 16:
        respond([txt_rr("cap.example.com", ["a-longer-probe-string"])])
    elif name == "gone.example.com":
        respond([], rcode=3)
    elif name == "nodata.example.com":
        respond([rr("nodata.example.com", 1, bytes([203, 0, 113, 50]))])
    elif name == "silent.example.com":
        pass
    elif name == "done.example.com" and qtype == 16:
        respond([txt_rr("done.example.com", ["done"])])
    if EXPECT <= SEEN:
        if VIOLATIONS:
            fail(f"refused queries were sent anyway: {VIOLATIONS}")
        print("PEER OK", flush=True)
        sys.exit(0)


while time.time() < DEADLINE:
    for fr in poll_frames():
        handle(fr)
    time.sleep(0.05)
fail(f"timed out; missing={sorted(EXPECT - SEEN)} violations={VIOLATIONS}")
