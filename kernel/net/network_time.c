#include "network_time.h"
#include "system/entropy.h"
#include "system/clock.h"
#include "wire.h"
#include "lwip/dns.h"
#include "lwip/udp.h"

/* A bounded, unicast SNTPv4 client (RFC 5905). This bootstraps UTC, not
 * authenticated time: source/nonce checks prevent unrelated replies but do
 * not authenticate a server or protect against an on-path attacker.
 * https://developers.cloudflare.com/time-services/ntp/usage/ */
#define SECOND    1000000ull
#define NTP_EPOCH 2208988800ull

enum { IDLE, RESOLVING, WAITING };

static const char server[] = "time.cloudflare.com";

enum { SERVER_PORT = 123 };
static struct udp_pcb *socket;
static ip_addr_t remote;
static unsigned phase, generation, retry_seconds;
static bool connected, dns_busy, was_ready;
static uint64_t next_attempt, earliest_request, deadline, sent_at;
static unsigned char nonce[8];

static bool timestamp(const unsigned char *p, uint64_t *us) {
    uint64_t seconds = be32(p);
    if (!seconds && !be32(p + 4)) return false;
    /* The supported 2000--2099 range crosses the NTP era rollover in 2036. */
    if (seconds < NTP_EPOCH + SYSTEM_CLOCK_MIN_SECONDS) seconds += 1ull << 32;
    seconds -= NTP_EPOCH;
    if (seconds < SYSTEM_CLOCK_MIN_SECONDS || seconds >= SYSTEM_CLOCK_END_SECONDS) return false;
    *us = seconds * SECOND + (((uint64_t)be32(p + 4) * SECOND) >> 32);
    return true;
}

static void cancel(void) {
    if (socket) {
        udp_remove(socket);
        socket = 0;
    }
    phase = IDLE;
    ++generation;
    /* An outstanding DNS query owns its callback until lwIP completes it. */
}

static void retry(void) {
    cancel();
    next_attempt = time_us() + (uint64_t)retry_seconds * SECOND;
    if (retry_seconds < 900) {
        retry_seconds *= 2;
        if (retry_seconds > 900) retry_seconds = 900;
    }
}

static void received(void *, struct udp_pcb *pcb, struct pbuf *packet,
                     const ip_addr_t *address, u16_t port) {
    unsigned char data[48];
    uint64_t now = time_us();
    bool matches = phase == WAITING && pcb == socket && packet->tot_len == sizeof(data) &&
                   port == SERVER_PORT && ip_addr_cmp(address, &remote) && now < deadline &&
                   pbuf_copy_partial(packet, data, sizeof(data), 0) == sizeof(data);
    pbuf_free(packet);
    if (!matches || (data[0] & 7) != 4 || ((data[0] >> 3) & 7) < 3 || ((data[0] >> 3) & 7) > 4 ||
        memcmp(data + 24, nonce, 8))
        return;
    if (!data[1]) {
        /* Respect rate limiting with bounded backoff; clear on link change so a
         * single spoofed KoD DENY/RSTR cannot permanently disable time sync. */
        bool refused = !memcmp(data + 12, "DENY", 4) || !memcmp(data + 12, "RSTR", 4);
        unsigned poll = data[2] >= 4 && data[2] <= 17 ? 1u << data[2] : 3600;
        if (refused && poll < 3600) poll = 3600;
        if (poll < 60) poll = 60;
        retry();
        earliest_request = time_us() + (uint64_t)poll * SECOND;
        return;
    }
    uint64_t receive_us, transmit_us;
    if ((data[0] >> 6) == 3 || data[1] > 15 || !timestamp(data + 32, &receive_us) ||
        !timestamp(data + 40, &transmit_us) || transmit_us < receive_us || now < sent_at ||
        now - sent_at > 5 * SECOND || transmit_us - receive_us > now - sent_at + 1000)
        return;
    uint64_t roundtrip = now - sent_at, processing = transmit_us - receive_us;
    uint64_t utc = transmit_us + (roundtrip > processing ? (roundtrip - processing) / 2 : 0);
    if (!system_clock_synchronize(utc)) {
        retry();
        return;
    }
    cancel();
    retry_seconds = 15;
    next_attempt = now + 3600 * SECOND;
}

static void resolved(const char *, const ip_addr_t *address, void *context) {
    dns_busy = false;
    if ((unsigned)(uintptr_t)context != generation || phase != RESOLVING || !connected) return;
    if (!address || ip_addr_isany(address) || ip_addr_ismulticast(address) ||
        ip4_addr_isloopback(ip_2_ip4(address)) ||
        ip4_addr_get_u32(ip_2_ip4(address)) == 0xffffffffu) {
        retry();
        return;
    }
    remote = *address;
    socket = udp_new();
    if (!socket || udp_bind(socket, IP_ADDR_ANY, 0) != ERR_OK) {
        retry();
        return;
    }
    udp_recv(socket, received, 0);
    struct pbuf *packet = pbuf_alloc(PBUF_TRANSPORT, 48, PBUF_RAM);
    if (!packet) {
        retry();
        return;
    }
    unsigned char data[48] = {0};
    data[0] = 0x23;
    data[2] = 6;
    data[3] = (unsigned char)-20;
    /* An unpredictable transmit cookie also works before UTC is known. */
    if (!entropy_read_now(nonce, sizeof(nonce))) {
        pbuf_free(packet);
        retry();
        return;
    }
    if (!be32(nonce) && !be32(nonce + 4)) nonce[7] = 1;
    memcpy(data + 40, nonce, 8);
    pbuf_take(packet, data, sizeof(data));
    sent_at = time_us();
    deadline = sent_at + 5 * SECOND;
    earliest_request = sent_at + 15 * SECOND;
    phase = WAITING;
    err_t error = udp_sendto(socket, packet, &remote, SERVER_PORT);
    pbuf_free(packet);
    if (error != ERR_OK) retry();
}

void network_time_poll(bool online, uint64_t now) {
    if (connected != online) {
        connected = online;
        cancel();
        next_attempt = now;
        earliest_request = now;
        retry_seconds = 15;
    }
    bool ready = system_clock_ready();
    if (was_ready && !ready) next_attempt = now;
    was_ready = ready;
    if (!connected) return;
    if (phase != IDLE && now >= deadline) retry();
    if (phase != IDLE || dns_busy || now < next_attempt || now < earliest_request) return;
    phase = RESOLVING;
    dns_busy = true;
    ++generation;
    deadline = now + 10 * SECOND;
    ip_addr_t address;
    err_t error = dns_gethostbyname(server, &address, resolved, (void *)(uintptr_t)generation);
    if (error == ERR_OK) resolved(server, &address, (void *)(uintptr_t)generation);
    else if (error != ERR_INPROGRESS) {
        dns_busy = false;
        retry();
    }
}
