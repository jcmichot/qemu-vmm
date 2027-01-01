/* SPDX-License-Identifier: GPL-2.0-or-later
 * FreeBSD Ethernet transport. One endpoint per NIC, optional worker per pair.
 */
#include <sys/event.h>
#include "qemu/thread.h"
#include "../target/i386/bhyve/qa_net.h"

#include "qa-active.h"
#include "qa-segment.h"

typedef struct QAGroup {
    void *base;
    uint32_t queues, refs;
    size_t stride;
} QAGroup;

typedef struct QAClient {
    NetClientState nc;
    QAGroup *group;
    struct qn_fast *map;
    struct qn_wide *wide;
    unsigned capacity, frame_max;
    int fd, kq;
    /* Only the main loop changes ownership and calls network APIs. */
    bool threaded, tx_owned;
    /* A pending receive BH may outlive a transition to backpressure. */
    bool rx_armed, rx_blocked, rx_failed;
    QemuThread thread;
    QemuMutex lock;
    QemuCond wake;
    QEMUBH *complete;
    bool stop, want_tx, done_tx;
    int tx_error;
    /* Notification lifetime is bounded by the current receive callback. */
    QANotify notify;
    struct VirtIODevice *dev;
    struct VirtQueue *vq;
    unsigned group_size, grouped;
    uint64_t notifications, merged;
    uint64_t wakeups, signals, staged, doubles, csum, tso, segments;
    bool sleeping, offload, prefixed;
    uint32_t flight, ceiling;
    uint32_t tx_head, rx_tail;
    bool profile;
    uint64_t io_us[2], io_max[2], io_calls[2];
    QASegment packet;
    uint8_t rx_packet[QA_VHDR + QN_MAX];
    QEMUBH *tx_bh, *rx_bh;
    uint32_t limit, pending, first, count;
    uint64_t tx, rx, calls, reads, uncertain, invalid, stalls;
} QAClient;

/* The guest starts on queue zero until it negotiates extra pairs. */
bool qa_set_active(NetClientState *peer, uint32_t count)
{
    if (!peer || peer->info->type != NET_CLIENT_DRIVER_QA) {
        return true;
    }
    QAClient *s = DO_UPCAST(QAClient, nc, peer);
    if (s->group->queues == 1) {
        return count == 1;
    }
    if (ioctl(s->fd, QN_ACTIVE, &count)) {
        error_report("qa: activating queues: %s", strerror(errno));
        return false;
    }
    fprintf(stderr, "qa: active=%u\n", count);
    return true;
}

static int qa_transfer(QAClient *s, uint32_t *count)
{
    struct qn_io io = { .index = s->nc.queue_index, .count = *count };
    int64_t start = s->profile ? g_get_monotonic_time() : 0;
    int rc = ioctl(s->fd, QN_MQSEND, &io);
    if (s->profile) {
        int saved = errno;
        uint64_t us = g_get_monotonic_time() - start;
        s->io_calls[1]++;
        s->io_us[1] += us;
        s->io_max[1] = MAX(s->io_max[1], us);
        errno = saved;
    }
    if (!rc && qatomic_load_acquire(&s->map->tx_cons.value) != s->tx_head) {
        errno = EPROTO;
        return -1;
    }
    return rc;
}

/* A direction has at most one outstanding operation. Publication of a
 * request transfers its slots to the worker until the completion BH. */
static void qa_submit_job(QAClient *s)
{
    qemu_mutex_lock(&s->lock);
    s->tx_owned = s->want_tx = true;
    if (s->sleeping) {
        s->signals++;
        s->sleeping = false;
        qemu_cond_signal(&s->wake);
    }
    qemu_mutex_unlock(&s->lock);
}

static void *qa_worker(void *opaque)
{
    QAClient *s = opaque;

    qemu_mutex_lock(&s->lock);
    for (;;) {
        while (!s->stop && !s->want_tx) {
            s->sleeping = true;
            qemu_cond_wait(&s->wake, &s->lock);
            s->sleeping = false;
        }
        if (!s->want_tx) {
            break;
        }
        uint32_t n = s->flight;
        s->want_tx = false;
        s->wakeups++;
        qemu_mutex_unlock(&s->lock);
        int error = qa_transfer(s, &n) < 0 ? errno : 0;
        qemu_mutex_lock(&s->lock);
        s->tx_error = error;
        s->done_tx = true;
        qemu_bh_schedule(s->complete);
    }
    qemu_mutex_unlock(&s->lock);
    return NULL;
}

