#!/usr/bin/env python3
"""Host-side peer for test_arpage.sh (Phase 21 inc.3).

Plays a virtual host 192.168.77.50 whose MAC moves:
  Phase 1: answers ARP for .50 as MAC A and answers
    the guest's echo requests (x4) as A.
  The move: stops answering as A entirely.
  Phase A (until 33 s after the move): records any
    ARP request for .50 (a violation - the guest
    must still be using its cached A mapping) and
    counts echo requests still addressed to A
    (x4 expected), answering nothing.
  Phase B: answers ARP for .50 as MAC B and answers
    echo requests addressed to B (x4).
PEER OK requires exactly 2 ARP requests for .50 in
total (one per resolution), none in phase A, 4
echoes to A before the move, 4 to A in phase A,
4 to B in phase B, and none to A in phase B.
"""
import socket
import struct
import sys
import time

RESULT = sys.argv[1] if len(sys.argv) > 1 else "/tmp/arpage_peer_result.txt"
GUEST_MAC = bytes.fromhex("525400123456")
GUEST_IP = bytes([192, 168, 77, 2])
HOST_IP = bytes([192, 168, 77, 50])
MAC_A = bytes.fromhex("0200000000AA")
MAC_B = bytes.fromhex("0200000000BB")
DEADLINE = time.time() + 300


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


def arp_reply(mac):
    reply = (
        GUEST_MAC + mac + b"\x08\x06"
        + struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2)
        + mac + HOST_IP + GUEST_MAC + GUEST_IP
    ).ljust(60, b"\x00")
    send_frame(reply)


def echo_reply(mac, ic):
    ric = bytearray(ic)
    ric[0] = 0
    ric[2] = ric[3] = 0
    ric[2:4] = struct.pack(">H", cksum(bytes(ric)))
    total = 20 + len(ric)
    ip = struct.pack(">BBHHH", 0x45, 0, total, 0x2222, 0) \
        + struct.pack(">BB", 64, 1) + b"\x00\x00" + HOST_IP + GUEST_IP
    ip = ip[:10] + struct.pack(">H", cksum(ip)) + ip[12:]
    send_frame((GUEST_MAC + mac + b"\x08\x00" + ip + bytes(ric)).ljust(60, b"\x00"))


arp_total = 0
arp_phaseA = 0
echoA1 = 0
echoA_pre = 0
echoB_early = 0
echoB_post = 0
echoA_post = 0
phase = 1
move_time = None


def evidence():
    return ("arp_total=%d arp_phaseA=%d echoA1=%d echoA_pre=%d "
            "echoB_early=%d echoB_post=%d echoA_post=%d"
            % (arp_total, arp_phaseA, echoA1, echoA_pre,
               echoB_early, echoB_post, echoA_post))


while time.time() < DEADLINE:
    if phase == "A" and time.time() > move_time + 33:
        phase = "B"
    for fr in poll_frames():
        if len(fr) < 14:
            continue
        etype = fr[12:14]
        dst_mac = fr[0:6]
        if etype == b"\x08\x06" and len(fr) >= 42:
            a = fr[14:42]
            op = struct.unpack(">H", a[6:8])[0]
            if op == 1 and a[24:28] == HOST_IP:
                arp_total += 1
                if phase == 1:
                    arp_reply(MAC_A)
                elif phase == "A":
                    arp_phaseA += 1  # violation: no reply
                else:
                    arp_reply(MAC_B)
            continue
        if etype == b"\x08\x00" and len(fr) >= 14 + 20 + 8:
            pkt = fr[14:]
            ihl = (pkt[0] & 0x0F) * 4
            tot = struct.unpack(">H", pkt[2:4])[0]
            if pkt[9] != 1 or pkt[16:20] != HOST_IP:
                continue
            ic = pkt[ihl:tot]
            if len(ic) < 8 or ic[0] != 8:
                continue
            if dst_mac == MAC_A:
                if phase == 1:
                    echo_reply(MAC_A, ic)
                    echoA1 += 1
                    if echoA1 == 4:
                        phase = "A"
                        move_time = time.time()
                elif phase == "A":
                    echoA_pre += 1  # counted, not answered
                else:
                    echoA_post += 1  # violation
            elif dst_mac == MAC_B:
                if phase == "B":
                    echo_reply(MAC_B, ic)
                    echoB_post += 1
                else:
                    echoB_early += 1  # violation
    if echoB_post >= 4:
        ok = (arp_total == 2 and arp_phaseA == 0 and echoA1 == 4
              and echoA_pre == 4 and echoB_early == 0 and echoA_post == 0)
        done(("PEER OK " if ok else "PEER FAIL ") + evidence())

done("PEER FAIL timeout " + evidence())
