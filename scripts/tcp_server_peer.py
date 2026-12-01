#!/usr/bin/env python3
"""TCP server-fd peer (Phase 20 inc.9).

Raw-frame client peer for srvtest. Four guest ports:
  10021 echo    - two sequential connections from the
                  SAME peer port (immediate reuse), a
                  third killed by a peer RST
  10022 backlog - A fills backlog 1; B's SYNs must be
                  dropped (no SYN-ACK) until A is
                  accepted, then B completes
  10023 rstq    - a queued connection must be RST
                  when the listener closes
  10024 unread  - data sent, never read: the guest's
                  close must be a RST, not a FIN
Usage: tcp_server_peer.py RESULT
"""
import socket
import struct
import sys
import time

RESULT = sys.argv[1]
PEER_IP = bytes([192, 168, 77, 1])
GUEST_IP = bytes([192, 168, 77, 2])
PEER_MAC = bytes([0x02, 0, 0, 0, 0, 0x99])
GUEST_MAC = bytes([0x52, 0x54, 0x00, 0x12, 0x34, 0x56])
F_FIN, F_SYN, F_RST, F_PSH, F_ACK = 0x01, 0x02, 0x04, 0x08, 0x10
T0 = time.time()
DEADLINE = T0 + 150

s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
for _ in range(120):
    try:
        s.connect(("127.0.0.1", 10000))
        break
    except OSError:
        time.sleep(0.5)
else:
    with open(RESULT, "w") as f:
        f.write("PEER FAIL: no QEMU socket backend\n")
    sys.exit(1)
s.settimeout(0.25)
rxbuf = bytearray()


def cksum(data):
    if len(data) % 2:
        data += b"\x00"
    total = 0
    for i in range(0, len(data), 2):
        total += (data[i] << 8) | data[i + 1]
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def send_frame(fr):
    s.sendall(struct.pack(">I", len(fr)) + fr)


def send_tcp(sport, dport, seq, ack, flags, payload=b""):
    seg = struct.pack(">HHII", sport, dport, seq, ack) \
        + bytes([0x50, flags]) + struct.pack(">HHH", 4096, 0, 0)
    pseudo = PEER_IP + GUEST_IP + struct.pack(">BBH", 0, 6,
                                              len(seg) + len(payload))
    seg = seg[:16] + struct.pack(">H", cksum(pseudo + seg + payload)) \
        + seg[18:]
    ip = bytes([0x45, 0, 0, 20 + len(seg) + len(payload), 0, 1, 0x40, 0,
                64, 6, 0, 0]) + PEER_IP + GUEST_IP
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    send_frame((GUEST_MAC + PEER_MAC + b"\x08\x00" + ip + seg
                + payload).ljust(60, b"\x00"))


def poll():
    global rxbuf
    try:
        chunk = s.recv(65536)
        if chunk:
            rxbuf += chunk
    except socket.timeout:
        pass
    except OSError:
        pass
    out = []
    while len(rxbuf) >= 4:
        (ln,) = struct.unpack(">I", bytes(rxbuf[:4]))
        if len(rxbuf) < 4 + ln:
            break
        out.append(bytes(rxbuf[4:4 + ln]))
        del rxbuf[:4 + ln]
    return out


def parse(fr):
    if len(fr) < 14 or fr[12:14] != b"\x08\x00":
        return None
    pkt = fr[14:]
    if len(pkt) < 40 or pkt[9] != 6 or pkt[16:20] != PEER_IP:
        return None
    ihl = (pkt[0] & 0x0F) * 4
    tot = struct.unpack(">H", pkt[2:4])[0]
    seg = pkt[ihl:tot]
    sport, dport, seq, ack = struct.unpack(">HHII", seg[:12])
    doff = (seg[12] >> 4) * 4
    return sport, dport, seq, ack, seg[13], seg[doff:]


def arp_reply(fr):
    if fr[12:14] == b"\x08\x06" and fr[38:42] == PEER_IP:
        reply = bytearray(28)
        reply[0:2] = b"\x08\x00"
        reply[2:4] = b"\x00\x01"
        reply[4] = 6
        reply[5] = 4
        reply[6:8] = b"\x00\x02"
        reply[8:14] = PEER_MAC
        reply[14:18] = PEER_IP
        reply[18:24] = fr[8:14]
        reply[24:28] = fr[14:18]
        send_frame((fr[8:14] + PEER_MAC + b"\x08\x06"
                    + bytes(reply)).ljust(60, b"\x00"))


