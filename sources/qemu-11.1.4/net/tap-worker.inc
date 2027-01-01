/* SPDX-License-Identifier: GPL-2.0-or-later
 * One reader and one BQL consumer. The reader never touches a virtqueue.
 * One slot always remains reserved until read() has finished.
 */
#ifndef TAP_READER_TEST
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#endif
#include <poll.h>

#define RX_CAP 512
#define RX_BYTES 2048  /* bridge path only: MTU 1500, vnet_hdr off */
typedef struct TapReader {
    QemuThread thread;
    QemuMutex lock;
    QemuCond room;
    QEMUBH *bh;
    int fd, wake[2];
    bool stop, fast, quit, waiting;
    uint64_t bursts;
    unsigned published;
    uint8_t separation[64];
    unsigned released, cursor, published_end;
    uint8_t separation2[64];
    unsigned head, tail, used, peak;
    uint64_t frames, waits, again, errors, bad;
    struct {
        unsigned len;
        uint8_t bytes[RX_BYTES];
    } slot[RX_CAP];
} TapReader;

static void *tap_reader_main(void *opaque)
{
    TapReader *r = opaque;
    struct pollfd fds[] = {{r->fd, POLLIN, 0}, {r->wake[0], POLLIN, 0}};

    for (;;) {
        int ready = RETRY_ON_EINTR(poll(fds, 2, -1));
        if (ready < 0 || fds[1].revents || !(fds[0].revents & POLLIN)) {
            if (ready < 0 || !fds[1].revents) {
                r->errors++;
            }
            return NULL;
        }
        for (;;) {
            ssize_t len;
            bool notify;

            qemu_mutex_lock(&r->lock);
            while (!r->stop && r->used == RX_CAP) {
                r->waits++;
                qemu_cond_wait(&r->room, &r->lock);
            }
            if (r->stop) {
                qemu_mutex_unlock(&r->lock);
                return NULL;
            }
            qemu_mutex_unlock(&r->lock);
            len = RETRY_ON_EINTR(read(r->fd, r->slot[r->head].bytes, RX_BYTES));
            if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                r->again++;
                break;
            }
            if (len <= 0) {
                r->errors++;
                return NULL;
            }
            if (len == RX_BYTES) {
                r->bad++; /* refuse a possibly truncated oversized frame */
                continue;
            }
            r->slot[r->head].len = len;
            qemu_mutex_lock(&r->lock);
            r->head = (r->head + 1) % RX_CAP;
            notify = r->used++ == 0;
            r->peak = MAX(r->peak, r->used);
            r->frames++;
            qemu_mutex_unlock(&r->lock);
            if (notify) {
                qemu_bh_schedule(r->bh);
            }
        }
    }
}

/* Each producer burst is published once. No delay to fill a batch:
 * EAGAIN immediately publishes even a single short frame. */
static void *tap_fast_main(void *opaque)
{
    TapReader *r = opaque;
    struct pollfd fds[] = {{r->fd, POLLIN, 0}, {r->wake[0], POLLIN, 0}};
    unsigned head = 0;

    for (;;) {
        int ready = RETRY_ON_EINTR(poll(fds, 2, -1));
        if (ready < 0 || fds[1].revents || !(fds[0].revents & POLLIN)) {
            if (ready < 0 || !fds[1].revents) {
                r->errors++;
            }
            return NULL;
        }
        while (!__atomic_load_n(&r->quit, __ATOMIC_ACQUIRE)) {
            unsigned tail = __atomic_load_n(&r->released, __ATOMIC_ACQUIRE);
            unsigned room = RX_CAP - (head - tail);
            unsigned count = 0;
            bool drained = false, failed = false;

            if (!room) {
                /* Pair the recheck with the consumer's release. The lock
                 * closes the gap between the test and sleeping. */
                qemu_mutex_lock(&r->lock);
                __atomic_store_n(&r->waiting, true, __ATOMIC_SEQ_CST);
                while (!r->stop && head - __atomic_load_n(&r->released,
                                           __ATOMIC_SEQ_CST) == RX_CAP) {
                    r->waits++;
                    qemu_cond_wait(&r->room, &r->lock);
                }
                __atomic_store_n(&r->waiting, false, __ATOMIC_SEQ_CST);
                qemu_mutex_unlock(&r->lock);
                continue;
            }
            for (unsigned i = 0; i < room && i < 32; i++) {
                unsigned pos = head % RX_CAP;
        ssize_t len = RETRY_ON_EINTR(read(r->fd, r->slot[pos].bytes,
                                                  RX_BYTES));
                if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    r->again++;
                    drained = true;
                    break;
                }
                if (len <= 0) {
                    r->errors++;
                    failed = true;
                    break;
                }
                if (len == RX_BYTES) {
                    r->bad++;
                    continue;
                }
                r->slot[pos].len = len;
                count++;
                head++;
            }
            if (count) {
                r->frames += count;
                r->bursts++;
                r->peak = MAX(r->peak, head - tail);
        __atomic_store_n(&r->published, head, __ATOMIC_RELEASE);
                qemu_bh_schedule(r->bh);
            }
            if (failed) {
                return NULL;
            }
            if (drained) {
                break;
            }
        }
        if (__atomic_load_n(&r->quit, __ATOMIC_ACQUIRE)) {
            return NULL;
        }
    }
}

