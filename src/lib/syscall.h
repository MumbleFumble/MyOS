#pragma once

/* Syscall numbers — must match kernel's sys/syscall.h */
#define SYS_WRITE  1
#define SYS_EXIT   2
#define SYS_READ   3
#define SYS_SBRK   4
#define SYS_CLEAR  5
#define SYS_GETPID 6
#define SYS_WAIT   7
#define SYS_EXEC   8
#define SYS_OPEN   9
#define SYS_CLOSE  10
#define SYS_READDIR   11
#define SYS_TIME      12
#define SYS_TELEMETRY 13
#define SYS_SETPOLICY 14
#define SYS_TELEMETRY_DRAIN 15
#define SYS_PF_DRAIN 16
#define SYS_PF_SETPOLICY 17
#define SYS_IO_DRAIN 18
#define SYS_BCACHE_STAT 19
#define SYS_PREFETCH_POLICY 20
#define SYS_ACCESS_DRAIN 21

/* Policy indices for sys_setpolicy() */
#define SCHED_POLICY_RR  0   /* round-robin  */
#define SCHED_POLICY_WF  1   /* weighted-fair */
#define SCHED_POLICY_ML  2   /* learned */

/* Matches kernel rtc_time_t exactly */
typedef struct {
    unsigned char  seconds;
    unsigned char  minutes;
    unsigned char  hours;
    unsigned char  day;
    unsigned char  month;
    unsigned short year;
} sys_time_t;

/*
 * Per-task telemetry snapshot — mirrors kernel task_stat_t exactly.
 * Returned in bulk by sys_telemetry().
 */
typedef struct {
    unsigned int   pid;
    unsigned char  state;     /* 0=READY 1=RUNNING 2=DEAD 3=WAITING */
    unsigned char  _pad[3];
    char           name[16];
    unsigned long  total_ticks;
    unsigned long  wait_ticks;
    unsigned long  syscall_count;
    unsigned long  io_block_count;
} task_stat_t;               /* 56 bytes */


/*
 * Per-context-switch trace record -- mirrors kernel struct switch_record.
 * Drained in bulk by sys_telemetry_drain().
 */
typedef struct {
    unsigned int   pid;
    unsigned char  state;     /* 0=READY 1=RUNNING 2=DEAD 3=WAITING */
    unsigned char  _pad[3];
    unsigned long  total_ticks;
    unsigned long  wait_ticks;
    unsigned long  syscall_count;
    unsigned long  io_block_count;
} trace_task_snapshot_t;      /* 40 bytes */

typedef struct {
    unsigned long  tick;
    unsigned int   prev_idx;
    unsigned int   next_idx;
    unsigned int   task_count;
    unsigned int   _pad;
    trace_task_snapshot_t tasks[32];
} switch_record_t;            /* 1304 bytes */

/* File descriptors */
#define STDIN   0
#define STDOUT  1
#define STDERR  2

/* Raw syscall stubs (implemented in syscall.S) */
long sys_write(long fd, const void *buf, long count);
long sys_read(long fd, void *buf, long count);
void sys_exit(long status) __attribute__((noreturn));
long sys_kill(long pid, long sig);
long sys_getpgid(long pid);
long sys_setpgid(long pid, long pgid);

/* Syscall numbers for the process-group calls
 * (Phase 18 inc.4), mirroring src/kernel/sys/
 * syscall.h; the stubs in syscall.S embed them. */
#define SYS_GETPGID 47
#define SYS_SETPGID 48

long sys_setfg(long pgid);
#define SYS_SETFG 49

long sys_trywait(long pid);
#define SYS_TRYWAIT 50
#define SYS_UDPSEND 51
#define SYS_UDPRECV 52
#define SYS_DNSQUERY 53
#define SYS_DFPROBE 54
#define SYS_PMMSTAT 55
#define SYS_SOCKET 56
#define SYS_BIND 57
#define SYS_SENDTO 58
#define SYS_RECVFROM 59
#define SYS_CONNECT 60
#define SYS_LISTEN 61
#define SYS_ACCEPT 62

/* Socket constants (Phase 20 inc.7), mirrored in
 * the kernel header. SOCK_NONBLOCK sets O_NONBLOCK
 * on the description at creation. */
