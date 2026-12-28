/* The USB controller (devices/xhci.c) and the USB device port (devices/virtio_usb.c, devices/bdif.c): rings, lengths and
   addresses that do not fit. The guest's driver is played here; nothing is translated or run. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bdif.h"
#include "vmapple.h"
#include "xhci.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define RAM_SIZE (32ull << 20)
#define BAR VMAPPLE_PCIE_MMIO /* the controller's registers */
#define DOORBELL(n) (BAR + 0x2000 + 4u * (n))

static HvMachine m;
static HvPcie *bus;
static HvXhci *x;
static HvBdif *bdif;
static HvVirtioUsb *port;

static uint32_t rd32(uint64_t pa) {
    uint32_t v = 0;
    hv_phys_read(&m, pa, &v, 4);
    return v;
}
static void wr32(uint64_t pa, uint32_t v) { hv_phys_write(&m, pa, &v, 4); }
static void wr64(uint64_t pa, uint64_t v) { hv_phys_write(&m, pa, &v, 8); }
static uint8_t *ram(uint64_t pa) { return hv_phys_ptr(&m, pa, 1); }

/* ---- the USB controller ---- */

/* Where the driver keeps its structures. */
enum {
    DCBAA = VMAPPLE_MEM + 0x10000, ERST = VMAPPLE_MEM + 0x11000, INPUT = VMAPPLE_MEM + 0x12000,
    OUTPUT = VMAPPLE_MEM + 0x13000, EP0_RING = VMAPPLE_MEM + 0x14000, IN_RING = VMAPPLE_MEM + 0x15000,
    BUFFER = VMAPPLE_MEM + 0x16000, CMD_RING = VMAPPLE_MEM + 0x20000, EVENT_RING = VMAPPLE_MEM + 0x100000,
};
#define EVENTS 0x8000u /* more than any test makes, so the event ring never wraps */
#define EP_IN 3        /* the interrupt IN endpoint's index */
#define IOC (1u << 5)

enum { NORMAL = 1, SETUP = 2, DATA = 3, STATUS = 4, LINK = 6, NOOP = 8, ENABLE_SLOT = 9, ADDRESS_DEVICE = 11, CONFIGURE_EP = 12,
       DISABLE_SLOT = 10, RESET_EP = 14, STOP_EP = 15, SET_DEQUEUE = 16, NOOP_CMD = 23, TRANSFER_EVENT = 32, COMMAND_EVENT = 33 };

typedef struct { uint64_t ring; unsigned n; } Ring;
static Ring cmd, ep0, in_ep;
static unsigned seen; /* events read so far */

static uint64_t trb(Ring *r, uint64_t param, uint32_t status, uint32_t control) {
    uint64_t at = r->ring + 16ull * r->n++;
    uint32_t t[4] = {(uint32_t)param, (uint32_t)(param >> 32), status, control | 1};
    memcpy(ram(at), t, 16);
    return at;
}
static uint64_t command(int type, uint64_t param, int slot, int ep) {
    return trb(&cmd, param, 0, (uint32_t)type << 10 | (uint32_t)ep << 16 | (uint32_t)slot << 24);
}

typedef struct { uint64_t param; uint32_t status; int type, cc; } Event;
/* The next event the driver has not seen; type 0 if there is none. */
static Event next_event(void) {
    uint32_t t[4];
    memcpy(t, ram(EVENT_RING + 16ull * seen), 16);
    if (!(t[3] & 1)) return (Event){0};
    seen++;
    return (Event){(uint64_t)t[1] << 32 | t[0], t[2], (t[3] >> 10) & 0x3f, (int)(t[2] >> 24)};
}
static unsigned skip_events(void) {
    unsigned n = 0;
    while (next_event().type) n++;
    return n;
}

/* Reset the controller and give it empty rings, as a driver does at start. */
static void start_controller(void) {
    memset(ram(DCBAA), 0, 0x10000);
    memset(ram(CMD_RING), 0, EVENT_RING - CMD_RING);
    memset(ram(EVENT_RING), 0, EVENTS * 16);
    cmd = (Ring){CMD_RING, 0}, ep0 = (Ring){EP0_RING, 0}, in_ep = (Ring){IN_RING, 0};
    seen = 0;
    wr32(BAR + 0x40, 2); /* HCRST */
    uint64_t segment[2] = {EVENT_RING, EVENTS};
    memcpy(ram(ERST), segment, 16);
    wr32(BAR + 0x1000 + 0x28, 1);
    wr64(BAR + 0x1000 + 0x30, ERST);
    wr64(BAR + 0x40 + 0x30, DCBAA);
    wr64(BAR + 0x40 + 0x18, CMD_RING | 1);
    wr32(BAR + 0x40, 1); /* run */
    skip_events();
}

