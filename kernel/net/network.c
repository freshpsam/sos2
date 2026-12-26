#include "network.h"
#include "boot/arguments.h"
#include "remote/server.h"
#include "network_time.h"
#include "remote/file_server.h"
#include "remote/desktop.h"
#include "remote/telnet.h"
#include "desktop/page_host.h"
#include "wifi/setup.h"
#include "net_device.h"
#include "user_abi.h"
#include "platform.h"
#include "system/entropy.h"
#include "memory/page_alloc.h"
#include "system/sha256.h"
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "lwip/dhcp.h"
#include "lwip/prot/dhcp.h"
#include "sos2_hooks.h"
#include "lwip/dns.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"

_Static_assert(sizeof(struct user_net_status) == 20, "native network status ABI");

/* Match advertised credit to the bounded per-socket receive ring. */
enum {
    SOCKET_COUNT = 2 * USER_NET_HANDLE_MAX,
    RECEIVE_BYTES = TCP_WND
};

enum { RECEIVE_PAGES = PAGES(RECEIVE_BYTES) };

enum { DNS_PER_PROCESS = 4, DNS_JOBS = 2 * DNS_PER_PROCESS };

/* Every connection lookup plus the SNTP lookup needs its own lwIP table entry. */
_Static_assert(DNS_JOBS < DNS_TABLE_SIZE,
               "lwIP DNS table smaller than connection lookups plus SNTP");

struct connection {
    uint32_t handle, pid, state;
    int error;
    struct tcp_pcb *pcb;
    char host[USER_NET_HOST_MAX + 1];
    uint16_t port;
    bool resolving, eof;
    uint64_t deadline;
    struct ring in;
};
static struct connection connections[SOCKET_COUNT];

/* lwIP's raw DNS API has no cancellation primitive. A closed connection keeps
 * its bounded resolver reservation until the callback/timeout completes. */
static struct {
    uint32_t handle, pid;
} dns_jobs[DNS_JOBS];
static struct net_device device;
static struct netif interface;
static bool started, previous_link, random_failed;
/* The address the desktop shows (0: none), told only when it changes. */
static uint32_t shown_address;
static uint32_t generation;
static uint8_t io_buffer[USER_NET_IO_MAX];
static bool broadcast_replies;

void network_dhcp_prepare(struct dhcp *d, struct dhcp_msg *msg, unsigned type) {
    /* Try ordinary unicast delivery first. After an unanswered DISCOVER,
     * request broadcast OFFER/ACK delivery (RFC 2131 section 4.1) rather than
     * retrying the same pre-address unicast path indefinitely. Keep that
     * preference through REQUEST; renewals with ciaddr set remain unicast. */
    if (type == DHCP_DISCOVER && d->tries) broadcast_replies = true;
    if (broadcast_replies && (type == DHCP_DISCOVER || type == DHCP_REQUEST) && !msg->ciaddr.addr)
        msg->flags = PP_HTONS(0x8000u);
}

void network_assert(void) { panic("network stack invariant failed"); }

/* The current poll's time, the main loop's for this turn (loop_time_us), and
 * lwIP's clock, that time in milliseconds, at most a turn old when a system
 * call has lwIP read it. */
static uint64_t poll_us;
static u32_t poll_ms;

u32_t sys_now(void) { return poll_ms; }

uint32_t network_random(void) {
    static uint32_t words[64], spin;
    static unsigned count;
    if (!count && entropy_read_now(words, sizeof(words))) count = 64;
    if (count) return words[--count];
    /* Fail closed: output() transmits nothing once random_failed is set and the
     * device stops after this poll. lwIP still redraws DNS ports and IDs until
     * they are >=1024 or unique, so never return a constant. */
    random_failed = true;
    spin += 0x9e3779b9u;
    return spin | 0x400u;
}

/* A new connection's initial sequence number (RFC 6528): a clock that steps
 * every 4 us plus a hash of the two ends under a key drawn when the stack
 * starts. */
static uint32_t isn_key[4];