#define AF_INET      2
#define SOCK_STREAM  1
#define SOCK_DGRAM   2
#define SOCK_NONBLOCK 0x800
void *sys_sbrk(long increment);
void  sys_clear(void);
long  sys_getpid(void);
long  sys_wait(long pid);
long  sys_exec(const char *name, const char *cmdline);
long  sys_exec_inherit(const char *name, const char *cmdline, const long *map);
long  sys_open(const char *path);
long  sys_close(long fd);
long  sys_readdir(long index, char *name_buf);
long  sys_time(sys_time_t *buf);
long  sys_telemetry(task_stat_t *buf, long max_tasks);
long  sys_setpolicy(long index);
long  sys_telemetry_drain(switch_record_t *buf, long max_records);

/* Page-fault record -- mirrors kernel struct pf_record exactly. */
typedef struct {
    unsigned long  tick;
    unsigned long  cr2;
    unsigned long  err_code;
    unsigned int   pid;
    unsigned int   resolved;
} pf_record_t;               /* 32 bytes */

long sys_pf_drain(pf_record_t *buf, long max_records);

long sys_pf_setpolicy(long index);

/* I/O record -- mirrors kernel struct io_record exactly. */
typedef struct {
    unsigned long  tsc_start;
    unsigned long  tsc_end;
    unsigned int   lba;
    unsigned int   count;
    unsigned int   latency_us;
    int            result;
} io_record_t;               /* 32 bytes */

long sys_io_drain(io_record_t *buf, long max_records);
long sys_bcache_stat(unsigned long *hits, unsigned long *misses, unsigned long *dirty);
long sys_bcache_sync(void);
long sys_fcreate(const char *path);
/* Phase 7: network status + test-frame send. */
struct netstat_out {
    unsigned char mac[6];
    unsigned char present;
    unsigned char link;
    unsigned long rx_frames;
    unsigned long tx_frames;
    unsigned int arp_rx;
    unsigned int arp_tx;
    unsigned int icmp_rx;
    unsigned int icmp_tx;
    unsigned int udp_rx;
    unsigned int udp_tx;
    unsigned int irq_rx;
    unsigned char ip[4];
    unsigned char gw[4];
    unsigned int bad_cksum;
    unsigned int frag_drop;   /* Phase 21 inc.4: appended, offsets unchanged */
};
long sys_netstat(struct netstat_out *out);
long sys_netsend(void);
long sys_ping(const unsigned char *ip, unsigned short seq);
struct dhcp_out {
    unsigned char ip[4];
    unsigned char gw[4];
    unsigned char mask[4];
    unsigned char dns[4];
    unsigned int lease_secs;
    unsigned int renewals;
};
long sys_dhcp(struct dhcp_out *out);
struct tcpecho_args {
    const char *data;
    unsigned int len;
    unsigned int cap;
    char *out;
};
/* Phase 19: UDP datagrams. udpsend returns the source
 * port used (src_port 0 asks for an ephemeral one) or
 * -1; udprecv claims the port, waits for one datagram
 * and fills src_ip/src_port; both return EFAULT (-3)
 * on a bad pointer before anything is sent or claimed. */
struct udpsend_args {
    unsigned short dst_port;
    unsigned short src_port;
    const void *data;
    unsigned int len;
};
struct udprecv_args {
    void *buf;
    unsigned int cap;
    unsigned char src_ip[4];
    unsigned short src_port;
};
long sys_udpsend(const unsigned char *ip, struct udpsend_args *args);
long sys_udprecv(unsigned short port, struct udprecv_args *args);
/* Phase 20 inc.7: UDP socket fds. SYS_UDPSEND /
 * SYS_UDPRECV above are RETIRED (the kernel returns
 * the ENOSYS-shaped -1); the stubs remain so the
 * netbad battery can assert the retirement.
 * sendto returns the bytes sent or -1 (EFAULT -3 on
 * a bad pointer, before anything is sent); the
 * socket's source port is its bound port, or an
 * ephemeral one implicitly bound on first send.
 * recvfrom returns the bytes received, fills
 * src_ip/src_port, blocks while the queue is empty
 * unless the socket was created with SOCK_NONBLOCK
 * (then -2 E_WOULDBLOCK); EFAULT on a bad pointer
 * before anything is dequeued. */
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
long sys_socket(long domain, long type, long protocol);
long sys_bind(long fd, long port);
long sys_sendto(long fd, const unsigned char *ip, struct sendto_args *args);
long sys_recvfrom(long fd, struct recvfrom_args *args);
/* Phase 20 inc.8: TCP client socket fds. connect
 * returns 0 once the connection is established,
 * -1 on failure (a refused connect frees the
 * connection slot and leaves the fd unconnected),
 * -2 on a SOCK_NONBLOCK description whose
 * handshake is still in flight (the connection
 * stays attached and completes in the
 * background). Stream data then moves through
 * sys_read / sys_write / sys_close on the fd. */