/* Slot 1: the device on a port (1 keyboard, 2 trackpad), addressed and with its interrupt endpoint configured. */
static void start_device(int on_port) {
    start_controller();
    wr64(DCBAA + 8, OUTPUT);
    uint32_t *in = (uint32_t *)ram(INPUT); /* control context, slot context, then the endpoints by index */
    in[1] = 1 | 2 | 1u << EP_IN;
    in[8 + 1] = (uint32_t)on_port << 16;
    in[8 * 2 + 2] = (uint32_t)EP0_RING | 1;
    in[8 * (EP_IN + 1) + 2] = (uint32_t)IN_RING | 1;
    command(ENABLE_SLOT, 0, 0, 0);
    command(ADDRESS_DEVICE, INPUT, 1, 0);
    command(CONFIGURE_EP, INPUT, 1, 0);
    wr32(DOORBELL(0), 0);
    for (int i = 0; i < 3; i++) {
        Event e = next_event();
        CHECK(e.type == COMMAND_EVENT && e.cc == 1);
    }
    CHECK(x->slots[1].dev == on_port - 1);
    wr32(DOORBELL(1), EP_IN);
}

static uint64_t setup(uint8_t type, uint8_t request, uint16_t value, uint16_t length) {
    return trb(&ep0, type | (uint64_t)request << 8 | (uint64_t)value << 16 | (uint64_t)length << 48, 8, (uint32_t)SETUP << 10 | 1u << 6);
}
static uint64_t data_in(uint64_t buffer, uint32_t length) {
    return trb(&ep0, buffer, length, (uint32_t)DATA << 10 | 1u << 16 | IOC);
}

static void test_capabilities(void) {
    CHECK((rd32(BAR) & 0xff) == 0x40);
    CHECK(rd32(BAR + 0x14) == 0x2000); /* DBOFF */
    for (uint32_t off = 0x1c; off < 0x40; off += 4) CHECK(rd32(BAR + off) == 0);
    uint64_t v = ~0ull;
    hv_phys_read(&m, BAR + 0x38, &v, 8);
    CHECK(v == 0);
}

static void test_reports(void) {
    /* A key arrives in the buffer the driver posted. */
    start_device(1);
    memset(ram(BUFFER), 0xee, 16);
    uint64_t at = trb(&in_ep, BUFFER, 8, (uint32_t)NORMAL << 10 | IOC);
    hv_xhci_key(x, 4, 1);
    hv_xhci_poll(x);
    Event e = next_event();
    CHECK(e.type == TRANSFER_EVENT && e.cc == 1 && e.param == at);
    CHECK(ram(BUFFER)[2] == 4 && ram(BUFFER)[8] == 0xee);
    /* A buffer of no bytes at the very start of RAM takes the report and nothing is written. */
    memset(ram(VMAPPLE_MEM), 0xee, 8);
    at = trb(&in_ep, VMAPPLE_MEM, 0, (uint32_t)NORMAL << 10 | IOC);
    hv_xhci_key(x, 4, 0);
    hv_xhci_poll(x);
    e = next_event();
    CHECK(e.type == TRANSFER_EVENT && e.cc == 1 && e.param == at);
    CHECK(ram(VMAPPLE_MEM)[0] == 0xee);
}

static void test_control_requests(void) {
    start_device(2);
    memset(ram(BUFFER), 0xee, 64);
    setup(0x80, 6, 0x100, 18); /* the device descriptor */
    data_in(BUFFER, 18);
    trb(&ep0, 0, 0, (uint32_t)STATUS << 10 | IOC);
    setup(0xa1, 1, 0x013f, 16); /* input report 0x3f: sixteen zeros */
    data_in(BUFFER + 32, 16);
    trb(&ep0, 0, 0, (uint32_t)STATUS << 10 | IOC);
    wr32(DOORBELL(1), 1);
    CHECK(ram(BUFFER)[0] == 18 && ram(BUFFER)[8] == 0xac && ram(BUFFER)[18] == 0xee);
    int zeros = 1;
    for (int i = 0; i < 16; i++) zeros &= ram(BUFFER + 32)[i] == 0;
    CHECK(zeros);
    CHECK(ram(BUFFER + 32)[16] == 0xee);
    CHECK(skip_events() == 4);
}

