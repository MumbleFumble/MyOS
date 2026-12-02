#pragma once

#include <stdint.h>

/* EFAULT: a syscall's user pointer was refused by the
 * validated copy layer (Phase 17 inc.3): the range is not
 * wholly present, user-accessible memory in the caller's
 * own address space. -3 collides with no existing return
 * in the tree (flat -1; E_WOULDBLOCK is -2). Mirrored for
 * user programs in src/lib/syscall.h. */
#define EFAULT (-3)

/* Syscall numbers */
#define SYS_WRITE   1   /* write(fd, buf, count)  -> bytes written */
#define SYS_EXIT    2   /* exit(status)           -> does not return */
#define SYS_READ    3   /* read(fd, buf, count)   -> bytes read     */
#define SYS_SBRK    4   /* sbrk(increment)        -> old break addr */
#define SYS_CLEAR   5   /* clear()                -> 0              */
#define SYS_GETPID  6   /* getpid()               -> current pid    */
#define SYS_WAIT    7   /* wait(pid)              -> child exit code */
#define SYS_EXEC    8   /* exec(name)             -> child pid      */
#define SYS_OPEN    9   /* open(path)             -> fd             */
#define SYS_CLOSE   10  /* close(fd)              -> 0              */
#define SYS_READDIR 11  /* readdir(index, namebuf)-> 0 or -1        */
#define SYS_TIME      12  /* time(rtc_time_t *buf)       -> 0          */
#define SYS_TELEMETRY 13  /* telemetry(buf, max_tasks)   -> task count */
#define SYS_SETPOLICY 14  /* setpolicy(index)            -> 0 or -1   */
#define SYS_TELEMETRY_DRAIN 15  /* telemetry_drain(buf, max) -> records  */
#define SYS_PF_DRAIN 16  /* pf_drain(buf, max) -> fault records      */
#define SYS_PF_SETPOLICY 17  /* pf_setpolicy(index) -> 0 or -1      */
#define SYS_IO_DRAIN 18  /* io_drain(buf, max) -> I/O records       */
#define SYS_BCACHE_STAT 19  /* bcache_stat(hits_out, misses_out) */
#define SYS_PREFETCH_POLICY 20  /* prefetch_policy(idx) -> 0/-1 */
#define SYS_ACCESS_DRAIN 21  /* access_drain(buf, max) -> demand access records */
#define SYS_DMA_STAT 22  /* dma_stat(dma_out, err_out, pio_out) */
#define SYS_WSTAT 23  /* wstat(dma_out, err_out, pio_out) - write path */
#define SYS_RAW_SECTOR 24  /* raw_sector(idx, buf, is_write) - scratch-area test hook */
#define SYS_BCACHE_SYNC 25  /* bcache_sync() -> 0 or -1 */
#define SYS_FCREATE 26     /* fcreate(path) -> fd (create/truncate) */
#define SYS_NETSTAT 27     /* netstat(out) -> 0 (Phase 7) */
#define SYS_NETSEND 28     /* netsend() -> 0 or -1 (Phase 7 test frame) */
#define SYS_PING 29        /* ping(ip_ptr, seq) -> rtt ticks or -1 (Phase 7) */
#define SYS_DHCP 30        /* dhcp(out_ptr) -> 0 or -1 (Phase 8) */
#define SYS_NSLOOKUP 31    /* nslookup(name, server_or_0, out4):
                              * 0 ok, -3 EFAULT, -4 NXDOMAIN,
                              * -5 no record, -6 timeout, -1 other
                              * (Phase 9; outcomes Phase 19 inc.4) */
#define SYS_TCPECHO 32     /* RETIRED (Phase 20 inc.8): dispatch returns -1, the tree's ENOSYS shape; TCP clients live in the socket-fd model (SYS_CONNECT) */
#define SYS_PFWEIGHTS 33   /* pfweights(mode, out) -> 0 or -1 (Phase 10) */
#define SYS_FUNLINK 34     /* funlink(path) -> 0 or -1 (Phase 11) */
#define SYS_FRENAME 35     /* frename(old, new) -> 0 or -1 (Phase 11) */
#define SYS_TCPLISTEN 36   /* RETIRED (Phase 20 inc.9): dispatch returns -1 (ENOSYS shape); listeners live in the socket-fd model (SYS_LISTEN) */
#define SYS_TCPACCEPT 37   /* RETIRED (Phase 20 inc.9): dispatch returns -1 (ENOSYS shape); see SYS_ACCEPT */
#define SYS_TCPSRV_CLOSE 38 /* RETIRED (Phase 20 inc.9): dispatch returns -1 (ENOSYS shape); close is the fd path */
#define SYS_TCPSRV_SEND 39 /* RETIRED (Phase 20 inc.9): dispatch returns -1 (ENOSYS shape); see SYS_WRITE on a stream fd */
#define SYS_TCPSRV_RECV 40 /* RETIRED (Phase 20 inc.9): dispatch returns -1 (ENOSYS shape); see SYS_READ on a stream fd */
#define SYS_DF 41          /* df(out) -> 0 or -1 (Phase 13) */
#define SYS_BCACHE_PROBE 42 /* bcache_probe(lba) -> state bits (Phase 13) */
#define SYS_DUP2 43        /* dup2(oldfd, newfd) -> newfd or -1 (Phase 14) */
#define SYS_EXEC_INHERIT 45 /* exec_inherit(name, cmdline, map) -> child pid */
#define SYS_PIPE 44        /* pipe(fds_out) -> 0 or -1 (Phase 14) */
#define SYS_KILL 46        /* kill(pid, sig) -> 0 or -1 (Phase 18) */

