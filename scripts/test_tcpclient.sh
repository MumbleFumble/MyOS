#!/bin/bash
# Phase 20 inc.8: TCP client socket fds end to end.
# user/httpc.c uses ONLY the socket fd calls.
# Phase 1 (peer mode main): an HTTP/1.0 GET whose
# response is compared byte-exact in-guest, then
# the table-full proof: four held connections fill
# tcp_conns[], a fifth connect fails with -1, and
# closing one frees a slot for a retry.
# Phase 2 (peer mode idle): the client writes one
# segment the peer never ACKs, then blocks reading
# the console - no network syscall in flight -
# while the peer counts the retransmissions the
# RX-task driver fires on its own (the inc-006
# client case, now observable through a socket fd).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
SERIAL=/tmp/tcpclient_serial.txt
SOCK=/tmp/tcpclient_mon.sock
RESULT=/tmp/tcp_client_peer_result.txt
PLOG=/tmp/tcp_client_peer_log.txt

[ -f "$ISO" ] || { echo "[test] FAIL: ISO missing: $ISO (run make iso)"; exit 1; }

QPID=""; PEER=""
cleanup() {
  [ -n "$QPID" ] && kill $QPID 2>/dev/null
  [ -n "$PEER" ] && kill $PEER 2>/dev/null
  rm -f "$SOCK"
}
fail() { echo "[test] FAIL: $1"; cleanup; exit 1; }

sendkey() {
  [ -S "$SOCK" ] || return 1
  printf 'sendkey %s\n' "$1" | socat - "UNIX-CONNECT:$SOCK" >/dev/null 2>&1
}

type_word() {
  local w="$1" i c k
  local len=${#w}
  for (( i=0; i<len; i++ )); do
    c="${w:i:1}"
    case "$c" in
      [a-z]) k="$c" ;;
      [A-Z]) k="shift-$(printf '%s' "$c" | tr 'A-Z' 'a-z')" ;;
      [0-9]) k="$c" ;;
      ' ') k="spc" ;;
      '/') k="slash" ;;
      '.') k="dot" ;;
      '-') k="minus" ;;
      '_') k="shift-minus" ;;
      '>') k="shift-dot" ;;
      '|') k="shift-backslash" ;;
      '=') k="equal" ;;
      '$') k="shift-4" ;;
      '{') k="shift-bracket_left" ;;
      '}') k="shift-bracket_right" ;;
      '?') k="shift-slash" ;;
      '@') k="shift-2" ;;
      '*') k="shift-8" ;;
      '!') k="shift-1" ;;
      '%') k="shift-5" ;;
      '&') k="shift-7" ;;
      '"') k="shift-apostrophe" ;;
      "'") k="apostrophe" ;;
      '\') k="backslash" ;;
      *) echo "[test] FAIL: type_word: unmapped char '$c'"; return 1 ;;
    esac
    sendkey "$k" || return 1
    sleep 0.05
  done
  sendkey ret
}

wait_serial() {
  local pat="$1" timeout="$2" n=0
  local limit=$(( timeout * 2 ))
  while [ $n -lt $limit ]; do
    grep -a -q "$pat" "$SERIAL" 2>/dev/null && return 0
    sleep 0.5; n=$((n+1))
  done
  return 1
}

check() {
  local pat="$1" want="$2" n
  n=$(grep -a -c "$pat" "$SERIAL" 2>/dev/null)
  [ "$n" = "$want" ] || fail "expected $want x '$pat' in serial, found $n"
}

boot() {
  rm -f "$SERIAL" "$SOCK" "$RESULT" "$PLOG"
  python3 "$ROOT/scripts/tcp_client_peer.py" "$RESULT" "$PLOG" "$1" &
  PEER=$!
  qemu-system-x86_64 -m 256 -display none -vga none \
    -serial "file:$SERIAL" \
    -monitor "unix:$SOCK,server,nowait" \
    -boot d -cdrom "$ISO" \
    -drive "file=$ROOT/build/disk.img,format=raw,if=ide,index=0" \
    -netdev socket,id=n0,listen=127.0.0.1:10000 \
    -device e1000,netdev=n0,mac=52:54:00:12:34:56 &
  QPID=$!
  wait_serial "MyOS shell" 60 || fail "guest did not boot to the shell"
  sleep 1
}

# ---- phase 1: HTTP GET + table full ----
boot main
type_word "exec httpc.elf get" || fail "could not type the get command"
wait_serial "httpc: done get" 90 || fail "httpc get did not finish (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)
$(cat "$PLOG" 2>/dev/null)"
type_word "exec httpc.elf fill" || fail "could not type the fill command"
wait_serial "httpc: done fill" 90 || fail "httpc fill did not finish (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)
$(cat "$PLOG" 2>/dev/null)"
for i in $(seq 1 40); do grep -q "^PEER OK" "$RESULT" 2>/dev/null && break; sleep 0.5; done
grep -q "^PEER OK" "$RESULT" || fail "peer result: $(cat "$RESULT" 2>/dev/null)"
check "httpc: ok" 8
check "httpc: FAIL" 0
cleanup; QPID=""; PEER=""
sleep 1

# ---- phase 2: idle client retransmits ----
boot idle
type_word "exec httpc.elf idle" || fail "could not type the idle command"
wait_serial "httpc: ok idle-sent" 60 || fail "httpc idle did not send (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)"
for i in $(seq 1 60); do grep -q "^IDLE OK" "$RESULT" 2>/dev/null && break; sleep 0.5; done
grep -q "^IDLE OK" "$RESULT" || fail "peer result: $(cat "$RESULT" 2>/dev/null) (peer log follows)
$(cat "$PLOG" 2>/dev/null)"
sendkey ctrl-c
sleep 2
check "httpc: FAIL" 0

cleanup
echo "[test] PASS: TCP client socket fds (HTTP GET byte-exact, table-full -1, idle retransmits $(grep -o 'retransmits=[0-9]*' "$RESULT"))"