class Conn:
    def __init__(self, sport, dport, iss):
        self.sport, self.dport, self.iss = sport, dport, iss
        self.state = "syn"          # syn -> est -> finwait -> done
        self.rcv_nxt = None
        self.sent = b""
        self.got = bytearray()
        self.rst_seen = False
        self.fin_seen = False
        self.synack_seen = 0
        self.last_syn = 0.0

    def seq_now(self):
        return self.iss + 1 + len(self.sent)

    def step(self, seg):
        if seg is None:
            return
        sport, dport, seq, ack, flags, payload = seg
        if sport != self.dport or dport != self.sport:
            return
        if flags & F_RST:
            self.rst_seen = True
            return
        if flags & F_SYN and flags & F_ACK:
            # Only OUR SYN-ACK counts: the echo pair shares
            # one 4-tuple, so the sibling connection's
            # SYN-ACK (different ack) must not move us.
            if ack != self.iss + 1:
                return
            self.synack_seen += 1
            self.rcv_nxt = seq + 1
            if self.state == "syn":
                send_tcp(self.sport, self.dport, self.iss + 1,
                         self.rcv_nxt, F_ACK)
                self.state = "est"
            return
        if payload and self.rcv_nxt is not None and seq == self.rcv_nxt:
            self.got += payload
            self.rcv_nxt += len(payload)
            send_tcp(self.sport, self.dport, self.seq_now(),
                     self.rcv_nxt, F_ACK)
        if flags & F_FIN and self.rcv_nxt is not None \
                and seq + len(payload) == self.rcv_nxt:
            self.rcv_nxt += 1
            self.fin_seen = True
            send_tcp(self.sport, self.dport, self.seq_now(),
                     self.rcv_nxt, F_ACK)
            if self.state == "finwait":
                send_tcp(self.sport, self.dport, self.seq_now(),
                         self.rcv_nxt, F_FIN | F_ACK)
                self.state = "done"


def fail(msg):
    with open(RESULT, "w") as f:
        f.write("PEER FAIL: " + msg + "\n")
    sys.exit(1)


# --- connection set ---
e1 = Conn(40101, 10021, 11000)   # echo conn 1
e2 = Conn(40101, 10021, 21000)   # echo conn 2, SAME port (reuse)
e3 = Conn(40102, 10021, 31000)   # RST victim
ba = Conn(40103, 10022, 41000)   # backlog A
bb = Conn(40104, 10022, 51000)   # backlog B (dropped, then served)
rq = Conn(40105, 10023, 61000)   # queued, then RST by listener close
un = Conn(40106, 10024, 71000)   # unread-data close
ALL = [e1, e2, e3, ba, bb, rq, un]

phase = "e1"
bb_first_syn = None
bb_synack_blocked_until = None
bb_blocked_ok = False

