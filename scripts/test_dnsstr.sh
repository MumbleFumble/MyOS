#!/usr/bin/env bash
# Phase 19 inc.5: fuller DNS II — string record
# types via SYS_DNSQUERY. QEMU socket netdev (TCP
# stream mode); scripts/dns_str_peer.py serves the
# cases. The shell's dnsquery must return TXT/MX/
# CNAME byte-exact with owner matching and chain
# following, name the distinct failures, and the
# dnsqtest.elf probe pins the syscall contract
# (unsupported qtype -1 with no packet sent, cap
# overflow writes nothing, -4/-5 numeric).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_dnsstr_serial.txt
SOCK=/tmp/qemu_dnsstr_mon.sock
PEERLOG=/tmp/myos_dnsstr_peer.log
rm -f "$SERIAL" "$SOCK" "$PEERLOG"

cd "$ROOT"
[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing"; exit 1; }

python3 "$ROOT/scripts/dns_str_peer.py" > "$PEERLOG" 2>&1 &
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

# (1) TXT, two character-strings concatenated
type_word "dnsquery txt text.example.com 192.168.77.1"
wait_for_count "Hello, world!" 1 || fail "TXT did not concatenate byte-exact"

# (2) MX as "<pref> <exchange>"
type_word "dnsquery mx mail.example.com 192.168.77.1"
wait_for_count "10 mail.example.org" 1 || fail "MX not formatted as '<pref> <exchange>'"

# (3) CNAME query returns the target name
type_word "dnsquery cname alias2.example.com 192.168.77.1"
wait_for_count "real.example.com" 1 || fail "CNAME query did not return the target"

# (4) TXT via a CNAME alias (chain following)
type_word "dnsquery txt txtalias.example.com 192.168.77.1"
wait_for_count "Hello, world!" 2 || fail "TXT via CNAME alias did not follow the chain"

# (5) decoy TXT for another owner is not returned
type_word "dnsquery txt multi.example.com 192.168.77.1"
wait_for_count "real-text" 1 || fail "the correct owner's TXT was not returned"
check "DECOY-TEXT" 0

# (6) distinct failures, named
type_word "dnsquery txt gone.example.com 192.168.77.1"
wait_for_count "dnsquery: no such name" 1 || fail "NXDOMAIN not named"
type_word "dnsquery txt nodata.example.com 192.168.77.1"
wait_for_count "dnsquery: no record" 1 || fail "no-record not named"
type_word "dnsquery txt silent.example.com 192.168.77.1"
wait_for_count "dnsquery: timed out" 1 || fail "timeout not named"

# (7) syscall contract probe: unsupported qtypes
# refused with no packet (the peer asserts it),
# cap overflow writes nothing, -4/-5 numeric.
type_word "exec dnsqtest.elf"
wait_for_count "DNSQTEST DONE" 1 || fail "dnsqtest did not finish"
check "dnsqtest: ok" 7
check "dnsqtest: FAIL" 0

grep -a -q "PEER OK" "$PEERLOG" || fail "peer unhappy: $(cat "$PEERLOG")"

# Shell alive after every case.
type_word "frobnicate zz"
wait_for_count "echo: frobnicate zz" 1 || fail "shell not alive at the end"

echo "[test] PASS: TXT/MX/CNAME byte-exact, chain following, decoy rejected, failures named, qtype/cap contract pinned"
exit 0
