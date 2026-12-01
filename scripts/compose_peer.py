#!/usr/bin/env python3
"""Composition peer for test_compose.sh (Phase 20 inc.10).

Server side of the framed socket backend for three
guest-initiated flows:
  10031 HTTP: read the request, answer a fixed body
        with known wc counts, FIN.
  10032 SINK: read exactly len(REQ) bytes (the seeded
        req.txt), verify byte-exact, FIN so the guest's
        nc can finish.
  10033 DUP2: after the handshake, send PAYLOAD, read
        the echo back (the guest's dup2cat returns it
        through its dup2'd fd 1), verify byte-exact, FIN.
Finishes when all three flows completed and the
guest's FINs were ACKed. RESULT file argv[1], log
argv[2]."""
import socket
import struct
import sys
import time

RESULT = sys.argv[1]
LOGF = sys.argv[2]
DEADLINE = time.time() + 150
T0 = time.time()

GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
GUEST_MAC = bytes([0x52, 0x54, 0x00, 0x12, 0x34, 0x56])
PEER_MAC = bytes([0x02, 0x00, 0x00, 0x00, 0x00, 0x99])
HTTP_PORT, SINK_PORT, DUP2_PORT = 10031, 10032, 10033
BODY = b"the quick brown fox\njumps over the lazy dog\n"
RESPONSE = b"HTTP/1.0 200 OK\r\nContent-Length: 44\r\n\r\n" + BODY
REQ = b"alpha beta gamma\n"
PAYLOAD = b"dup2 carries this line\n"

F_FIN, F_SYN, F_RST, F_PSH, F_ACK = 0x01, 0x02, 0x04, 0x08, 0x10
log = []


def finish(msg):
    with open(RESULT, "w") as fh:
        fh.write(msg + "\n")
    with open(LOGF, "w") as fh:
        fh.write("\n".join(log) + f"\n{msg}\n")
    sys.exit(0)


def fail(msg):
    finish(f"PEER FAIL: {msg}")


