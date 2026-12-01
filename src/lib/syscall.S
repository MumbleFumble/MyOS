/* Minimal syscall stubs for ring-3 user programs.
 * Calling convention: standard SysV x86-64 (rdi, rsi, rdx for args).
 * Kernel ABI:  rax = syscall nr,  rdi/rsi/rdx = arg1/2/3.
 * Return value in rax.
 */

.code64
.intel_syntax noprefix

/* Process entry point (Phase 11 inc.4). The kernel ELF loader
 * builds a System V initial stack (argc at [rsp], argv pointers
 * above it), but a C _start expects argc/argv in rdi/rsi. _entry
 * bridges the two and is the ELF entry of every user program.
 * If _start returns, exit(0). */
.global _entry
_entry:
    mov  rdi, [rsp]         /* argc */
    lea  rsi, [rsp + 8]     /* argv */
    xor  rbp, rbp
    call _start
    xor  rdi, rdi
    mov  rax, 2             /* SYS_EXIT */
    int  0x80
    ud2

/* long sys_write(long fd, const void *buf, long count) */
.global sys_write
sys_write:
    mov  rax, 1         /* SYS_WRITE */
    int  0x80
    ret

/* void sys_exit(long status) — does not return */
.global sys_exit
sys_exit:
    mov  rax, 2         /* SYS_EXIT */
    int  0x80
.hang:
    hlt
    jmp .hang

/* long sys_read(long fd, void *buf, long count) */
.global sys_read
sys_read:
    mov  rax, 3         /* SYS_READ */
    int  0x80
    ret

/* void *sys_sbrk(long increment) */
.global sys_sbrk
sys_sbrk:
    mov  rax, 4         /* SYS_SBRK */
    int  0x80
    ret

/* void sys_clear(void) */
.global sys_clear
sys_clear:
    mov  rax, 5         /* SYS_CLEAR */
    int  0x80
    ret

/* long sys_getpid(void) */
.global sys_getpid
sys_getpid:
    mov  rax, 6         /* SYS_GETPID */
    int  0x80
    ret

/* long sys_wait(long pid) */
.global sys_wait
sys_wait:
    mov  rax, 7         /* SYS_WAIT */
    int  0x80
    ret

/* long sys_open(const char *path) */
.global sys_open
sys_open:
    mov  rax, 9         /* SYS_OPEN */
    int  0x80
    ret

/* long sys_close(long fd) */
.global sys_close
sys_close:
    mov  rax, 10        /* SYS_CLOSE */
    int  0x80
    ret

/* long sys_readdir(long index, char *name_buf) */
.global sys_readdir
sys_readdir:
    mov  rax, 11        /* SYS_READDIR */
    int  0x80
    ret

/* long sys_time(sys_time_t *buf) */
.global sys_time
sys_time:
    mov  rax, 12        /* SYS_TIME */
    int  0x80
    ret

/* long sys_telemetry(task_stat_t *buf, long max_tasks) */
.global sys_telemetry
sys_telemetry:
    mov  rax, 13        /* SYS_TELEMETRY */
    int  0x80
    ret

/* long sys_telemetry_drain(switch_record_t *buf, long max_records) */
.global sys_telemetry_drain
sys_telemetry_drain:
    mov  rax, 15        /* SYS_TELEMETRY_DRAIN */
    int  0x80
    ret

/* long sys_pf_drain(pf_record_t *buf, long max_records) */
.global sys_pf_drain
sys_pf_drain:
    mov  rax, 16        /* SYS_PF_DRAIN */
    int  0x80
    ret

/* long sys_pf_setpolicy(long index) */
.global sys_pf_setpolicy
sys_pf_setpolicy:
    mov  rax, 17        /* SYS_PF_SETPOLICY */
    int  0x80
    ret

/* long sys_io_drain(io_record_t *buf, long max_records) */
.global sys_io_drain
sys_io_drain:
    mov  rax, 18        /* SYS_IO_DRAIN */
    int  0x80
    ret

/* long sys_bcache_stat(unsigned long *hits, unsigned long *misses) */
.global sys_bcache_stat
sys_bcache_stat:
    mov  rax, 19        /* SYS_BCACHE_STAT */
    int  0x80
    ret

/* long sys_dma_stat(unsigned long *dma, unsigned long *err, unsigned long *pio) */
.global sys_dma_stat
sys_dma_stat:
    mov  rax, 22        /* SYS_DMA_STAT */
    int  0x80
    ret

