#!/usr/bin/env python3
"""UDP socket-fd peer for scripts/test_sockfds.sh
(Phase 20 inc.7).

QEMU socket-netdev in TCP listen mode: we connect
and exchange length-prefixed Ethernet frames with
the guest (192.168.77.2). The guest's socktest
binds UDP 41001 (A) and 41002 (B) and drives:

  hello-a from A -> we send "reply-a" to A and
                    "only-b" to B (cross-talk bait)
  hello-b from B -> we send "reply-b" to B
  late    from A -> we wait 2 s, then send
                    "late-reply" to A (the guest's
                    blocking recvfrom must wait)

Usage: udp_sock_peer.py RESULT_FILE LOG_FILE
Writes "PEER OK ..." or "PEER FAIL: ..." to the
result file.
"""
import socket
import struct
import sys
import time

GUEST_IP = bytes([192, 168, 77, 2])
GUEST_MAC = bytes.fromhex("525400123456")
PEER_IP = bytes([192, 168, 77, 1])
PEER_MAC = bytes.fromhex("020000000099")
PEER_PORT = 9999
PORT_A, PORT_B = 41001, 41002


def csum(data):
    if len(data) % 2:
        data += b"\x00"
    s = 0
    for i in range(0, len(data), 2):
        s += (data[i] << 8) | data[i + 1]
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


def send_udp(sock, dst_port, payload, log, tag):
    udp = struct.pack(">HHHH", PEER_PORT, dst_port, 8 + len(payload), 0) + payload
    iph = struct.pack(">BBHHHBBH", 0x45, 0, 20 + len(udp),
                      0x4242, 0, 64, 17, 0) + PEER_IP + GUEST_IP
    iph = iph[:10] + struct.pack(">H", csum(iph)) + iph[12:]
    frame = GUEST_MAC + PEER_MAC + struct.pack(">H", 0x0800) + iph + udp
    sock.sendall(struct.pack(">I", len(frame)) + frame)
    log.append(f"{time.time() - T0:7.3f} sent {tag} to {dst_port}")


def main():
    global T0
    result_path = sys.argv[1]
    log_path = sys.argv[2]
    log = []
    seen = set()
    late_at = None

    def finish(ok, msg):
        with open(result_path, "w") as fh:
            fh.write(("PEER OK " if ok else "PEER FAIL: ") + msg + "\n")
        with open(log_path, "w") as fh:
            fh.write("\n".join(log) + "\n")
        sys.exit(0 if ok else 1)

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    deadline = time.time() + 30
    while True:
        try:
            sock.connect(("127.0.0.1", 10000))
            break
        except OSError:
            if time.time() > deadline:
                finish(False, "connect timeout")
            time.sleep(0.2)
    sock.settimeout(0.25)
    T0 = time.time()
    buf = b""
    end = time.time() + 90
    while time.time() < end:
        if late_at is not None and time.time() >= late_at:
            send_udp(sock, PORT_A, b"late-reply", log, "late-reply")
            seen.add("late")
            late_at = None
            if {"a", "b", "late"} <= seen:
                finish(True, f"served={','.join(sorted(seen))}")
        try:
            chunk = sock.recv(65536)
            if not chunk:
                finish(False, f"eof seen={seen}")
            buf += chunk
        except socket.timeout:
            pass
        except OSError as exc:
            finish(False, f"recv error {exc} seen={seen}")
        while len(buf) >= 4:
            (flen,) = struct.unpack(">I", buf[:4])
            if len(buf) < 4 + flen:
                break
            frame = buf[4:4 + flen]
            buf = buf[4 + flen:]
            if len(frame) >= 42 and frame[12:14] == b"\x08\x06":
                arp = frame[14:42]
                if arp[6:8] == b"\x00\x01" and arp[24:28] == PEER_IP:
                    rep = (struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2)
                           + PEER_MAC + PEER_IP + arp[8:14] + arp[14:18])
                    out = (arp[8:14] + PEER_MAC + b"\x08\x06" + rep).ljust(60, b"\x00")
                    sock.sendall(struct.pack(">I", len(out)) + out)
                    log.append(f"{time.time() - T0:7.3f} arp reply sent")
                continue
            if len(frame) < 42 or frame[12:14] != b"\x08\x00":
                continue
            ihl = (frame[14] & 0x0F) * 4
            tot = struct.unpack(">H", frame[16:18])[0]
            seg = frame[14:14 + tot]
            if len(seg) < ihl + 8 or seg[9] != 17:
                continue
            udp = seg[ihl:]
            sport, dport = struct.unpack(">HH", udp[:4])
            if dport != PEER_PORT:
                continue
            payload = udp[8:]
            log.append(f"{time.time() - T0:7.3f} got {payload!r} from {sport}")
            if payload == b"hello-a" and sport == PORT_A:
                send_udp(sock, PORT_A, b"reply-a", log, "reply-a")
                send_udp(sock, PORT_B, b"only-b", log, "only-b")
                seen.add("a")
            elif payload == b"hello-b" and sport == PORT_B:
                send_udp(sock, PORT_B, b"reply-b", log, "reply-b")
                seen.add("b")
            elif payload == b"late" and sport == PORT_A:
                late_at = time.time() + 2.0
            if {"a", "b"} <= seen and late_at is None and "late" in seen:
                finish(True, f"served={','.join(sorted(seen))}")
    finish(False, f"timeout seen={seen}")


if __name__ == "__main__":
    main()