struct connect_args {
    unsigned short port;
};
long sys_connect(long fd, const unsigned char *ip, struct connect_args *args);
long sys_listen(long fd, long backlog);
long sys_accept(long fd, struct tcpaccept_out *out);
struct pfweights_out {
    int w[13];
    unsigned int pos;
    unsigned int neg;
};
long sys_pfweights(unsigned int mode, struct pfweights_out *out);
struct df_out {
    unsigned int cap_sectors, free_sectors, records, live_records,
                 live_sectors, dead_records, dead_sectors;
};
struct pmmstat_out {
    unsigned int free_pages, total_pages;
};
long sys_pmmstat(struct pmmstat_out *out);
long sys_df(struct df_out *out);
long sys_bcache_probe(long lba);
long sys_dup2(long oldfd, long newfd);
/* Would-block sentinel for non-blocking pipe I/O: the call
 * cannot complete now but the fd is fine (pipe empty with a
 * writer still open, or full). Distinct from -1 (error) and
 * 0 (EOF). Mirrors E_WOULDBLOCK in the kernel's fd.h. */
#define E_WOULDBLOCK (-2)

/* Exit code a waiter collects for a task killed by the
 * kernel's fault path (Phase 17 inc.2). Mirrors EXIT_FAULT
 * in the kernel's sched.h. */
#define EXIT_FAULT 4000

/* Signal-death status band (Phase 18 inc.3): a task
 * terminated by SYS_KILL with signal sig collects
 * EXIT_SIGNAL_BASE + sig. Mirrors EXIT_SIGNAL_BASE in
 * src/kernel/proc/sched.h; replaces inc.2's
 * EXIT_KILLED 4001, which no path produces now. */
#define EXIT_SIGNAL_BASE 4096

/* Signal vocabulary for sys_kill (Phase 18 inc.3):
 * POSIX numbers, the only signals this kernel knows.
 * All terminate the target; there are no handlers. */
#define SIGINT   2
#define SIGKILL  9
#define SIGTERM 15

/* A core syscall's user pointer was refused by the
 * kernel's validated copy layer (Phase 17 inc.3). Mirrors
 * EFAULT in the kernel's syscall.h. */
#define EFAULT (-3)
long sys_pipe(long *fds_out);
long sys_funlink(const char *path);
long sys_frename(const char *old_path, const char *new_path);
struct tcpaccept_out {
    unsigned char ip[4];
    unsigned short port;
    unsigned short _pad;
};
long sys_tcplisten(long port);
long sys_tcpaccept(struct tcpaccept_out *out);
long sys_tcpsrv_close(void);
long sys_tcpsrv_send(const void *data, long len);
long sys_tcpsrv_recv(void *out, long cap);
long sys_tcpecho(const unsigned char *ip, unsigned short port,
                 struct tcpecho_args *args);
/* sys_nslookup outcomes (Phase 19 inc.4): 0 success,
 * EFAULT -3 bad pointer, -1 other failure. */
#define NS_NXDOMAIN (-4)   /* the name does not exist */
#define NS_NORECORD (-5)   /* no A record at the end of the chain */
#define NS_TIMEOUT  (-6)   /* no completing response in ~4 s */
long sys_nslookup(const char *name, const unsigned char *server,
                  unsigned char out[4]);
/* sys_dnsquery (Phase 19 inc.5): query a string
 * record type (qtype 16 TXT, 15 MX, 5 CNAME) and
 * receive the formatted record as a NUL-terminated
 * string in out (capacity cap). Returns the string
 * length on success; NS_NXDOMAIN / NS_NORECORD /
 * NS_TIMEOUT for those outcomes, EFAULT (-3) on a
 * bad pointer, -1 otherwise (including an
 * unsupported qtype and a result that does not
 * fit cap — in both cases out is not written). */
struct dnsquery_args {
    long qtype;
    char *out;
    long cap;
};
long sys_dfprobe(void);
long sys_dnsquery(const char *name, const unsigned char *server,
                  struct dnsquery_args *args);
long sys_dma_stat(unsigned long *dma, unsigned long *err, unsigned long *pio);
long sys_wstat(unsigned long *dma, unsigned long *err, unsigned long *pio);
long sys_raw_sector(unsigned long idx, void *buf, long is_write);
long sys_prefetch_policy(long index);

/* Demand access record -- mirrors kernel struct access_record exactly. */
typedef struct {
    unsigned long  seq;
    unsigned int   lba;
    unsigned int   hit;
    unsigned int   file_id;
    unsigned int   file_off;
} access_record_t;           /* 24 bytes */

long sys_access_drain(access_record_t *buf, long max_records);
