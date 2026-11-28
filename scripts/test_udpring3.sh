#!/usr/bin/env bash
# Phase 19 inc.3: UDP datagrams for ring 3.
# QEMU socket netdev (TCP stream mode; the sandbox drops
# UDP sendto). scripts/udp_ring3_peer.py plays the network
# at 192.168.77.1:9999; user/udptest.c runs the checks in
# the guest (reserved claims refused, byte-exact round
# trip with source reporting, drop-newest overflow on the
# 4-slot queue, truncation at the receive cap). The shell
# udpecho builtin is then exercised against the same peer.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_udpring3_serial.txt
SOCK=/tmp/qemu_udpring3_mon.sock
PEERLOG=/tmp/myos_udpring3_peer.log
rm -f "$SERIAL" "$SOCK" "$PEERLOG"

cd "$ROOT"
[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing"; exit 1; }

python3 "$ROOT/scripts/udp_ring3_peer.py" > "$PEERLOG" 2>&1 &
PEERPID=$!
sleep 1

qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" \
  -drive file="$DISK",format=raw,if=ide,index=0 \
  -netdev "socket,id=n0,connect=127.0.0.1:10000" \
  -device "e1000,netdev=n0,mac=52:54:00:12:34:56" &
QPID=$!
cleanup() {
  kill $QPID 2>/dev/null; wait $QPID 2>/dev/null
  kill $PEERPID 2>/dev/null; wait $PEERPID 2>/dev/null
}
trap cleanup EXIT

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
  local s="$1" want="$2" n=0
  for _ in $(seq 1 90); do
    n=$(count "$s" "$SERIAL")
    [ "$n" -ge "$want" ] && return 0
    sleep 2
  done
  echo "[test] timed out waiting for '$s' >= $want (saw $n)"
  return 1
}

fail() { echo "[test] FAIL: $1"; tail -30 "$SERIAL" 2>/dev/null; cat "$PEERLOG" 2>/dev/null; exit 1; }
check() {
  local n
  n=$(count "$1" "$SERIAL")
  [ "$n" -eq "$2" ] || fail "count of '$1' is $n, expected $2"
}

for _ in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
[ -S "$SOCK" ] || fail "monitor socket never appeared"
wait_for_count "MyOS" 1 || fail "kernel banner missing"

type_word "exec udptest.elf"
wait_for_count "udptest: done" 1 || fail "udptest did not finish (peer log follows)"

check "udptest: ok" 13
check "udptest: FAIL" 0
grep -a -q "PEER OK" "$PEERLOG" || fail "peer did not serve all triggers: $(cat "$PEERLOG")"

# The shell builtin, composed like tcpecho, against the
# same peer: it must print the peer's reply verbatim.
type_word "udpecho 192.168.77.1 9999 udp-hello-19"
wait_for_count "udp-reply-19" 1 || fail "udpecho printed no reply"

echo "[test] PASS: ring-3 UDP round trip, reserved claims refused, drop-newest overflow, truncation, shell udpecho"
exit 0
