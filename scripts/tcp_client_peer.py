#!/usr/bin/env python3
"""TCP client peer for test_tcpclient.sh (Phase 20 inc.8).

Server side of the framed socket backend for three
guest ports:
  9999  HTTP: read the request, record it, answer a
        fixed response and close (FIN).
  10001 HOLD: complete handshakes and hold the
        connections open (table-full proof).
  10002 IDLE: complete the handshake, then never
        ACK the guest's data segment; count its
        (re)transmissions.
Modes (argv[3]): "main" finishes when the HTTP
exchange is done and four HOLD flows exist;
"idle" finishes when the data segment has been
seen at least 3 times. RESULT file argv[1], log
argv[2]."""
import socket
import struct
import sys
import time

RESULT = sys.argv[1]
LOGF = sys.argv[2]
MODE = sys.argv[3] if len(sys.argv) > 3 else "main"
DEADLINE = time.time() + 150
T0 = time.time()

GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
GUEST_MAC = bytes([0x52, 0x54, 0x00, 0x12, 0x34, 0x56])
PEER_MAC = bytes([0x02, 0x00, 0x00, 0x00, 0x00, 0x99])
HTTP_PORT, HOLD_PORT, IDLE_PORT = 9999, 10001, 10002
RESPONSE = b"HTTP/1.0 200 OK\r\nContent-Length: 5\r\n\r\nhello"
IDLE_PAYLOAD = b"idle-data-0123456789"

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
        self.gport = gport        # guest ephemeral port
        self.kind = kind          # 'http' | 'hold' | 'idle'
        self.iss = 4000 + gport
        self.seq = self.iss + 1   # after the SYN-ACK
        self.rcv_nxt = giss + 1
        self.req = b""
        self.answered = False
        self.fin_acked = False
        self.idle_hits = 0


flows = {}
http_req = None


def handle(fr):
    global http_req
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
    kind = {HTTP_PORT: "http", HOLD_PORT: "hold", IDLE_PORT: "idle"}.get(dport)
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
    if payload and seq == fl.rcv_nxt:
        if kind == "idle":
            if payload == IDLE_PAYLOAD:
                fl.idle_hits += 1
                log.append(f"{time.time() - T0:7.3f} idle data hit {fl.idle_hits}")
            return  # never ACKed, on purpose
        fl.rcv_nxt += len(payload)
        if kind == "http":
            fl.req += payload
            send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_ACK)
            if b"\r\n\r\n" in fl.req and not fl.answered:
                fl.answered = True
                http_req = fl.req
                log.append(f"{time.time() - T0:7.3f} http request {fl.req!r}")
                send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_PSH | F_ACK, RESPONSE)
                fl.seq += len(RESPONSE)
                send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_FIN | F_ACK)
                fl.seq += 1
    if flags & F_FIN and seq + len(payload) == fl.rcv_nxt - 1 and fl.fin_acked:
        send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_ACK)  # re-ACK a retransmitted FIN
    if flags & F_FIN and seq + len(payload) == fl.rcv_nxt:
        fl.rcv_nxt += 1
        fl.fin_acked = True
        send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_ACK)
        if kind == "hold":
            # Cooperative close: FIN back so the guest's
            # FIN_WAIT completes and its slot frees (an
            # unclosed hold connection is never FINed).
            send_tcp(sport, dport, fl.seq, fl.rcv_nxt, F_FIN | F_ACK)
            fl.seq += 1


while time.time() < DEADLINE:
    for fr in poll_frames():
        handle(fr)
    holds = sum(1 for f in flows.values() if f.kind == "hold")
    http_done = http_req is not None and any(
        f.kind == "http" and f.fin_acked for f in flows.values())
    idle_hits = max([f.idle_hits for f in flows.values() if f.kind == "idle"]
                    or [0])
    # holds >= 5: the fifth hold flow is the guest's
    # fill-after-close retry, which can only connect
    # after the first hold's FIN exchange completed
    # against this still-living peer.
    if MODE == "main" and http_done and holds >= 5:
        finish(f"PEER OK http=1 hold={holds} req={http_req!r}")
    if MODE == "idle" and idle_hits >= 3:
        finish(f"IDLE OK retransmits={idle_hits}")
    time.sleep(0.02)
fail(f"timeout mode={MODE} http_req={http_req!r} flows={len(flows)}")
