#pragma once
#include <stdint.h>

/* Minimal network stack (Phase 7): ARP + IPv4 + ICMP echo + UDP echo.
 * Static IPv4 address 192.168.77.2/24 (the socket-backend test peers
 * play the network; for a future slirp backend the guest address
 * would be 10.0.2.15). See net.c. */

/* Kernel task body: drains the e1000 RX ring into net_input(). */
void net_rx_task(void);

/* Dispatch one received Ethernet frame (ARP / IPv4 / log others). */
void net_input(const uint8_t *frame, uint16_t len);

/* ARP cache: 1 if ip is known (mac_out filled), else 0. */
int  net_arp_lookup(const uint8_t ip[4], uint8_t mac_out[6]);
/* Broadcast an ARP request for ip (async; the reply fills the cache). */
void net_arp_request(const uint8_t ip[4]);

/* Send an ICMP echo request to ip via mac and arm the pending state.
 * Returns 0 on send. net_ping_result() then reports the outcome:
 * 1 = reply received (*rtt_ticks filled), 0 = still waiting,
 * -1 = nothing pending. */
int  net_ping_send(const uint8_t ip[4], const uint8_t mac[6], uint16_t seq);
int  net_ping_result(uint32_t *rtt_ticks);

/* DHCP client (Phase 8 inc.3), driven by SYS_DHCP. */
void net_dhcp_start(void);
void net_dhcp_request(void);
int  net_dhcp_state(void);       /* 0 idle, 1 discover, 2 request, 3 bound, -1 nak */
int  net_dhcp_have_offer(void);
void net_dhcp_info(uint8_t ip[4], uint8_t gw[4], uint8_t mask[4],
                   uint8_t dns[4], uint32_t *lease_secs,
                   uint32_t *renewals);
void net_our_ip(uint8_t out[4]);
void net_gateway(uint8_t out[4]);
/* Next hop for dst: gateway when off-link, else dst itself. */
void net_route_ip(const uint8_t ip[4], uint8_t next_hop[4]);

/* UDP datagrams for ring 3 (Phase 19 inc.3). net_udp_send
 * transmits one datagram (checksum 0, like the stack's
 * other UDP sends); a zero *src_port_io asks for an
 * ephemeral port, written back on success. Ports 7
 * (echo), 68 (DHCP) and DNS_CLIENT_PORT are reserved
 * to kernel-internal consumers: net_udp_port_reserved
 * names them, sends from them and binds on them are
 * refused.
 * UDP sockets (Phase 20 inc.7): a fixed table of
 * per-socket state behind FILE_SOCKET descriptions.
 * net_sock_alloc takes a free slot (-1 when full);
 * net_sock_bind claims its port (0, a reserved port,
 * an already-bound socket, or a port another live
 * socket holds all fail with -1); net_sock_send
 * transmits from the socket's port, implicitly
 * binding an ephemeral one on first send;
 * net_sock_recv dequeues one datagram from the
 * socket's own queue, truncated to cap, 0 when
 * empty, -1 on a bad id; net_sock_close releases
 * the port and discards the queue. */
int net_udp_port_reserved(uint16_t port);
int net_udp_send(const uint8_t dst_ip[4], const uint8_t dst_mac[6],
                 uint16_t *src_port_io, uint16_t dst_port,
                 const uint8_t *data, uint16_t len);
int net_sock_alloc(void);
int net_sock_bind(int id, uint16_t port);
int net_sock_send(int id, const uint8_t dst_ip[4],
                  const uint8_t dst_mac[6], uint16_t dst_port,
                  const uint8_t *data, uint16_t len);
int net_sock_recv(int id, uint8_t *out, uint32_t cap,
                  uint8_t src_ip[4], uint16_t *src_port);
void net_sock_close(int id);

/* DNS resolver (Phase 9 inc.1), driven by SYS_NSLOOKUP. */
/* net_dns_poll outcomes (Phase 19 inc.4): 1 done,
 * 0 waiting, -4 NXDOMAIN, -5 no record at the end
 * of the CNAME chain, -1 other error. */
int  net_dns_begin(const char *name, const uint8_t server_ip[4],
                   const uint8_t server_mac[6]);
int  net_dns_poll(uint8_t out_ip[4]);
int  net_dns_str_begin(const char *name, const uint8_t server_ip[4],
                       const uint8_t server_mac[6], uint16_t qtype);
int  net_dns_str_poll(char *out, uint32_t cap);   /* 1 done, 0 waiting, -1 error */
void net_dns_server(uint8_t out[4]);    /* from DHCP, else 0.0.0.0 */

/* TCP connection states: the fd-model stack's state
 * vocabulary (net.c's struct tcp_conn). The Phase 9
 * SYS_TCPECHO surface that once drove a single global
 * client is retired (Phase 20 inc.8). */
enum { NET_TCP_CLOSED = 0, NET_TCP_SYN_SENT, NET_TCP_ESTABLISHED,
       NET_TCP_FIN_WAIT, NET_TCP_CLOSE_WAIT, NET_TCP_LAST_ACK,
       NET_TCP_LISTEN, NET_TCP_SYN_RCVD };
/* TCP client connections for socket fds (Phase 20
 * inc.8, replacing the bespoke tcp_cur surface):
 * net_tcp_connect_idx claims a free, unowned slot,
 * sends the SYN and returns the slot index (-1
 * when the table is full); the indexed accessors
 * serve the owning description only (a slot whose
 * fd_owned flag is clear answers as closed). */
int  net_tcp_connect_idx(const uint8_t ip[4], const uint8_t mac[6],
                         uint16_t port);
int  net_tcp_conn_state_idx(int idx);
int  net_tcp_conn_error_idx(int idx);
int  net_tcp_conn_acked_idx(int idx);
int  net_tcp_conn_eof_idx(int idx);
int  net_tcp_conn_send_idx(int idx, const uint8_t *data,
                           uint32_t len);
int  net_tcp_conn_recv_idx(int idx, uint8_t *out, uint32_t cap);
void net_tcp_conn_close_idx(int idx);
void net_tcp_conn_abort_idx(int idx);
void net_tcp_retransmit(void);
/* TCP listeners (Phase 20 inc.9): a LISTEN slot in
 * tcp_conns[] owned by a FILE_SOCKET description
 * (fd_owned). Queued connections carry the listener's
 * slot index; accept claims the oldest completed one
 * for the accepting description. */
int  net_tcp_listen_idx(uint16_t port, int backlog);
int  net_tcp_accept_idx(int lidx);
void net_tcp_listener_close_idx(int lidx);
void net_tcp_listener_detach_idx(int lidx);
int  net_tcp_conn_peer_idx(int idx, uint8_t ip[4],
                           uint16_t *port);
void net_tcp_conn_unown_idx(int idx);
int  net_tcp_port_listened(uint16_t port);
void net_tcp_server_tick(void);

void net_stack_stats(uint32_t *arp_rx, uint32_t *arp_tx,
                     uint32_t *icmp_rx, uint32_t *icmp_tx,
                     uint32_t *udp_rx, uint32_t *udp_tx,
                     uint32_t *bad_cksum, uint32_t *frag_drop);
