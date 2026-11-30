#include <stdint.h>
#include "exceptions.h"
#include "idt.h"
#include "port_io.h"
#include "../mem/vmm.h"
#include "../mem/pmm.h"
#include "timer.h"
#include "../proc/sched.h"

#include "gdt.h"

extern void pf_stub(void);
extern void exc8_stub(void);
extern void df_probe_trigger(void);
extern void exc0_stub(void);
extern void exc1_stub(void);
extern void exc6_stub(void);
extern void exc12_stub(void);
extern void exc13_stub(void);

static void fault_kill_current(void);

/* -----------------------------------------------------------------------
 * Demand-paged user region (Phase 2, increment 2).
 *
 * Pages in [DEMAND_BASE, DEMAND_BASE + DEMAND_PAGES*4K) are never mapped
 * up front. The first touch of each page raises #PF (not-present, from
 * ring 3); the handler allocates a zeroed frame and maps it, then
 * returns so the faulting instruction re-executes and succeeds.
 *
 * DEMAND_BASE = 0x20000000000 (2TB): clear of user ELFs (1TB),
 * the user stack (1TB+16MB), and the inc.1 probe address (5TB).
 * ----------------------------------------------------------------------- */
#define DEMAND_BASE  0x20000000000UL
#define DEMAND_PAGES 16UL

/* Frame table for the demand region (Phase 2, increment 4).
 * The region may hold at most DEMAND_QUOTA frames; a fault needing
 * a fifth frame evicts a victim chosen by the active policy.
 * NOTE: the table is global, so two tasks sharing the demand region
 * would share the quota. Fine for now; per-task quotas are future work. */
static struct demand_frame demand_frames[DEMAND_QUOTA];
static uint64_t demand_seq = 0;
static uint32_t page_fault_count[16];  /* indexed by page in demand region */
static struct pf_policy *active_pf_policy = &pf_policy_fifo;

void pf_set_policy(struct pf_policy *p)
{
    if (p && p->pick_victim)
        active_pf_policy = p;
}

uint64_t pf_current_seq(void)
{
    return demand_seq;
}

/* COM1 was initialised by kernel_main's serial_init(); reuse the port. */
static void exc_putchar(char c)
{
    while (!(inb(0x3F8 + 5) & 0x20)) { }
    outb(0x3F8, (uint8_t)c);
}

static void exc_puts(const char *s)
{
    while (*s) exc_putchar(*s++);
}

static void exc_puthex64(uint64_t v)
{
    exc_puts("0x");
    for (int i = 15; i >= 0; i--) {
        uint8_t n = (v >> (i * 4)) & 0xF;
        exc_putchar(n < 10 ? (char)('0' + n) : (char)('A' + n - 10));
    }
}

static void zero_frame(uint64_t phys)
{
    /* PMM frames live in the identity-mapped region: phys == virt. */
    uint8_t *p = (uint8_t *)phys;
    for (uint64_t i = 0; i < PAGE_SIZE; i++)
        p[i] = 0;
}

/*
 * Page-fault handler (Phase 2, increment 2: demand paging).
 *
 * Prints the faulting address (CR2) and the decoded error code. If the
 * fault is a not-present access from ring 3 inside the demand region,
 * it allocates a zeroed frame, maps it into the *faulting* address
 * space (the interrupt did not switch CR3, so vmm_current_cr3() is the
 * faulting process's), and returns -- pf_stub's iretq re-executes
 * the faulting instruction, which now succeeds. Anything else
 * (protection fault, supervisor fault, address outside the demand
 * region) still halts, exactly as in increment 1.
 */
/* -----------------------------------------------------------------------
 * Fault telemetry ring (Phase 2, increment 3).
 *
 * Records every #PF: tick, CR2, error code, faulting pid, and whether
 * the handler resolved it via demand-mapping. Drained by SYS_PF_DRAIN.
 * ----------------------------------------------------------------------- */
static struct pf_record pf_ring[PF_TRACE_RING_SIZE];
static uint32_t pf_head  = 0;   /* index of oldest record */
static uint32_t pf_count = 0;   /* number of valid records */

static void pf_trace_record(uint64_t cr2, uint64_t err_code, int resolved)
{
    uint32_t pid = 0;
    if (err_code & 0x4) {  /* user-mode fault: attribute to current task */
        struct task *t = sched_current_task();
        if (t) pid = t->pid;
    }

    __asm__ volatile("cli");
    uint32_t slot;
    if (pf_count < PF_TRACE_RING_SIZE) {
        slot = (pf_head + pf_count) % PF_TRACE_RING_SIZE;
        pf_count++;
    } else {
        /* Ring full: overwrite oldest. */
        slot = pf_head;
        pf_head = (pf_head + 1) % PF_TRACE_RING_SIZE;
    }
    pf_ring[slot].tick      = (uint64_t)timer_ticks();
    pf_ring[slot].cr2       = cr2;
    pf_ring[slot].err_code  = err_code;
    pf_ring[slot].pid       = pid;
    pf_ring[slot].resolved  = (uint32_t)resolved;
    __asm__ volatile("sti");
}

