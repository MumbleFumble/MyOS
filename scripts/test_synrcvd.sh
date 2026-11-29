#!/usr/bin/env bash
# Phase 19 inc.7: SYN_RCVD expiry. The peer
# (scripts/tcp_synrcvd_peer.py) holds one
# legitimate connection E open on tcpechosrv,
# fills the remaining connection slots with
# half-open SYNs (never ACKed), and asserts each
# half-open gets exactly 1 + 5 SYN-ACKs and then
# silence (the slot frees itself at ~63 s under
# RTO_INIT 100 doubling), that a SYN sent while
# the table is full gets no SYN-ACK, that E's
# echo path works throughout, and that a
# legitimate handshake + echo completes after
# expiry (second tcpechosrv run below).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_synrcvd_serial.txt
SOCK=/tmp/qemu_synrcvd_mon.sock
RESULT=/tmp/tcp_synrcvd_peer_result.txt

[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing (run make iso first)"; exit 1; }

for pid in $(pgrep -f "[q]emu-system-x86_64" 2>/dev/null); do kill -9 "$pid" 2>/dev/null; done
sleep 1
rm -f "$SERIAL" "$SOCK" "$RESULT"

python3 "$ROOT/scripts/tcp_synrcvd_peer.py" "$RESULT" &
PEERPID=$!
qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" -drive "file=$DISK,format=raw,if=ide,index=0" \
  -netdev "socket,id=n0,listen=127.0.0.1:10000" \
  -device "e1000,netdev=n0,mac=52:54:00:12:34:56" &
QPID=$!

fail() { echo "[test] FAIL: $1"; kill -9 "$QPID" "$PEERPID" 2>/dev/null; [ -f "$RESULT" ] && cat "$RESULT"; tail -20 "$SERIAL" 2>/dev/null; exit 1; }
send() { echo "$1" | socat - "UNIX-CONNECT:$SOCK" >/dev/null 2>&1; }
count() { grep -o -F "$1" "$2" 2>/dev/null | wc -l; }

type_word() {
  local w="$1" i c k
  for (( i=0; i<${#w}; i++ )); do
    c="${w:i:1}"
    case "$c" in
      ' ') k="spc" ;;
      '.') k="dot" ;;
      '-') k="minus" ;;
      '/') k="slash" ;;
      '>') k="shift-dot" ;;
      '|') k="shift-backslash" ;;
      '=') k="equal" ;;
      '_') k="shift-minus" ;;
      '$') k="shift-4" ;;
      '?') k="shift-slash" ;;
      '{') k="shift-bracket_left" ;;
      '}') k="shift-bracket_right" ;;
      [A-Z]) k="shift-$(echo "$c" | tr 'A-Z' 'a-z')" ;;
      *)   k="$c" ;;
    esac
    send "sendkey $k"
    sleep 0.04
  done
  send "sendkey ret"
  sleep 0.5
}

wait_for_count() {
  local s="$1" want="$2" tries="${3:-90}" n=0
  for _ in $(seq 1 "$tries"); do
    n=$(count "$s" "$SERIAL")
    [ "$n" -ge "$want" ] && return 0
    sleep 2
  done
  echo "[test] timed out waiting for '$s' >= $want (saw $n)"
  return 1
}

for _ in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
[ -S "$SOCK" ] || fail "monitor socket never appeared"
wait_for_count "MyOS" 1 30 || fail "kernel banner missing"

# Run 1: E is accepted and held by the peer while
# the half-opens expire around it.
type_word "tcpechosrv 8080"
wait_for_count "tcpechosrv: accepted" 1 45 || fail "E was not accepted"
wait_for_count "tcpechosrv: closed" 1 150 || fail "run 1 did not close after E's FIN"

# Run 2: the post-expiry legitimate connection L
# is accepted and echoes.
type_word "tcpechosrv 8080"
wait_for_count "tcpechosrv: accepted" 2 45 || fail "L was not accepted by run 2"
wait_for_count "tcpechosrv: closed" 2 60 || fail "run 2 did not close"

for _ in $(seq 1 30); do [ -f "$RESULT" ] && break; sleep 2; done
[ -f "$RESULT" ] || fail "peer wrote no result"
grep -q "^PEER OK" "$RESULT" || fail "peer unhappy: $(cat "$RESULT")"
cat "$RESULT"

type_word "frobnicate zz"
wait_for_count "echo: frobnicate zz" 1 30 || fail "shell not alive at the end"

kill -9 "$QPID" "$PEERPID" 2>/dev/null
echo "[test] PASS: half-open slots expire after exactly 5 SYN-ACK retransmits; established conn unaffected; post-expiry handshake + echo work"
exit 0