/* Only the BQL consumer modifies cursor. A borrowed slot stays reserved
 * until delivery returns. QEMU copies queued packets in net/queue.c. */
static int tap_fast_next(TapReader *r, uint8_t **buf)
{
    unsigned pos = r->cursor % RX_CAP;
    /* One acquire per published span. Never retain a slot past release. */
    if (r->cursor == r->published_end) {
        r->published_end = __atomic_load_n(&r->published, __ATOMIC_ACQUIRE);
    }
    if (r->cursor == r->published_end) {
        return 0;
    }
    *buf = r->slot[pos].bytes;
    r->cursor++;
    return r->slot[pos].len;
}

static void tap_fast_release(TapReader *r)
{
    __atomic_store_n(&r->released, r->cursor, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&r->waiting, __ATOMIC_SEQ_CST)) {
        qemu_mutex_lock(&r->lock);
        qemu_cond_signal(&r->room);
        qemu_mutex_unlock(&r->lock);
    }
}

static TapReader *tap_reader_new(TAPState *s, bool fast)
{
    TapReader *r = g_new0(TapReader, 1);
    int flags = fcntl(s->fd, F_GETFL);
    if (flags < 0 || !(flags & O_NONBLOCK) || pipe2(r->wake, O_CLOEXEC) < 0) {
        error_report("QEMU-VMM needs a wake pipe and nonblocking TAP");
        exit(EXIT_FAILURE);
    }
    r->fd = s->fd;
    r->fast = fast;
    qemu_mutex_init(&r->lock);
    qemu_cond_init(&r->room);
    r->bh = qemu_bh_new(tap_send, s);
    qemu_thread_create(&r->thread, "tap-rx", fast ? tap_fast_main : tap_reader_main, r,
                       QEMU_THREAD_JOINABLE);
    return r;
}

static bool tap_reader_pending(TapReader *r)
{
    bool pending;
    if (r->fast) {
        return r->cursor != __atomic_load_n(&r->published, __ATOMIC_ACQUIRE);
    }
    qemu_mutex_lock(&r->lock);
    pending = r->used != 0;
    qemu_mutex_unlock(&r->lock);
    return pending;
}

static int tap_reader_take(TapReader *r, uint8_t *dst)
{
    int len = 0;
    qemu_mutex_lock(&r->lock);
    if (r->used) {
        len = r->slot[r->tail].len;
        memcpy(dst, r->slot[r->tail].bytes, len);
        r->tail = (r->tail + 1) % RX_CAP;
        if (r->used-- == RX_CAP) {
            qemu_cond_signal(&r->room);
        }
    }
    qemu_mutex_unlock(&r->lock);
    return len;
}

static void tap_reader_stop(TapReader *r)
{
    qemu_mutex_lock(&r->lock);
    r->stop = true;
    __atomic_store_n(&r->quit, true, __ATOMIC_RELEASE);
    qemu_cond_signal(&r->room);
    qemu_mutex_unlock(&r->lock);
    close(r->wake[1]); /* POLLHUP also wakes an idle reader */
    qemu_thread_join(&r->thread);
    if (r->fast) {
        r->used = r->published - r->released;
        info_report("QEMU-VMM bursts=%" PRIu64, r->bursts);
    }
    close(r->wake[0]);
    qemu_bh_delete(r->bh);
    info_report("QEMU-VMM frames=%" PRIu64 " peak=%u pending=%u full_waits=%" PRIu64
                " eagain=%" PRIu64 " read_errors=%" PRIu64 " oversize=%" PRIu64,
                r->frames, r->peak, r->used, r->waits, r->again, r->errors, r->bad);
    qemu_cond_destroy(&r->room);
    qemu_mutex_destroy(&r->lock);
    g_free(r);
}
