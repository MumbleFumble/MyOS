# MyOS Phase 22 — IP fragment reassembly: design

Status: DESIGN for manager adoption (Phase 22 inc-001, Dec 12, 2026).
Base: HEAD 71325bb (Phase 21 inc-004: fragments refused by policy).
Owner decision (Dec 11, 2026): replace refusal-by-policy with real
reassembly. This document is the design that implementation briefs
will be written against. No kernel code changes in this increment.

## 1. Audit summary (what exists today)

All file/line references are to src/kernel/drivers/net.c at 71325bb
unless stated otherwise.

### 1.1 The refusal path
- `ipv4_input` (net.c:1254) validates, in order: frame length,
  version, IP total length, IHL, header checksum (bad → 
  `stat_bad_cksum++`, drop), destination (ours or broadcast, else
  silent drop). Only then, at net.c:1281–1286, the Phase 21 inc-004
  check drops any datagram with MF set or offset ≠ 0
  (`stat_frag_drop++`, net.c:29) and returns.
- A fragment therefore touches NO state before refusal beyond the
  header-checksum computation: it does not reach `arp_learn`
  (net.c:1288), does not dispatch, allocates nothing. The refusal
  point — after destination, before arp_learn — is exactly where
  reassembly hooks in (§3).
- Outbound never fragments: `send_ipv4_from` hardwires ip+6 = 0 and
  all in-tree payloads are ≤ 1,064 B against a 1,500 B MTU
  (Phase 21 inc-001 audit §1). Reassembly is receive-only.

### 1.2 The receive path a queue plugs into
- `net_rx_task` (net.c:2711) owns ALL input processing. It copies
  each frame out of the e1000 descriptor ring into its own stack
  buffer `uint8_t frame[2048]` via `e1000_recv`, then calls
  `net_input(frame, len)` synchronously. Consequences:
  - The frame pointer is valid only for the duration of the
    `net_input` call. **Reassembly must copy fragment bytes into its
    own storage; it can never retain the frame pointer.**
  - All input-path state in net.c is touched from this one task
    context (the e1000 IRQ handler only wakes the task). **The
    reassembly table needs no locks**, like the ARP cache and the
    TCP table beside it.
  - Frames are at most 2,048 B (the task buffer), so a single
    fragment carries at most ~1,974 B of IP payload. Larger
    fragments cannot arrive on this link at all.
- The loop's structure (net.c:2714–2752): every iteration calls
  `net_dhcp_tick()`, `net_tcp_retransmit()`, `net_tcp_server_tick()`,
  drains all pending frames, then blocks 10 ticks while any TCP
  connection is active, else 50. **A reassembly reaper is a fourth
  driver call in that list** (§5) — the seam Phase 20 inc-006 built
  for exactly this kind of work. No new timer machinery, nothing in
  IRQ context; the never-rules are untouched.
- Protocol dispatch (net.c:1289–1294) calls `icmp_input` /
  `udp_input` / `tcp_input` with `(f, len, total)`; all three use
  `f + 6` as the peer MAC and `f + 14` as the IP header. **A
  frame-shaped delivery buffer lets the completed datagram re-enter
  through the identical dispatch with zero changes to the three
  input functions** (§7).

### 1.3 Tests that pin refusal
- Exactly one test pins refusal: `scripts/test_fragdrop.sh` +
  `scripts/fragdrop_peer.py` (Phase 21 inc-004). Its assertions:
  both fragment forms deliver nothing, `fragdrop` (the netstat
  rendering of `stat_frag_drop`) moves by exactly 2, an unfragmented
  control is delivered after. §8 converts it.