static void qa_account_tx(QAClient *s, int error)
{
    /* Never replay a possibly partially committed batch. */
    if (error) {
        if (!s->uncertain) {
            warn_report("qa: QN_SEND: %s", strerror(error));
        }
        s->uncertain += s->flight;
    } else {
        s->tx += s->flight;
    }
    s->flight = 0;
}

static struct qn_slot qa_tx_slot(QAClient *s)
{
    if (!s->pending && !s->tx_owned) {
        qemu_bh_schedule(s->tx_bh);
    }
    if (s->tx_owned) {
        s->staged++;
    }
    /* One submitted batch plus one pending batch fit in 32 slots. */
    return qn_slot_at(s->map, s->wide, s->tx_head + s->pending++, 1);
}

static void qa_drain_segments(QAClient *s)
{
    while (s->packet.size && s->pending < s->limit) {
        struct qn_slot f = qa_tx_slot(s);
        *f.len = qa_next(&s->packet, f.data);
        s->segments += s->packet.mss != 0;
    }
}

static void qa_tx_ready(QAClient *s)
{
    if (s->pending) {
        qemu_bh_schedule(s->tx_bh);
    }
    qa_drain_segments(s);
    if (!s->packet.size && s->pending < s->limit) {
        qemu_flush_queued_packets(&s->nc);
    }
}

static void qa_flush(void *opaque)
{
    QAClient *s = opaque;
    if (!s->pending || s->tx_owned) {
        return;
    }
    s->calls++;
    s->flight = s->pending;
    s->tx_head += s->flight;
    qatomic_store_release(&s->map->tx_prod.value, s->tx_head);
    s->pending = 0;
    /* Grow on saturation, shrink on sparse traffic. Never wait for a
     * full batch. The next batch is capped by the operator's ceiling. */
    if (s->flight == s->limit || s->packet.size) {
        s->limit = MIN(s->ceiling, 2 * s->limit);
    } else if (s->flight * 4 < s->limit) {
        s->limit = MAX(1U, s->limit / 2);
    }
    if (s->threaded) {
        qa_submit_job(s);
        qa_drain_segments(s);
        return;
    }
    int rc = qa_transfer(s, &s->flight);
    qa_account_tx(s, rc < 0 ? errno : 0);
    qa_tx_ready(s);
}

static ssize_t qa_receive_iov(NetClientState *nc, const struct iovec *iov,
                              int n)
{
    QAClient *s = DO_UPCAST(QAClient, nc, nc);
    size_t len = iov_size(iov, n);
    if (s->packet.size || s->pending == s->limit) {
        s->stalls++;
        return 0;
    }
    if (s->offload) {
        uint8_t vh[QA_VHDR];
        if (len < QA_VHDR + 14 || len - QA_VHDR > sizeof(s->packet.bytes) ||
            iov_to_buf(iov, n, 0, vh, QA_VHDR) != QA_VHDR ||
            iov_to_buf(iov, n, QA_VHDR, s->packet.bytes, len - QA_VHDR) != len - QA_VHDR ||
            !qa_prepare(&s->packet, vh, len - QA_VHDR)) {
            s->invalid++;
            return len;
        }
        s->csum += (vh[0] & 1) != 0;
        s->tso += s->packet.mss != 0;
        qa_drain_segments(s);
    } else if (len >= 14 && len <= s->frame_max) {
        struct qn_slot f = qa_tx_slot(s);
        *f.len = iov_to_buf(iov, n, 0, f.data, len);
    } else {
        s->invalid++;
    }
    return len;
}

static ssize_t qa_receive(NetClientState *nc, const uint8_t *buf, size_t len)
{
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
    return qa_receive_iov(nc, &iov, 1);
}

static void qa_resume(NetClientState *nc, ssize_t len)
{
    QAClient *s = DO_UPCAST(QAClient, nc, nc);
    s->rx_blocked = false;
    qemu_bh_schedule(s->rx_bh);
}

static void qa_notify_flush(QAClient *s)
{
    if (s->notify) {
        QANotify fn = s->notify;
        s->notify = NULL;
        s->grouped = 0;
        s->notifications++;
        fn(s->dev, s->vq);
    }
}

/* Do not delay notifications outside the synchronous RX loop, or across
 * different virtqueues when the guest has enabled RSS. */
