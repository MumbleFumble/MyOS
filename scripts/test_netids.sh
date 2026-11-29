#!/usr/bin/env bash
# Phase 19 inc.6: unpredictable DNS/DHCP transaction
# IDs. QEMU socket netdev (TCP stream mode);
# scripts/netids_peer.py captures the IDs on the
# wire and asserts: >= 6 successive DNS query IDs
# pairwise distinct and none sequentially related;
# two DHCP transactions use different xids with
# DISCOVER->REQUEST sharing one xid per
# transaction; a wrong-ID DNS response (decoy
# address) is ignored and the correct-ID response
# resolves. Flows complete normally throughout.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_netids_serial.txt
SOCK=/tmp/qemu_netids_mon.sock
PEERLOG=/tmp/myos_netids_peer.log
rm -f "$SERIAL" "$SOCK" "$PEERLOG"

cd "$ROOT"
[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing"; exit 1; }

python3 "$ROOT/scripts/netids_peer.py" > "$PEERLOG" 2>&1 &
PEERPID=$!
sleep 1

qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" -drive "file=$DISK,format=raw,if=ide,index=0" \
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
  for _ in $(seq 1 60); do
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

# Six successive DNS queries, distinct names.
for n in 1 2 3 4 5 6; do
  type_word "nslookup id$n.example.com 192.168.77.1"
  wait_for_count "203.0.113.1" "$n" || fail "query id$n did not resolve"
done

# A wrong-ID response (decoy) is ignored; the
# correct-ID response resolves.
type_word "nslookup wrongid.example.com 192.168.77.1"
wait_for_count "203.0.113.1" 7 || fail "correct-ID response did not resolve"
check "203.0.113.66" 0

# Two independent DHCP transactions.
type_word "dhcp"
wait_for_count "dhcp: bound 192.168.77.2" 1 || fail "first DHCP transaction did not bind"
type_word "dhcp"
wait_for_count "dhcp: bound 192.168.77.2" 2 || fail "second DHCP transaction did not bind"

grep -a -q "PEER OK" "$PEERLOG" || fail "peer unhappy: $(cat "$PEERLOG")"

# Shell alive at the end.
type_word "frobnicate zz"
wait_for_count "echo: frobnicate zz" 1 || fail "shell not alive at the end"

echo "[test] PASS: DNS IDs distinct and non-sequential, DHCP xids differ per transaction (shared within), wrong-ID response ignored"
exit 0