- No other test references fragments or the counter (grep over
  scripts/, user/, src/lib/: only the fragdrop pair, the lib
  netstat_out definition, and hello.c's print). The two netstat
  batteries (test_badptr2, test_netbadptr) consume `struct
  netstat_out` but assert nothing about the frag field; the
  append-only growth discipline of inc-004 keeps them green.

## 2. Design at a glance

A fixed table of **4 reassembly slots** lives as static state in
net.c beside the ARP cache. Each slot reassembles ONE datagram of
at most **16,384 payload bytes** from at most **32 fragments**,
tracked by a bitmap of 8-byte units. Fragments are intercepted in
`ipv4_input` at the exact point they are refused today, copied into
the slot, and on completion the datagram is delivered through the
existing dispatch. Incomplete datagrams die by a **15 s timeout**
reaped from the RX task loop. Overlaps are refused (identical
duplicates tolerated). Every loss is counted, in three counters
that distinguish completion, policy refusal, and timeout.

## 3. Interception point and per-fragment flow

In `ipv4_input`, the inc-004 check is replaced by a call:

```c
    uint16_t frag = be16(ip + 6);
    if ((frag & 0x2000) || (frag & 0x1FFF)) {   /* MF set or offset != 0 */
        reasm_input(f, total, frag);
        return;
    }
```

Everything before that point is unchanged: length/version/IHL
validation, **per-fragment header-checksum verification** (a
fragment with a bad header checksum is a badck drop, never a
reassembly event), and the destination test (fragments for other
hosts never reach reassembly, as today). Everything after it is
unchanged for unfragmented traffic, which falls through byte-for-
byte as today. `reasm_input` runs in RX task context, like all of
net.c's input path.

`reasm_input(f, total, frag)`:
1. Extract key (src, dst, id, proto) from the header; payload =
   `ip + ihl`, payload_len = `total - ihl`; byte offset =
   `(frag & 0x1FFF) * 8`; mf = `frag & 0x2000`.
2. Malformed checks (each: drop the fragment, `stat_frag_drop++`,
   no slot touched): DF and MF both set; byte offset ≥
   REASM_MAX_BYTES; offset + payload_len > REASM_MAX_BYTES;
   a non-final fragment (mf set) whose payload_len is not a
   multiple of 8 (RFC 791 alignment rule).
3. Find the slot for the key. If none and a free slot exists,
   claim it (pinning src/dst/id/proto, the IHL of this fragment,
   the source MAC of this frame, deadline = now + TIMEOUT).
   If none and no slot is free: **refuse-new** — drop the
   fragment, `stat_frag_drop++` (§4.3).
4. Slot consistency checks (each: drop the WHOLE datagram, free
   the slot, `stat_frag_drop++`): this fragment's IHL differs from
   the pinned IHL; a total-length conflict (an MF=0 fragment
   implies total = offset + payload_len; a second, different
   implied total, or any fragment extending beyond the known
   total, is a conflict).
5. Overlap handling (§6): compute the fragment's unit range in
   the bitmap. Fully covered with identical bytes → ignore the
   fragment (no-op). Any other intersection with already-received
   units → drop the whole datagram, free the slot,
   `stat_frag_drop++`.
6. Copy the payload into the slot at its byte offset, mark the
   units, add newly covered bytes to `have_bytes`. If offset == 0,
   save the full IP header (ihl bytes) for delivery. If mf == 0,
   record `total_payload = offset + payload_len`.
7. Completion (§7): if the offset-0 fragment has arrived, the
   total is known, and `have_bytes == total_payload`, deliver and
   free the slot.

## 4. State and strict memory bounds

### 4.1 The numbers
| Bound | Value | Reason |
|---|---|---|
| Concurrent incomplete datagrams (slots) | **4** | Matches the stack's scale (TCP_MAX_CONN 4, ARP 8). Fragmentation is exceptional traffic here; 4 in flight is generous. |
| Per-datagram payload cap (REASM_MAX_BYTES) | **16,384 B** | >10× the largest datagram this stack has ever carried (≤1,064 B payload, 1,500 MTU); covers any plausible test (an 8 KiB datagram in six 1,472 B fragments) while keeping static cost bounded. (Open question 1: 8,192 halves the cost; design recommends 16,384 for headroom.) |
| Per-datagram fragment cap | **32** | With the byte cap, count alone cannot be the memory vector; 32 is ~5× what the byte cap needs at minimum useful fragment sizes and stops bookkeeping abuse. |
| Per-slot storage | 16,384 data + 256 bitmap + 60 header + ~40 key/state ≈ **16.7 KB** | Bitmap is one bit per 8-byte unit: 16,384/8 = 2,048 bits = 256 B. |
| Global ceiling | 4 slots ≈ **67 KB, all static** | See 4.2. |
| Timeout | **1,500 ticks (15 s)** | §5. |

### 4.2 Where the memory lives — and why static
Reassembly storage is **static arrays in net.c**, like the ARP
cache, the TCP table, and every other net.c structure. It is NOT
kmalloc'd: the kernel heap's kfree is a no-op, so any per-datagram
allocation would leak permanently — disqualifying on its own. It
is NOT PMM frames: kernel statics sit in the kernel image inside
the 16 MiB identity-mapped boot reserve. Expressed against the
PMM for scale: 67 KB ≈ 17 frames of the 65,504 total (0.026%),
drawn from a pool the PMM does not manage. The ceiling is a
compile-time constant; **no input from the wire can make
reassembly hold more than 67 KB, ever.** That sentence is the
security core of the design and the first thing the tests prove
(§8, flood case).

### 4.3 Eviction policy: refuse-new
When all 4 slots are busy, a fragment for a NEW key is dropped
and counted; existing slots are never evicted early.
- Against evict-oldest: an attacker who can fill the table can
  also flush it — four junk first-fragments would kill any
  legitimate in-progress datagram at will. Eviction converts a
  bounded resource into an attack amplifier.
- The cost of refuse-new is slot squatting: 4 junk fragments deny
  reassembly service for at most one timeout (15 s). That is the
  strictly weaker attack, it is bounded, and it is observable
  (frag_drop moves). Legitimate in-tree senders (the test peers,
  LAN hosts) are not in an adversarial relationship with the
  stack; where they are, 15 s of degraded fragment service —
  with unfragmented traffic completely unaffected — is the right
  price for never letting the wire destroy state it did not
  create.

## 5. Timeout and reaper

- Each slot carries `deadline = timer_ticks() + 1500` set at claim
  and NOT refreshed by subsequent fragments. (Refreshing would let
  a one-fragment-per-14 s drip keep a slot forever; the datagram's
  lifetime is a property of the datagram, not of its last
  fragment. 15 s is ~4 orders of magnitude beyond this link's
  fragment inter-arrival times — fragments of one datagram arrive
  back-to-back — while halving the squat window of the common
  30 s default. Open question 2.)
- `reasm_tick()` runs in `net_rx_task` beside `net_dhcp_tick()` /
  `net_tcp_retransmit()` / `net_tcp_server_tick()` — task context,
  wrap-safe unsigned tick comparison, frees any slot past its
  deadline (`stat_frag_to++` per expired datagram). Cadence: the
  loop iterates on every frame arrival and at worst every 50 ticks
  idle, so expiry granularity is ≤ 0.5 s against a 15 s budget.
- No ICMP Time Exceeded is generated for an expired datagram.
  Deliberate: the counter is the observability, and emitting ICMP
  errors toward the sender of an incomplete datagram is
  reflection surface bought for no in-tree consumer.

## 6. Overlap policy: refuse, with identical-duplicate tolerance

- A fragment whose byte range is **fully covered** by already-
  received units AND whose bytes are **identical** to what is
  stored is ignored (a bounded memcmp over the overlap). A
  duplicated frame on the wire — the one benign overlap that
  actually occurs — is then harmless.
- **Any other overlap drops the whole datagram** (slot freed,
  `stat_frag_drop++`): partial overlaps, and same-range fragments
  with differing bytes, are both refused.
- Why not first-wins or last-wins (keep the datagram, pick a
  copy)? Both force the stack to choose which of two conflicting
  byte streams the transport layer sees — the classic
  insertion/evasion ambiguity. There is no legitimate producer of
  conflicting overlaps in this stack's world (outbound never
  fragments; in-tree peers fragment honestly), so the ambiguity
  buys nothing and the refusal is deterministic and exactly
  countable in tests. Refusal also matches the kernel's standing
  posture: every other ambiguity in this input path (bad checksum,
  out-of-window RST, wrong-ID DNS) is refused and counted, never
  resolved by preference.
