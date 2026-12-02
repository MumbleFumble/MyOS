#!/usr/bin/env python3
"""Benchmark peer for scripts/bench.sh (Phase opt-002).

Server side of the framed socket backend for two
guest-initiated flows, timed host-side:
  UDP sink on 10101: count payload bytes of 2000
        datagrams (1024 B each), stamp first/last
        payload arrival.
  TCP sink on 10102: accept the guest's connection,
        ACK in order, count 262144 bytes, stamp
        first/last payload arrival, take the FIN.
  sendto sink on 10103 (opt-007): count 512 B
        datagrams; an 8 B "BEND"+count terminator
        carries the guest's claimed count, reported
        alongside the counted one.
  TCP source on 10104 (opt-007): the guest connects
        and reads with 64 B reads; the peer streams
        262144 bytes of the pattern byte k = k & 0xFF,
        window-paced by the guest's ACKs, with a
        stall resend for lost segments.
Frame/ARP/TCP machinery follows scripts/
compose_peer.py. RESULT file argv[1], log argv[2].
The guest has no loopback interface; "loopback
throughput" in the harness means guest<->this peer
on 192.168.77.1 over the framed backend."""
import socket
import struct
import sys
import time

RESULT = sys.argv[1]
LOGF = sys.argv[2]
DEADLINE = time.time() + 900
T0 = time.time()

GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
GUEST_MAC = bytes([0x52, 0x54, 0x00, 0x12, 0x34, 0x56])
PEER_MAC = bytes([0x02, 0x00, 0x00, 0x00, 0x00, 0x99])
UDP_PORT, TCP_PORT = 10101, 10102
UDP_EXPECT_N, UDP_LEN = 2000, 1024
TCP_EXPECT = 262144
SENDTO_PORT, RECV_PORT = 10103, 10104
SENDTO_LEN = 512
RECV_TOTAL = 262144

F_FIN, F_SYN, F_RST, F_PSH, F_ACK = 0x01, 0x02, 0x04, 0x08, 0x10
log = []


def finish(msg):
    with open(RESULT, "w") as fh:
        fh.write(msg + "\n")
    with open(LOGF, "w") as fh:
        fh.write("\n".join(log) + f"\n{msg}\n")
    sys.exit(0)


def fail(msg):
    finish(f"BENCHPEER FAIL: {msg}")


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


udp_n = 0
udp_bytes = 0
udp_first = None
udp_last = None
tcp = None  # dict: iss, seq, rcv_nxt, bytes, first, last, fin
sto_n = 0
sto_first = None
sto_last = None
sto_claimed = None
tsend = None  # dict: iss, gport, acked, sent, wnd, first, ack_time, fin, last_prog


def tsend_pump(now):
    if tsend is None:
        return
    while tsend["sent"] < RECV_TOTAL:
        inflight = tsend["sent"] - tsend["acked"]
        if inflight >= tsend["wnd"]:
            break
        n = min(1024, tsend["wnd"] - inflight, RECV_TOTAL - tsend["sent"])
        if n <= 0:
            break
        off = tsend["sent"]
        payload = bytes(((off + i) & 0xFF) for i in range(n))
        send_tcp(tsend["gport"], RECV_PORT, tsend["iss"] + 1 + off,
                 tsend["gisn"] + 1, F_PSH | F_ACK, payload)
        if tsend["first"] is None:
            tsend["first"] = now
        tsend["sent"] += n


def handle_tsend(fr, pkt, ihl, tot, now):
    global tsend
    seg = pkt[ihl:tot]
    sport, dport, seq, ack = struct.unpack(">HHII", seg[:12])
    doff = (seg[12] >> 4) * 4
    flags = seg[13]
    wnd = struct.unpack(">H", seg[14:16])[0]
    if flags & F_SYN and not flags & F_ACK:
        if tsend is None:
            tsend = {"iss": 7000 + RECV_PORT, "gport": sport,
                     "gisn": seq, "acked": 0, "sent": 0,
                     "wnd": wnd, "first": None, "ack_time": None,
                     "fin": False, "last_prog": now}
            log.append(f"{now - T0:7.3f} tsend syn from {sport} wnd={wnd}")
        send_tcp(sport, RECV_PORT, tsend["iss"], seq + 1, F_SYN | F_ACK)
        return
    if tsend is None or sport != tsend["gport"]:
        return
    if flags & F_ACK:
        tsend["wnd"] = wnd
        rel = ack - (tsend["iss"] + 1)
        if 0 <= rel <= RECV_TOTAL and rel > tsend["acked"]:
            tsend["acked"] = rel
            tsend["last_prog"] = now
            if rel >= RECV_TOTAL and tsend["ack_time"] is None:
                tsend["ack_time"] = now
    if flags & F_FIN:
        tsend["fin"] = True
        send_tcp(sport, RECV_PORT, tsend["iss"] + 1 + tsend["sent"],
                 tsend["gisn"] + 2, F_ACK)
    tsend_pump(now)


