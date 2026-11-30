#!/usr/bin/env bash
# Phase 20 inc.6: retransmission with NO network
# syscall in flight. The peer (scripts/tcp_idle_peer.py)
# handshakes connection E with the foreground
# `tcpechosrv 50001`, echoes once, then sends a
# half-open SYN H whose SYN-ACK it never ACKs. This
# harness kills the guest's job with Ctrl-C while it
# sits in its recv loop: H's SYN_RCVD slot is orphaned
# (owner dead, no network syscall in flight, guest at
# the shell prompt). The peer requires >= 2 SYN-ACK
# retransmissions for H AFTER the kill — only the RX
# task's new driver loop can produce them (before
# inc.6 the only server-tick drivers were the dead
# owner's own wait loops). The serial must never show
# "tcpsrv: closed" (the close never ran), and the
# shell must answer afterwards.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_tcpidle_serial.txt
SOCK=/tmp/qemu_tcpidle_mon.sock
RESULT=/tmp/tcp_idle_peer_result.txt
PLOG=/tmp/tcp_idle_peer_log.txt
KILLFLAG=/tmp/tcpidle_killed

[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing (run make iso first)"; exit 1; }

for pid in $(pgrep -f "[q]emu-system-x86_64" 2>/dev/null); do kill -9 "$pid" 2>/dev/null; done
sleep 1
rm -f "$SERIAL" "$SOCK" "$RESULT" "$PLOG" "$KILLFLAG"

python3 "$ROOT/scripts/tcp_idle_peer.py" "$RESULT" "$PLOG" "$KILLFLAG" &
PEERPID=$!
qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" -drive "file=$DISK,format=raw,if=ide,index=0" \
  -netdev "socket,id=n0,listen=127.0.0.1:10000" \
  -device "e1000,netdev=n0,mac=52:54:00:12:34:56" &
QPID=$!
cleanup() { kill -9 "$QPID" "$PEERPID" 2>/dev/null; }
trap cleanup EXIT

send() { echo "$1" | socat - "UNIX-CONNECT:$SOCK" >/dev/null 2>&1; }
count() { grep -o -F "$1" "$2" 2>/dev/null | wc -l; }
fail() { echo "[test] FAIL: $1"; [ -f "$PLOG" ] && cat "$PLOG"; [ -f "$RESULT" ] && cat "$RESULT"; tail -20 "$SERIAL" 2>/dev/null; exit 1; }

type_chars() { # no Enter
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
      '%') k="shift-5" ;;
      '&') k="shift-7" ;;
      '?') k="shift-slash" ;;
      [A-Z]) k="shift-$(echo "$c" | tr 'A-Z' 'a-z')" ;;
      *)   k="$c" ;;
    esac
    send "sendkey $k"
    sleep 0.06
  done
}
type_word() { type_chars "$1"; send "sendkey ret"; sleep 0.6; }

wait_serial() { # wait_serial <string> <seconds>
  local s="$1"
  for _ in $(seq 1 "$2"); do
    [ "$(count "$s" "$SERIAL")" -ge 1 ] && return 0
    sleep 1
  done
  fail "timed out waiting for '$s' in serial"
}
wait_log() { # wait_log <string> <seconds>
  local s="$1"
  for _ in $(seq 1 "$2"); do
    grep -q -F "$s" "$PLOG" 2>/dev/null && return 0
    sleep 1
  done
  fail "timed out waiting for '$s' in peer log"
}

for _ in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
sleep 6   # guest boot to the shell prompt

type_word "exec tcpsrv.elf 50001"
wait_serial "tcpsrv: accepted" 90
wait_log "H syn sent" 60

# The job sits in its recv loop with H half-open.
# Kill it: H's slot is orphaned from here on.
send "sendkey ctrl-c"
sleep 1
touch "$KILLFLAG"

# The peer observes for 14 s after the kill, then rules.
for _ in $(seq 1 40); do [ -f "$RESULT" ] && break; sleep 1; done
[ -f "$RESULT" ] || fail "peer wrote no result"
grep -q "^PEER OK" "$RESULT" || fail "peer result: $(cat "$RESULT")"

# The close never ran: the job died in its recv loop.
[ "$(count 'tcpsrv: closed' "$SERIAL")" -eq 0 ] \
  || fail "tcpsrv: closed appeared - the server was not killed mid-service"

# The shell is alive at the prompt afterwards.
type_word "frobnicate zz"
wait_serial "frobnicate" 15

echo "[test] PASS: SYN-ACK retransmits fire with no network syscall in flight ($(cat "$RESULT"))"