uint32_t network_tcp_isn(uint32_t local, uint16_t local_port, uint32_t remote,
                         uint16_t remote_port) {
    uint32_t ends[3] = {local, remote, (uint32_t)local_port << 16 | remote_port}, word;
    uint8_t digest[32];
    struct sha256 hash;
    sha256_begin(&hash);
    sha256_add(&hash, isn_key, sizeof(isn_key));
    sha256_add(&hash, ends, sizeof(ends));
    sha256_end(&hash, digest);
    memcpy(&word, digest, sizeof(word));
    return word + (uint32_t)(poll_us >> 2);
}

static int error_code(err_t error) {
    switch (error) {
        case ERR_OK: return 0;
        case ERR_MEM:
        case ERR_BUF: return USER_EAGAIN;
        case ERR_TIMEOUT: return USER_ETIMEDOUT;
        case ERR_RTE: return USER_ENETUNREACH;
        case ERR_RST: return USER_ECONNRESET;
        case ERR_CLSD:
        case ERR_ABRT: return USER_ECONNABORTED;
        default: return USER_EIO;
    }
}

static void fail_connection(struct connection *c, int error) {
    if (c->pcb) {
        network_attach(c->pcb, 0, 0, 0);
        tcp_abort(c->pcb);
    }
    c->pcb = 0;
    c->state = USER_NET_FAILED;
    c->error = error;
}

static void connection_error(void *argument, err_t error) {
    struct connection *c = argument;
    c->error =
        error == ERR_RST && c->state == USER_NET_CONNECTING ? USER_ECONNREFUSED : error_code(error);
    c->pcb = 0;
    c->state = USER_NET_FAILED;
}

static err_t receive_data(void *argument, struct tcp_pcb *, struct pbuf *p, err_t error) {
    (void)error; /* always ERR_OK */
    struct connection *c = argument;
    if (!p) {
        c->eof = true;
        return ERR_OK;
    }
    if (p->tot_len > RECEIVE_BYTES - c->in.count) return ERR_MEM;
    ring_put_pbuf(&c->in, p);
    pbuf_free(p);
    /* Advertise receive credit only after the owning process consumes bytes. */
    return ERR_OK;
}

unsigned network_held_pages(void) { return remote_desktop_held_pages() + file_server_held_pages(); }

static err_t connected(void *argument, struct tcp_pcb *, err_t error) {
    (void)error; /* always ERR_OK: connection_error tells of a failure */
    ((struct connection *)argument)->state = USER_NET_CONNECTED;
    return ERR_OK;
}

static void resolved(const char *, const ip_addr_t *address, void *argument) {
    uint32_t handle = (uint32_t)(uintptr_t)argument;
    for (unsigned i = 0; i < DNS_JOBS; ++i)
        if (dns_jobs[i].handle == handle) dns_jobs[i].handle = 0;
    struct connection *c = &connections[handle % SOCKET_COUNT];
    /* A late DNS callback cannot attach to a closed/reused process handle. */
    if (c->handle != handle || c->state != USER_NET_CONNECTING) return;
    if (!address || ip_addr_isany(address) || ip_addr_ismulticast(address) ||
        ip4_addr_isloopback(ip_2_ip4(address)) ||
        ip4_addr_isbroadcast(ip_2_ip4(address), &interface) ||
        ip4_addr_eq(ip_2_ip4(address), netif_ip4_addr(&interface))) {
        fail_connection(c, USER_EHOSTUNREACH);
        return;
    }
    c->pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!c->pcb) {
        fail_connection(c, USER_ENOMEM);
        return;
    }
    network_attach(c->pcb, c, receive_data, connection_error);
    tcp_nagle_disable(c->pcb);
    err_t error = tcp_connect(c->pcb, address, c->port, connected);
    if (error != ERR_OK) fail_connection(c, error_code(error));
}

static err_t output(struct netif *, struct pbuf *packet) {
    uint8_t frame[NET_FRAME_MAX];
    if (random_failed || !device.link()) return ERR_IF;
    if (packet->tot_len > sizeof(frame)) return ERR_BUF;
    pbuf_copy_partial(packet, frame, packet->tot_len, 0);
    return device.send(frame, packet->tot_len) ? ERR_OK : ERR_MEM;
}

static err_t configure(struct netif *netif) {
    netif->name[0] = 's';
    netif->name[1] = 'n';
    netif->mtu = 1500;
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, device.mac, 6);
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;
    netif->output = etharp_output;
    netif->linkoutput = output;
    return ERR_OK;
}

