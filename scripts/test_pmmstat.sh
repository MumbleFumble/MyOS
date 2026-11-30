#!/usr/bin/env bash
# Phase 20 inc.3 (P2) recorded the baselines;
# inc.4 (P3) AMENDS this test (authorised by
# name in the inc-004 brief) from direction-only
# to DELTA assertions against them:
#   inc-003 baselines: boot 61354, after 5
#   argtest.elf runs 61294 (delta 60 -- the
#   task-death leak), after pmmprobe's sbrk
#   cycles 61087 (delta 207 -- the sbrk leak).
# With the destroy path and the sbrk fix, the
# free count must return EXACTLY to the boot
# figure after both workloads (tolerance 0:
# teardown is synchronous in the death funnels
# before the parent shell's next prompt, and
# kernel stacks live in the static task array,
# so a run's whole PMM footprint is its
# address space). pmmprobe also runs the OOM
# rollback case (a 300 MiB grow must fail with
# break + free count unchanged, retry works).
# Total stays the hand-computed 65504 (highest
# usable e820 region ends at 0xFFE0000 under
# QEMU -m 256; 0xFFE0000 / 4096 = 65504).
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
ISO="$ROOT/build/myos.iso"
IMG="$ROOT/build/disk.img"
SERIAL=/tmp/myos_pmmstat_serial.txt
SOCK=/tmp/qemu_pmmstat_mon.sock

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

# Type `pmmstat`, wait for a NEW readout line, and
# echo its free count.
pmm_reads=0
read_free() {
  pmm_reads=$((pmm_reads + 1))
  type_word "pmmstat"
  wait_for_count "pmm: free " "$pmm_reads" 30 || return 1
  grep -a -o "pmm: free [0-9]*" "$SERIAL" | tail -1 | grep -o "[0-9]*"
}

for _ in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
[ -S "$SOCK" ] || fail "monitor socket never appeared"
wait_for_count "MyOS" 1 30 || fail "kernel banner missing"

F_BOOT=$(read_free) || fail "first pmmstat read failed"
F_BOOT2=$(read_free) || fail "second pmmstat read failed"
[ -n "$F_BOOT" ] && [ -n "$F_BOOT2" ] || fail "pmmstat values did not parse"
[ "$F_BOOT" = "$F_BOOT2" ] || fail "repeat read unstable: $F_BOOT then $F_BOOT2"
TOTAL=$(grep -a -o "total [0-9]*" "$SERIAL" | tail -1 | grep -o "[0-9]*")
[ "$TOTAL" = "65504" ] || fail "total is $TOTAL, expected the hand count 65504"

for i in 1 2 3 4 5; do
  type_word "exec argtest.elf one two"
done
wait_for_count "argv[0]=argtest.elf" 5 60 || fail "argtest runs did not complete"
F_RUNS=$(read_free) || fail "post-runs pmmstat read failed"
[ "$F_RUNS" = "$F_BOOT" ] || fail "free count did not return to boot after 5 program runs ($F_BOOT -> $F_RUNS; inc-003 leak baseline was 61294)"

type_word "exec pmmprobe.elf"
wait_for_count "PMMPROBE DONE" 1 60 || fail "pmmprobe did not complete"
grep -a -q "pmmprobe: oom ok" "$SERIAL" || fail "OOM rollback case did not pass inside pmmprobe"
F_SBRK=$(read_free) || fail "post-sbrk pmmstat read failed"
[ "$F_SBRK" = "$F_BOOT" ] || fail "free count did not return to boot after sbrk cycles ($F_BOOT -> $F_SBRK; inc-003 leak baseline was 61087)"

type_word "frobnicate zz"
wait_for_count "echo: frobnicate zz" 1 30 || fail "shell not alive at the end"

kill -9 "$QPID" 2>/dev/null
echo "[test] PASS: boot=$F_BOOT after_5_argtest_runs=$F_RUNS (delta $((F_RUNS - F_BOOT))) after_sbrk_cycles=$F_SBRK (delta $((F_SBRK - F_BOOT))) oom_rollback=ok total=$TOTAL (inc-003 baselines: 61354 / 61294 / 61087)"
exit 0
