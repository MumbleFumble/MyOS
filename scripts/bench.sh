#!/bin/bash
# bench.sh - benchmark harness driver (Phase opt-002).
#
# A MEASUREMENT TOOL, not a suite test: it is run
# solo, never from the sweep. Boots the guest 5
# times on a fixed disk seed, drives bench.elf
# through every adopted metric, and writes
# scripts/bench_baseline.txt with median + spread
# (max-min) per metric. Protocol and metric
# definitions: myos-opt-001-report.md section 6.
#
# The guest has no loopback interface: "loopback
# throughput" is guest<->bench_peer.py on
# 192.168.77.1 over the framed socket backend,
# host-measured at the peer. The tree has no fsync
# syscall: the FS metric's durability op is
# sys_bcache_sync, named as such in the output.
set -u
cd "$(dirname "$0")/.."
ISO=build/myos.iso
RUNS=5
SEED="${BENCH_SEED:-$HOME/workspace/bench_seed.img}"
WORK="$HOME/workspace/bench_runs"
UDP_PORT=10101
TCP_PORT=10102
SENDTO_PORT=10103
RECV_PORT=10104

mkdir -p "$WORK"
make iso CROSS_COMPILE= > "$WORK/make.log" 2>&1 || { echo "BENCH FAIL: build"; exit 1; }
if [ ! -f "$SEED" ]; then
  # The seed is a FRESH mkfs image: the suite-shared
  # build/disk.img has a full 64-entry file table and
  # cannot take the bench files. Force a rebuild.
  rm -f build/disk.img
  make disk CROSS_COMPILE= >> "$WORK/make.log" 2>&1 || { echo "BENCH FAIL: seed build"; exit 1; }
  cp build/disk.img "$SEED"
fi
SEEDSHA=$(sha256sum "$SEED" | cut -d' ' -f1)
ISO_BYTES=$(stat -c %s build/myos.iso)
DISK_BYTES=$(stat -c %s build/disk.img)

now() { date +%s.%N; }

wait_serial() { # pattern timeout_s file
  local pat="$1" tmo="$2" f="$3" i
  for i in $(seq 1 $(( tmo * 10 ))); do
    grep -a -q "$pat" "$f" 2>/dev/null && return 0
    sleep 0.1
  done
  return 1
}

sendkey() { # mon_sock key
  echo "sendkey $2" | socat - "UNIX-CONNECT:$1" >/dev/null 2>&1
}

type_word() { # mon_sock word
  local mon="$1" w="$2" i c k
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
      *) echo "BENCH FAIL: type_word unmapped '$c'"; return 1 ;;
    esac
    sendkey "$mon" "$k" || return 1
    sleep 0.05
  done
  sendkey "$mon" ret
}