/* long sys_wstat(unsigned long *dma, unsigned long *err, unsigned long *pio) */
.global sys_wstat
sys_wstat:
    mov  rax, 23        /* SYS_WSTAT */
    int  0x80
    ret

/* long sys_raw_sector(unsigned long idx, void *buf, long is_write) */
.global sys_raw_sector
sys_raw_sector:
    mov  rax, 24        /* SYS_RAW_SECTOR */
    int  0x80
    ret
/* long sys_bcache_sync(void) */
.global sys_bcache_sync
sys_bcache_sync:
    mov  rax, 25        /* SYS_BCACHE_SYNC */
    int  0x80
    ret
/* long sys_fcreate(const char *path) */
.global sys_fcreate
sys_fcreate:
    mov  rax, 26        /* SYS_FCREATE */
    int  0x80
    ret
/* long sys_netstat(struct netstat_out *out) */
.global sys_netstat
sys_netstat:
    mov  rax, 27        /* SYS_NETSTAT */
    int  0x80
    ret

/* long sys_netsend(void) */
.global sys_netsend
sys_netsend:
    mov  rax, 28        /* SYS_NETSEND */
    int  0x80
    ret
/* long sys_ping(const unsigned char *ip, unsigned short seq) */
.global sys_ping
sys_ping:
    mov  rax, 29        /* SYS_PING */
    int  0x80
    ret
/* long sys_dhcp(struct dhcp_out *out) */
.global sys_dhcp
sys_dhcp:
    mov  rax, 30        /* SYS_DHCP */
    int  0x80
    ret
/* long sys_nslookup(const char *name, const unsigned char *server,
 *                   unsigned char out[4]) */
.global sys_nslookup
sys_nslookup:
    mov  rax, 31        /* SYS_NSLOOKUP */
    int  0x80
    ret
/* long sys_tcpecho(const unsigned char *ip, unsigned short port,
 *                  struct tcpecho_args *args) */
.global sys_tcpecho
sys_tcpecho:
    mov  rax, 32        /* SYS_TCPECHO */
    int  0x80
    ret
/* long sys_pfweights(unsigned int mode, struct pfweights_out *out) */
.global sys_pfweights
sys_pfweights:
    mov  rax, 33        /* SYS_PFWEIGHTS */
    int  0x80
    ret
/* long sys_funlink(const char *path) */
.global sys_funlink
sys_funlink:
    mov  rax, 34        /* SYS_FUNLINK */
    int  0x80
    ret

/* long sys_frename(const char *old_path, const char *new_path) */
.global sys_frename
sys_frename:
    mov  rax, 35        /* SYS_FRENAME */
    int  0x80
    ret

/* long sys_tcplisten(long port) */
.global sys_tcplisten
sys_tcplisten:
    mov  rax, 36        /* SYS_TCPLISTEN */
    int  0x80
    ret

/* long sys_tcpaccept(struct tcpaccept_out *out) */
.global sys_tcpaccept
sys_tcpaccept:
    mov  rax, 37        /* SYS_TCPACCEPT */
    int  0x80
    ret

/* long sys_tcpsrv_close(void) */
.global sys_tcpsrv_close
sys_tcpsrv_close:
    mov  rax, 38        /* SYS_TCPSRV_CLOSE */
    int  0x80
    ret

/* long sys_tcpsrv_send(const void *data, long len) */
.global sys_tcpsrv_send
sys_tcpsrv_send:
    mov  rax, 39        /* SYS_TCPSRV_SEND */
    int  0x80
    ret

/* long sys_tcpsrv_recv(void *out, long cap) */
.global sys_tcpsrv_recv
sys_tcpsrv_recv:
    mov  rax, 40        /* SYS_TCPSRV_RECV */
    int  0x80
    ret

/* long sys_pmmstat(struct pmmstat_out *out) */
.global sys_pmmstat
sys_pmmstat:
    mov  rax, 55        /* SYS_PMMSTAT */
    int  0x80
    ret

/* long sys_dfprobe(void) */
.global sys_dfprobe
sys_dfprobe:
    mov  rax, 54        /* SYS_DFPROBE */
    int  0x80
    ret

/* long sys_df(struct df_out *out) */
.global sys_df
sys_df:
    mov  rax, 41        /* SYS_DF */
    int  0x80
    ret
/* long sys_bcache_probe(long lba) */
.global sys_bcache_probe
sys_bcache_probe:
    mov  rax, 42        /* SYS_BCACHE_PROBE */
    int  0x80
    ret