int pf_trace_drain(struct pf_record *buf, int max)
{
    if (!buf || max <= 0)
        return 0;

    __asm__ volatile("cli");
    uint32_t n = pf_count < (uint32_t)max ? pf_count : (uint32_t)max;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t slot = (pf_head + i) % PF_TRACE_RING_SIZE;
        buf[i] = pf_ring[slot];
    }
    pf_head   = (pf_head + n) % PF_TRACE_RING_SIZE;
    pf_count -= n;
    __asm__ volatile("sti");

    return (int)n;
}

void page_fault_handler(uint64_t err_code)
{
    uint64_t cr2;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    /* Telemetry: record before deciding. Resolved iff we will demand-map. */
    uint64_t page0 = cr2 & ~(PAGE_SIZE - 1);
    int will_resolve = (!(err_code & 0x1)) && (err_code & 0x4) &&
                     (page0 >= DEMAND_BASE) &&
                     (page0 < DEMAND_BASE + DEMAND_PAGES * PAGE_SIZE);
    pf_trace_record(cr2, err_code, will_resolve);

    exc_puts("\r\n[pf] PAGE FAULT cr2=");
    exc_puthex64(cr2);
    exc_puts(" err=");
    exc_puthex64(err_code);
    exc_puts(" (");
    exc_puts((err_code & 0x1) ? "protection" : "not-present");
    exc_puts((err_code & 0x2) ? " write" : " read");
    exc_puts((err_code & 0x4) ? " user" : " supervisor");
    if (err_code & 0x8)  exc_puts(" reserved-bit");
    if (err_code & 0x10) exc_puts(" instr-fetch");
    exc_puts(")\r\n");

    uint64_t page = cr2 & ~(PAGE_SIZE - 1);
    int not_present = !(err_code & 0x1);
    int user_mode   = (err_code & 0x4) != 0;
    int in_region   = (page >= DEMAND_BASE) &&
                    (page < DEMAND_BASE + DEMAND_PAGES * PAGE_SIZE);

    if (not_present && user_mode && in_region) {
        uint64_t cr3 = vmm_current_cr3();

        /* Find a free frame-table slot. */
        int slot = -1;
        for (int i = 0; i < DEMAND_QUOTA; i++) {
            if (demand_frames[i].virt == 0) { slot = i; break; }
        }

        uint64_t frame;
        if (slot < 0) {
            /* Quota exhausted: ask the policy for a victim. */
            int victim = active_pf_policy->pick_victim(demand_frames,
                                                       DEMAND_QUOTA);
            if (victim < 0) {
                exc_puts("[pf] eviction policy found no victim - halting\r\n");
                goto halt;
            }
            /* Victim belongs to the faulting address space (see note
             * on the global table); unmap it here. */
            exc_puts("[pf] evicting page ");
            exc_puthex64(demand_frames[victim].virt);
            exc_puts("\r\n");
            vmm_unmap_page(demand_frames[victim].virt);
            frame = demand_frames[victim].phys;  /* reuse the frame */
            slot = victim;
        } else {
            frame = pmm_alloc_page();
            if (!frame) {
                exc_puts("[pf] demand-map OOM - halting\r\n");
                goto halt;
            }
        }

        zero_frame(frame);
        vmm_map_page_in(cr3, frame, page,
                        PAGE_PRESENT | PAGE_RW | PAGE_USER);
        uint32_t pidx = (uint32_t)((page - DEMAND_BASE) / PAGE_SIZE);
        uint32_t freq = ++page_fault_count[pidx];
        demand_frames[slot].virt = page;
        demand_frames[slot].phys = frame;
        demand_frames[slot].seq  = demand_seq++;
        demand_frames[slot].cr3  = cr3;
        demand_frames[slot].freq = freq;
        exc_puts("[pf] demand-mapped page ");
        exc_puthex64(page);
        exc_puts(" <- frame ");
        exc_puthex64(frame);
        exc_puts("\r\n");
        /* Return: iretq re-executes the faulting instruction. */
        return;
    }

    /* Phase 17 inc.2: a USER-mode fault that the demand
     * path did not resolve kills the faulting task with
     * EXIT_FAULT; the kernel and every other task run on.
     * Supervisor faults (including bad syscall pointers at
     * CPL0, which are the copy_from/to_user step's problem)
     * keep the halt below. */
    if (user_mode) {
        exc_puts("[pf] user fault outside demand region - killing faulting task\r\n");
        fault_kill_current();
    }

    exc_puts("[pf] outside demand region or unrecoverable - halting\r\n");

halt:
    __asm__ volatile("cli");
    for (;;) __asm__ volatile("hlt");
}