bool qa_defer_notify(NetClientState *peer, struct VirtIODevice *dev,
                     struct VirtQueue *vq, QANotify notify)
{
    if (!peer || peer->info->type != NET_CLIENT_DRIVER_QA) {
        return false;
    }
    QAClient *s = DO_UPCAST(QAClient, nc, peer);
    if (!s->group_size) {
        return false;
    }
    if (s->notify && (s->dev != dev || s->vq != vq)) {
        qa_notify_flush(s);
    }
    s->dev = dev;
    s->vq = vq;
    s->merged += s->notify != NULL;
    s->notify = notify;
    if (++s->grouped >= s->group_size) {
        qa_notify_flush(s);
    }
    return true;
}

static void qa_read(void *opaque)
{
    QAClient *s = opaque;
    struct kevent ev;
    struct timespec zero = { 0 };

    if (s->rx_blocked || s->rx_failed) {
        return;
    }
    if (s->first == s->count) {
        int ret = kevent(s->kq, NULL, 0, &ev, 1, &zero);
        if (ret < 0 && errno == EINTR) {
            qemu_bh_schedule(s->rx_bh);
            return;
        }
        uint32_t end = qatomic_load_acquire(&s->map->rx_prod.value);
        unsigned available = end - s->rx_tail;
        if (ret < 0 || (ret && (ev.flags & (EV_ERROR | EV_EOF))) ||
            available > s->capacity) {
            qemu_set_fd_handler(s->kq, NULL, NULL, NULL);
            s->rx_armed = false;
            s->rx_failed = true;
            error_report("qa: invalid direct RX window");
            return;
        }
        if (!available) {
            return;
        }
        s->reads++;
        s->first = 0;
        s->count = MIN(available, QN_SLOTS);
        s->doubles += s->count > QN_BATCH;
    }
    unsigned left = s->count - s->first;
    s->group_size = left >= 16 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
    while (s->first < s->count) {
        struct qn_slot f = s->prefixed ? qn_prefixed_rx(s->map, s->rx_tail) :
            qn_slot_at(s->map, s->wide, s->rx_tail, 0);
        const size_t len_on_wire = *f.len;
        s->first++;
        s->rx_tail++;
        if (len_on_wire < 14 || len_on_wire > s->frame_max) {
            s->invalid++;
            continue;
        }
        s->rx++;
        uint8_t *data = f.data;
        size_t len = len_on_wire;
        if (s->prefixed) {
            /* The ring slot stays owned until delivery or queue copy. */
            memset(data, 0, QN_PREFIX);
            len += QN_PREFIX;
        } else if (s->offload) {
            memset(s->rx_packet, 0, QA_VHDR);
            memcpy(s->rx_packet + QA_VHDR, data, len);
            data = s->rx_packet;
            len += QA_VHDR;
        }
        if (!qemu_send_packet_async(&s->nc, data, len, qa_resume)) {
            s->stalls++;
            s->rx_blocked = true;
            s->rx_armed = false;
            qemu_set_fd_handler(s->kq, NULL, NULL, NULL);
            break;
        }
    }
    s->group_size = 0;
    qa_notify_flush(s);
    /* Pair the producer barrier with a consumer recheck. */
    qatomic_store_release(&s->map->rx_cons.value, s->rx_tail);
    smp_mb();
    if (!s->rx_blocked && qatomic_load_acquire(&s->map->rx_prod.value) != s->rx_tail) {
        qemu_bh_schedule(s->rx_bh);
    }
}

static void qa_restart(void *opaque)
{
    QAClient *s = opaque;
    if (s->rx_blocked || s->rx_failed) {
        return;
    }
    if (!s->rx_armed) {
        qemu_set_fd_handler(s->kq, qa_read, NULL, s);
        s->rx_armed = true;
    }
    qa_read(s);
}

static void qa_complete(void *opaque)
{
    QAClient *s = opaque;
    qemu_mutex_lock(&s->lock);
    bool done = s->done_tx;
    int error = s->tx_error;
    s->done_tx = false;
    qemu_mutex_unlock(&s->lock);
    if (done) {
        s->tx_owned = false;
        qa_account_tx(s, error);
        qa_tx_ready(s);
    }
}