- (Open question 4: refuse-on-any-overlap including identical
  duplicates is the stricter alternative; the design recommends
  the tolerance above, argued here.)

## 7. Delivery into the post-Phase-20 stack

On completion, the slot assembles a frame-shaped delivery buffer
(its own static storage, 14 + 60 + 16,384 B worst case — part of
the 67 KB ceiling accounting in §4.1 via the data array):

1. Ethernet header: dst = our MAC, src = the source MAC stored at
   slot claim (from the first-arriving fragment's frame — used
   only as the reply destination, the same trust level as
   arp_learn's existing any-sender learning), type 0x0800.
2. IP header: the saved offset-0 header, patched — total length =
   ihl + total_payload, flags/offset = 0 (DF preserved as sent),
   header checksum recomputed.
3. Payload: the reassembled bytes.
4. `arp_learn(src, stored MAC)` — exactly once per completed
   datagram, at the point an unfragmented datagram would have
   taught the cache (fragments never teach it early; a datagram
   that never completes never teaches it at all).
5. Dispatch through the same tail ipv4_input uses today —
   `icmp_input` / `udp_input` / `tcp_input` with the assembled
   frame. The implementation extracts that tail into a helper
   both paths call; the three input functions are not modified.

Behaviour under the fd/socket model is then automatic: a
reassembled UDP datagram lands in the bound socket's queue
exactly like an unfragmented one, and the existing downstream
caps remain the backstops they already are — the socket queue's
1,024 B payload truncation, the echo path's 2,014 B segment
check, TCP's own receive caps. Reassembly widens what can ARRIVE
at those paths (up to the 16,384 B cap); it changes none of their
rules. Broadcast-destined fragments follow the same path (they
pass the existing destination test today). A reassembled ICMP
echo request is answered like any other.

One designed-out class, stated explicitly: the **tiny-fragment**
attack (a first fragment too short to hold the transport header,
aimed at filters that inspect only the first fragment) does not
exist here, because nothing is ever dispatched from a partial
datagram — dispatch sees only complete datagrams, whole headers
and all.

## 8. Counters and observability

The `stat_*` family grows by two, with the same append-only
netstat discipline as inc-004 (fields appended at the end of
`netstat_out`, all duplicated definitions updated, hello.c
prints them):

- `stat_frag_drop` (existing): policy refusals only — malformed
  fragments, consistency failures, overlaps, no-slot refuse-new,
  over-cap. (Semantics narrow slightly vs inc-004: fragments are
  no longer dropped merely for being fragments.)
- `stat_frag_ok` (new, netstat `fragok=`): completed datagrams
  delivered.
- `stat_frag_to` (new, netstat `fragto=`): datagrams expired by
  the reaper.

Every fragment outcome is attributable to exactly one counter,
which is what makes the adversarial tests below assertable as
exact deltas rather than impressions. (Open question 3: folding
timeouts into frag_drop instead is the one-counter alternative;
the design recommends three for attribution.)

## 9. Test plan

All tests are fault-peer tests in the established mould (raw-
frame Python peer, guest evidence through netstat counters and
delivered payloads, exact deltas). The suite's net solos
(test_net, test_ping, test_dhcp, test_udp, test_netids,
test_arpage, test_badptr2, test_netbadptr) must stay green
unmodified; the suite total stays 88 with one replacement:

- **test_fragdrop.sh → REPLACED by test_fragreasm.sh** (peer
  renamed to match). The refusal semantics it pinned no longer
  exist; converting it in place keeps one fragment test in the
  suite. Its surviving sub-assertions move across: an incomplete
  datagram is never dispatched (the old form-(b) crafted fragment
  — a non-first fragment whose payload is a complete datagram —
  now proves this as a reassembly case: nothing is delivered, and
  the datagram later expires by timeout), and the unfragmented
  control is delivered.
- Cases in the new test (each with its counter contract):
  1. **Happy path, out of order:** a UDP datagram to echo port 7
     in 3 fragments sent middle, last, first → echoed payload
     byte-exact; frag_ok +1, frag_drop +0.
  2. **Interleaved datagrams:** fragments of two datagrams
     (different ids) alternated → both complete, payloads
     unmixed; frag_ok +2.
  3. **Identical duplicate:** a fragment sent twice verbatim →
     datagram completes; frag_ok +1, frag_drop +0.
  4. **Conflicting overlap:** a fragment, then a same-range
     fragment with different bytes → nothing delivered;
     frag_drop +1; a subsequent honest datagram still completes
     (the table is not poisoned).
  5. **Partial overlap:** fragments [0..16) then [8..24) →
     dropped; frag_drop +1, nothing delivered.
  6. **Incomplete + timeout:** first fragment only → nothing
     delivered; after 15 s + margin, frag_to +1; the slot is
     reusable (a complete datagram then succeeds).
  7. **Flood / slot exhaustion:** 4 junk first-fragments (distinct
     keys) fill the table → a 5th, legitimate datagram is
     refuse-new (frag_drop moves, nothing delivered); after the
     timeout frees the slots, the same legitimate datagram
     completes. This is the memory-bound proof in test form: the
     wire cannot make the kernel hold more than the ceiling, and
     service recovers by itself.
  8. **Over-cap fragment:** a fragment whose offset+length
     exceeds 16,384 → dropped (frag_drop +1), no slot claimed.
  9. **Misaligned non-final fragment:** payload length 7 with MF
     set → dropped (frag_drop +1).
  10. **Conflicting totals:** two MF=0 fragments for one key
      implying different totals → datagram dropped (frag_drop +1).
- Host-side unit coverage: none proposed — the reassembly logic
  is net.c-internal and stateful across the RX loop; the peer
  tests exercise it through the real stack, which is the house
  pattern for this subsystem (cf. TCP fault peer, Phase 15).

## 10. Implementation shape (for the coming briefs)

Suggested split, each its own verified increment:
- inc-002: slot table + interception + happy-path delivery +
  counters (cases 1–3).
- inc-003: refusal completeness — overlap, malformed, over-cap,
  conflicting totals (cases 4, 5, 8, 9, 10).
- inc-004: timeout/reaper + flood behaviour (cases 6, 7), suite
  re-run, milestone to the Reviewer.
Bounds and constants live in one place in net.c, named
( REASM_SLOTS, REASM_MAX_BYTES, REASM_MAX_FRAGS,
REASM_TIMEOUT_TICKS ), each with the reason in a comment, in the
house style of ARP_TTL_TICKS (inc-003).

## 11. Open questions for the manager

1. REASM_MAX_BYTES: 16,384 (recommended) or 8,192 (halves static
   cost to ~34 KB, still 5× any in-tree datagram)?
2. Timeout: 15 s (recommended) or 30 s (Linux-like; doubles the
   squat window and the timeout test's wall time)?
3. Counters: three (frag_drop / frag_ok / frag_to, recommended
   for exact test attribution) or fold timeouts into frag_drop?
4. Overlap: identical-duplicate tolerance (recommended) or
   refuse-on-any-overlap, strictly?
5. Slot count 4: agreed as the stack-scale default, or should
   the flood bound be demonstrated against a different number?