/* long sys_dup2(long oldfd, long newfd) */
.global sys_dup2
sys_dup2:
    mov  rax, 43        /* SYS_DUP2 */
    int  0x80
    ret

/* long sys_pipe(long *fds_out) */
.global sys_pipe
sys_pipe:
    mov  rax, 44        /* SYS_PIPE */
    int  0x80
    ret

/* long sys_kill(long pid) */
.global sys_kill
sys_kill:
    mov  rax, 46        /* SYS_KILL */
    int  0x80
    ret

/* long sys_getpgid(long pid) */
.global sys_getpgid
sys_getpgid:
    mov  rax, 47        /* SYS_GETPGID */
    int  0x80
    ret

/* long sys_setpgid(long pid, long pgid) */
.global sys_setpgid
sys_setpgid:
    mov  rax, 48        /* SYS_SETPGID */
    int  0x80
    ret

/* long sys_setfg(long pgid) */
.global sys_setfg
sys_setfg:
    mov  rax, 49        /* SYS_SETFG */
    int  0x80
    ret

/* long sys_trywait(long pid) */
.global sys_trywait
sys_trywait:
    mov  rax, 50        /* SYS_TRYWAIT */
    int  0x80
    ret

/* long sys_udpsend(const unsigned char *ip, struct udpsend_args *args) */
.global sys_udpsend
sys_udpsend:
    mov  rax, 51        /* SYS_UDPSEND */
    int  0x80
    ret

/* long sys_udprecv(unsigned short port, struct udprecv_args *args) */
.global sys_udprecv
sys_udprecv:
    mov  rax, 52        /* SYS_UDPRECV */
    int  0x80
    ret

/* long sys_socket(long domain, long type, long protocol) */
.global sys_socket
sys_socket:
    mov  rax, 56        /* SYS_SOCKET */
    int  0x80
    ret

/* long sys_bind(long fd, long port) */
.global sys_bind
sys_bind:
    mov  rax, 57        /* SYS_BIND */
    int  0x80
    ret

/* long sys_sendto(long fd, const unsigned char *ip, struct sendto_args *args) */
.global sys_sendto
sys_sendto:
    mov  rax, 58        /* SYS_SENDTO */
    int  0x80
    ret

/* long sys_recvfrom(long fd, struct recvfrom_args *args) */
.global sys_recvfrom
sys_recvfrom:
    mov  rax, 59        /* SYS_RECVFROM */
    int  0x80
    ret

/* long sys_connect(long fd, const unsigned char *ip, struct connect_args *args) */
.global sys_connect
sys_connect:
    mov  rax, 60        /* SYS_CONNECT */
    int  0x80
    ret

/* long sys_listen(long fd, long backlog) */
.global sys_listen
sys_listen:
    mov  rax, 61        /* SYS_LISTEN */
    int  0x80
    ret

/* long sys_accept(long fd, struct tcpaccept_out *out) */
.global sys_accept
sys_accept:
    mov  rax, 62        /* SYS_ACCEPT */
    int  0x80
    ret

/* long sys_dnsquery(const char *name, const unsigned char *server,
 *                   struct dnsquery_args *args) */
.global sys_dnsquery
sys_dnsquery:
    mov  rax, 53        /* SYS_DNSQUERY */
    int  0x80
    ret

/* long sys_prefetch_policy(long index) */
.global sys_prefetch_policy
sys_prefetch_policy:
    mov  rax, 20        /* SYS_PREFETCH_POLICY */
    int  0x80
    ret

/* long sys_access_drain(access_record_t *buf, long max_records) */
.global sys_access_drain
sys_access_drain:
    mov  rax, 21        /* SYS_ACCESS_DRAIN */
    int  0x80
    ret

/* long sys_setpolicy(long index) */
.global sys_setpolicy
sys_setpolicy:
    mov  rax, 14        /* SYS_SETPOLICY */
    int  0x80
    ret

/* long sys_exec(const char *name, const char *cmdline) */
/* rdi = name, rsi = cmdline — already in correct regs for arg1/arg2 */
.global sys_exec
sys_exec:
    mov  rax, 8         /* SYS_EXEC */
    int  0x80
    ret
/* long sys_exec_inherit(const char *name, const char *cmdline, const long *map) */
.global sys_exec_inherit
sys_exec_inherit:
    mov  rax, 45        /* SYS_EXEC_INHERIT */
    int  0x80
    ret

.section .note.GNU-stack,"",@progbits