def handle(fr):
    global udp_n, udp_bytes, udp_first, udp_last, tcp
    if len(fr) >= 42 and fr[12:14] == b"\x08\x06":
        arp = fr[14:42]
        if arp[6:8] == b"\x00\x01" and arp[24:28] == PEER_IP:
            rep = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2) \
                + PEER_MAC + PEER_IP + arp[8:14] + arp[14:18]
            send_frame((arp[8:14] + PEER_MAC + b"\x08\x06" + rep).ljust(60, b"\x00"))
        return
    if len(fr) < 34 or fr[12:14] != b"\x08\x00":
        return
    pkt = fr[14:]
    ihl = (pkt[0] & 0x0F) * 4
    tot = struct.unpack(">H", pkt[2:4])[0]
    if pkt[16:20] != PEER_IP:
        return
    now = time.time()
    if pkt[9] == 17:  # UDP
        udp = pkt[ihl:tot]
        if len(udp) < 8:
            return
        sport, dport, ulen = struct.unpack(">HHH", udp[:6])
        plen = min(ulen - 8, len(udp) - 8)
        if dport == SENDTO_PORT:
            global sto_n, sto_first, sto_last, sto_claimed
            payload = udp[8:8 + plen]
            if plen == 8 and payload[:4] == b"BEND":
                sto_claimed = struct.unpack(">I", payload[4:8])[0]
                log.append(f"{now - T0:7.3f} sendto terminator claimed={sto_claimed} counted={sto_n}")
            elif plen == SENDTO_LEN:
                sto_n += 1
                if sto_first is None:
                    sto_first = now
                sto_last = now
            return
        if dport != UDP_PORT:
            return
        udp_n += 1
        udp_bytes += plen
        if udp_first is None:
            udp_first = now
            log.append(f"{now - T0:7.3f} udp first")
        udp_last = now
        return
    if pkt[9] != 6:
        return
    seg = pkt[ihl:tot]
    sport, dport, seq, ack = struct.unpack(">HHII", seg[:12])
    doff = (seg[12] >> 4) * 4
    flags = seg[13]
    payload = seg[doff:]
    if dport == RECV_PORT:
        handle_tsend(fr, pkt, ihl, tot, now)
        return
    if dport != TCP_PORT:
        return
    if flags & F_SYN and not flags & F_ACK:
        if tcp is None:
            tcp = {"iss": 4000 + TCP_PORT, "seq": 4000 + TCP_PORT + 1,
                   "rcv_nxt": seq + 1, "bytes": 0, "first": None,
                   "last": None, "fin": False, "gport": sport}
            log.append(f"{now - T0:7.3f} tcp syn from {sport}")
        send_tcp(sport, TCP_PORT, tcp["iss"], tcp["rcv_nxt"],
                 F_SYN | F_ACK)
        return
    if tcp is None or sport != tcp["gport"]:
        return
    if payload and seq == tcp["rcv_nxt"]:
        tcp["rcv_nxt"] += len(payload)
        tcp["bytes"] += len(payload)
        if tcp["first"] is None:
            tcp["first"] = now
        tcp["last"] = now
        send_tcp(sport, TCP_PORT, tcp["seq"], tcp["rcv_nxt"], F_ACK)
    elif payload and seq < tcp["rcv_nxt"]:
        # Retransmission of counted bytes: re-ACK only.
        send_tcp(sport, TCP_PORT, tcp["seq"], tcp["rcv_nxt"], F_ACK)
    if flags & F_FIN and seq + len(payload) == tcp["rcv_nxt"]:
        tcp["rcv_nxt"] += 1
        tcp["fin"] = True
        send_tcp(sport, TCP_PORT, tcp["seq"], tcp["rcv_nxt"], F_ACK)


while time.time() < DEADLINE:
    for fr in poll_frames():
        handle(fr)
    if tsend is not None and tsend["acked"] < tsend["sent"] \
            and time.time() - tsend["last_prog"] > 0.5:
        off = tsend["acked"]
        n = min(1024, tsend["sent"] - off)
        payload = bytes(((off + i) & 0xFF) for i in range(n))
        send_tcp(tsend["gport"], RECV_PORT, tsend["iss"] + 1 + off,
                 tsend["gisn"] + 1, F_PSH | F_ACK, payload)
        tsend["last_prog"] = time.time()
        log.append(f"{time.time() - T0:7.3f} tsend stall resend off={off} n={n}")
    if udp_n >= UDP_EXPECT_N and tcp is not None \
            and tcp["bytes"] >= TCP_EXPECT and tcp["fin"] \
            and sto_claimed is not None and tsend is not None \
            and tsend["acked"] >= RECV_TOTAL and tsend["fin"]:
        uspan = (udp_last - udp_first) if udp_first else 0.0
        tspan = (tcp["last"] - tcp["first"]) if tcp["first"] else 0.0
        sspan = (sto_last - sto_first) if sto_first else 0.0
        rspan = (tsend["ack_time"] - tsend["first"]) \
            if tsend["first"] and tsend["ack_time"] else 0.0
        finish(f"BENCHPEER OK udp_bytes={udp_bytes} udp_span_s={uspan:.4f} "
               f"tcp_bytes={tcp['bytes']} tcp_span_s={tspan:.4f} "
               f"sendto_n={sto_n} sendto_claimed={sto_claimed} sendto_span_s={sspan:.4f} "
               f"tcprecv_acked={tsend['acked']} tcprecv_span_s={rspan:.4f}")
    time.sleep(0.01)
fail(f"timeout udp_n={udp_n} udp_bytes={udp_bytes} "
     f"tcp={None if tcp is None else (tcp['bytes'], tcp['fin'])} "
     f"sto_n={sto_n} sto_claimed={sto_claimed} "
     f"tsend={None if tsend is None else (tsend['acked'], tsend['sent'], tsend['fin'])}")
