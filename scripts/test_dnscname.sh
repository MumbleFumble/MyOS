#!/usr/bin/env bash
# Phase 19 inc.4: fuller DNS I — CNAME following and
# distinct outcomes. QEMU socket netdev (TCP stream
# mode); scripts/dns_cname_peer.py serves the cases.
# The shell's nslookup (explicit server 192.168.77.1)
# must resolve the chains byte-exact, reject the
# decoy A, and name NXDOMAIN / no-record / timeout
# distinctly; a CNAME loop is a prompt generic error.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_dnscname_serial.txt
SOCK=/tmp/qemu_dnscname_mon.sock
PEERLOG=/tmp/myos_dnscname_peer.log
rm -f "$SERIAL" "$SOCK" "$PEERLOG"

cd "$ROOT"
[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing"; exit 1; }

python3 "$ROOT/scripts/dns_cname_peer.py" > "$PEERLOG" 2>&1 &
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

# (1) in-response two-hop chain with a decoy A first
type_word "nslookup www.example.com 192.168.77.1"
wait_for_count "203.0.113.10" 1 || fail "www chain did not resolve to the target's A"
check "203.0.113.99" 0

# (2) CNAME-only, then A on re-query
type_word "nslookup alias.example.com 192.168.77.1"
wait_for_count "203.0.113.20" 1 || fail "alias re-query chain did not resolve"

# (3) two-hop cross-response chain
type_word "nslookup hop.example.com 192.168.77.1"
wait_for_count "203.0.113.30" 1 || fail "two-hop chain did not resolve"

# (4) NXDOMAIN
type_word "nslookup gone.example.com 192.168.77.1"
wait_for_count "nslookup: no such name" 1 || fail "NXDOMAIN not named"

# (5) NODATA
type_word "nslookup empty.example.com 192.168.77.1"
wait_for_count "nslookup: no record" 1 || fail "no-record not named"

# (6) silence -> timeout (the resolver budget is ~4 s)
type_word "nslookup silent.example.com 192.168.77.1"
wait_for_count "nslookup: timed out" 1 || fail "timeout not named"

# (7) CNAME loop -> prompt generic error, no hang
type_word "nslookup loop.example.com 192.168.77.1"
wait_for_count "nslookup: failed" 1 || fail "loop was not refused as an error"

grep -a -q "PEER OK" "$PEERLOG" || fail "peer did not see every query: $(cat "$PEERLOG")"

# Shell alive after every case.
type_word "frobnicate zz"
wait_for_count "echo: frobnicate zz" 1 || fail "shell not alive at the end"

echo "[test] PASS: CNAME chains (in-response + re-query + two-hop), decoy rejected, NXDOMAIN/no-record/timeout named, loop refused"
exit 0