/* DMA reaches RAM only: a transfer or a context placed on the controller's own doorbells rings none of them. */
static void test_dma_to_registers(void) {
    start_device(1);
    command(DISABLE_SLOT, 0, 1, 0); /* waits for a doorbell */
    memset(ram(BUFFER), 0xee, 32);
    setup(0x80, 0, 0, 2); /* GET_STATUS: two zeros */
    data_in(DOORBELL(0), 2);
    setup(0x80, 6, 0x100, 18);
    data_in(BUFFER, 18);
    wr32(DOORBELL(1), 1);
    CHECK(x->slots[1].dev == 0);
    CHECK(ram(BUFFER)[0] == 18);
    CHECK(next_event().type == TRANSFER_EVENT && next_event().type == TRANSFER_EVENT && next_event().type == 0);

    /* The trackpad's report starts with 2: as a doorbell value, an endpoint of the same slot. */
    start_device(2);
    uint64_t at = trb(&in_ep, DOORBELL(1), 4, (uint32_t)NORMAL << 10 | IOC);
    hv_xhci_touch_button(x, 1);
    hv_xhci_poll(x);
    CHECK(x->slots[1].ep_running[2] == 0);
    CHECK(next_event().param == at);
    hv_xhci_touch_button(x, 0);

    /* An output context whose endpoint 2 is doorbell 0: the commands still finish in order. */
    start_controller();
    wr64(DCBAA + 8, DOORBELL(0) - 32 * 2);
    uint64_t first = command(RESET_EP, 0, 1, 2), second = command(ENABLE_SLOT, 0, 0, 0);
    wr32(DOORBELL(0), 0);
    CHECK(next_event().param == first);
    CHECK(next_event().param == second);
}

static void test_endpoint_ids(void) {
    start_device(1);
    uint32_t before[8];
    memcpy(before, ram(OUTPUT), 32);
    static const int types[3] = {RESET_EP, STOP_EP, SET_DEQUEUE};
    for (int i = 0; i < 3; i++) command(types[i], 0, 1, 0);
    wr32(DOORBELL(0), 0);
    for (int i = 0; i < 3; i++) CHECK(next_event().cc == 5); /* TRB error */
    CHECK(!memcmp(before, ram(OUTPUT), 32)); /* the slot's own context */
    command(STOP_EP, 0, 1, EP_IN);
    wr32(DOORBELL(0), 0);
    CHECK(next_event().cc == 1);
    CHECK((rd32(OUTPUT + 32 * EP_IN) & 7) == 3 && !x->slots[1].ep_running[EP_IN]);
}

/* Rings without an end, or outside RAM: each doorbell comes back (or the test's alarm ends it). */
static void test_rings(void) {
    /* A dequeue pointer above RAM, with the cycle state an address without memory would match. */
    start_controller();
    wr64(BAR + 0x40 + 0x18, 1ull << 44);
    wr32(DOORBELL(0), 0);
    CHECK(skip_events() == 0);

    /* A command and a link back to it that does not toggle the cycle. */
    start_controller();
    command(NOOP_CMD, 0, 0, 0);
    trb(&cmd, CMD_RING, 0, (uint32_t)LINK << 10);
    wr32(DOORBELL(0), 0);
    CHECK(skip_events() > 0);
    /* The driver ends the loop: the next commands run. */
    cmd.n = 0;
    uint64_t at = command(ENABLE_SLOT, 0, 0, 0);
    memset(ram(CMD_RING + 16), 0, 16);
    hv_xhci_poll(x);
    CHECK(next_event().param == at);

    /* More commands at once than one go takes: polling gets them all. */
    start_controller();
    for (int i = 0; i < 10000; i++) command(NOOP_CMD, 0, 0, 0);
    wr32(DOORBELL(0), 0);
    for (int i = 0; i < 10; i++) hv_xhci_poll(x);
    CHECK(skip_events() == 10000);

    /* The same for the control endpoint. */
    start_device(1);
    trb(&ep0, 0, 0, (uint32_t)NOOP << 10);
    trb(&ep0, EP0_RING, 0, (uint32_t)LINK << 10);
    wr32(DOORBELL(1), 1);
    hv_xhci_poll(x);
    command(SET_DEQUEUE, 1ull << 44, 1, 1);
    wr32(DOORBELL(0), 0);
    wr32(DOORBELL(1), 1);
    CHECK(x->slots[1].ep[1].dequeue == 1ull << 44);

    /* And the interrupt endpoint, where such a TRB takes no report. */
    start_device(1);
    trb(&in_ep, 0, 0, (uint32_t)NOOP << 10);
    trb(&in_ep, IN_RING, 0, (uint32_t)LINK << 10);
    hv_xhci_key(x, 5, 1);
    hv_xhci_poll(x);
    CHECK(x->rhead != x->rtail);
    hv_xhci_key(x, 5, 0);
}

