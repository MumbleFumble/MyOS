#!/usr/bin/env bash
# Phase 20 inc.2: #DF handler on an IST stack.
# (Named test_doublefault.sh: test_df.sh is the
# existing Phase 13 disk-free test.)
# Boots, runs the shell's `dfprobe` builtin
# (SYS_DFPROBE): the kernel trigger points RSP
# at a non-canonical address and raises #DE;
# delivering #DE must push the frame onto that
# stack, the push faults, and a fault during
# exception delivery is a double fault, now
# delivered through the vector-8 gate on IST1.
# Asserts:
# (a) the handler's diagnostic appears:
#     "[df] DOUBLE FAULT vector=0x0000000000000008 ... - halting"
# (b) the machine HALTS: no triple-fault reset
#     — the boot banner and the kernel's init
#     lines appear exactly ONCE in the whole
#     serial log, and input typed after the
#     fault gets no response;
# (c) is the rest of the suite on this tree
#     (normal boot without the probe).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
ISO="$ROOT/build/myos.iso"
IMG="$ROOT/build/disk.img"
SERIAL=/tmp/myos_doublefault_serial.txt
SOCK=/tmp/qemu_doublefault_mon.sock

[ -f "$ISO" ] || { echo "[test] FAIL: $ISO missing (run make iso first)"; exit 1; }

for pid in $(pgrep -f "[q]emu-system-x86_64" 2>/dev/null); do kill -9 "$pid" 2>/dev/null; done
sleep 1
rm -f "$SERIAL" "$SOCK"

qemu-system-x86_64 -m 256 -display none -vga none \
  -serial "file:$SERIAL" -monitor "unix:$SOCK,server,nowait" \
  -boot d -cdrom "$ISO" -drive "file=$IMG,format=raw,if=ide,index=0" &
QPID=$!

fail() { echo "[test] FAIL: $1"; kill -9 "$QPID" 2>/dev/null; tail -20 "$SERIAL" 2>/dev/null; exit 1; }
send() { echo "$1" | socat - "UNIX-CONNECT:$SOCK" >/dev/null 2>&1; }
count() { grep -o -F -e "$1" "$2" 2>/dev/null | wc -l; }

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

for _ in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
[ -S "$SOCK" ] || fail "monitor socket never appeared"
wait_for_count "MyOS" 1 30 || fail "kernel banner missing"

type_word "dfprobe"
wait_for_count "[df] DOUBLE FAULT vector=0x0000000000000008" 1 30 || fail "#DF diagnostic missing (triple fault or no delivery?)"
wait_for_count "- halting" 1 10 || fail "handler did not reach the halt"

# (b) Halt, not reset: give a triple fault every
# chance to reboot and print a second banner.
sleep 10
type_word "frobnicate zz"
sleep 4
n_banner=$(count "MyOS" "$SERIAL")
[ "$n_banner" -eq 1 ] || fail "boot banner seen $n_banner times (machine reset?)"
n_init=$(count "exceptions_init done" "$SERIAL")
[ "$n_init" -eq 1 ] || fail "kernel init lines seen $n_init times (machine reset?)"
n_echo=$(count "echo: frobnicate zz" "$SERIAL")
[ "$n_echo" -eq 0 ] || fail "shell answered input after the #DF (not halted)"

kill -9 "$QPID" 2>/dev/null
echo "[test] PASS: #DF delivered on IST1, diagnostic printed, machine halted (single boot banner, no reset, no shell response)"
exit 0