/* Phase 17 inc.2: terminate the current task through the
 * ordinary exit machinery with the distinctive fault exit
 * code, so a parent waiting in SYS_WAIT collects
 * EXIT_FAULT. Called only for faults taken from ring 3,
 * with IRQs off (exception gate); never returns. The
 * task's fds ARE torn down (Phase 18 inc.2, like every
 * death path); its address space is not reclaimed (the
 * parked lifecycle residual; pool sizing absorbs it). */
static void fault_kill_current(void)
{
    struct task *t = sched_current_task();
    if (t) t->exit_code = EXIT_FAULT;
    if (t) fd_teardown_task(t);
    sched_current_exit();
    for (;;) __asm__ volatile("hlt");
}

/* Generic CPU-exception handler (Phase 17 inc.2), entered
 * from exc_stubs.S for vectors 0 (#DE), 1 (#DB), 6 (#UD),
 * 12 (#SS) and 13 (#GP). cs is the interrupted context's
 * CS from the CPU frame: RPL 3 means the exception was
 * taken from ring 3 and the task is killed with
 * EXIT_FAULT; RPL 0 keeps the historical halt (previously
 * these vectors had no gate at all and escalated to a
 * triple fault / reset). Never returns. */
void exception_handler(uint64_t vec, uint64_t err, uint64_t cs)
{
    exc_puts("\r\n[exc] vector ");
    exc_puthex64(vec);
    exc_puts(" err=");
    exc_puthex64(err);
    exc_puts(" cs=");
    exc_puthex64(cs);
    if ((cs & 3) != 0) {
        exc_puts(" - killing faulting task\r\n");
        fault_kill_current();
    }
    exc_puts(" - kernel exception, halting\r\n");
    __asm__ volatile("cli");
    for (;;) __asm__ volatile("hlt");
}

/* Phase 20 inc.2: the dedicated #DF stack (IST1). 4 KiB:
 * the handler only formats one diagnostic line through the
 * exc_puts/exc_puthex64 path (small fixed frames, no
 * recursion, no blocking) and halts, so a single page is
 * ample — the same order as the stacks the other exception
 * handlers already run on. It lives in BSS: always mapped,
 * never demand-paged, and independent of whatever stack
 * state provoked the fault. */
static uint8_t df_stack[4096] __attribute__((aligned(16)));

/* #DF handler (Phase 20 inc.2), entered from exc8_stub on
 * the IST1 stack with the CPU frame's fields. A double
 * fault means exception delivery itself failed; the
 * interrupted context is unrecoverable by construction, so
 * the Phase 17 ring-0 policy applies unconditionally:
 * print the fault state and halt cleanly. Never returns. */
void double_fault_handler(uint64_t vec, uint64_t err, uint64_t rip,
                          uint64_t cs, uint64_t rflags, uint64_t rsp)
{
    exc_puts("\r\n[df] DOUBLE FAULT vector=");
    exc_puthex64(vec);
    exc_puts(" err=");
    exc_puthex64(err);
    exc_puts(" rip=");
    exc_puthex64(rip);
    exc_puts(" cs=");
    exc_puthex64(cs);
    exc_puts(" rflags=");
    exc_puthex64(rflags);
    exc_puts(" rsp=");
    exc_puthex64(rsp);
    exc_puts(" - halting\r\n");
    __asm__ volatile("cli");
    for (;;) __asm__ volatile("hlt");
}

void exceptions_init(void)
{
    /* Vector 14 = #PF. 0x8E = present, ring 0, 64-bit interrupt gate. */
    idt_set_gate(14, (uint64_t)pf_stub, 0x08, 0x8E);
    /* Phase 20 inc.2: vector 8 (#DF) on IST1, so delivery
     * does not depend on the current stack at all — the
     * failure mode #DF exists for is a broken stack. */
    tss_set_ist1((uint64_t)(df_stack + sizeof(df_stack)));
    idt_set_gate_ist(8, (uint64_t)exc8_stub, 0x08, 0x8E, 1);
    /* Phase 17 inc.2: user-reachable CPU exceptions share
     * the kill-the-task path (see exception_handler). */
    idt_set_gate(0,  (uint64_t)exc0_stub,  0x08, 0x8E);
    idt_set_gate(1,  (uint64_t)exc1_stub,  0x08, 0x8E);
    idt_set_gate(6,  (uint64_t)exc6_stub,  0x08, 0x8E);
    idt_set_gate(12, (uint64_t)exc12_stub, 0x08, 0x8E);
    idt_set_gate(13, (uint64_t)exc13_stub, 0x08, 0x8E);
}