run_once() { # idx icount(0/1)
  local idx="$1" ico="$2"
  local dir="$WORK/run$idx"
  rm -rf "$dir"; mkdir -p "$dir"
  cp "$SEED" "$dir/disk.img"
  local serial="$dir/serial.log" mon="$dir/mon.sock"
  local result="$dir/peer_result.txt" plog="$dir/peer.log"
  : > "$serial"
  python3 scripts/bench_peer.py "$result" "$plog" &
  local peer_pid=$!
  local extra=()
  [ "$ico" = "1" ] && extra=(-icount 5)
  local t0
  t0=$(now)
  qemu-system-x86_64 -m 256 -display none -vga none \
    -serial "file:$serial" -monitor "unix:$mon,server,nowait" \
    -boot d -cdrom "$ISO" \
    -drive "file=$dir/disk.img,format=raw,if=ide,index=0" \
    -netdev socket,id=n0,listen=127.0.0.1:10000 \
    -device e1000,netdev=n0,mac=52:54:00:12:34:56 "${extra[@]}" &
  local qemu_pid=$!

  local boot_tmo=120 pid_tmo=120
  [ "$ico" = "1" ] && { boot_tmo=300; pid_tmo=300; }
  if ! wait_serial "MyOS shell" $boot_tmo "$serial"; then
    echo "run$idx: BOOT TIMEOUT" > "$dir/metrics.txt"
    kill $qemu_pid $peer_pid 2>/dev/null; return 1
  fi
  local t1
  t1=$(now)
  echo "boot_s=$(awk "BEGIN{printf \"%.3f\", $t1 - $t0}")" >> "$dir/metrics.txt"
  sleep 1

  type_word "$mon" "exec bench.elf pid" || return 1
  wait_serial "BENCH pid iters=" $pid_tmo "$serial" || { echo "run$idx pid timeout"; kill $qemu_pid $peer_pid 2>/dev/null; return 1; }
  grep -a -o "BENCH pid iters=[0-9]* ticks=[0-9]*" "$serial" | tail -1 \
    | sed -e 's/BENCH pid iters=/pid_iters=/' -e 's/ ticks=/\npid_ticks=/' >> "$dir/metrics.txt"

  if [ "$ico" = "1" ]; then
    kill $qemu_pid $peer_pid 2>/dev/null
    return 0
  fi

  type_word "$mon" "exec bench.elf pipe" || return 1
  wait_serial "BENCH pipe bytes=" 180 "$serial" || { echo "run$idx pipe timeout"; kill $qemu_pid $peer_pid 2>/dev/null; return 1; }
  grep -a -o "BENCH pipe bytes=[0-9]* reps=[0-9]* ticks=[0-9]*" "$serial" | tail -1 \
    | sed -e 's/BENCH pipe bytes=/pipe_bytes=/' -e 's/ reps=/\npipe_reps=/' -e 's/ ticks=/\npipe_ticks=/' >> "$dir/metrics.txt"

  type_word "$mon" "exec bench.elf fs" || return 1
  wait_serial "BENCH fs begin" 60 "$serial" || { echo "run$idx fs begin timeout"; kill $qemu_pid $peer_pid 2>/dev/null; return 1; }
  local fs0 fs1
  fs0=$(now)
  wait_serial "BENCH fs ops=" 300 "$serial" || { echo "run$idx fs timeout"; kill $qemu_pid $peer_pid 2>/dev/null; return 1; }
  fs1=$(now)
  echo "fs_wall_s=$(awk "BEGIN{printf \"%.3f\", $fs1 - $fs0}")" >> "$dir/metrics.txt"
  grep -a -o "BENCH fs ops=50 files=10 bytes=204800 ticks=[0-9]*" "$serial" | tail -1 \
    | grep -o "ticks=[0-9]*" | sed 's/ticks/fs_ticks/' >> "$dir/metrics.txt"

  type_word "$mon" "exec bench.elf udp 192.168.77.1 $UDP_PORT" || return 1
  wait_serial "BENCH udp sent=" 180 "$serial" || { echo "run$idx udp timeout"; kill $qemu_pid $peer_pid 2>/dev/null; return 1; }
  grep -a -o "BENCH udp sent=[0-9]* bytes=[0-9]* ticks=[0-9]*" "$serial" | tail -1 \
    | sed -e 's/BENCH udp sent=/udp_sent=/' -e 's/ bytes=/\nudp_guest_bytes=/' -e 's/ ticks=/\nudp_guest_ticks=/' >> "$dir/metrics.txt"

  type_word "$mon" "exec bench.elf tcp 192.168.77.1 $TCP_PORT" || return 1
  wait_serial "BENCH tcp sent=" 180 "$serial" || { echo "run$idx tcp timeout"; kill $qemu_pid $peer_pid 2>/dev/null; return 1; }

  type_word "$mon" "exec bench.elf sendto 192.168.77.1 $SENDTO_PORT" || return 1
  wait_serial "BENCH sendto sent=" 300 "$serial" || { echo "run$idx sendto timeout"; kill $qemu_pid $peer_pid 2>/dev/null; return 1; }
  grep -a -o "BENCH sendto sent=[0-9]* len=[0-9]* ticks=[0-9]*" "$serial" | tail -1 \
    | sed -e 's/BENCH sendto sent=/sendto_sent=/' -e 's/ len=/\nsendto_len=/' -e 's/ ticks=/\nsendto_guest_ticks=/' >> "$dir/metrics.txt"

  type_word "$mon" "exec bench.elf tcprecv 192.168.77.1 $RECV_PORT" || return 1
  wait_serial "BENCH tcprecv bytes=" 600 "$serial" || { echo "run$idx tcprecv timeout"; kill $qemu_pid $peer_pid 2>/dev/null; return 1; }
  grep -a -o "BENCH tcprecv bytes=[0-9]* read=[0-9]* ticks=[0-9]*" "$serial" | tail -1 \
    | sed -e 's/BENCH tcprecv bytes=/tcprecv_bytes=/' -e 's/ read=/\ntcprecv_read=/' -e 's/ ticks=/\ntcprecv_ticks=/' >> "$dir/metrics.txt"

  for i in $(seq 1 120); do [ -f "$result" ] && break; sleep 0.5; done
  if [ -f "$result" ]; then
    grep -a -o "udp_bytes=[0-9]* udp_span_s=[0-9.]*" "$result" | tr ' ' '\n' >> "$dir/metrics.txt"
    grep -a -o "tcp_bytes=[0-9]* tcp_span_s=[0-9.]*" "$result" | tr ' ' '\n' >> "$dir/metrics.txt"
    grep -a -o "sendto_n=[0-9]* sendto_claimed=[0-9]* sendto_span_s=[0-9.]*" "$result" | tr ' ' '\n' >> "$dir/metrics.txt"
    grep -a -o "tcprecv_acked=[0-9]* tcprecv_span_s=[0-9.]*" "$result" | tr ' ' '\n' >> "$dir/metrics.txt"
  else
    echo "run$idx: PEER RESULT MISSING" >> "$dir/metrics.txt"
  fi
  kill $qemu_pid 2>/dev/null
  kill $peer_pid 2>/dev/null
  return 0
}

