/* The guest's name lookups (host/dns_proxy.c), in packets whose lengths do not agree. Nothing is asked of the network. */
#include <arpa/inet.h>
#include <dns_sd.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "dns_proxy.h"
#include "machine.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* The system's resolver, replaced: no lookup starts, so every query the proxy takes is handed back. */
DNSServiceErrorType DNSServiceQueryRecord(DNSServiceRef *ref, DNSServiceFlags flags, uint32_t interface, const char *name,
                                          uint16_t type, uint16_t cls, DNSServiceQueryRecordReply callback, void *context) {
    (void)ref, (void)flags, (void)interface, (void)name, (void)type, (void)cls, (void)callback, (void)context;
    return kDNSServiceErr_Unknown;
}

static _Atomic uint32_t handed_back;
static void take_back(const uint8_t *frame, uint32_t len, int to_guest) {
    (void)frame;
    if (!to_guest) atomic_store(&handed_back, len);
}

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }

/* An Ethernet frame with a UDP datagram from the guest; `extra` is added to the IP length only. Returns its length. */
static uint32_t udp_frame(uint8_t *f, const char *to, unsigned port, const void *data, unsigned len, unsigned extra) {
    static const uint8_t macs[12] = {0x52, 0x55, 10, 0, 2, 2, 2, 0, 0, 0x12, 0x34, 0x56};
    unsigned iplen = 20 + 8 + len + extra;
    memcpy(f, macs, 12);
    f[12] = 0x08, f[13] = 0;
    uint8_t *ip = f + 14, *udp = ip + 20;
    memset(ip, 0, 28);
    ip[0] = 0x45, ip[8] = 64, ip[9] = 17;
    put16(ip + 2, iplen);
    inet_pton(AF_INET, "10.0.2.15", ip + 12);
    inet_pton(AF_INET, to, ip + 16);
    uint32_t sum = 0;
    for (int i = 0; i < 20; i += 2) sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    put16(ip + 10, ~sum & 0xffff);
    put16(udp, 5000);
    put16(udp + 2, port);
    put16(udp + 4, 8 + len);
    memcpy(udp + 8, data, len);
    memset(udp + 8 + len, 0x41, extra);
    return 14 + iplen;
}

static void test_dns_lengths(void) {
    static const uint8_t query[] = {0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 4, 't', 'e', 's', 't', 0, 0, 1, 0, 1};
    static uint8_t frame[2048];
    hv_knob[HV_K_DNSPROXY] = 1;
    hv_dns_proxy_start();
    uint32_t len = udp_frame(frame, "10.0.2.3", 53, query, sizeof query, 0);
    CHECK(hv_dns_proxy_take(frame, len, take_back) == 1);
    for (int i = 0; i < 5000 && !atomic_load(&handed_back); i++) usleep(1000);
    CHECK(atomic_load(&handed_back) == len);
    len = udp_frame(frame, "10.0.2.3", 53, query, sizeof query, 1000); /* a packet longer than its datagram */
    CHECK(hv_dns_proxy_take(frame, len, take_back) == 0);
    len = udp_frame(frame, "10.0.2.3", 53, query, sizeof query, 1);
    CHECK(hv_dns_proxy_take(frame, len, take_back) == 0);
    hv_dns_proxy_stop();
}

int main(void) {
    alarm(60);
    test_dns_lengths();
    printf(failures ? "%d failures\n" : "ok\n", failures);
    return failures != 0;
}