/* ---- the USB device port ---- */

#define VQ (VMAPPLE_MEM + 0x200000)        /* the response queue: descriptors, available ring, used ring */
#define PAYLOAD (VMAPPLE_MEM + 0x400000)   /* one 4 MB buffer */
#define NOWHERE 0x0000100000000000ull      /* no memory and no device */
#define MAX_RESPONSE (4u << 20)            /* HV_VUSB_MAX_RESPONSE */
#define MAX_WAITING (64ull << 20)          /* HV_VUSB_MAX_WAITING */

typedef struct { uint64_t addr; uint32_t len; uint16_t flags, next; } Desc;

static uint64_t waiting_bytes(void) {
    uint64_t n = 0;
    for (uint32_t i = port->in_head; i != port->in_tail; i++) n += port->in[i % HV_VUSB_RING].len;
    return n;
}

static void start_queue(void) {
    memset(ram(VQ), 0, 0x3000);
    HvVirtq *q = &port->vio.q[1];
    memset(q, 0, sizeof *q);
    q->size = 64, q->enabled = 1;
    q->desc = VQ, q->avail = VQ + 0x1000, q->used = VQ + 0x2000;
    port->vio.status = 0;
    hv_virtio_usb_poll(port);
    port->vio.status = 4; /* DRIVER_OK */
    hv_virtio_usb_poll(port);
}

/* Offer a response in n readable buffers. */
static void offer(const HvVirtqSeg *seg, int n) {
    Desc *d = (Desc *)ram(VQ);
    for (int i = 0; i < n; i++) d[i] = (Desc){seg[i].addr, seg[i].len, i + 1 < n, (uint16_t)(i + 1)};
    uint16_t *avail = (uint16_t *)ram(VQ + 0x1000);
    avail[2 + avail[1] % 64] = 0;
    avail[1]++;
    hv_virtio_usb_poll(port);
}

static void test_virtio_responses(void) {
    start_queue();
    uint8_t *p = ram(PAYLOAD);
    for (uint32_t i = 0; i < 65536; i++) p[i] = (uint8_t)(i * 7);
    p[0] = HV_VUSB_RSP_DATA, p[1] = 0x81;
    /* 64 KB in four pieces arrives whole. */
    HvVirtqSeg s[32];
    for (int i = 0; i < 4; i++) s[i] = (HvVirtqSeg){PAYLOAD + 16384u * i, 16384, 0};
    offer(s, 4);
    HvVusbMsg r = {0};
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1);
    CHECK(r.type == HV_VUSB_RSP_DATA && r.len == 65534 && r.data && !memcmp(r.data, p + 2, 65534));
    free(r.data);

    /* Its second buffer is not in memory: only what was copied counts. */
    s[0] = (HvVirtqSeg){PAYLOAD, 8, 0};
    s[1] = (HvVirtqSeg){NOWHERE, 0x80000000u, 0};
    offer(s, 2);
    CHECK(waiting_bytes() <= MAX_RESPONSE);
    hv_vusb_flush(port);
    s[1].len = 64;
    offer(s, 2);
    memset(&r, 0, sizeof r);
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1 && r.len == 6);
    free(r.data);

    /* The same 4 MB over and over: refused, the host's read ends, and the driver gets its buffer back. */
    for (int i = 0; i < 32; i++) s[i] = (HvVirtqSeg){PAYLOAD, 4u << 20, 0};
    uint16_t used = ((uint16_t *)ram(VQ + 0x2000))[1];
    offer(s, 32);
    CHECK((uint16_t)(((uint16_t *)ram(VQ + 0x2000))[1] - used) == 1);
    memset(&r, 0, sizeof r);
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1);
    CHECK(r.type == HV_VUSB_RSP_ABORT && r.len == 0);
    free(r.data);

    /* Responses nobody reads stop at the total, and reading makes room again. */
    s[0] = (HvVirtqSeg){PAYLOAD, 4u << 20, 0};
    for (int i = 0; i < 20; i++) offer(s, 1);
    uint64_t full = waiting_bytes();
    CHECK(full <= MAX_WAITING && full > MAX_WAITING / 2);
    memset(&r, 0, sizeof r);
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1);
    free(r.data);
    offer(s, 1);
    CHECK(waiting_bytes() == full);
    hv_vusb_flush(port);
    CHECK(waiting_bytes() == 0);
    offer(s, 1);
    CHECK(waiting_bytes() == (4u << 20) - 2);
    port->vio.status = 0;
    hv_virtio_usb_poll(port);
}

