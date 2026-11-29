#!/usr/bin/env python3
"""Transaction-ID peer for scripts/test_netids.sh
(socket backend, TCP stream mode).

Phase 19 inc.6 evidence: captures the transaction
IDs the guest actually puts on the wire and
asserts the unpredictability properties:
  - at least 6 successive DNS queries (distinct
    names id1..id6.example.com, so no cache hits)
    have pairwise-distinct IDs, and no two differ
    by exactly 1 (no sequential relation);
  - two independent DHCP transactions (two shell
    `dhcp` runs) use different xids, and within
    each transaction the REQUEST carries the
    DISCOVER's xid (semantics preserved);
  - for wrongid.example.com the peer first
    answers with a WRONG id (carrying a decoy
    address 203.0.113.66), then with the correct
    id (203.0.113.1): the guest must ignore the
    wrong-ID response — the test asserts the
    decoy never appears in the serial.
Also answers ARP. Prints PEER OK when every
assertion holds; PEER FAIL on timeout/violation.
"""
import socket
import struct
import sys
import time

GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
PEER_MAC = bytes.fromhex("020000000099")
BCAST_IP = bytes([255, 255, 255, 255])
BCAST_MAC = b"\xff" * 6
LEASE = 3600
DEADLINE = time.time() + 240

DNS_IDS = []          # query IDs for id1..id6, in order
WRONGID_SEEN = []
DHCP_TXNS = []        # xid per completed transaction
CUR_XID = None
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


# ---- DHCP (the dhcp_peer.py pattern) ----

def bootp_reply(req, msg_type):
    p = bytearray(300)
    p[0] = 2
    p[1] = 1
    p[2] = 6
    p[4:8] = req[4:8]
    p[16:20] = GUEST_IP
    p[20:24] = PEER_IP
    p[28:44] = req[28:44]
    p[236:240] = b"\x63\x82\x53\x63"
    opts = struct.pack(">BBB", 53, 1, msg_type)
    opts += struct.pack(">BB", 54, 4) + PEER_IP
    opts += struct.pack(">BB", 1, 4) + bytes([255, 255, 255, 0])
    opts += struct.pack(">BB", 3, 4) + PEER_IP
    opts += struct.pack(">BB", 6, 4) + PEER_IP
    opts += struct.pack(">BBI", 51, 4, LEASE)
    opts += b"\xff"
    p[240:240 + len(opts)] = opts
    return bytes(p)


def dhcp_frame(req_bootp, msg_type):
    body = bootp_reply(req_bootp, msg_type)
    udp = struct.pack(">HHHH", 67, 68, 8 + len(body), 0) + body
    total = 20 + len(udp)
    ip = struct.pack(">BBHHHBBH", 0x45, 0, total, 7, 0, 64, 17, 0)
    ip += PEER_IP + BCAST_IP
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    return BCAST_MAC + PEER_MAC + b"\x08\x00" + ip + udp


def dhcp_msg(frame):
    if len(frame) < 14 + 20 + 8 + 240 or frame[12:14] != b"\x08\x00":
        return None, None
    pkt = frame[14:]
    ihl = (pkt[0] & 0x0F) * 4
    if pkt[9] != 17:
        return None, None
    udp = pkt[ihl:]
    sport, dport = struct.unpack(">HH", udp[:4])
    if sport != 68 or dport != 67:
        return None, None
    p = udp[8:]
    if p[236:240] != b"\x63\x82\x53\x63":
        return None, None
    o = 240
    while o + 1 < len(p):
        code = p[o]
        if code == 255:
            break
        if code == 0:
            o += 1
            continue
        ln = p[o + 1]
        if code == 53 and ln >= 1:
            return p[o + 2], p
        o += 2 + ln
    return None, None


def handle_dhcp(mt, p):
    global CUR_XID
    xid = struct.unpack(">I", p[4:8])[0]
    if mt == 1:   # DISCOVER
        CUR_XID = xid
        send_frame(dhcp_frame(p, 2))   # OFFER
    elif mt == 3:  # REQUEST
        if CUR_XID is None or xid != CUR_XID:
            VIOLATIONS.append(
                f"REQUEST xid {xid:#x} != DISCOVER xid {CUR_XID}")
        else:
            DHCP_TXNS.append(xid)
        send_frame(dhcp_frame(p, 5))   # ACK


# ---- DNS ----

def dns_respond(src_mac, sport, qid, question, ip):
    ans = b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + bytes(ip)
    resp = struct.pack(">HHHHHH", qid, 0x8180, 1, 1, 0, 0) + question + ans
    send_frame(udp_packet(src_mac, PEER_IP, GUEST_IP, 53, sport, resp))


def handle_dns(fr, pkt, ihl, tot):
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
    src_mac = fr[6:12]
    if name.startswith("id") and name.endswith(".example.com") \
            and name[2:-12].isdigit():
        DNS_IDS.append(qid)
        print(f"DNSID {name} {qid}", flush=True)
        dns_respond(src_mac, sport, qid, question, [203, 0, 113, 1])
    elif name == "wrongid.example.com":
        WRONGID_SEEN.append(qid)
        # Wrong ID first, with a decoy address.
        dns_respond(src_mac, sport, qid ^ 1, question, [203, 0, 113, 66])
        time.sleep(0.8)
        dns_respond(src_mac, sport, qid, question, [203, 0, 113, 1])


def check_done():
    if len(DNS_IDS) < 6 or len(DHCP_TXNS) < 2 or not WRONGID_SEEN:
        return
    if VIOLATIONS:
        fail(f"transaction semantics violated: {VIOLATIONS}")
    ids = DNS_IDS[:6]
    if len(set(ids)) != 6:
        fail(f"DNS IDs not pairwise distinct: {ids}")
    for a in range(6):
        for b in range(a + 1, 6):
            if abs(ids[a] - ids[b]) == 1:
                fail(f"DNS IDs sequentially related: {ids}")
    if DHCP_TXNS[0] == DHCP_TXNS[1]:
        fail(f"DHCP xids identical across transactions: {DHCP_TXNS}")
    print(f"PEER OK dns_ids={ids} dhcp_xids={DHCP_TXNS}", flush=True)
    sys.exit(0)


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
    mt, p = dhcp_msg(fr)
    if mt is not None:
        handle_dhcp(mt, p)
        return
    pkt = fr[14:]
    ihl = (pkt[0] & 0x0F) * 4
    tot = struct.unpack(">H", pkt[2:4])[0]
    if pkt[9] != 17 or pkt[16:20] != PEER_IP:
        return
    handle_dns(fr, pkt, ihl, tot)


while time.time() < DEADLINE:
    for fr in poll_frames():
        handle(fr)
        check_done()
    time.sleep(0.05)
fail(f"timed out; dns_ids={DNS_IDS} dhcp_txns={DHCP_TXNS} "
     f"wrongid={WRONGID_SEEN} violations={VIOLATIONS}")