while time.time() < DEADLINE:
    now = time.time()
    # drive SYNs per phase
    if phase == "e1" and now - e1.last_syn > 0.5 and e1.state == "syn":
        send_tcp(e1.sport, e1.dport, e1.iss, 0, F_SYN)
        e1.last_syn = now
    elif phase == "e1est" and (not e1.sent
                               or (bytes(e1.got) != e1.sent
                                   and now - e1.last_syn > 1.2)):
        # (Re)send until the echo lands: a first copy can
        # race the previous same-tuple husk's teardown.
        e1.sent = b"echo-one-123"
        e1.last_syn = now
        send_tcp(e1.sport, e1.dport, e1.iss + 1, e1.rcv_nxt,
                 F_PSH | F_ACK, e1.sent)
    elif phase == "e2" and now - e2.last_syn > 0.5 and e2.state == "syn":
        send_tcp(e2.sport, e2.dport, e2.iss, 0, F_SYN)
        e2.last_syn = now
    elif phase == "e2est" and (not e2.sent
                               or (bytes(e2.got) != e2.sent
                                   and now - e2.last_syn > 1.2)):
        e2.sent = b"echo-two-456"
        e2.last_syn = now
        send_tcp(e2.sport, e2.dport, e2.iss + 1, e2.rcv_nxt,
                 F_PSH | F_ACK, e2.sent)
    elif phase == "e3" and now - e3.last_syn > 0.5 and e3.state == "syn":
        send_tcp(e3.sport, e3.dport, e3.iss, 0, F_SYN)
        e3.last_syn = now
    elif phase == "e3est" and not e3.sent:
        e3.sent = b"Z"
        send_tcp(e3.sport, e3.dport, e3.iss + 1, e3.rcv_nxt,
                 F_PSH | F_ACK, e3.sent)
        send_tcp(e3.sport, e3.dport, e3.iss + 2, e3.rcv_nxt, F_RST)
        phase = "backlog"
    elif phase == "backlog":
        if ba.state == "syn" and now - ba.last_syn > 0.5:
            send_tcp(ba.sport, ba.dport, ba.iss, 0, F_SYN)
            ba.last_syn = now
        if ba.state == "est":
            if bb_first_syn is None:
                bb_first_syn = now
                bb_synack_blocked_until = now + 1.5
            if now - bb.last_syn > 0.4:
                send_tcp(bb.sport, bb.dport, bb.iss, 0, F_SYN)
                bb.last_syn = now
            if bb.synack_seen == 0 and now > bb_synack_blocked_until:
                bb_blocked_ok = True
            if bb.state == "est":
                # A fills the backlog of 1 and the guest
                # holds it queued ~3 s before accepting;
                # B's first SYN-ACK must come at least
                # 2 s after its first SYN.
                if now - bb_first_syn < 2.0:
                    fail("backlog: B got a SYN-ACK while A queued")
                bb.sent = b"bk"
                send_tcp(bb.sport, bb.dport, bb.iss + 1, bb.rcv_nxt,
                         F_PSH | F_ACK, bb.sent)
                phase = "backlog-echo"
    elif phase == "backlog-echo" and bytes(bb.got) != b"bk" \
            and now - bb.last_syn > 1.2:
        bb.last_syn = now
        send_tcp(bb.sport, bb.dport, bb.iss + 1, bb.rcv_nxt,
                 F_PSH | F_ACK, bb.sent)
    elif phase == "rstq":
        if rq.state == "syn" and now - rq.last_syn > 0.5:
            send_tcp(rq.sport, rq.dport, rq.iss, 0, F_SYN)
            rq.last_syn = now
    elif phase == "unread":
        if un.state == "syn" and now - un.last_syn > 0.5:
            send_tcp(un.sport, un.dport, un.iss, 0, F_SYN)
            un.last_syn = now
        elif un.state == "est" and not un.sent:
            un.sent = b"unread-data"
            send_tcp(un.sport, un.dport, un.iss + 1, un.rcv_nxt,
                     F_PSH | F_ACK, un.sent)
            send_tcp(un.sport, un.dport, un.seq_now(), un.rcv_nxt,
                     F_FIN | F_ACK)
            phase = "unread-wait"

    for fr in poll():
        arp_reply(fr)
        seg = parse(fr)
        if seg is not None:
            print("rx sport=%d dport=%d seq=%d ack=%d fl=%02x len=%d"
                  " t=%.1f" % (seg[0], seg[1], seg[2], seg[3], seg[4],
                               len(seg[5]), now - T0), flush=True)
        for c in ALL:
            c.step(seg)

    # phase transitions on observed state
    if phase != getattr(poll, "_lp", None):
        poll._lp = phase
        print("phase", phase, "t=%.1f" % (now - T0), flush=True)
    if phase == "e1" and e1.state == "est":
        phase = "e1est"
    elif phase == "e1est" and bytes(e1.got) == b"echo-one-123":
        send_tcp(e1.sport, e1.dport, e1.seq_now(), e1.rcv_nxt,
                 F_FIN | F_ACK)
        e1.state = "finwait"
        phase = "e2"
    elif phase == "e2" and e2.state == "est":
        phase = "e2est"
    elif phase == "e2est" and bytes(e2.got) == b"echo-two-456":
        send_tcp(e2.sport, e2.dport, e2.seq_now(), e2.rcv_nxt,
                 F_FIN | F_ACK)
        e2.state = "finwait"
        phase = "e3"
    elif phase == "e3" and e3.state == "est":
        phase = "e3est"
    elif phase == "backlog-echo" and bytes(bb.got) == b"bk":
        phase = "rstq"
    elif phase == "rstq" and rq.rst_seen:
        phase = "unread"
    elif phase == "unread-wait" and un.rst_seen:
        with open(RESULT, "w") as f:
            f.write("PEER OK echo=2 reset=1 backlog=1 rstq=1 "
                    "unread=1\n")
        sys.exit(0)

fail("timeout in phase " + phase)