static void qa_cleanup(NetClientState *nc)
{
    QAClient *s = DO_UPCAST(QAClient, nc, nc);

    qemu_set_fd_handler(s->kq, NULL, NULL, NULL);
    if (s->threaded) {
        /* Join before deleting BHs or dropping the last mapping. */
        qemu_mutex_lock(&s->lock);
        s->stop = true;
        qemu_cond_signal(&s->wake);
        qemu_mutex_unlock(&s->lock);
        qemu_thread_join(&s->thread);
        qemu_bh_delete(s->complete);
        if (s->done_tx) {
            qa_account_tx(s, s->tx_error);
        }
        qemu_cond_destroy(&s->wake);
        qemu_mutex_destroy(&s->lock);
    }
    if (s->profile) {
        struct qn_profile p = { .index = nc->queue_index, .enabled = 1 };
        if (!ioctl(s->fd, QN_PROFILE, &p)) {
            fprintf(stderr, "direct pair=%u tx_ns=%ju rx_ns=%ju injected=%ju "
                    "drops=%ju runs=%ju alerts=%ju notify=%ju merged=%ju\n",
                    p.index, (uintmax_t)p.tx_ns, (uintmax_t)p.rx_ns,
                    (uintmax_t)p.injected, (uintmax_t)p.drops,
                    (uintmax_t)p.runs, (uintmax_t)p.alerts,
                    (uintmax_t)s->notifications, (uintmax_t)s->merged);
        }
        for (int i = 0; i < 2; i++) {
            fprintf(stderr, "ioctl pair=%d dir=%s calls=%ju us=%ju max_us=%ju\n",
                    nc->queue_index, i ? "tx" : "rx", (uintmax_t)s->io_calls[i],
                    (uintmax_t)s->io_us[i], (uintmax_t)s->io_max[i]);
        }
    }
    fprintf(stderr, "qa: pair=%d worker=%d jobs=%ju\n",
            nc->queue_index, s->threaded, (uintmax_t)s->wakeups);
    fprintf(stderr, "ring: pair=%d signals=%ju staged=%ju over16=%ju "
            "checksums=%ju tso=%ju segments=%ju residual=%zu\n",
            nc->queue_index, (uintmax_t)s->signals, (uintmax_t)s->staged,
            (uintmax_t)s->doubles, (uintmax_t)s->csum, (uintmax_t)s->tso,
            (uintmax_t)s->segments, s->packet.size);
    qemu_purge_queued_packets(nc);
    qemu_bh_delete(s->rx_bh);
    qemu_bh_delete(s->tx_bh);
    if (s->prefixed) {
        fprintf(stderr, "qa: ABI23 pair=%d prefix_frames=%ju\n",
                nc->queue_index, (uintmax_t)s->rx);
    }
    fprintf(stderr, "qa: queue=%d tx=%ju rx=%ju sends=%ju reads=%ju stalls=%ju "
            "invalid=%ju uncertain=%ju pending=%u unread=%u\n",
            nc->queue_index, (uintmax_t)s->tx, (uintmax_t)s->rx, (uintmax_t)s->calls,
            (uintmax_t)s->reads, (uintmax_t)s->stalls, (uintmax_t)s->invalid,
            (uintmax_t)s->uncertain, s->pending, s->count - s->first);
    close(s->kq);
    if (--s->group->refs == 0) {
        close(s->fd);
        munmap(s->group->base, s->group->stride * s->group->queues);
        g_free(s->group);
    }
}

static bool qa_has_vnet_hdr(NetClientState *nc)
{
    QAClient *s = DO_UPCAST(QAClient, nc, nc);
    return s->offload;
}

static NetClientInfo qa_info = {
    .type = NET_CLIENT_DRIVER_QA,
    .size = sizeof(QAClient),
    .receive = qa_receive,
    .receive_iov = qa_receive_iov,
    .cleanup = qa_cleanup,
    .has_vnet_hdr = qa_has_vnet_hdr,
};