static void test_rom_responses(void) {
    uint64_t channel = VMAPPLE_BDOOR + 0x100000, chain = VMAPPLE_MEM + 0x210000;
    wr32(channel + 0x400, 1);
    wr32(channel + 0x410, 1);
    struct { uint64_t addr; uint32_t len; uint16_t one, flags; } d[5];
    ram(PAYLOAD)[0] = HV_VUSB_RSP_DATA, ram(PAYLOAD)[1] = 0x81;
    d[0].addr = PAYLOAD, d[0].len = 4096, d[0].one = 1, d[0].flags = 0;
    memcpy(ram(chain), d, 16);
    wr64(channel + 0x408, chain);
    HvVusbMsg r = {0};
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1 && r.type == HV_VUSB_RSP_DATA && r.len == 4094);
    free(r.data);
    for (int i = 0; i < 5; i++) d[i] = d[0], d[i].len = 4u << 20, d[i].flags = i < 4;
    memcpy(ram(chain), d, sizeof d);
    wr64(channel + 0x408, chain);
    CHECK(rd32(channel + 0x10) == 1); /* done */
    memset(&r, 0, sizeof r);
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1);
    CHECK(r.type == HV_VUSB_RSP_ABORT && r.len == 0);
    free(r.data);
    wr32(channel + 0x400, 0);
}

int main(void) {
    alarm(120); /* a ring or a lock that never ends fails here; the whole test takes a few seconds */
    if (hv_machine_init(&m, 4 << 20) != 0) {
        fprintf(stderr, "no machine\n");
        return 1;
    }
    uint8_t *mem = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED || hv_machine_add_ram(&m, VMAPPLE_MEM, RAM_SIZE, mem, 0) != 0) {
        fprintf(stderr, "no guest memory\n");
        return 1;
    }
    HvGic *gic = hv_gicv3_create(&m, VMAPPLE_GIC_DIST, VMAPPLE_GIC_REDIST);
    bus = hv_pcie_create(&m, gic, VMAPPLE_PCIE_ECAM, 0x10000000, VMAPPLE_PCIE_MMIO, 0x1fff0000, 32 + VMAPPLE_IRQ_PCIE);
    x = hv_xhci_create(&m, bus);
    port = hv_virtio_usb_create(&m, bus);
    bdif = hv_bdif_create(&m, VMAPPLE_BDOOR, NULL, NULL);
    bdif->usb = port;
    uint64_t cfg = VMAPPLE_PCIE_ECAM + ((uint64_t)x->pci.slot << 15);
    wr32(cfg + 0x10, (uint32_t)BAR);
    wr32(cfg + 0x14, 0);
    wr32(cfg + 0x04, 0x6); /* memory, bus master */

    test_capabilities();
    test_reports();
    test_control_requests();
    test_dma_to_registers();
    test_endpoint_ids();
    test_rings();
    test_virtio_responses();
    test_rom_responses();
    printf(failures ? "%d failures\n" : "ok\n", failures);
    return failures != 0;
}
