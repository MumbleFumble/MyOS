#!/usr/bin/env python3
"""Shell-bounds peer for scripts/test_shellbounds.sh.

Phase 19 inc.8 evidence. Server-role peer on the
socket backend:
  - ports 8080 and 50001: TCP echo servers;
  - port 80: HTTP server that records the exact
    request bytes and answers with fixed bodies;
  - a prober that sends a SYN to the GUEST's port
    8080 every 3 s: the guest must never answer
    with a SYN-ACK (nothing in the test may listen
    on 8080 — under the old unbounded parse,
    `tcplisten 4294975376` would have wrapped to
    8080 and listened).

Assertions (any violation = PEER FAIL):
  - no inbound connection to peer port 8080 ever
    (the wrapped tcpecho must not connect);
  - no SYN-ACK from guest port 8080 ever
    (the wrapped tcplisten must not listen);
  - the 5-digit port 50001 echo round-trips;
  - the /index.html request arrives byte-exact
    ("GET /index.html HTTP/1.0\\r\\nHost:
    192.168.77.1\\r\\n\\r\\n");
  - the long-path request (208 bytes, the
    longest the shell's 191-char arg cap can
    express for this host) arrives byte-exact,
    untruncated.
Writes "PEER OK ..." / "PEER FAIL: ..." to
argv[1].
"""
import socket
import struct
import sys
import time

RESULT = sys.argv[1] if len(sys.argv) > 1 else "/tmp/shellbounds_peer_result.txt"
GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
GUEST_MAC = bytes.fromhex("525400123456")
PEER_MAC = bytes.fromhex("020000000099")

START = time.time()
DEADLINE = START + 280
F_FIN, F_SYN, F_RST, F_PSH, F_ACK = 0x01, 0x02, 0x04, 0x08, 0x10

LONG_PATH = "/" + "a" * 170
EXPECT_REQ1 = b"GET /index.html HTTP/1.0\r\nHost: 192.168.77.1\r\n\r\n"
EXPECT_REQ2 = ("GET " + LONG_PATH + " HTTP/1.0\r\nHost: "
               "192.168.77.1\r\n\r\n").encode()
RESP1 = b"HTTP/1.0 200 OK\r\nContent-Length: 7\r\n\r\npeaches"
RESP2 = b"HTTP/1.0 200 OK\r\nContent-Length: 10\r\n\r\nlongpathok"

state = {
    "saw_conn_8080": False,
    "saw_synack_8080": False,
    "echo_50001": False,
    "req1_ok": False,
    "req2_ok": False,
}


def done(msg):
    with open(RESULT, "w") as f:
        f.write(msg + "\n")
    sys.exit(0 if msg.startswith("PEER OK") else 1)


def fail(msg):
    done(f"PEER FAIL: {msg}")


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
        time.sleep(1)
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


def send_tcp(sport, dport, seq, ack, flags, data=b""):
    seg = struct.pack(">HHII", sport, dport, seq, ack) \
        + struct.pack(">BBHHH", 5 << 4, flags, 2048, 0, 0) + data
    pseudo = PEER_IP + GUEST_IP + struct.pack(">BBH", 0, 6, len(seg))
    seg = seg[:16] + struct.pack(">H", cksum(pseudo + seg)) + seg[18:]
    total = 20 + len(seg)
    ip = struct.pack(">BBHHH", 0x45, 0, total, 0x5555, 0) \
        + struct.pack(">BB", 64, 6) + b"\x00\x00" + PEER_IP + GUEST_IP
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    send_frame((GUEST_MAC + PEER_MAC + b"\x08\x00" + ip + seg).ljust(60, b"\x00"))


