#ifndef SOS2_LWIP_OPTIONS_H
#define SOS2_LWIP_OPTIONS_H
/* All raw API calls run on the one kernel CPU outside interrupt handlers.
 * Memory, pending packets and work per poll are bounded independently of pages. */
#define NO_SYS               1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_SOCKET          0
#define LWIP_NETCONN         0
#define LWIP_IPV4            1
#define LWIP_IPV6            0
#define LWIP_ARP             1
#define LWIP_ETHERNET        1
#define LWIP_ICMP            1
#define LWIP_RAW             0
#define LWIP_UDP             1
#define LWIP_TCP             1
#define LWIP_DHCP            1
#define LWIP_HOOK_FILENAME   "sos2_hooks.h"
#define LWIP_DNS             1
#define DNS_MAX_NAME_LENGTH  254
/* Eight concurrent connection lookups (kernel/net/network.c) plus SNTP. */
#define DNS_TABLE_SIZE             9
#define DNS_MAX_REQUESTS           16
#define DNS_LOCAL_HOSTLIST         0
/* Names under .test answered before DNS, for every lookup, when
 * sos2.test-host gives their address (kernel/net/network.c). */
struct ip4_addr;
int network_test_name(const char *name, __SIZE_TYPE__ length, struct ip4_addr *address);
#define DNS_LOOKUP_LOCAL_EXTERN(name, length, address, type) \
    network_test_name(name, length, address)
#define LWIP_DNS_SECURE            7
#define LWIP_DHCP_DOES_ACD_CHECK   0
#define LWIP_NETIF_STATUS_CALLBACK 0
#define LWIP_NETIF_LINK_CALLBACK   1
#define LWIP_NETIF_HOSTNAME        0
#define LWIP_STATS                 0
#define LWIP_PROVIDE_ERRNO         0
/* Four bytes on ARM32; host protocol tests also allocate pointer-bearing
 * lwIP objects and must use their host's pointer alignment. */
#define MEM_ALIGNMENT __SIZEOF_POINTER__
#define MEM_SIZE      (512 * 1024)
/* The heap and pools in the kernel's cached CPU-private memory: only CPU 0
 * runs lwIP, and no device reads its buffers (frames are copied). */
#define LWIP_DECLARE_MEMORY_ALIGNED(variable_name, size) \
    u8_t variable_name[LWIP_MEM_ALIGN_BUFFER(size)] __attribute__((section(".cpu_private")))
/* The listeners are the remote desktop, Telnet and the file server,
 * with a data port for each of its four sessions
 * (kernel/net/file_server.c): pages only connect. Their connections say when
 * they are to be given up as lost (keep_idle), and their ports open again
 * while closed ones still wait out their two minutes (SOF_REUSEADDR). The
 * connections: the pages' sockets (16), the viewer and one more, and four
 * sessions with a data connection each, one terminal and room for closing ones. */
#define LWIP_TCP_KEEPALIVE      1
#define SO_REUSE                1
#define MEMP_NUM_TCP_PCB        32
#define MEMP_NUM_TCP_PCB_LISTEN 7
#define MEMP_NUM_TCP_SEG        512
#define MEMP_NUM_UDP_PCB        20
#define PBUF_POOL_SIZE          512
#define PBUF_POOL_BUFSIZE       1536
#define TCP_MSS                 1460
#define LWIP_WND_SCALE          1
#define TCP_RCV_SCALE           2
#define TCP_WND                 (128 * 1024)
#define TCP_SND_BUF             (128 * 1024)
#define TCP_SNDLOWAT            (32 * 1024)
#define TCP_SND_QUEUELEN        256
/* Wi-Fi loses and reorders frames: segments past a gap wait for it, and
 * SACK tells the server which ones to resend, instead of whole windows.
 * Each connection may hold 64 of the pool's buffers that way. */
#define TCP_QUEUE_OOSEQ     1
#define LWIP_TCP_SACK_OUT   1
#define TCP_OOSEQ_MAX_PBUFS 32
#define TCP_LISTEN_BACKLOG  1
#define IP_REASSEMBLY       0
#define IP_FRAG             0
#define LWIP_TCP_TIMESTAMPS 0
/* lwIP only consults LWIP_HOOK_TCP_ISN (not LWIP_TCP_ISN); without it, ISNs
 * come from a predictable counter. Each connection's is hashed from its ends
 * (network_tcp_isn). */
__UINT32_TYPE__ network_tcp_isn(__UINT32_TYPE__ local, __UINT16_TYPE__ local_port,
                                __UINT32_TYPE__ remote, __UINT16_TYPE__ remote_port);
#define LWIP_HOOK_TCP_ISN(local_ip, local_port, remote_ip, remote_port) \
    network_tcp_isn(ip4_addr_get_u32(ip_2_ip4(local_ip)), local_port, \
                    ip4_addr_get_u32(ip_2_ip4(remote_ip)), remote_port)
#define LWIP_DHCP_MAX_DNS_SERVERS 2
#define LWIP_NETIF_TX_SINGLE_PBUF 1
#endif