def cksum(data):
    if len(data) % 2:
        data += b"\x00"
    total = sum(struct.unpack(">%dH" % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


s = None
while time.time() < DEADLINE:
    try:
        s = socket.create_connection(("127.0.0.1", 10000), timeout=5)
        break
    except OSError:
        time.sleep(0.5)
if s is None:
    fail("could not connect to QEMU socket")
s.settimeout(0.3)
rxbuf = b""


def poll_frames():
    global rxbuf
    frames = []
    try:
        while True:
            chunk = s.recv(65536)
            if not chunk:
                break
            rxbuf += chunk
            while len(rxbuf) >= 4:
                n = struct.unpack(">I", rxbuf[:4])[0]
                if len(rxbuf) < 4 + n:
                    break
                frames.append(rxbuf[4:4 + n])
                rxbuf = rxbuf[4 + n:]
            if len(chunk) < 65536:
                break
    except (socket.timeout, BlockingIOError):
        pass
    return frames


def send_frame(fr):
    s.sendall(struct.pack(">I", len(fr)) + fr)


def send_tcp(dport_guest, sport, seq, ack, flags, data=b""):
    seg = struct.pack(">HHII", sport, dport_guest, seq, ack) \
        + struct.pack(">BBHHH", 5 << 4, flags, 2048, 0, 0) + data
    pseudo = PEER_IP + GUEST_IP + struct.pack(">BBH", 0, 6, len(seg))
    seg = seg[:16] + struct.pack(">H", cksum(pseudo + seg)) + seg[18:]
    total = 20 + len(seg)
    ip = struct.pack(">BBHHH", 0x45, 0, total, 0x5555, 0) \
        + struct.pack(">BB", 64, 6) + b"\x00\x00" + PEER_IP + GUEST_IP
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    send_frame((GUEST_MAC + PEER_MAC + b"\x08\x00" + ip + seg).ljust(60, b"\x00"))


class Flow:
    def __init__(self, gport, kind, giss):
        self.gport = gport
        self.kind = kind          # 'http' | 'sink' | 'dup2'
        self.iss = 4000 + gport
        self.seq = self.iss + 1
        self.rcv_nxt = giss + 1
        self.buf = b""
        self.answered = False
        self.sent = False
        self.fin_acked = False


flows = {}
http_req = None
sink_ok = False
dup2_ok = False


def handle(fr):
    global http_req, sink_ok, dup2_ok
    if len(fr) >= 42 and fr[12:14] == b"\x08\x06":
        arp = fr[14:42]
        if arp[6:8] == b"\x00\x01" and arp[24:28] == PEER_IP:
            rep = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2) \
                + PEER_MAC + PEER_IP + arp[8:14] + arp[14:18]
            send_frame((arp[8:14] + PEER_MAC + b"\x08\x06" + rep).ljust(60, b"\x00"))
        return
    if len(fr) < 54 or fr[12:14] != b"\x08\x00":
        return
    pkt = fr[14:]
    ihl = (pkt[0] & 0x0F) * 4
    tot = struct.unpack(">H", pkt[2:4])[0]
    if pkt[9] != 6 or pkt[16:20] != PEER_IP:
        return
    seg = pkt[ihl:tot]
    sport, dport, seq, ack = struct.unpack(">HHII", seg[:12])
    doff = (seg[12] >> 4) * 4
    flags = seg[13]
    payload = seg[doff:]
    kind = {HTTP_PORT: "http", SINK_PORT: "sink",
            DUP2_PORT: "dup2"}.get(dport)
    if kind is None:
        return
    fl = flows.get(sport)
    if flags & F_SYN and not flags & F_ACK:
        if fl is None:
            fl = Flow(sport, kind, seq)
            flows[sport] = fl
            log.append(f"{time.time() - T0:7.3f} syn {kind} from {sport}")
        send_tcp(sport, dport, fl.iss, fl.rcv_nxt, F_SYN | F_ACK)
        return
    if fl is None:
        return
    if kind == "dup2" and not fl.sent and (flags & F_ACK) \
            and seq == fl.rcv_nxt and not payload:
        # Handshake complete: send the payload once.
        fl.sent = True
        send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_PSH | F_ACK, PAYLOAD)
        fl.seq += len(PAYLOAD)
        log.append(f"{time.time() - T0:7.3f} dup2 payload sent")
        return
    if payload and seq == fl.rcv_nxt:
        fl.rcv_nxt += len(payload)
        fl.buf += payload
        send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_ACK)
        if kind == "http" and b"\r\n\r\n" in fl.buf \
                and not fl.answered:
            fl.answered = True
            http_req = fl.buf
            log.append(f"{time.time() - T0:7.3f} http request {fl.buf!r}")
            send_tcp(sport, dport, fl.seq, fl.rcv_nxt,
                     F_PSH | F_ACK, RESPONSE)
            fl.seq += len(RESPONSE)
            send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_FIN | F_ACK)
            fl.seq += 1
        elif kind == "sink" and len(fl.buf) >= len(REQ) \
                and not fl.answered:
            fl.answered = True
            if fl.buf[:len(REQ)] == REQ:
                sink_ok = True
                log.append(f"{time.time() - T0:7.3f} sink byte-exact")
            else:
                log.append(f"{time.time() - T0:7.3f} sink MISMATCH {fl.buf!r}")
            send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_FIN | F_ACK)
            fl.seq += 1
        elif kind == "dup2" and fl.buf == PAYLOAD and not fl.answered:
            fl.answered = True
            dup2_ok = True
            log.append(f"{time.time() - T0:7.3f} dup2 echo byte-exact")
            send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_FIN | F_ACK)
            fl.seq += 1
    if flags & F_FIN and seq + len(payload) == fl.rcv_nxt - 1 \
            and fl.fin_acked:
        send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_ACK)
    if flags & F_FIN and seq + len(payload) == fl.rcv_nxt:
        fl.rcv_nxt += 1
        fl.fin_acked = True
        send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_ACK)


while time.time() < DEADLINE:
    for fr in poll_frames():
        handle(fr)
    done = {k: any(f.kind == k and f.fin_acked for f in flows.values())
            for k in ("http", "sink", "dup2")}
    if done["http"] and done["sink"] and done["dup2"] \
            and sink_ok and dup2_ok and http_req is not None:
        nh = sum(1 for f in flows.values() if f.kind == "http")
        ns = sum(1 for f in flows.values() if f.kind == "sink")
        nd = sum(1 for f in flows.values() if f.kind == "dup2")
        finish(f"PEER OK http={nh} sink={ns} dup2={nd} req={http_req!r}")
    time.sleep(0.02)
fail(f"timeout http_req={http_req!r} sink_ok={sink_ok} "
     f"dup2_ok={dup2_ok} flows={len(flows)}")
