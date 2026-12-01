#!/usr/bin/env bash
# Headless test for Phase 20 inc.9: a TCP server built
# only from fd calls (user/srvtest.c). The peer asserts:
# two sequential echo connections with the second
# reusing the first's source port (no TIME_WAIT), a
# write after peer RST failing in the guest, backlog
# drop (B's SYN unanswered while A fills backlog 1,
# answered after A is accepted), a queued connection
# RST when the listener closes, and a close with
# unread data sending RST rather than FIN.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
DISK="$ROOT/build/disk.img"
SERIAL=/tmp/myos_tcpsrvfds_serial.txt
SOCK=/tmp/qemu_tcpsrvfds_mon.sock
RESULT=/tmp/tcpsrvfds_peer_result.txt
LOG=/tmp/tcpsrvfds_peer_log.txt

[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing (run make iso first)"; exit 1; }

for pid in $(pgrep -f "[q]emu-system-x86_64" 2>/dev/null); do kill -9 "$pid" 2>/dev/null; done
sleep 1
rm -f "$SERIAL" "$SOCK" "$RESULT" "$LOG"

python3 "$ROOT/scripts/tcp_server_peer.py" "$RESULT" > "$LOG" 2>&1 &
PEERPID=$!
qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" -drive "file=$DISK,format=raw,if=ide,index=0" \
  -netdev "socket,id=n0,listen=127.0.0.1:10000" \
  -device "e1000,netdev=n0,mac=52:54:00:12:34:56" &
QPID=$!

fail() { echo "[test] FAIL: $1"; kill -9 "$QPID" "$PEERPID" 2>/dev/null; exit 1; }

for i in $(seq 1 40); do [ -S "$SOCK" ] && break; sleep 0.5; done
sleep 14

type_word() {
  local str="$1" i c k
  for (( i=0; i<${#str}; i++ )); do
    c="${str:$i:1}"
    case "$c" in
      ' ') k="spc" ;; '.') k="dot" ;; '-') k="minus" ;; '/') k="slash" ;;
      '_') k="shift-minus" ;; '>') k="shift-dot" ;; '|') k="shift-backslash" ;;
      '=') k="equal" ;; '$') k="shift-4" ;; '{') k="shift-bracket_left" ;;
      '}') k="shift-bracket_right" ;; '?') k="shift-slash" ;; '@') k="shift-2" ;;
      '*') k="shift-8" ;; '!') k="shift-1" ;; '%') k="shift-5" ;;
      '&') k="shift-7" ;; '"') k="shift-apostrophe" ;; "'") k="apostrophe" ;;
      '\') k="backslash" ;;
      [A-Z]) k="shift-$(echo "$c" | tr 'A-Z' 'a-z')" ;;
      *) k="$c" ;;
    esac
    echo "sendkey $k"
    sleep 0.06
  done
  echo "sendkey ret"
  sleep 0.6
}
type_cmd() { { type_word "$1"; } | socat - UNIX-CONNECT:"$SOCK" >/dev/null 2>&1 || true; }
count() { grep -a -c "$1" "$SERIAL" 2>/dev/null || true; }
wait_count() {
  local i
  for i in $(seq 1 "$3"); do
    [ "$(count "$1")" -ge "$2" ] && return 0
    grep -q "PEER FAIL" "$RESULT" 2>/dev/null && return 1
    grep -a -q "srvtest: FAIL" "$SERIAL" 2>/dev/null && return 1
    sleep 1
  done
  return 1
}

type_cmd "exec srvtest.elf echo 10021"
wait_count "srvtest: done echo" 1 90 || fail "echo mode did not finish ($(grep -a 'srvtest:' "$SERIAL" | tail -3))"
type_cmd "exec srvtest.elf backlog 10022"
wait_count "srvtest: done backlog" 1 90 || fail "backlog mode did not finish ($(grep -a 'srvtest:' "$SERIAL" | tail -3))"
type_cmd "exec srvtest.elf rstq 10023"
wait_count "srvtest: done rstq" 1 60 || fail "rstq mode did not finish ($(grep -a 'srvtest:' "$SERIAL" | tail -3))"
type_cmd "exec srvtest.elf unread 10024"
wait_count "srvtest: done unread" 1 60 || fail "unread mode did not finish ($(grep -a 'srvtest:' "$SERIAL" | tail -3))"

for i in $(seq 1 60); do
  grep -q "PEER OK" "$RESULT" 2>/dev/null && break
  grep -q "PEER FAIL" "$RESULT" 2>/dev/null && fail "peer verdict: $(cat "$RESULT")"
  sleep 1
done
grep -q "PEER OK" "$RESULT" 2>/dev/null || fail "peer never finished: $(cat "$RESULT" 2>/dev/null || echo none)"

oks=$(count "srvtest: ok")
[ "$oks" -eq 7 ] || fail "expected 7 srvtest ok lines, saw $oks"
echo "[test] PASS: TCP server socket fds (echo x2 same-port reuse, write-after-RST -1, backlog drop, listener-close RST, unread-close RST; $(cat "$RESULT" | tr -d '\n'))"
kill -9 "$QPID" "$PEERPID" 2>/dev/null
exit 0
