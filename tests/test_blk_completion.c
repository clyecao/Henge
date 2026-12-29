/* Real disk workers and virtqueues. Hold the first read until the CPU has
   scanned past its slot, then finish it during publication of the second. */
#include "virtio_blk.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_int release_first, wakes;

static int read_sector(HvDisk *disk, uint64_t off, const struct iovec *iov, int count) {
    if (off >= disk->size || count != 1 || iov->iov_len != 512) return -1;
    if (!off) while (!atomic_load(&release_first)) usleep(100);
    memset(iov->iov_base, (int)(off / 512), 512);
    return 0;
}

static void push(HvVirtio *v, int q, const HvVirtqElem *e, uint32_t written) {
    hv_virtq_push(v, q, e, written);
    if (e->head == 2) {
        HvVirtioBlk *b = v->dev;
        atomic_store(&release_first, 1);
        while (__atomic_load_n(&b->completed, __ATOMIC_ACQUIRE) < 5) usleep(100);
    }
}

#define hv_disk_readv read_sector
#define hv_virtq_push push
#define hv_machine_wake(m) ((void)atomic_fetch_add(&wakes, 1))
#include "../devices/virtio_blk.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define RAM 0x80000000ull
static HvMachine machine;
static _Alignas(16384) uint8_t mem[0x8000];

static void offer(uint16_t n, uint32_t type) {
    struct { uint32_t type, reserved; uint64_t sector; } h = {type, 0, n};
    unsigned at = 0x3000 + 1024 * n;
    uint32_t bytes = type == T_IN ? 513 : 1;
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d[] = {
        {RAM + at, sizeof h, 1, (uint16_t)(2 * n + 1)}, {RAM + at + sizeof h, bytes, 2, 0},
    };
    memcpy(mem + at, &h, sizeof h);
    memset(mem + at + sizeof h, 0xff, bytes);
    memcpy(mem + n * sizeof d, d, sizeof d);
    uint16_t head = 2 * n, index = n + 1;
    memcpy(mem + 0x1004 + 2 * n, &head, 2);
    memcpy(mem + 0x1002, &index, 2);
}

int main(void) {
    alarm(15);
    CHECK(!hv_machine_init(&machine, 4 << 20));
    CHECK(!hv_machine_add_ram(&machine, RAM, sizeof mem, mem, 0));
    HvGic *gic = hv_gicv3_create(&machine, 0x1000000, 0x2000000);
    HvPcie *bus = hv_pcie_create(&machine, gic, 0x3000000, 1 << 20, 0x10000000, 0x10000000, 32);
    CHECK(gic && bus);
    HvDisk disk = {.fd = -1, .wfd = -1, .size = 64 << 10};
    HvVirtioBlk *b = hv_virtio_blk_create(&machine, bus, &disk, HV_VBLK_ROOT);
    CHECK(b && b->workers_started >= 2);
    HvVirtio *v = &b->vio;
    v->status = 15;
    v->q[0] = (HvVirtq){.enabled = 1, .size = 16, .desc = RAM, .avail = RAM + 0x1000, .used = RAM + 0x2000};
    hv_virtio_blk_poll(b);
    CHECK(!b->look);

    /* Reads 1 and 2 finish together. The barrier and read 4 must wait for read 0. */
    for (int i = 0; i < 5; i++) offer(i, i == 3 ? T_APPLE_BARRIER : T_IN);
    v->notify(v, 0);
    while (__atomic_load_n(&b->completed, __ATOMIC_ACQUIRE) < 2) usleep(100);
    hv_virtio_blk_poll(b);
    hv_virtio_blk_stop(b);
    CHECK(atomic_load(&wakes) == 2 && b->requests == 4 && b->published == 0);
    CHECK(hv_virtio_blk_idle(b) && b->requests == 5 && b->queued_bytes == 0);
    CHECK(mem[0x2002] == 5 && mem[0x2004] == 2 && mem[0x2024] == 0);

    /* A paused VM can miss the doorbell. The first ready poll after restart
       must still consume a descriptor even without completed work. */
    offer(5, T_IN);
    v->notify(v, 0);
    v->status = 0;
    CHECK(!hv_virtio_blk_start(b));
    hv_virtio_blk_poll(b);
    CHECK(b->look && b->submitted == 5);
    v->status = 15;
    hv_virtio_blk_poll(b);
    hv_virtio_blk_drain(b);
    hv_virtio_blk_stop(b);
    CHECK(hv_virtio_blk_idle(b) && b->published == 6 && b->requests == 6);
    CHECK(atomic_load(&wakes) == 3 && mem[0x2002] == 6 && mem[0x202c] == 10);
    for (int i = 0; i < 6; i++) {
        uint8_t *data = mem + 0x3010 + i * 1024;
        CHECK(i == 3 ? data[0] == S_OK : data[0] == i && data[512] == S_OK);
    }
    hv_virtio_blk_destroy(b);
    hv_machine_free(&machine);
    free(bus);
    free(gic);
    puts("Disk completions: coalescing, mid-scan completion, barrier and resume passed");
    return 0;
}