for i in $(seq 1 $RUNS); do
  echo "bench run $i/$RUNS ..."
  run_once "$i" 0 || echo "run $i FAILED (see $WORK/run$i)"
done

echo "icount experiment ..."
run_once ico 1 || echo "icount run failed"

python3 - "$WORK" "$RUNS" "$SEEDSHA" "$ISO_BYTES" "$DISK_BYTES" <<'PYEOF'
import sys, os, subprocess

work, runs, seedsha, iso_b, disk_b = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4], sys.argv[5]

def load(idx):
    d = {}
    p = os.path.join(work, f"run{idx}", "metrics.txt")
    if not os.path.exists(p):
        return d
    for line in open(p):
        line = line.strip()
        if "=" in line:
            k, v = line.split("=", 1)
            try:
                d[k] = float(v)
            except ValueError:
                pass
    return d

def med(vals):
    v = sorted(vals)
    return v[len(v) // 2] if v else float("nan")

def spread(vals):
    return (max(vals) - min(vals)) if vals else float("nan")

data = [load(i) for i in range(1, runs + 1)]
def series(fn):
    out = []
    for d in data:
        try:
            out.append(fn(d))
        except (KeyError, ZeroDivisionError):
            pass
    return out

metrics = [
    ("boot_to_shell_s", series(lambda d: d["boot_s"]), "host wall, QEMU launch -> 'MyOS shell' in serial"),
    ("syscall_ticks_per_10k", series(lambda d: d["pid_ticks"] * 10000 / d["pid_iters"]), "guest PIT ticks per 10000 sys_getpid (telemetry total_ticks)"),
    ("pipe_bytes_per_s", series(lambda d: d["pipe_bytes"] / (d["pipe_ticks"] / 100.0)), "guest ticks at 100 Hz nominal, 64 KB reps in 1 KB chunks"),
    ("fs_wall_s", series(lambda d: d["fs_wall_s"]), "host wall, BENCH fs begin -> result; 50 create/write/sync ops x 4096 B over 10 names (DISKFS_MAX_FILES=64, ~45 system files aboard), sys_bcache_sync per op (no fsync syscall in tree)"),
    ("udp_bytes_per_s", series(lambda d: d["udp_bytes"] / d["udp_span_s"]), "host-measured at peer, guest<->peer 192.168.77.1 framed backend (no guest loopback iface); 2000 x 1024 B datagrams"),
    ("tcp_bytes_per_s", series(lambda d: d["tcp_bytes"] / d["tcp_span_s"]), "host-measured at peer, guest<->peer 192.168.77.1 framed backend; 262144 B stream (span dominated by the guest stream writer 10-tick wait slices: 256 segments x ~0.1 s)"),
    ("sendto_per_s", series(lambda d: d["sendto_n"] / d["sendto_span_s"] if d["sendto_n"] == d["sendto_claimed"] == d["sendto_sent"] else (_ for _ in ()).throw(KeyError("unconfirmed"))), "host-measured at peer, framed backend; 20000 x 512 B sys_sendto datagrams, peer-counted vs guest-claimed (runs where the counts differ are dropped, so loss cannot read as fast)"),
    ("tcp_recv_bytes_per_s", series(lambda d: d["tcprecv_acked"] / d["tcprecv_span_s"] if d["tcprecv_acked"] == 262144 else (_ for _ in ()).throw(KeyError("short"))), "host-measured at peer (first payload -> final ACK), framed backend; peer streams 262144 B of pattern byte k = k & 0xFF window-paced by the guest, guest reads 64 B at a time (TCP_RX_CAP 2048: each read shifts the ~1984 B remainder in tcp_conn_recv); every byte verified in the guest, peer confirms acked == 262144. Guest own-ticks read ~0 (the reader blocks, not runs) and are kept only as a diagnostic"),
]
head = subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True, text=True).stdout.strip()
lines = []
lines.append("MyOS benchmark baseline (opt-002) - committed as data before any optimisation")
lines.append(f"head={head} qemu=-m 256 TCG, framed socket backend, solo runs={runs}")
lines.append(f"disk seed: fresh mkfs image bench_seed.img sha256={seedsha} (copy of build/disk.img at the harness commit; fresh scratch copy per run)")
lines.append("median of 5 runs; spread = max - min")
lines.append("")
for name, vals, note in metrics:
    lines.append(f"{name} median={med(vals):.3f} spread={spread(vals):.3f} n={len(vals)}  # {note}")
lines.append(f"iso_bytes value={iso_b}  # stat build/myos.iso")
lines.append(f"disk_img_bytes value={disk_b}  # stat build/disk.img")
lines.append("")
ico = load("ico")
if "pid_iters" in ico and "pid_ticks" in ico:
    per10k = ico["pid_ticks"] * 10000 / ico["pid_iters"]
    base = med(metrics[1][1])
    lines.append(f"icount note: one extra boot with -icount 5 completed; bench pid gave ticks_per_10k={per10k:.3f} vs non-icount median={base:.3f}. "
                 "PIT ticks under -icount advance with virtual (instruction-counted) time, not host wall time, so guest tick metrics under -icount are NOT comparable to the wall-clock baseline; the harness protocol is non-icount median-of-5. Host wall timings never use -icount.")
else:
    lines.append("icount note: the -icount 5 experiment boot did not complete a bench pid run within its timeout; guest tick timings under -icount are therefore unmeasured, and the harness protocol is non-icount median-of-5 (host wall timings never use -icount).")
out = "\n".join(lines) + "\n"
print(out)
with open("scripts/bench_baseline.txt", "w") as fh:
    fh.write(out)
PYEOF
echo "baseline written to scripts/bench_baseline.txt"
