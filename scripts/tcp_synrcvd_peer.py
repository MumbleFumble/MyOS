#!/usr/bin/env python3
"""SYN_RCVD-expiry peer for scripts/test_synrcvd.sh.

Phase 19 inc.7 evidence, against the guest's
tcpechosrv on port 8080 (4-slot table: 1 LISTEN +
3 connection slots):

  E  (40001) a legitimate connection, established
     first and held open; its echo data path is
     exercised before, during and after the flood
     (it must be unaffected).
  H1 (40002), H2 (40003) half-open floods: SYN,
     never ACK. Together with E they fill the
     table. Each must receive EXACTLY 1 + 5
     SYN-ACKs (original + TCP_SYNACK_RETRIES
     timer retransmits) and then silence: the
     slot frees itself at the next elapsed RTO
     (~63 s after the SYN under RTO_INIT 100
     doubling: 100+200+400+800+1600+3200 ticks).
  L  (40004) a legitimate client whose SYN during
     the full-table phase gets NO SYN-ACK
     (dropped), and whose re-SYN after the
     half-opens expire completes a full handshake
     and a data echo (via the test's second
     tcpechosrv run).

Writes "PEER OK ..." / "PEER FAIL: ..." to the
result file named by argv[1].
"""
import socket
import struct
import sys
import time

RESULT = sys.argv[1] if len(sys.argv) > 1 else "/tmp/tcp_synrcvd_peer_result.txt"
GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
GUEST_MAC = bytes.fromhex("525400123456")
PEER_MAC = bytes.fromhex("020000000099")
DPORT = 8080

E_PORT, E_ISS = 40001, 1000
H1_PORT, H1_ISS = 40002, 2000
H2_PORT, H2_ISS = 40003, 3000
L_PORT, L_ISS = 40004, 4000

START = time.time()
DEADLINE = START + 280
F_FIN, F_SYN, F_RST, F_PSH, F_ACK = 0x01, 0x02, 0x04, 0x08, 0x10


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


def send_tcp(sport, seq, ack, flags, data=b""):
    seg = struct.pack(">HHII", sport, DPORT, seq, ack) \
        + struct.pack(">BBHHH", 5 << 4, flags, 2048, 0, 0) + data
    pseudo = PEER_IP + GUEST_IP + struct.pack(">BBH", 0, 6, len(seg))
    seg = seg[:16] + struct.pack(">H", cksum(pseudo + seg)) + seg[18:]
    total = 20 + len(seg)
    ip = struct.pack(">BBHHH", 0x45, 0, total, 0x5555, 0) \
        + struct.pack(">BB", 64, 6) + b"\x00\x00" + PEER_IP + GUEST_IP
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    send_frame((GUEST_MAC + PEER_MAC + b"\x08\x00" + ip + seg).ljust(60, b"\x00"))


def parse(fr):
    """(our_port, seq, ack, flags, payload) for a guest segment."""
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
    if sport != DPORT:
        return None
    doff = (seg[12] >> 4) * 4
    return dport, seq, ack, seg[13], seg[doff:]


class Conn:
    def __init__(self, port, iss):
        self.port = port
        self.iss = iss
        self.seq = iss          # next seq to send
        self.giss = None        # guest ISS, from the SYN-ACK
        self.acked = 0          # guest bytes acked so far
        self.synacks = 0
        self.established = False
        self.echoed = set()     # payloads echoed back to us
        self.fin_sent = False
        self.fin_acked = False

    def ack_upto(self):
        return self.giss + 1 + self.acked

    def send_ack(self):
        send_tcp(self.port, self.seq, self.ack_upto(), F_ACK)

    def send_data(self, data):
        send_tcp(self.port, self.seq, self.ack_upto(),
                 F_PSH | F_ACK, data)
        self.seq += len(data)

    def send_fin(self):
        send_tcp(self.port, self.seq, self.ack_upto(), F_FIN | F_ACK)
        self.seq += 1
        self.fin_sent = True


E = Conn(E_PORT, E_ISS)
H1 = Conn(H1_PORT, H1_ISS)
H2 = Conn(H2_PORT, H2_ISS)
L = Conn(L_PORT, L_ISS)
CONNS = {c.port: c for c in (E, H1, H2, L)}

phase = "e_syn"
t_phase = time.time()
t_h = None
echo_rounds = [8, 23, 38, 53]   # seconds after t_h
echo_idx = 0
l2_sent_at = None
l2_echoed = False


