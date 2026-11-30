#!/usr/bin/env python3
"""Idle-guest retransmit peer for scripts/test_tcpidle.sh
(Phase 20 inc.6: the TCP retransmit drivers moved into
the network RX task loop).

Scenario: the guest runs `tcpechosrv 50001` in the
foreground. This peer (a) opens connection E,
handshakes and echoes once, proving the server works;
(b) sends a half-open SYN H and never ACKs its
SYN-ACK. The harness then kills the guest's job with
Ctrl-C while it sits in its recv loop: H's SYN_RCVD
slot is orphaned — its owner task is dead, no network
syscall is in flight anywhere, and the guest sits at
the shell prompt.

Under the pre-inc.6 code nothing would ever
retransmit H's SYN-ACK again (the only server-tick
drivers were the dead owner's own wait loops). With
the drivers in the RX task loop, the SYN-ACK keeps
retransmitting on RTO (1 s, doubling). The peer
counts H's SYN-ACKs, timestamps them against the
harness's kill flag file, and requires at least 2
SYN-ACK retransmissions AFTER the kill.

Writes "PEER OK synacks_total=N synacks_after_kill=M"
or "PEER FAIL ..." to the RESULT file (argv[1]);
event log to argv[2]; kill flag file is argv[3].
"""
import os
import socket
import struct
import sys
import time

RESULT = sys.argv[1]
LOGF = sys.argv[2]
KILLFLAG = sys.argv[3]

GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
PEER_MAC = bytes.fromhex("020000000099")
GUEST_MAC = bytes.fromhex("525400123456")
DPORT = 50001
E_PORT, E_ISS = 40001, 1000
H_PORT, H_ISS = 40002, 2000

START = time.time()
DEADLINE = START + 240
F_FIN, F_SYN, F_RST, F_PSH, F_ACK = 0x01, 0x02, 0x04, 0x08, 0x10


def log(msg):
    line = f"{time.time() - START:7.3f} {msg}"
    with open(LOGF, "a") as f:
        f.write(line + "\n")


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
s.settimeout(0.2)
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
    """(dport, seq, ack, flags, payload) for a guest TCP
    segment to one of our ports, or None (ARP answered)."""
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
    if pkt[9] != 6:
        return None
    t = pkt[ihl:tot]
    if len(t) < 20:
        return None
    sport, dport = struct.unpack(">HH", t[:4])
    if sport != DPORT or dport not in (E_PORT, H_PORT):
        return None
    seq, ack = struct.unpack(">II", t[4:12])
    doff = (t[12] >> 4) * 4
    return dport, seq, ack, t[13], t[doff:]


e_nxt = E_ISS
e_gseq = None
echo_ok = False
h_synacks = []       # times of H's SYN-ACKs
kill_time = None
state = "e-syn"
last_syn = 0.0
h_sent_at = None

send_tcp(E_PORT, e_nxt, 0, F_SYN)
e_nxt += 1
last_syn = time.time()
log("E syn sent")

while time.time() < DEADLINE:
    if kill_time is None and os.path.exists(KILLFLAG):
        kill_time = time.time()
        log("kill flag seen")
    for fr in poll_frames():
        p = parse(fr)
        if p is None:
            continue
        dport, seq, ack, flags, payload = p
        if flags & F_RST:
            if dport == E_PORT and state in ("e-syn",):
                state = "e-rst"
            continue
        if dport == H_PORT and (flags & F_SYN) and (flags & F_ACK) \
                and ack == H_ISS + 1:
            h_synacks.append(time.time())
            log(f"H synack #{len(h_synacks)} at {time.time() - START:.3f}")
            continue
        if dport != E_PORT:
            continue
        if state == "e-syn" and (flags & F_SYN) and (flags & F_ACK):
            e_gseq = seq + 1
            send_tcp(E_PORT, e_nxt, e_gseq, F_ACK)
            state = "established"
            log("E handshake complete")
            send_tcp(E_PORT, e_nxt, e_gseq, F_PSH | F_ACK, b"hello")
            e_nxt += 5
            state = "echo-sent"
            log("E echo data sent")
            continue
        if state == "echo-sent" and payload:
            if payload != b"hello":
                fail(f"echo payload mismatch: {payload!r}")
            e_gseq = seq + len(payload)
            send_tcp(E_PORT, e_nxt, e_gseq, F_ACK)
            echo_ok = True
            log("echo-ok")
            # Now the half-open SYN H, never ACKed.
            send_tcp(H_PORT, H_ISS, 0, F_SYN)
            h_sent_at = time.time()
            state = "h-open"
            log("H syn sent (never acked)")
            continue
    if state == "e-rst" or (state == "e-syn" and time.time() - last_syn > 3):
        if state == "e-rst":
            time.sleep(0.5)
        send_tcp(E_PORT, E_ISS, 0, F_SYN)
        e_nxt = E_ISS + 1
        state = "e-syn"
        last_syn = time.time()
        log("E syn resent")
    if kill_time is not None and time.time() - kill_time > 14:
        break
    time.sleep(0.05)

if not echo_ok:
    fail("echo never completed")
if h_sent_at is None:
    fail("H was never sent")
if kill_time is None:
    fail("harness never raised the kill flag")
after = [t for t in h_synacks if t > kill_time]
log(f"H synacks total={len(h_synacks)} after_kill={len(after)}")
if len(after) >= 2:
    done(f"PEER OK synacks_total={len(h_synacks)} "
         f"synacks_after_kill={len(after)} echo=1")
fail(f"only {len(after)} SYN-ACK retransmits after the kill "
     f"(total {len(h_synacks)}) — RX-task driving not proven")
