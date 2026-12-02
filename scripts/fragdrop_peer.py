#!/usr/bin/env python3
"""Host-side peer for test_fragdrop.sh (Phase 21 inc.4).

Plays 192.168.77.1 on the socket link:
  - Answers the guest's ARP request and its trigger
    ping (4 ICMP echo requests -> 4 replies).
  - After the ping, sends three UDP datagrams to
    the guest's echo port 7, 0.3 s apart:
      A: a first fragment (MF set, offset 0) of a
         UDP datagram - only the header + 8 bytes
         are present;
      B: a non-first fragment (offset 1, MF clear)
         whose payload is a COMPLETE valid UDP
         datagram - pre-fix the guest parsed those
         bytes as a fresh header and echoed it, so
         this form discriminates the refusal;
      C: an unfragmented UDP datagram (control).
  - Counts UDP echo replies from the guest: exactly
    ONE (the control, payload FRAGOK42) may arrive.
PEER OK requires frags_sent=2 and udp_echoes=1.
The frag-drop counter itself is read by the test
script through the guest's netstat, not here.
"""
import socket
import struct
import sys
import time

RESULT = sys.argv[1] if len(sys.argv) > 1 else "/tmp/fragdrop_peer_result.txt"
GUEST_MAC = bytes.fromhex("525400123456")
PEER_MAC = bytes.fromhex("020000000099")
GUEST_IP = bytes([192, 168, 77, 2])
PEER_IP = bytes([192, 168, 77, 1])
DEADLINE = time.time() + 240


def done(msg):
    with open(RESULT, "w") as f:
        f.write(msg + "\n")
    sys.exit(0 if msg.startswith("PEER OK") else 1)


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
    done("PEER FAIL: could not connect to QEMU socket")
s.settimeout(0.5)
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
    except socket.timeout:
        pass
    while len(rxbuf) >= 4:
        (ln,) = struct.unpack(">I", rxbuf[:4])
        if len(rxbuf) < 4 + ln:
            break
        frames.append(rxbuf[4:4 + ln])
        rxbuf = rxbuf[4 + ln:]
    return frames


def send_frame(frame):
    s.sendall(struct.pack(">I", len(frame)) + frame)


def ip_frame(proto, payload, frag_field, ident):
    total = 20 + len(payload)
    ip = struct.pack(">BBHHH", 0x45, 0, total, ident, frag_field) \
        + struct.pack(">BB", 64, proto) + b"\x00\x00" + PEER_IP + GUEST_IP
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    return (GUEST_MAC + PEER_MAC + b"\x08\x00" + ip + payload).ljust(60, b"\x00")


def udp_packet(sport, payload):
    return struct.pack(">HHHH", sport, 7, 8 + len(payload), 0) + payload


def send_fragments_and_control():
    # A: first fragment - UDP header + first 8 payload
    # bytes of a 16-byte payload, MF set, offset 0.
    full = udp_packet(12345, b"FIRSTFRAGPAYLOAD")
    send_frame(ip_frame(17, full[:16], 0x2000, 0xF001))
    time.sleep(0.3)
    # B: non-first fragment - payload is a complete,
    # valid UDP datagram (would be echoed pre-fix).
    inner = udp_packet(12346, b"NONFIRSTFRAGOK!!")
    send_frame(ip_frame(17, inner, 0x0001, 0xF002))
    time.sleep(0.3)
    # C: unfragmented control.
    send_frame(ip_frame(17, udp_packet(12347, b"FRAGOK42"), 0, 0xF003))


icmp_answered = 0
udp_echoes = 0
echo_payloads = []
sent = False

while time.time() < DEADLINE:
    for fr in poll_frames():
        if len(fr) < 14:
            continue
        etype = fr[12:14]
        if etype == b"\x08\x06" and len(fr) >= 42:
            a = fr[14:42]
            op = struct.unpack(">H", a[6:8])[0]
            if op == 1 and a[24:28] == PEER_IP:
                reply = (
                    GUEST_MAC + PEER_MAC + b"\x08\x06"
                    + struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2)
                    + PEER_MAC + PEER_IP + GUEST_MAC + GUEST_IP
                ).ljust(60, b"\x00")
                send_frame(reply)
            continue
        if etype != b"\x08\x00" or len(fr) < 14 + 20:
            continue
        pkt = fr[14:]
        ihl = (pkt[0] & 0x0F) * 4
        tot = struct.unpack(">H", pkt[2:4])[0]
        body = pkt[ihl:tot]
        if pkt[9] == 1 and pkt[16:20] == PEER_IP and len(body) >= 8 and body[0] == 8:
            ric = bytearray(body)
            ric[0] = 0
            ric[2] = ric[3] = 0
            ric[2:4] = struct.pack(">H", cksum(bytes(ric)))
            send_frame(ip_frame(1, bytes(ric), 0, 0x2222))
            icmp_answered += 1
            if icmp_answered == 4 and not sent:
                sent = True
                time.sleep(0.5)
                send_fragments_and_control()
        elif pkt[9] == 17 and pkt[16:20] == PEER_IP and len(body) >= 8:
            udp_echoes += 1
            echo_payloads.append(body[8:])
    if sent and udp_echoes >= 1:
        time.sleep(2)  # grace: a wrongly-delivered fragment echo would land
        ok = udp_echoes == 1 and echo_payloads == [b"FRAGOK42"]
        done(("PEER OK " if ok else "PEER FAIL ")
             + "frags_sent=2 udp_echoes=%d payloads=%r" % (udp_echoes, echo_payloads))

done("PEER FAIL timeout icmp_answered=%d udp_echoes=%d sent=%s"
     % (icmp_answered, udp_echoes, sent))