static int net_init_qa(const Netdev *netdev, const char *name,
                       NetClientState *peer, Error **errp)
{
    const NetdevQaOptions *opt = &netdev->u.qa;
    unsigned limit = opt->has_batch ? opt->batch : QN_BATCH;
    struct qa_bind bind = { .abi = QN_ABI, .fd = -1 };
    struct qn_fast *map = MAP_FAILED;
    struct kevent ev;
    unsigned queues = opt->has_queues ? opt->queues : 1;
    int fd, kq[QN_MAXQ] = { -1, -1, -1, -1 };
    QAGroup *group;
    if ((queues != 1 && queues != 2 && queues != 4) || (peer && queues > 1)) {
        error_setg(errp, "qa: use 1, 2 or 4 queues with -netdev");
        return -1;
    }
    bool wide = opt->has_jumbo && opt->jumbo;
    if (wide && opt->has_offload && opt->offload) {
        error_setg(errp, "qa: jumbo requires offload=off");
        return -1;
    }
    bool prefixed = opt->has_offload && opt->offload &&
        !g_strcmp0(g_getenv("QEMU_QA_BATCH_RX"), "1");
    QEMU_BUILD_BUG_ON(QN_PREFIX != QA_VHDR);
    QEMU_BUILD_BUG_ON(QN_RX_OFFSET + QN_RX_STEP * QN_RX_SLOTS > QN_FAST_STRIDE);
    size_t stride = wide ? QN_WIDE_STRIDE : QN_FAST_STRIDE;
    size_t bytes = stride * queues;
    NetClientState *nc;
    QAClient *s;

    if (!limit || limit > QN_BATCH) {
        error_setg(errp, "qa: batch must be 1..%d", QN_BATCH);
        return -1;
    }
    fd = open(QA_DEVICE, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        error_setg_errno(errp, errno, "qa: open " QA_DEVICE);
        return -1;
    }
    bind.fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (bind.fd < 0 || ftruncate(bind.fd, bytes)) {
        goto fail;
    }
    map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, bind.fd, 0);
    struct qn_bind req = {
        .base = { .abi = wide ? QN_WIDE_ABI : prefixed ? QN_PREFIX_ABI : QN_FAST_ABI, .fd = bind.fd }, .queues = queues,
    };
    if (map == MAP_FAILED || ioctl(fd, QN_MQBIND, &req)) {
        goto fail;
    }
    /* Register every filter before publishing any clients. */
    for (unsigned i = 0; i < queues; i++) {
        kq[i] = kqueue();
        EV_SET(&ev, fd, EVFILT_READ, EV_ADD, i, 0, NULL);
        if (kq[i] < 0 || fcntl(kq[i], F_SETFD, FD_CLOEXEC) ||
            kevent(kq[i], &ev, 1, NULL, 0, NULL)) {
            goto fail;
        }
    }
    close(bind.fd);
    group = g_new0(QAGroup, 1);
    group->base = map;
    group->stride = stride;
    group->refs = group->queues = queues;
    for (unsigned i = 0; i < queues; i++) {
        nc = qemu_new_net_client(&qa_info, peer, "qa", name);
        s = DO_UPCAST(QAClient, nc, nc);
        s->fd = fd;
        s->kq = kq[i];
        nc->queue_index = i;
        s->group = group;
        s->map = (void *)((char *)map + stride * i);
        s->wide = wide ? (struct qn_wide *)s->map : NULL;
        s->prefixed = prefixed;
        s->capacity = wide ? QN_WIDE_RX : QN_RX_SLOTS;
        s->frame_max = wide ? QN_WIDE_MAX : QN_MAX;
        s->ceiling = limit;
        s->limit = MIN(limit, 4U);
        s->profile = !g_strcmp0(g_getenv("QEMU_BHYVE_PROFILE"), "1");
        if (s->profile) {
            struct qn_profile p = { .index = i, .enabled = 1 };
            if (ioctl(fd, QN_PROFILE, &p)) {
                warn_report("qa: copy profiling unavailable");
            }
        }
        s->offload = opt->has_offload && opt->offload;
        nc->vnet_hdr_len = s->offload ? QA_VHDR : 0;
        s->tx_bh = qemu_bh_new(qa_flush, s);
        s->rx_bh = qemu_bh_new(qa_restart, s);
        s->threaded = opt->has_workers && opt->workers;
        if (s->threaded) {
            char label[16];
            snprintf(label, sizeof(label), "qa-io-%u", i);
            qemu_mutex_init(&s->lock);
            qemu_cond_init(&s->wake);
            s->complete = qemu_bh_new(qa_complete, s);
            qemu_thread_create(&s->thread, label, qa_worker, s,
                               QEMU_THREAD_JOINABLE);
        }
        qa_restart(s);
    }
    return 0;

fail:
    error_setg_errno(errp, errno, "qa: endpoint setup");
    for (unsigned i = 0; i < queues; i++) {
        if (kq[i] >= 0) {
            close(kq[i]);
        }
    }
    if (map != MAP_FAILED) {
        munmap(map, bytes);
    }
    if (bind.fd >= 0) {
        close(bind.fd);
    }
    close(fd);
    return -1;
}
