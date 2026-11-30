#!/bin/bash
# test_sockfds.sh - Phase 20 inc.7 proof: UDP socket
# fds end to end. user/socktest.c uses ONLY socket /
# bind / sendto / recvfrom / close against
# scripts/udp_sock_peer.py: two sockets bound to
# different ports receive only their own datagrams
# (per-socket queues, no cross-talk, source ip/port
# reported), a NONBLOCK recvfrom returns -2 on an
# empty queue, and a blocking recvfrom waits for a
# datagram the peer sends 2 s late.
#
# QEMU socket netdev is TCP listen mode (the sandbox
# drops localhost UDP); guest 192.168.77.2, peer
# 192.168.77.1:9999.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
SERIAL=/tmp/myos_sockfds_serial.txt
SOCK=/tmp/qemu_sockfds_mon.sock
RESULT=/tmp/udp_sock_peer_result.txt
PLOG=/tmp/udp_sock_peer_log.txt

[ -f "$ISO" ] || { echo "[test] FAIL: ISO missing - run make iso first"; exit 1; }
rm -f "$SERIAL" "$SOCK" "$RESULT" "$PLOG"

python3 "$ROOT/scripts/udp_sock_peer.py" "$RESULT" "$PLOG" &
PEER=$!

qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" \
  -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" \
  -drive "file=$ROOT/build/disk.img,format=raw,if=ide,index=0" \
  -netdev socket,id=n0,listen=127.0.0.1:10000 \
  -device e1000,netdev=n0,mac=52:54:00:12:34:56 &
QPID=$!

cleanup() {
  kill $QPID 2>/dev/null
  kill $PEER 2>/dev/null
  rm -f "$SOCK"
}
fail() { echo "[test] FAIL: $1"; cleanup; exit 1; }

sendkey() {
  [ -S "$SOCK" ] || return 1
  printf 'sendkey %s\n' "$1" | socat - "UNIX-CONNECT:$SOCK" >/dev/null 2>&1
}

type_word() {
  local w="$1" i c n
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

wait_serial "MyOS shell" 60 || fail "guest did not boot to the shell"
sleep 1

type_word "exec socktest.elf" || fail "could not type the socktest command"
wait_serial "socktest: done" 90 || fail "socktest did not finish (peer log and serial tail follow)
$(cat "$PLOG" 2>/dev/null)
$(tail -15 "$SERIAL" 2>/dev/null)"

check "socktest: ok" 8
check "socktest: FAIL" 0

[ -f "$RESULT" ] || fail "peer wrote no result"
grep -q "^PEER OK" "$RESULT" || fail "peer result: $(cat "$RESULT" 2>/dev/null)"

echo "[test] PASS: UDP socket fds end to end ($(cat "$RESULT"))"
cleanup
exit 0