/* Signal vocabulary (Phase 18 inc.3): the only signals
 * SYS_KILL accepts. POSIX numbers. Every one of them
 * terminates the target in this phase -- there are no
 * handlers, no masks and no stop/continue. Mirrored in
 * src/lib/syscall.h. */
#define SIGINT   2
#define SIGKILL  9
#define SIGTERM 15
#define SYS_GETPGID 47       /* getpgid(pid) -> pgid or -1 (Phase 18) */
#define SYS_SETPGID 48       /* setpgid(pid, pgid) -> 0 or -1 (Phase 18) */
#define SYS_SETFG 49         /* setfg(pgid) -> 0 or -1: record the console
                              * foreground group for Ctrl-C (Phase 18) */
#define SYS_TRYWAIT 50       /* trywait(pid) -> exit code, -2 if still
                              * running, -1 if not the caller's child
                              * (Phase 18: shell job reaping) */
#define SYS_UDPSEND 51       /* RETIRED (Phase 20 inc.7): dispatch
                              * returns -1 (ENOSYS shape); UDP lives in
                              * the socket-fd model (SYS_SENDTO) */
#define SYS_UDPRECV 52       /* RETIRED (Phase 20 inc.7): dispatch
                              * returns -1 (ENOSYS shape); see
                              * SYS_RECVFROM */
#define SYS_DNSQUERY 53      /* dnsquery(name, server_or_0, args):
                              * string length on success, -3 EFAULT,
                              * -4 NXDOMAIN, -5 no record, -6 timeout,
                              * -1 other (incl. unsupported qtype and
                              * a result that does not fit cap; out is
                              * written only on success, whole)
                              * (Phase 19 inc.5) */
#define SYS_PMMSTAT 55       /* pmmstat(out): free/total page
                              * counts (Phase 20 inc.3) */
#define SYS_SOCKET 56        /* socket(domain, type, protocol) -> fd
                              * or -1 (Phase 20 inc.7: UDP only) */
#define SYS_BIND 57          /* bind(fd, port) -> 0 or -1
                              * (Phase 20 inc.7) */
#define SYS_SENDTO 58        /* sendto(fd, ip, args) -> bytes sent
                              * or -1, EFAULT on a bad pointer
                              * (Phase 20 inc.7) */
#define SYS_RECVFROM 59      /* recvfrom(fd, args) -> bytes received,
                              * -2 E_WOULDBLOCK on a non-blocking
                              * socket's empty queue, EFAULT on a
                              * bad pointer (Phase 20 inc.7) */
#define SYS_CONNECT 60       /* connect(fd, ip, args) -> 0 on an
                              * established stream connection, -1 on
                              * failure, -2 when a non-blocking
                              * description's handshake is still in
                              * flight, EFAULT on a bad pointer
                              * (Phase 20 inc.8) */
#define SYS_LISTEN 61        /* listen(fd, backlog) -> 0 or -1:
                              * marks a bound stream socket as a
                              * listener (Phase 20 inc.9) */
#define SYS_ACCEPT 62        /* accept(fd, out) -> new fd for the
                              * next queued connection, -2 on a
                              * non-blocking listener's empty
                              * queue, EFAULT on a bad out pointer
                              * (Phase 20 inc.9) */

/* Socket constants (Phase 20 inc.7), mirrored in
 * src/lib/syscall.h. SOCK_NONBLOCK is a bit in the
 * type argument: it sets O_NONBLOCK on the open
 * file description at creation. */
#define AF_INET      2
#define SOCK_STREAM  1
#define SOCK_DGRAM   2
#define SOCK_NONBLOCK 0x800

struct sendto_args {
    unsigned short dst_port;
    const void *data;
    unsigned int len;
};
struct recvfrom_args {
    void *buf;
    unsigned int cap;
    unsigned char src_ip[4];
    unsigned short src_port;
};
struct connect_args {
    unsigned short port;
};
#define SYS_DFPROBE 54       /* dfprobe(): deliberate double
                              * fault for the #DF/IST proof;
                              * never returns (the machine
                              * halts in the #DF handler)
                              * (Phase 20 inc.2) */

/* Scheduling policy indices for SYS_SETPOLICY */
#define SCHED_POLICY_RR  0   /* round-robin (default)   */
#define SCHED_POLICY_WF  1   /* weighted-fair           */
#define SCHED_POLICY_ML  2   /* learned (linear model)  */

/* fd values */
#define FD_STDIN    0
#define FD_STDOUT   1
#define FD_STDERR   2

/*
 * Install int 0x80 trap gate in the IDT (DPL=3 so ring-3 code can invoke it).
 */
void syscall_init(void);

/*
 * Called from isr80.S with the syscall number and first three arguments.
 * Returns the syscall return value in RAX.
 */
int64_t syscall_dispatch(uint64_t nr, uint64_t arg1, uint64_t arg2, uint64_t arg3);