def parse(fr):
    """(sport, dport, seq, ack, flags, payload) for a guest segment."""
    if len(fr) < 14:
        return None
    if fr[12:14] == b"\x08\x06" and len(fr) >= 42:
        arp = fr[14:42]
        if arp[6:8] == b"\x00\x01" and arp[24:28] == PEER_IP:
            reply = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2) \
                + PEER_MAC + PEER_IP + arp[8:14] + arp[14:18]
            send_frame((arp[8:14] + PEER_MAC + b"\x08\x06" + reply).ljust(60, b"\x00"))
        return None
    if fr[12:14] != b"\x08\x00" or len(fr) < 14 + 20 + 20:
        return None
    pkt = fr[14:]
    ihl = (pkt[0] & 0x0F) * 4
    tot = struct.unpack(">H", pkt[2:4])[0]
    if pkt[9] != 6 or pkt[16:20] != PEER_IP:
        return None
    seg = pkt[ihl:tot]
    sport, dport, seq, ack = struct.unpack(">HHII", seg[:12])
    doff = (seg[12] >> 4) * 4
    return sport, dport, seq, ack, seg[13], seg[doff:]


class SrvConn:
    """One guest-initiated connection to a peer port."""
    ISS = 9000

    def __init__(self, gport, pport, giss):
        self.gport = gport      # guest ephemeral port
        self.pport = pport      # our port (8080/50001/80)
        self.giss = giss
        self.seq = self.ISS + 1
        self.acked = 0
        self.data = b""
        self.responded = False

    def ack_upto(self):
        return self.giss + 1 + self.acked

    def send(self, flags, data=b""):
        send_tcp(self.pport, self.gport, self.seq,
                 self.ack_upto(), flags, data)
        self.seq += len(data) + (1 if flags & (F_SYN | F_FIN) else 0)


conns = {}
probe_seq = 4242
last_probe = 0.0

while time.time() < DEADLINE:
    for fr in poll_frames():
        r = parse(fr)
        if not r:
            continue
        sport, dport, seq, ack, flags, data = r

        # Segments FROM the guest's port 8080: only the
        # prober talks there. A SYN-ACK means the guest
        # is listening on 8080 — the wrapped tcplisten.
        if sport == 8080:
            if (flags & (F_SYN | F_ACK)) == (F_SYN | F_ACK):
                state["saw_synack_8080"] = True
            continue

        # Guest-initiated connections to our ports.
        if flags & F_SYN and not (flags & F_ACK):
            if dport == 8080:
                state["saw_conn_8080"] = True
            c = SrvConn(sport, dport, seq)
            conns[sport] = c
            c.send(F_SYN | F_ACK)
            continue
        c = conns.get(sport)
        if c is None:
            continue
        if data:
            c.acked += len(data)
            c.data += data
            if c.pport in (8080, 50001):
                c.send(F_PSH | F_ACK, data)   # echo
                if c.pport == 50001 and data == b"hello-high":
                    state["echo_50001"] = True
            elif c.pport == 80 and c.data.endswith(b"\r\n\r\n") \
                    and not c.responded:
                c.responded = True
                if c.data == EXPECT_REQ1:
                    state["req1_ok"] = True
                    c.send(F_PSH | F_ACK, RESP1)
                    c.send(F_FIN | F_ACK)
                elif c.data == EXPECT_REQ2:
                    state["req2_ok"] = True
                    c.send(F_PSH | F_ACK, RESP2)
                    c.send(F_FIN | F_ACK)
                else:
                    fail(f"port-80 request not byte-exact: {c.data!r}")
        if flags & F_FIN:
            c.acked += 1
            c.send(F_ACK)

    now = time.time()
    if now - last_probe > 3:
        last_probe = now
        send_tcp(40099, 8080, probe_seq, 0, F_SYN)

    if state["saw_synack_8080"]:
        fail("guest answered a probe SYN on 8080 with a SYN-ACK "
             "(a wrapped tcplisten listened)")
    if state["saw_conn_8080"]:
        fail("guest connected to peer port 8080 "
             "(a wrapped tcpecho connected)")
    if state["echo_50001"] and state["req1_ok"] and state["req2_ok"]:
        done("PEER OK echo50001=1 req1_bytes=48 req2_bytes=208 "
             "probe_synacks=0 conn8080=0")

    time.sleep(0.05)

fail(f"timed out: {state}")