def on_seg(port, seq, ack, flags, data):
    c = CONNS.get(port)
    if c is None:
        return
    if (flags & (F_SYN | F_ACK)) == (F_SYN | F_ACK):
        c.synacks += 1
        if c in (H1, H2) and c.synacks > 6:
            fail(f"{port}: SYN-ACK count {c.synacks} exceeds 1 + 5 "
                 f"(the cap is not working)")
        if c is L and phase == "full":
            fail("L got a SYN-ACK while the table was full "
                 "(slot geometry or the flood fill is wrong)")
        if c.giss is None:
            c.giss = seq
            c.seq = c.iss + 1
            if c in (E, L):
                c.send_ack()
                c.established = True
        return
    if c.giss is None:
        return
    if data:
        c.acked += len(data)
        c.echoed.add(bytes(data))
        c.send_ack()
    if flags & F_FIN:
        c.acked += 1
        c.send_ack()
        c.fin_acked = True


while time.time() < DEADLINE:
    for fr in poll_frames():
        r = parse(fr)
        if r:
            on_seg(*r)
    now = time.time()

    if phase == "e_syn":
        if E.established:
            E.send_data(b"echo-one")
            phase = "flood"
        elif now - t_phase > 2:
            send_tcp(E_PORT, E_ISS, 0, F_SYN)
            t_phase = now

    elif phase == "flood":
        if b"echo-one" in E.echoed:
            send_tcp(H1_PORT, H1_ISS, 0, F_SYN)
            send_tcp(H2_PORT, H2_ISS, 0, F_SYN)
            send_tcp(L_PORT, L_ISS, 0, F_SYN)   # must be dropped
            t_h = now
            phase = "full"
        elif now - t_phase > 30:
            fail("E's first echo never came back")

    elif phase == "full":
        if echo_idx < len(echo_rounds) and now - t_h > echo_rounds[echo_idx]:
            E.send_data(f"round-{echo_idx}".encode())
            echo_idx += 1
        if now - t_h > 75:
            if H1.synacks != 6 or H2.synacks != 6:
                fail(f"half-open SYN-ACK counts H1={H1.synacks} "
                     f"H2={H2.synacks}, expected exactly 6 each")
            if L.synacks != 0:
                fail(f"L got {L.synacks} SYN-ACKs while the table "
                     f"was full")
            missing = [i for i in range(len(echo_rounds))
                       if f"round-{i}".encode() not in E.echoed]
            if missing:
                fail(f"E echo rounds missing during the flood: {missing}")
            # Expiry is proven. Close E; the test then
            # starts a second tcpechosrv, and only THEN
            # can L's handshake survive (run 1's close
            # resets every server slot — pre-existing
            # Phase 12 semantics). L's SYN is retried
            # until the new listener answers it.
            E.send_fin()
            phase = "l_wait"
            t_phase = now

    elif phase == "l_wait":
        if L.established:
            phase = "l_data"
            t_phase = now
        elif now - t_phase > 60:
            fail("L's post-expiry SYN never got a SYN-ACK "
                 "(the half-open slots were not freed)")
        elif now - t_phase > 3 and (now - t_phase) % 3 < 0.06:
            send_tcp(L_PORT, L_ISS, 0, F_SYN)

    elif phase == "l_data":
        if l2_sent_at is None or now - l2_sent_at > 5:
            if not l2_echoed:
                # seq was advanced by send_data the first time;
                # retransmits reuse the original seq.
                if l2_sent_at is None:
                    L.send_data(b"echo-two")
                else:
                    send_tcp(L_PORT, L.seq - 8, L.ack_upto(),
                             F_PSH | F_ACK, b"echo-two")
                l2_sent_at = now
        if b"echo-two" in L.echoed:
            l2_echoed = True
            L.send_fin()
            phase = "drain"
            t_phase = now
        elif now - t_phase > 60:
            fail("L's data was never echoed after the second accept")

    elif phase == "drain":
        if now - t_phase > 3:
            done(f"PEER OK h1_synacks={H1.synacks} "
                 f"h2_synacks={H2.synacks} l_full_synacks=0 "
                 f"e_echo_rounds={len(echo_rounds) + 1} l_echoed=1")

    time.sleep(0.05)

fail(f"timed out in phase {phase}: H1={H1.synacks} H2={H2.synacks} "
     f"L={L.synacks} E_est={E.established} L_est={L.established}")
