#!/usr/bin/env bash
# Phase 21 inc.3: ARP entries age out after
# ARP_TTL_TICKS (3000 ticks = 30 s). The peer plays
# 192.168.77.50 as MAC A, then silently moves it to
# MAC B. Three guest `ping 192.168.77.50` commands:
#   1. resolves (ARP #1), 4 replies from A;
#   2. ~6 s later, BEFORE the TTL: still uses the
#      cached A mapping (peer sees 4 echo requests
#      to A and NO new ARP request), gets no reply;
#   3. after the TTL: re-resolves (ARP #2), peer
#      answers as B, 4 replies from B.
# The peer's counters are the evidence for both
# halves; the serial log confirms the replies.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_arpage_serial.txt
SOCK=/tmp/qemu_arpage_mon.sock
RESULT=/tmp/arpage_peer_result.txt

[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing (run make iso first)"; exit 1; }

rm -f "$SERIAL" "$SOCK" "$RESULT"
python3 "$ROOT/scripts/arpage_peer.py" "$RESULT" &
PEERPID=$!
qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" -drive "file=$DISK,format=raw,if=ide,index=0" \
  -netdev "socket,id=n0,listen=127.0.0.1:10000" \
  -device "e1000,netdev=n0,mac=52:54:00:12:34:56" &
QPID=$!

type_word() {
  local w="$1"
  for ((i=0; i<${#w}; i++)); do
    local c="${w:i:1}"
    case "$c" in
      [a-z]) k="$c" ;;
      [0-9]) k="$c" ;;
      ' ') k="spc" ;;
      '.') k="dot" ;;
      '-') k="minus" ;;
      '_') k="shift-minus" ;;
      *) echo "[test] no key mapping for '$c'" >&2; return 1 ;;
    esac
    printf 'sendkey %s\n' "$k" | socat - "UNIX-CONNECT:$SOCK" >/dev/null
    sleep 0.06
  done
}

send_cmds() {
  local line
  while IFS= read -r line; do
    type_word "$line"
    printf 'sendkey ret\n' | socat - "UNIX-CONNECT:$SOCK" >/dev/null
    sleep 0.3
  done
}

fail() { echo "[test] FAIL: $1"; kill -9 "$QPID" "$PEERPID" 2>/dev/null; exit 1; }

count_of() { grep -a -c "$1" "$SERIAL" 2>/dev/null || true; }

wait_count() { # wait_count <pattern> <want> <seconds>
  local n=0
  for _ in $(seq 1 "$3"); do
    n=$(count_of "$1")
    [ "${n:-0}" -ge "$2" ] && return 0
    sleep 1
  done
  echo "[test] saw only ${n:-0} x '$1'"
  return 1
}

for i in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.2; done
[ -S "$SOCK" ] || fail "monitor socket never appeared"
sleep 20

printf '%s\n' "ping 192.168.77.50" | send_cmds
wait_count "reply from 192.168.77.50" 4 60 || fail "ping 1 did not get 4 replies from A"

sleep 5
printf '%s\n' "ping 192.168.77.50" | send_cmds
wait_count "ping: no reply" 4 60 || fail "ping 2 did not time out on all 4 (cached-A half)"

sleep 20
printf '%s\n' "ping 192.168.77.50" | send_cmds
wait_count "reply from 192.168.77.50" 8 90 || fail "ping 3 did not get 4 replies from B"

for i in $(seq 1 30); do [ -f "$RESULT" ] && break; sleep 1; done
grep -q "PEER OK" "$RESULT" 2>/dev/null || fail "peer verdict: $(cat "$RESULT" 2>/dev/null || echo none)"

echo "[test] PASS: ARP entry cached before TTL (echoes to A, no re-ARP), re-resolved after TTL (fresh ARP, traffic to B); $(cat "$RESULT")"
kill -9 "$QPID" "$PEERPID" 2>/dev/null
exit 0
