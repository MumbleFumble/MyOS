#!/usr/bin/env bash
# Phase 19 inc.8: shell parse bounds. Proves:
# (a) tcplisten / tcpechosrv / httpd / tcpecho
#     each reject a 6-digit port with their usage
#     line;
# (b) the discriminating wrap case: 4294975376
#     accumulates (unbounded, mod 2^32) to 8080 in
#     the old code — tcpecho must NOT connect to
#     the peer's watched 8080 and tcplisten must
#     NOT listen on 8080 (the peer probes the
#     guest's 8080 throughout and fails on any
#     SYN-ACK; it also fails on any inbound 8080
#     connection);
# (c) a legitimate 5-digit port (tcpecho to
#     50001) echoes end to end;
# (e) a normal httpget's request arrives at the
#     peer byte-exact and the body prints;
# (d) the longest httpget the shell can express
#     (191-char arg cap: host 192.168.77.1 + a
#     171-char path = a 208-byte request) arrives
#     byte-exact, untruncated. (The req[512]
#     overflow itself is unreachable through the
#     shell's measured bounds — see the inc-008
#     report's worst-case arithmetic; the sput
#     bound makes it impossible by construction.)
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_shellbounds_serial.txt
SOCK=/tmp/qemu_shellbounds_mon.sock
RESULT=/tmp/shellbounds_peer_result.txt

[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing (run make iso first)"; exit 1; }

for pid in $(pgrep -f "[q]emu-system-x86_64" 2>/dev/null); do kill -9 "$pid" 2>/dev/null; done
sleep 1
rm -f "$SERIAL" "$SOCK" "$RESULT"

python3 "$ROOT/scripts/shellbounds_peer.py" "$RESULT" &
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
  local s="$1" want="$2" tries="${3:-60}" n=0
  for _ in $(seq 1 "$tries"); do
    n=$(count "$s" "$SERIAL")
    [ "$n" -ge "$want" ] && return 0
    sleep 2
  done
  echo "[test] timed out waiting for '$s' >= $want (saw $n)"
  return 1
}
check() {
  local n
  n=$(count "$1" "$SERIAL")
  [ "$n" -eq "$2" ] || fail "count of '$1' is $n, expected $2"
}

for _ in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
[ -S "$SOCK" ] || fail "monitor socket never appeared"
wait_for_count "MyOS" 1 30 || fail "kernel banner missing"

# (a) 6-digit ports rejected by all four commands.
type_word "tcplisten 123456"
wait_for_count "usage: tcplisten <port>" 1 || fail "tcplisten accepted a 6-digit port"
type_word "tcpechosrv 123456"
wait_for_count "usage: tcpechosrv <port>" 1 || fail "tcpechosrv accepted a 6-digit port"
type_word "httpd 123456 hello.txt"
wait_for_count "usage: httpd <port> <file>" 1 || fail "httpd accepted a 6-digit port"
type_word "tcpecho 192.168.77.1 123456 x"
wait_for_count "usage: tcpecho <ip> <port> <text>" 1 || fail "tcpecho accepted a 6-digit port"

# (b) The wrap case: 4294975376 mod 2^32 = 8080.
type_word "tcpecho 192.168.77.1 4294975376 wrap"
wait_for_count "usage: tcpecho <ip> <port> <text>" 2 || fail "tcpecho wrapped onto 8080"
type_word "tcplisten 4294975376"
wait_for_count "usage: tcplisten <port>" 2 || fail "tcplisten wrapped onto 8080"
sleep 4   # let the peer's prober sample the guest's 8080

# (c) A legitimate 5-digit port works end to end.
type_word "tcpecho 192.168.77.1 50001 hello-high"
wait_for_count "hello-high" 1 || fail "5-digit port 50001 echo failed"

# (e) Normal httpget, byte-exact at the peer.
type_word "httpget 192.168.77.1 /index.html"
wait_for_count "peaches" 1 || fail "normal httpget failed"

# (d) The longest expressible httpget path.
LONGPATH="/$(printf 'a%.0s' $(seq 1 170))"
type_word "httpget 192.168.77.1 $LONGPATH"
wait_for_count "longpathok" 1 || fail "long-path httpget failed"

for _ in $(seq 1 30); do [ -f "$RESULT" ] && break; sleep 2; done
[ -f "$RESULT" ] || fail "peer wrote no result"
grep -q "^PEER OK" "$RESULT" || fail "peer unhappy: $(cat "$RESULT")"
cat "$RESULT"

type_word "frobnicate zz"
wait_for_count "echo: frobnicate zz" 1 30 || fail "shell not alive at the end"

kill -9 "$QPID" "$PEERPID" 2>/dev/null
echo "[test] PASS: 6+-digit ports rejected at all four parsers, wrap-to-8080 does not act, 5-digit port works, httpget requests byte-exact (48 and 208 bytes)"
exit 0
