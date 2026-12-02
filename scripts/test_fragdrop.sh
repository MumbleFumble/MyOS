#!/usr/bin/env bash
# Phase 21 inc.4: fragmented IPv4 datagrams are
# refused by policy in ipv4_input, counted by the
# frag_drop counter (netstat's fragdrop= field).
# The peer answers the guest's trigger ping, then
# sends a first fragment (MF, offset 0), a non-first
# fragment (offset 1) whose payload is a complete
# valid UDP datagram (delivered pre-fix), and an
# unfragmented control datagram. Evidence:
#   - netstat fragdrop moves by exactly 2;
#   - the peer receives exactly ONE UDP echo (the
#     control) - nothing was delivered for either
#     fragment form, and the stack is not wedged.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_fragdrop_serial.txt
SOCK=/tmp/qemu_fragdrop_mon.sock
RESULT=/tmp/fragdrop_peer_result.txt

[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing (run make iso first)"; exit 1; }

rm -f "$SERIAL" "$SOCK" "$RESULT"
python3 "$ROOT/scripts/fragdrop_peer.py" "$RESULT" &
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

fragdrop_last() {
  grep -a -o "fragdrop=[0-9]*" "$SERIAL" 2>/dev/null | tail -1 | cut -d= -f2
}

for i in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.2; done
[ -S "$SOCK" ] || fail "monitor socket never appeared"
sleep 20

printf '%s\n' "netstat" | send_cmds
sleep 2
BASE=$(fragdrop_last)
[ "$BASE" = "0" ] || fail "fragdrop baseline is '$BASE', expected 0"

printf '%s\n' "ping 192.168.77.1" | send_cmds
ok=0
for i in $(seq 1 60); do
  n=$(grep -a -c "reply from 192.168.77.1" "$SERIAL" 2>/dev/null || true)
  [ "${n:-0}" -ge 4 ] && { ok=1; break; }
  sleep 1
done
[ "$ok" -eq 1 ] || fail "trigger ping got only ${n:-0} replies"

for i in $(seq 1 30); do [ -f "$RESULT" ] && break; sleep 1; done
grep -q "PEER OK" "$RESULT" 2>/dev/null || fail "peer verdict: $(cat "$RESULT" 2>/dev/null || echo none)"

printf '%s\n' "netstat" | send_cmds
sleep 2
AFTER=$(fragdrop_last)
[ "$AFTER" = "2" ] || fail "fragdrop after is '$AFTER', expected exactly 2 (delta over baseline 0)"

echo "[test] PASS: both fragment forms refused (fragdrop 0 -> 2 via netstat), nothing delivered, unfragmented control echoed; $(cat "$RESULT")"
kill -9 "$QPID" "$PEERPID" 2>/dev/null
exit 0