static void receive_frame(const void *bytes, unsigned length) {
    if (!started || !previous_link) return;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)length, PBUF_POOL);
    if (!p) return;
    if (pbuf_take(p, bytes, (u16_t)length) != ERR_OK || interface.input(p, &interface) != ERR_OK)
        pbuf_free(p);
}

/* sos2.test-host=A.B.C.D: every name under .test, the domain RFC 6761 keeps
 * for testing, which no public resolver answers, resolves to that address
 * without DNS, so that web-platform-tests' hosts (web-platform.test, its
 * subdomains, not-web-platform.test) all reach the server that serves them
 * (docs/wpt.md). Off (any) unless given. */
static ip_addr_t test_host;

static void test_host_init(const char *args) {
    char text[16];
    if (!boot_argument_copy(args, "sos2.test-host=", text, sizeof(text))) return;
    if (!ipaddr_aton(text, &test_host) || !IP_IS_V4(&test_host) || ip_addr_isany(&test_host))
        panic("invalid sos2.test-host boot argument");
}

/* lwIP's local lookup before DNS (kernel/net/lwip/lwipopts.h): a name of
 * length bytes under .test gets sos2.test-host's address. */
int network_test_name(const char *name, size_t length, ip_addr_t *address) {
    if (ip_addr_isany(&test_host)) return ERR_VAL;
    if (length && name[length - 1] == '.') --length;
    if (length < 6 || lwip_strnicmp(name + length - 5, ".test", 5)) return ERR_VAL;
    ip_addr_copy(*address, test_host);
    return ERR_OK;
}

static bool addressed(void) {
    return started && device.online() && device.link() && previous_link &&
           !ip4_addr_isany_val(*netif_ip4_addr(&interface));
}

void network_init(const struct platform_devices *devices) {
    shown_address = UINT32_MAX; /* never assigned: the first poll tells it */
    test_host_init(devices->bootargs);
    file_server_init();
    board_network_init(devices, &device);
}

bool network_startup_pending(void) {
    return device.online() && !started;
}

uint64_t network_poll_deadline(uint64_t now) {
    if (remote_desktop_busy()) return now;
    if (device.next_poll) return device.next_poll();
    if (!device.online()) return UINT64_MAX;
    return now + (remote_desktop_waiting() ? 250 : 2000);
}

const char *network_address(void) {
    return shown_address && shown_address != UINT32_MAX
               ? ip4addr_ntoa(netif_ip4_addr(&interface))
               : 0;
}

