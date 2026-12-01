#!/bin/bash
# Phase 20 inc.10: standalone ring-3 ELF tools compose
# through the shell over socket fds alone.
#   (a) httpget.elf 192.168.77.1 10031 /x | wc.elf
#       wc prints the served body's counts: 2 9 44.
#   (b) cat.elf req.txt | nc.elf 192.168.77.1 10032
#       the peer receives req.txt byte-exact (17 bytes)
#       on nc's stdin. (The shell has no '<' input
#       redirection - '<' is an ordinary character in
#       shell_parse - so the file reaches the socket
#       tool's stdin through the pipeline path, the
#       shell's stdin-composition mechanism. Reported
#       as the inc-010 blocker for the manager's ruling.)
#   (c) dup2cat.elf 192.168.77.1 10033
#       dup2s its socket onto fds 0/1 and echoes the
#       peer's 23-byte payload back byte-exact through
#       fd 1.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ISO="$ROOT/build/myos.iso"
WORK="$(mktemp -d)"
SERIAL="$WORK/serial.log"
SOCK="$WORK/mon.sock"
RESULT="$WORK/result.txt"
PLOG="$WORK/peer.log"
DISK="$WORK/disk.img"

[ -f "$ISO" ] || { echo "[test] FAIL: ISO missing: $ISO (run make iso)"; exit 1; }

cp "$ROOT/build/disk.img" "$DISK"
python3 - "$DISK" <<'EOF'
import struct, sys
path = sys.argv[1]
img = bytearray(open(path, 'rb').read())
magic, count = struct.unpack_from('<II', img, 0)
assert magic == 0x4D594653, "bad magic"
off = 512
for _ in range(count):
    size = struct.unpack_from('<Q', img, off + 64)[0]
    off += ((80 + size + 511) // 512) * 512
def add(name, data):
    global off, count
    hdr = bytearray(80)
    nb = name.encode()
    hdr[0:len(nb)] = nb
    struct.pack_into('<Q', hdr, 64, len(data))
    rec = bytes(hdr) + data
    rec += b'\0' * (((len(rec) + 511) // 512) * 512 - len(rec))
    img[off:off + len(rec)] = rec
    off += len(rec)
    count += 1
add("req.txt", b"alpha beta gamma\n")
struct.pack_into('<I', img, 4, count)
open(path, 'wb').write(img)
EOF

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
      '<') k="shift-comma" ;;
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

python3 "$ROOT/scripts/compose_peer.py" "$RESULT" "$PLOG" &
PEER=$!
qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" \
  -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" \
  -drive "file=$DISK,format=raw,if=ide,index=0" \
  -netdev socket,id=n0,listen=127.0.0.1:10000 \
  -device e1000,netdev=n0,mac=52:54:00:12:34:56 &
QPID=$!
wait_serial "MyOS shell" 60 || fail "guest did not boot to the shell"
sleep 1

type_word "httpget.elf 192.168.77.1 10031 /x | wc.elf" || fail "could not type (a)"
wait_serial "2 9 44" 90 || fail "(a) wc counts missing (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)
$(cat "$PLOG" 2>/dev/null)"

type_word "cat.elf req.txt | nc.elf 192.168.77.1 10032" || fail "could not type (b)"
wait_serial "nc: done up=17 down=0" 90 || fail "(b) nc did not finish (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)
$(cat "$PLOG" 2>/dev/null)"

type_word "nc.elf 192.168.77.1 10032 < req.txt" || fail "could not type (b literal)"
for i in $(seq 1 60); do
  [ "$(grep -a -c "nc: done up=17 down=0" "$SERIAL" 2>/dev/null)" -ge 2 ] && break
  sleep 1
done
[ "$(grep -a -c "nc: done up=17 down=0" "$SERIAL")" -eq 2 ] || fail "(b literal) nc did not finish (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)
$(cat "$PLOG" 2>/dev/null)"

type_word "nc.elf 192.168.77.1 10032 < nosuch.txt" || fail "could not type (neg missing)"
wait_serial "shell: cannot open nosuch.txt" 30 || fail "(neg) missing-file error missing (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)"

type_word "cat.elf req.txt | nc.elf 192.168.77.1 10032 < req.txt" || fail "could not type (neg stage)"
wait_serial "shell: input redirection in a pipeline must be on the first stage" 30 || fail "(neg) non-first-stage refusal missing (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)"

type_word "exec dup2cat.elf 192.168.77.1 10033" || fail "could not type (c)"
wait_serial "dup2cat: ok 23" 90 || fail "(c) dup2cat did not finish (serial tail follows)
$(tail -5 "$SERIAL" 2>/dev/null)
$(cat "$PLOG" 2>/dev/null)"

for i in $(seq 1 40); do grep -q "^PEER OK" "$RESULT" 2>/dev/null && break; sleep 0.5; done
grep -q "^PEER OK" "$RESULT" || fail "peer result: $(cat "$RESULT" 2>/dev/null) (peer log follows)
$(cat "$PLOG" 2>/dev/null)"
grep -q "GET /x HTTP/1.0" "$RESULT" || fail "peer did not record the GET request line: $(cat "$RESULT")"
grep -q "^PEER OK http=1 sink=2 dup2=1" "$RESULT" || fail "peer flow counts wrong: $(cat "$RESULT")"
[ "$(grep -a -c "syn sink" "$PLOG")" -eq 2 ] || fail "sink connections != 2 (a negative connected?)"
[ "$(grep -a -c "syn http" "$PLOG")" -eq 1 ] || fail "http connections != 1"
[ "$(grep -a -c "syn dup2" "$PLOG")" -eq 1 ] || fail "dup2 connections != 1"

cleanup
echo "[test] PASS: ELF tool composition (httpget|wc body counts 2 9 44, nc stdin byte-exact 17 pipeline + literal '<', missing-file + non-first-stage '<' refused with no connection, dup2 socket->0/1 echo byte-exact 23; $(cat "$RESULT"))"
