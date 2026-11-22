#include <fcntl.h>
#include <errno.h>
#include "../core/machine.h"
#include "disk.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>

#define DISK_IO_CHUNK (128u << 20)

int hv_disk_open(HvDisk *d, const char *path, uint64_t offset, int readonly) {
    d->wfd = -1;
    d->fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (d->fd < 0) return -1;
    struct stat st;
    if (fstat(d->fd, &st) != 0 || (uint64_t)st.st_size < offset) {
        close(d->fd);
        d->fd = -1;
        return -1;
    }
    d->offset = offset;
    d->size = (uint64_t)st.st_size - offset;
    d->readonly = readonly;
    /* HV_WRITE_CACHE=0: writes skip the host's cache (F_NOCACHE), so a long run of them cannot pile up
       gigabytes of dirty pages; reads stay cached, and the kernel keeps the two coherent. Off by default:
       on the Mac bench big writes took 2-3x as long that way (2 GB + sync 4-6 s -> 9-17 s) and everyday
       work was no faster. The phone's installer turns it on for the restore, which writes ~15 GB at once. */
    const char *wc = getenv("HV_WRITE_CACHE");
    if (!readonly && wc && !atoi(wc)) {
        d->wfd = open(path, O_RDWR);
        if (d->wfd >= 0 && fcntl(d->wfd, F_NOCACHE, 1) == -1) {
            close(d->wfd);
            d->wfd = -1;
        }
    }
    return 0;
}

void hv_disk_close(HvDisk *d) {
    if (d->fd >= 0) close(d->fd);
    if (d->wfd >= 0) close(d->wfd);
    d->fd = d->wfd = -1;
}

int hv_disk_read(HvDisk *d, uint64_t off, void *buf, uint64_t len) {
    if (off > d->size || len > d->size - off) return -1;
    uint8_t *p = buf;
    while (len) {
        size_t count = len > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)len;
        ssize_t n = pread(d->fd, p, count, (off_t)(d->offset + off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        off += (uint64_t)n;
        len -= (uint64_t)n;
    }
    return 0;
}

int hv_disk_write(HvDisk *d, uint64_t off, const void *buf, uint64_t len) {
    if (d->readonly || off > d->size || len > d->size - off) return -1;
    const uint8_t *p = buf;
    while (len) {
        size_t count = len > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)len;
        ssize_t n = pwrite(d->wfd >= 0 ? d->wfd : d->fd, p, count, (off_t)(d->offset + off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        off += (uint64_t)n;
        len -= (uint64_t)n;
    }
    return 0;
}

static int disk_iov(HvDisk *d, int fd, uint64_t off, const struct iovec *iov, int iovcnt, int write) {
    if (iovcnt <= 0) return 0;
    uint64_t total = 0;
    for (int i = 0; i < iovcnt; i++) total += iov[i].iov_len;
    if (off > d->size || total > d->size - off) return -1;
    struct iovec local[128];
    if (iovcnt == 1) {
        return write ? hv_disk_write(d, off, iov[0].iov_base, iov[0].iov_len)
                     : hv_disk_read(d, off, iov[0].iov_base, iov[0].iov_len);
    }
    int idx = 0;
    size_t skip = 0;
    while (idx < iovcnt) {
        int n = 0;
        uint64_t chunk = 0;
        while (idx + n < iovcnt && n < 128) {
            size_t len = iov[idx + n].iov_len - (n == 0 ? skip : 0);
            if (chunk && chunk + len > DISK_IO_CHUNK) break;
            if (len > DISK_IO_CHUNK) len = DISK_IO_CHUNK;
            local[n].iov_base = (uint8_t *)iov[idx + n].iov_base + (n == 0 ? skip : 0);
            local[n].iov_len = len;
            chunk += len;
            n++;
            if (chunk >= DISK_IO_CHUNK) break;
        }
        ssize_t got = write ? pwritev(fd, local, n, (off_t)(d->offset + off))
                            : preadv(fd, local, n, (off_t)(d->offset + off));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        off += (uint64_t)got;
        size_t adv = (size_t)got;
        while (adv && idx < iovcnt) {
            size_t rem = iov[idx].iov_len - skip;
            if (adv >= rem) {
                adv -= rem;
                idx++;
                skip = 0;
            } else {
                skip += adv;
                adv = 0;
            }
        }
    }
    return 0;
}

int hv_disk_readv(HvDisk *d, uint64_t off, const struct iovec *iov, int iovcnt) {
    return disk_iov(d, d->fd, off, iov, iovcnt, 0);
}

int hv_disk_writev(HvDisk *d, uint64_t off, const struct iovec *iov, int iovcnt) {
    if (d->readonly) return -1;
    return disk_iov(d, d->wfd >= 0 ? d->wfd : d->fd, off, iov, iovcnt, 1);
}

int hv_disk_zero(HvDisk *d, uint64_t off, uint64_t len) {
    static const uint8_t zeros[64 << 10];
    if (d->readonly || off > d->size || len > d->size - off) return -1;
    while (len) {
        uint64_t n = len > sizeof zeros ? sizeof zeros : len;
        if (hv_disk_write(d, off, zeros, n) != 0) return -1;
        off += n;
        len -= n;
    }
    return 0;
}

/* HV_FLUSH: 0 fsync; 1 nothing here, what was written is safe in the host's cache as long as the
   host runs; 2 fcntl(F_BARRIERFSYNC). */
int hv_disk_flush(HvDisk *d) {
    if (d->readonly) return 0;
    switch (hv_knob[HV_K_FLUSH]) {
    case 1: return 0;
    case 2: return fcntl(d->fd, F_BARRIERFSYNC) == -1 ? -1 : 0;
    default: return fsync(d->fd);
    }
}