void network_poll(void) {
    poll_us = loop_time_us();
    poll_ms = (u32_t)(poll_us / 1000);
    device.poll(receive_frame);
    uint32_t address = addressed() ? ip4_addr_get_u32(netif_ip4_addr(&interface)) : 0;
    if (address != shown_address) {
        shown_address = address;
        page_host_network_status(address != 0);
    }
    /* lwIP waits for randomness, but accepted sockets keep their deadline. */
    if (!started && device.online() && entropy_read_now(isn_key, sizeof(isn_key))) {
        lwip_init();
        started = netif_add(&interface, 0, 0, 0, 0, configure, ethernet_input);
        if (started) netif_set_default(&interface);
        else device.stop();
    }
    bool link = started && device.online() && device.link();
    if (link != previous_link) {
        previous_link = link;
        if (link) {
            broadcast_replies = false;
            netif_set_up(&interface);
            netif_set_link_up(&interface);
            if (dhcp_start(&interface) != ERR_OK) {
                device.stop();
                link = previous_link = false;
            }
        } else {
            dhcp_stop(&interface);
            netif_set_link_down(&interface);
            netif_set_down(&interface);
            netif_set_addr(&interface, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
            for (unsigned i = 0; i < SOCKET_COUNT; ++i)
                if (connections[i].handle) fail_connection(&connections[i], USER_ENETDOWN);
            dns_clear_cache();
        }
    }
    if (started) {
        sys_check_timeouts();
        tcp_txnow();
    }
    bool ready = addressed() && !random_failed;
    network_time_poll(ready, poll_us);
    if (started && remote_desktop_available()) {
        remote_desktop_poll(poll_us, ready);
        file_server_poll(ready);
        telnet_poll(poll_us, ready);
    }
    for (unsigned i = 0; i < SOCKET_COUNT; ++i) {
        struct connection *c = &connections[i];
        if (!c->handle) continue;
        if (random_failed || !device.online()) {
            fail_connection(c, USER_ENETDOWN);
            continue;
        }
        if (c->state != USER_NET_CONNECTING) continue;
        if (poll_us >= c->deadline) {
            fail_connection(c, USER_ETIMEDOUT);
            continue;
        }
        if (!addressed() || c->resolving) continue;
        unsigned own = 0, job = DNS_JOBS;
        for (unsigned j = 0; j < DNS_JOBS; ++j) {
            if (dns_jobs[j].handle && dns_jobs[j].pid == c->pid) ++own;
            if (!dns_jobs[j].handle) job = j;
        }
        if (own >= DNS_PER_PROCESS || job == DNS_JOBS) continue;
        dns_jobs[job].handle = c->handle;
        dns_jobs[job].pid = c->pid;
        c->resolving = true;
        ip_addr_t address;
        err_t error = dns_gethostbyname(c->host, &address, resolved, (void *)(uintptr_t)c->handle);
        if (error == ERR_OK) resolved(c->host, &address, (void *)(uintptr_t)c->handle);
        /* A full resolver table or pcb pool is transient: retry on a later
         * poll until the connection deadline. No callback stays registered. */
        else if (error == ERR_MEM) {
            dns_jobs[job].handle = 0;
            c->resolving = false;
        } else if (error != ERR_INPROGRESS) {
            dns_jobs[job].handle = 0;
            fail_connection(c, error_code(error));
        }
    }
    if (random_failed) device.stop();
}

static struct connection *lookup(unsigned pid, uint32_t handle) {
    struct connection *c = &connections[handle % SOCKET_COUNT];
    return handle && c->handle == handle && c->pid == pid ? c : 0;
}

static void close_connection(struct connection *c) {
    if (c->pcb) network_close(c->pcb);
    vm_cpu_free(c->in.data, RECEIVE_PAGES);
    memset(c, 0, sizeof(*c));
}

void network_close_process(unsigned pid) {
    for (unsigned i = 0; i < SOCKET_COUNT; ++i)
        if (connections[i].handle && connections[i].pid == pid) {
            /* Termination must release all buffers immediately, even if the peer
             * refuses to ACK. Normal close below can finish a graceful TCP close. */
            fail_connection(&connections[i], USER_ECONNABORTED);
            close_connection(&connections[i]);
        }
}

/* SYS_NET_OPEN: the host is size bytes at address, as a path is. */
static int connect_to(unsigned pid, struct vm_space *space, user_ptr address, user_ptr size,
                      user_ptr port) {
    if (!port || port > 65535 || !size || size > USER_NET_HOST_MAX) return USER_EINVAL;
    char host[USER_NET_HOST_MAX + 1];
    unsigned length = (unsigned)size;
    if (!vm_copy_from_user(space, host, address, length)) return USER_EFAULT;
    if (!user_net_host_valid(host, length)) return USER_EINVAL;
    host[length] = 0;
    /* The root's dot ("example.com.") names the same host; lwIP would send it
     * as an empty label, in a query no server answers. */
    if (host[length - 1] == '.') host[--length] = 0;
    if (!device.online() || random_failed) return USER_ENETDOWN;
    /* The table is shared by every page. Divide it between the pages that use
     * the network so a few busy pages cannot take every socket; an over-share
     * request is transient (EAGAIN) and the renderer retries. */
    unsigned own = 0, users = 1;
    for (unsigned i = 0; i < SOCKET_COUNT; ++i) {
        const struct connection *c = &connections[i];
        if (!c->handle) continue;
        if (c->pid == pid) {
            ++own;
            continue;
        }
        bool counted = false;
        for (unsigned j = 0; j < i; ++j)
            if (connections[j].handle && connections[j].pid == c->pid) {
                counted = true;
                break;
            }
        if (!counted) ++users;
    }
    unsigned share = SOCKET_COUNT / users;
    if (share < 2) share = 2;
    if (share > USER_NET_HANDLE_MAX) share = USER_NET_HANDLE_MAX;
    if (own == USER_NET_HANDLE_MAX || generation == 0x07ffffffu) return USER_EMFILE;
    if (own >= share) return USER_EAGAIN;
    for (unsigned i = 0; i < SOCKET_COUNT; ++i)
        if (!connections[i].handle) {
            /* Allocate only live sockets. Large static rings would overlap lk2nd's
             * DTB reservation; these cached kernel pages never alias a user mapping
             * or a device DMA queue. Close returns them immediately. */
            uint8_t *received = vm_cpu_alloc(RECEIVE_PAGES);
            if (!received) return USER_ENOMEM;
            struct connection *c = &connections[i];
            *c = (struct connection){.handle = (++generation) * SOCKET_COUNT + i,
                                     .pid = pid,
                                     .port = (uint16_t)port,
                                     .state = USER_NET_CONNECTING,
                                     .deadline = time_us() + 15000000,
                                     .in = {.data = received, .size = RECEIVE_BYTES}};
            memcpy(c->host, host, length + 1);
            return (int)c->handle;
        }
    return USER_ENOMEM;
}

int32_t network_call(unsigned pid, struct vm_space *space, unsigned call, user_ptr a, user_ptr b,
                     user_ptr bytes) {
    if (call == SYS_NET_OPEN) return connect_to(pid, space, a, b, bytes);
    if (call == SYS_NET_STATUS && !a) {
        if (b) return USER_EINVAL;
        uint32_t flags = 0;
        if (device.online()) flags |= USER_NET_DEVICE;
        if (device.link()) flags |= USER_NET_LINK;
        if (addressed()) flags |= USER_NET_ADDRESS;
        return (int32_t)flags;
    }
    struct connection *c = lookup(pid, (uint32_t)a);
    if (!c) return USER_EBADF;
    if (call == SYS_NET_CLOSE) {
        close_connection(c);
        return 0;
    }
    if (call == SYS_NET_STATUS) {
        struct user_net_status status = {.state = c->state,
                                         .flags = c->eof ? USER_NET_READ_EOF : 0,
                                         .readable = c->in.count,
                                         .error = c->error};
        if (c->state == USER_NET_CONNECTED && c->pcb) status.writable = tcp_sndbuf(c->pcb);
        return vm_copy_to_user(space, b, &status, sizeof(status)) ? 0 : USER_EFAULT;
    }
    if (call != SYS_NET_WRITE && call != SYS_NET_READ) return USER_ENOSYS;
    if (bytes > USER_NET_IO_MAX) return USER_EINVAL;
    if (!bytes) return 0;
    if (!vm_accessible(space, b, bytes, call == SYS_NET_WRITE ? VM_READ : VM_WRITE))
        return USER_EFAULT;
    if (call == SYS_NET_READ && c->in.count) {
        if (bytes > c->in.count) bytes = c->in.count;
        unsigned length = (unsigned)bytes, first = ring_run(&c->in);
        if (first > length) first = length;
        if (!vm_copy_to_user(space, b, c->in.data + c->in.head, first) ||
            !vm_copy_to_user(space, b + first, c->in.data, length - first))
            return USER_EFAULT;
        ring_drop(&c->in, length);
        network_taken(c->pcb, length);
        return (int32_t)length;
    }
    if (c->state == USER_NET_FAILED) return c->error;
    if (c->state != USER_NET_CONNECTED) return USER_EAGAIN;
    if (call == SYS_NET_READ) return c->eof ? 0 : USER_EAGAIN;
    if (bytes > tcp_sndbuf(c->pcb)) bytes = tcp_sndbuf(c->pcb);
    if (!bytes) return USER_EAGAIN;
    if (!vm_copy_from_user(space, io_buffer, b, bytes)) return USER_EFAULT;
    err_t error = tcp_write(c->pcb, io_buffer, (u16_t)bytes, TCP_WRITE_FLAG_COPY);
    if (error != ERR_OK) return error_code(error);
    (void)tcp_output(c->pcb);
    return (int32_t)bytes;
}

bool network_service_pending(void) {
    return wifi_setup_pending() || file_server_pending();
}

/* A file transfer's steps take turns with Wi-Fi's work. */
void network_service_work(void) {
    static bool files_turn;
    if (file_server_pending() && (files_turn || !wifi_setup_pending())) {
        files_turn = false;
        file_server_service();
    } else {
        files_turn = true;
        wifi_setup_service();
    }
}
