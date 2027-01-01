/* SPDX-License-Identifier: BSD-2-Clause
 * Experimental single Ethernet endpoint. Ownership follows the open
 * descriptor. Never expose kernel addresses or retain guest pointers. */
#define QN_DEPTH 128
CTASSERT(QN_RX_OFFSET + QN_RX_STEP * QN_RX_SLOTS <= QN_FAST_STRIDE);
CTASSERT(sizeof(struct qn_wide) <= QN_WIDE_STRIDE);
CTASSERT(QN_WIDE_MAX < 65536);
CTASSERT(sizeof(struct qn_map) <= QN_MAP);
CTASSERT(sizeof(struct qn_ring) <= QN_STRIDE);
CTASSERT(sizeof(struct qn_fast) <= QN_FAST_STRIDE);
static u_int net_owner;
struct endpoint {
    struct mtx lock;          /* RX and kqueue */
    struct mtx tx_lock;       /* TX only, never nested around if_input */
    struct taskqueue *tq;
    int cpu;
    uint64_t ticks, tx_ticks, rx_ticks, mismatches, samples;
    uint64_t seen;
    struct knlist readers;
    if_t iface;
    struct qn_frame queue[QN_DEPTH];
    struct qn_fast *direct;
    struct qn_wide *wide;
    struct qn_profile stats;
    struct task tx_task, rx_task;
    bool prefixed, closing, rx_scheduled;
    uint32_t published; /* Visible producer, distinct from reserved slots. */
    uint64_t publications, grouped, frames, input_calls;
    struct mbuf *out[QN_DEPTH];
    unsigned head, queued;
    bool scheduled; /* Protected by tx_lock until the consumer drains out[]. */
    volatile u_int buckets[1024], next_bucket[2];
    volatile uint64_t offered; /* One writer under the RX lock. */
    uint64_t coalesced, peak, large_batches;
    unsigned first, count;
    uint32_t tx_cons, rx_prod; /* Never trust mirrored kernel cursors. */
    u_int io_busy; /* One in-flight transfer per pair. */
    /* Only the first element owns the shared interface configuration. */
    unsigned queues, active;
};
/* CPU selection is sampled once on bind. -1 leaves placement to ULE.
 * The last profile survives close, so a reader never follows a stale ep. */
static int qa_cpu[QN_MAXQ] = { -1, -1, -1, -1 };
static uint64_t qa_us[QN_MAXQ], qa_misses[QN_MAXQ], qa_samples[QN_MAXQ];
static uint64_t qa_seen[QN_MAXQ], qa_tx_us[QN_MAXQ], qa_rx_us[QN_MAXQ];
static uint64_t qa_coalesced[QN_MAXQ];
static uint64_t qa_peak[QN_MAXQ];
static uint64_t qa_large_batches[QN_MAXQ];
/* Last closed interface, summed across queue pairs. */
static uint64_t qa_publications, qa_grouped, qa_frames, qa_inputs;
SYSCTL_U64(_dev_qemu_accel, OID_AUTO, rx_publications, CTLFLAG_RD,
    &qa_publications, 0, "RX producer publications");
SYSCTL_U64(_dev_qemu_accel, OID_AUTO, rx_grouped, CTLFLAG_RD,
    &qa_grouped, 0, "RX frames published in groups of two or more");
SYSCTL_U64(_dev_qemu_accel, OID_AUTO, rx_frames, CTLFLAG_RD,
    &qa_frames, 0, "RX frames published");
SYSCTL_U64(_dev_qemu_accel, OID_AUTO, input_calls, CTLFLAG_RD,
    &qa_inputs, 0, "Calls to if_input");
#define QA_CPU_SYSCTLS(i) \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, large_batches##i, CTLFLAG_RD, \
        &qa_large_batches[i], 0, "Last TX large_batches"); \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, peak##i, CTLFLAG_RD, \
        &qa_peak[i], 0, "Last TX peak"); \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, coalesced##i, CTLFLAG_RD, \
        &qa_coalesced[i], 0, "Last TX coalesced"); \
    SYSCTL_INT(_dev_qemu_accel, OID_AUTO, cpu##i, CTLFLAG_RW, \
        &qa_cpu[i], 0, "TX CPU for next bind, -1 for automatic"); \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, worker_us##i, CTLFLAG_RD, \
        &qa_us[i], 0, "Last TX task CPU microseconds"); \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, submit_us##i, CTLFLAG_RD, \
        &qa_tx_us[i], 0, "TX submission critical section CPU microseconds"); \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, receive_us##i, CTLFLAG_RD, \
        &qa_rx_us[i], 0, "RX publication critical section CPU microseconds"); \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, misses##i, CTLFLAG_RD, \
        &qa_misses[i], 0, "Last TX task starts outside requested CPU"); \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, samples##i, CTLFLAG_RD, \
        &qa_samples[i], 0, "Last profiled TX task starts"); \
    SYSCTL_U64(_dev_qemu_accel, OID_AUTO, seen##i, CTLFLAG_RD, \
        &qa_seen[i], 0, "CPU mask at task entry, first 64 CPUs")
QA_CPU_SYSCTLS(0);
QA_CPU_SYSCTLS(1);
QA_CPU_SYSCTLS(2);
QA_CPU_SYSCTLS(3);
#undef QA_CPU_SYSCTLS

/* Observe scheduler runtime including this slice, without modifying
 * accounting. Accumulate in ticks to avoid rounding each short batch. */
static uint64_t
qn_runtime(void)
{
    uint64_t ticks;
    critical_enter();
    ticks = curthread->td_runtime + (cpu_ticks() - PCPU_GET(switchtime));
    critical_exit();
    return ticks;
}

/* The shared consumer is never used as an address. The kernel alone
 * selects the destination slot, even if a client corrupts its cursor. */
static uint32_t
qn_used(struct endpoint *ep)
{
    return ep->rx_prod - atomic_load_acq_int(&ep->direct->rx_cons.value);
}

static int
qn_readable(struct knote *kn, long hint)
{
    struct endpoint *ep = kn->kn_hook;
    if (ep->direct) {
        kn->kn_data = ep->published - atomic_load_acq_int(&ep->direct->rx_cons.value);
        return kn->kn_data != 0;
    }
    kn->kn_data = ep->count;
    return ep->count != 0;
}
static void
qn_detach(struct knote *kn)
{
    struct endpoint *ep = kn->kn_hook;
    knlist_remove(&ep->readers, kn, 0);
}
static const struct filterops qn_filter = {
    .f_isfd = 1, .f_detach = qn_detach, .f_event = qn_readable
};

static int
qn_kqfilter(struct cdev *dev, struct knote *kn)
{
    struct channel *ch;
    int error = devfs_get_cdevpriv((void **)&ch);
    if (error)
        return error;
    if (kn->kn_filter != EVFILT_READ)
        return EINVAL;
    struct endpoint *ep = (void *)atomic_load_acq_ptr((uintptr_t *)&ch->net);
    if (!ep)
        return ENXIO;
    /* One kqueue per pair. Pin the binding for the life of this knote. */
    if (kn->kn_sfflags >= ep->queues)
        return EINVAL;
    ep += kn->kn_sfflags;
    kn->kn_fop = &qn_filter;
    kn->kn_hook = ep;
    knlist_add(&ep->readers, kn, 0);
    return 0;
}

static void
qn_flush(if_t ifp)
{
    struct endpoint *ep = if_getsoftc(ifp);
    for (unsigned i = 0; i < ep->queues; i++) {
        mtx_lock(&ep[i].lock);
        ep[i].count = 0;
        mtx_unlock(&ep[i].lock);
    }
}

/* Keep IPv4 TCP/UDP flows ordered. ARP, fragments and other traffic
 * stay on the primary pair. Never assume a contiguous mbuf header. */
static unsigned
qn_select(struct endpoint *root, struct mbuf *m, unsigned active)
{
    uint8_t scratch[38];
    const uint8_t *h;
    if (active == 1 || m->m_pkthdr.len < (int)sizeof(scratch))
        return 0;
    /* Avoid copying contiguous Ethernet/IPv4 headers. Never assume
     * alignment, and retain the same fallback for fragments and options. */
    if (!(m->m_flags & M_EXTPG) && m->m_len >= (int)sizeof(scratch))
        h = mtod(m, const uint8_t *);
    else {
        m_copydata(m, 0, sizeof(scratch), (char *)scratch);
        h = scratch;
    }
    if (h[12] != 8 || h[13] || h[14] != 0x45 || (h[20] & 0x3f) ||
        h[21] || (h[23] != 6 && h[23] != 17))
        return 0;
    uint32_t src, dst, ports;
    memcpy(&src, h + 26, 4);
    memcpy(&dst, h + 30, 4);
    memcpy(&ports, h + 34, 4);
    uint32_t hash = (src ^ (dst * 0x9e3779b1U) ^ ports ^ h[23]);
    hash ^= hash >> 16;
    hash *= 0x85ebca6bU;
    hash ^= hash >> 13;
    /* Separate protocol buckets. Only new flows consult the byte
     * counters. Rotate ties and never move a live flow under load. */
    unsigned udp = h[23] == 17;
    volatile u_int *slot = &root->buckets[(hash & 511) + udp * 512];
    u_int token = atomic_load_acq_int(slot);
    if (!token) {
        unsigned best = atomic_fetchadd_int(&root->next_bucket[udp], 1) % active;
        uint64_t least = atomic_load_acq_64(&root[best].offered);
        for (unsigned i = 0; i < active; i++) {
            uint64_t bytes = atomic_load_acq_64(&root[i].offered);
            if (bytes < least) {
                best = i;
                least = bytes;
            }
        }
        token = best + 1;
        if (!atomic_cmpset_rel_int(slot, 0, token))
            token = atomic_load_acq_int(slot);
    }
    return (token - 1) % active;
}

/* The configured link MTU may be smaller than the mapped slot. */
static unsigned
qn_frame_limit(struct endpoint *ep)
{
    if (!ep->wide)
        return QN_MAX;
    unsigned mtu = if_getmtu(ep->iface);
    return MIN(mtu, QN_WIDE_MTU) + ETHER_HDR_LEN;
}

/* Aggregate notifications, never Ethernet payloads. Complete the first
 * packet immediately and flush a short tail on the existing taskqueue.
 * rx_prod includes unpublished slots, so a slow guest cannot be overrun. */
static void
qn_publish(struct endpoint *ep)
{
    uint32_t n = ep->rx_prod - ep->published;
    if (n == 0)
        return;
    ep->frames += n;
    ep->publications++;
    if (n > 1)
        ep->grouped += n;
    ep->published = ep->rx_prod;
    atomic_store_rel_int(&ep->direct->rx_prod.value, ep->published);
    atomic_thread_fence_seq_cst();
    /* The consumer may have drained the previous window concurrently. */
    if (qn_used(ep) <= n) {
        ep->stats.alerts++;
        KNOTE_LOCKED(&ep->readers, 0);
    }
}

static void
qn_rx_flush(void *arg, int pending)
{
    struct endpoint *ep = arg;
    mtx_lock(&ep->lock);
    qn_publish(ep);
    ep->rx_scheduled = false;
    mtx_unlock(&ep->lock);
}

static int
qn_transmit(if_t ifp, struct mbuf *m)
{
    struct endpoint *ep = if_getsoftc(ifp);
    ep += qn_select(ep, m, atomic_load_acq_int(&ep->active));
    int len = m->m_pkthdr.len;
    int error = 0;
    mtx_lock(&ep->lock);
    uint64_t begin = ep->stats.enabled ? qn_runtime() : 0;
    if (ep->closing || !(if_getdrvflags(ifp) & IFF_DRV_RUNNING))
        error = ENETDOWN;
    else if (len < ETHER_HDR_LEN || (unsigned)len > qn_frame_limit(ep))
        error = EMSGSIZE;
    else if (ep->direct) {
        /* Include drops so a full ring cannot attract additional flows. */
        atomic_store_rel_64(&ep->offered, ep->offered + len);
        uint32_t used = qn_used(ep);
        if (used >= (ep->wide ? QN_WIDE_RX : QN_RX_SLOTS)) {
            ep->stats.drops++;
            error = ENOBUFS;
        } else {
            struct qn_slot f = ep->prefixed ?
                qn_prefixed_rx(ep->direct, ep->rx_prod) :
                qn_slot_at(ep->direct, ep->wide, ep->rx_prod, 0);
            unsigned char *dst = f.data + (ep->prefixed ? QN_PREFIX : 0);
            sbintime_t start = ep->stats.enabled ? sbinuptime() : 0;
            if (m->m_len == len && !(m->m_flags & M_EXTPG))
                memcpy(dst, mtod(m, const void *), len);
            else
                m_copydata(m, 0, len, (char *)dst);
            if (start)
                ep->stats.rx_ns += sbttons(sbinuptime() - start);
            *f.len = len;
            ep->rx_prod++;
            if (!ep->prefixed || used == 0 ||
                ep->rx_prod - ep->published >= QN_BATCH) {
                qn_publish(ep);
            } else if (!ep->rx_scheduled) {
                ep->rx_scheduled = true;
                taskqueue_enqueue(ep->tq, &ep->rx_task);
            }
        }
    } else if (ep->count == QN_DEPTH)
        error = ENOBUFS;
    else {
        struct qn_frame *f = &ep->queue[(ep->first + ep->count) % QN_DEPTH];
        m_copydata(m, 0, len, (char *)f->data);
        f->len = len;
        /* Level-triggered EVFILT_READ stays ready until the queue drains. */
        if (ep->count++ == 0)
            KNOTE_LOCKED(&ep->readers, 0);
    }
    if (begin) {
        uint64_t finish = qn_runtime();
        if (finish >= begin)
            ep->rx_ticks += finish - begin;
    }
    mtx_unlock(&ep->lock);
    if_inc_counter(ifp, error ? IFCOUNTER_OERRORS : IFCOUNTER_OPACKETS, 1);
    if (!error)
        if_inc_counter(ifp, IFCOUNTER_OBYTES, len);
    m_freem(m);
    return error;
}

static void
qn_init(void *arg)
{
    struct endpoint *ep = arg;
    if_setdrvflagbits(ep->iface, IFF_DRV_RUNNING, 0);
}

static int
qn_control(if_t ifp, u_long cmd, caddr_t data)
{
    if (cmd == SIOCSIFFLAGS) {
        if (if_getflags(ifp) & IFF_UP)
            qn_init(if_getsoftc(ifp));
        else
            if_setdrvflagbits(ifp, 0, IFF_DRV_RUNNING);
        return 0;
    }
    if (cmd == SIOCSIFMTU) {
        struct endpoint *ep = if_getsoftc(ifp);
        int mtu = ((struct ifreq *)data)->ifr_mtu;
        if (mtu < 1500 || mtu > (ep->wide ? QN_WIDE_MTU : 1500))
            return EINVAL;
        if_setmtu(ifp, mtu);
        return 0;
    }
    return ether_ioctl(ifp, cmd, data);
}

/* Only kernel-owned mbufs cross the asynchronous boundary. Never hold
 * the queue mutex while entering the network stack. */
static void
qn_deliver(void *arg, int pending)
{
    struct endpoint *ep = arg;
    struct epoch_tracker et;

    CURVNET_SET(vnet0);
    mtx_lock(&ep->tx_lock);
    bool profile = ep->stats.enabled;
    uint64_t start = 0;
    if (profile) {
        start = qn_runtime();
        unsigned cpu = PCPU_GET(cpuid);
        ep->samples++;
        if (cpu < 64)
            ep->seen |= 1ULL << cpu;
        if (ep->cpu >= 0 && cpu != (unsigned)ep->cpu)
            ep->mismatches++;
    }
    ep->stats.runs++;
    while (ep->queued) {
        /* Pop under the TX lock. Release it before entering the stack. */
        /* Drain immediately, extending the batch only under pressure. */
        unsigned limit = ep->queued >= 2 * QN_BATCH ? 2 * QN_BATCH : QN_BATCH;
        unsigned n = MIN(ep->queued, limit);
        if (n > QN_BATCH)
            ep->large_batches++;
        /* FreeBSD ether_input consumes an m_nextpkt list. Preserve
         * each packet's m_next chain, including external clusters. */
        struct mbuf *head = NULL, **tail = &head;
        unsigned bytes = 0;
        for (unsigned i = 0; i < n; i++) {
            struct mbuf *m = ep->out[ep->head];
            ep->head = (ep->head + 1) % QN_DEPTH;
            bytes += m->m_pkthdr.len;
            *tail = m;
            tail = &m->m_nextpkt;
        }
        *tail = NULL;
        ep->queued -= n;
        ep->input_calls++;
        mtx_unlock(&ep->tx_lock);
        NET_EPOCH_ENTER(et);
        if_input(ep->iface, head);
        NET_EPOCH_EXIT(et);
        if_inc_counter(ep->iface, IFCOUNTER_IPACKETS, n);
        if_inc_counter(ep->iface, IFCOUNTER_IBYTES, bytes);
        mtx_lock(&ep->tx_lock);
        ep->stats.injected += n;
    }
    ep->scheduled = false;
    if (profile) {
        uint64_t end = qn_runtime();
        if (end >= start)
            ep->ticks += end - start;
    }
    mtx_unlock(&ep->tx_lock);
    CURVNET_RESTORE();
}

static int
qn_start(struct endpoint *ep, unsigned i)
{
    cpuset_t mask;
    int cpu = atomic_load_acq_int((volatile u_int *)&qa_cpu[i]);
    if (cpu < -1 || (cpu >= 0 && ((unsigned)cpu > mp_maxid || CPU_ABSENT(cpu))))
        return EINVAL;
    ep->cpu = cpu;
    CPU_ZERO(&mask);
    if (cpu >= 0)
        CPU_SET(cpu, &mask);
    ep->tq = taskqueue_create("qa-tx", M_WAITOK,
        taskqueue_thread_enqueue, &ep->tq);
    if (ep->tq == NULL)
        return ENOMEM;
    return taskqueue_start_threads_cpuset(&ep->tq, 1, PI_NET,
        cpu < 0 ? NULL : &mask, "qa-tx-%u", i);
}

static int
qn_create(struct channel *ch, unsigned queues)
{
    const uint8_t mac[6] = {0x02, 0x51, 0x41, 0, 0, 1};
    if (!atomic_cmpset_acq_int(&net_owner, 0, 1))
        return EBUSY;
    if_t old = ifunit_ref("qa0");
    if (old) {
        if_rele(old);
        atomic_store_rel_int(&net_owner, 0);
        return EEXIST;
    }
    if_t ifp = if_alloc(IFT_ETHER);
    if (!ifp) {
        atomic_store_rel_int(&net_owner, 0);
        return ENOMEM;
    }
    struct endpoint *ep = malloc(sizeof(*ep) * queues, M_QUALAB, M_WAITOK | M_ZERO);
    ep->queues = queues;
    ep->active = 1;
    for (unsigned i = 0; i < queues; i++) {
        ep[i].iface = ifp;
        if (ch->direct) {
            int error = qn_start(&ep[i], i);
            if (error) {
                /* No producer is visible until ether_ifattach. */
                for (unsigned j = 0; j <= i; j++) {
                    if (ep[j].tq)
                        taskqueue_free(ep[j].tq);
                    if (j < i) {
                        knlist_destroy(&ep[j].readers);
                        mtx_destroy(&ep[j].tx_lock);
                        mtx_destroy(&ep[j].lock);
                    }
                }
                free(ep, M_QUALAB);
                if_free(ifp);
                atomic_store_rel_int(&net_owner, 0);
                return error;
            }
            if (ch->wide) {
                ep[i].wide = (void *)((char *)ch->page + i * QN_WIDE_STRIDE);
                ep[i].direct = &ep[i].wide->base;
            } else {
                ep[i].direct = (void *)((char *)ch->page + i * QN_FAST_STRIDE);
            }
            ep[i].prefixed = ch->prefixed;
            TASK_INIT(&ep[i].rx_task, 0, qn_rx_flush, &ep[i]);
            ep[i].stats.index = i;
            TASK_INIT(&ep[i].tx_task, 0, qn_deliver, &ep[i]);
        }
        mtx_init(&ep[i].tx_lock, "qa tx", NULL, MTX_DEF);
        mtx_init(&ep[i].lock, "qa rx", NULL, MTX_DEF);
        knlist_init_mtx(&ep[i].readers, &ep[i].lock);
    }
    if_initname(ifp, "qa", 0);
    if_setsoftc(ifp, ep);
    if_setflags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST);
    if_settransmitfn(ifp, qn_transmit);
    if_setqflushfn(ifp, qn_flush);
    if_setinitfn(ifp, qn_init);
    if_setioctlfn(ifp, qn_control);
    ether_ifattach(ifp, mac);
    if_link_state_change(ifp, LINK_STATE_UP);
    atomic_store_rel_ptr((uintptr_t *)&ch->net, (uintptr_t)ep);
    return 0;
}

static void
qn_destroy(struct endpoint *ep)
{
    if_setdrvflagbits(ep->iface, 0, IFF_DRV_RUNNING);
    qa_publications = qa_grouped = qa_frames = qa_inputs = 0;
    for (unsigned i = 0; i < ep->queues; i++)
        if (ep[i].direct) {
            /* Close the enqueue gate before draining either task. */
            mtx_lock(&ep[i].lock);
            ep[i].closing = true;
            mtx_unlock(&ep[i].lock);
            taskqueue_drain(ep[i].tq, &ep[i].tx_task);
            taskqueue_drain(ep[i].tq, &ep[i].rx_task);
            qa_publications += ep[i].publications;
            qa_grouped += ep[i].grouped;
            qa_frames += ep[i].frames;
            qa_inputs += ep[i].input_calls;
            taskqueue_free(ep[i].tq);
            qa_us[i] = cputick2usec(ep[i].ticks);
            qa_tx_us[i] = cputick2usec(ep[i].tx_ticks);
            qa_rx_us[i] = cputick2usec(ep[i].rx_ticks);
            qa_coalesced[i] = ep[i].coalesced;
            qa_peak[i] = ep[i].peak;
            qa_large_batches[i] = ep[i].large_batches;
            qa_samples[i] = ep[i].samples;
            qa_misses[i] = ep[i].mismatches;
            qa_seen[i] = ep[i].seen;
        }
    ether_ifdetach(ep->iface);
    NET_EPOCH_WAIT();
    if_free(ep->iface);
    for (unsigned i = 0; i < ep->queues; i++) {
        knlist_clear(&ep[i].readers, 0);
        knlist_destroy(&ep[i].readers);
        mtx_destroy(&ep[i].tx_lock);
        mtx_destroy(&ep[i].lock);
    }
    free(ep, M_QUALAB);
    atomic_store_rel_int(&net_owner, 0);
}

static int
qn_inject(struct channel *ch, struct qn_frame *frames, unsigned start, unsigned count)
{
    struct epoch_tracker et;
    if_t ifp = ch->net->iface;
    if (!(if_getdrvflags(ifp) & IFF_DRV_RUNNING))
        return ENETDOWN;
    for (unsigned i = 0; i < count; i++) {
        struct qn_frame *slot = &frames[(start + i) % QN_SLOTS];
        /* Snapshot the length once. No user mapping access inside epoch. */
        unsigned len = *(volatile uint16_t *)&slot->len;
        if (len < ETHER_HDR_LEN || len > QN_MAX)
            return EMSGSIZE;
        struct mbuf *m = m_devget((char *)slot->data, len, ETHER_ALIGN, ifp, NULL);
        if (!m)
            return ENOBUFS;
        if_inc_counter(ifp, IFCOUNTER_IPACKETS, 1);
        if_inc_counter(ifp, IFCOUNTER_IBYTES, len);
        NET_EPOCH_ENTER(et);
        if_input(ifp, m);
        NET_EPOCH_EXIT(et);
    }
    return 0;
}

/*
 * Private copy of a large guest frame. A 64 kB packet normally needs
 * four 16 KiB clusters. m_devget uses up to 32 smaller clusters and
 * remains the fallback if a large allocation would block. The shared
 * bytes never back an mbuf handed to the network stack.
 */
static struct mbuf *
qn_jumbo_copy(if_t ifp, unsigned char *data, unsigned len)
{
    struct mbuf *head = NULL, **tail = &head;
    unsigned done = 0;

    while (done != len) {
        unsigned pad = done == 0 ? ETHER_ALIGN : 0;
        unsigned n = MIN(len - done, MJUM16BYTES - pad);
        struct mbuf *m = m_get3(n + pad, M_NOWAIT, MT_DATA,
            done == 0 ? M_PKTHDR : 0);
        if (m == NULL) {
            if (head != NULL)
                m_freem(head);
            return m_devget((char *)data, len, ETHER_ALIGN, ifp, NULL);
        }
        m->m_data += pad;
        m->m_len = n;
        memcpy(mtod(m, void *), data + done, n);
        *tail = m;
        tail = &m->m_next;
        done += n;
    }
    head->m_pkthdr.rcvif = ifp;
    head->m_pkthdr.len = len;
    return head;
}

/* Reserve capacity before publishing any part of the batch. */
static int
qn_async(struct endpoint *ep, unsigned count)
{
    struct qn_fast *r = ep->direct;
    uint32_t end = atomic_load_acq_int(&r->tx_prod.value);
    struct mbuf *batch[QN_BATCH];
    unsigned made = 0;
    int error = 0;
    if (end - ep->tx_cons != count)
        return EINVAL;
    mtx_lock(&ep->tx_lock);
    uint64_t begin = ep->stats.enabled ? qn_runtime() : 0;
    if (ep->queued + count > QN_DEPTH)
        error = ENOBUFS;
    if (!(if_getdrvflags(ep->iface) & IFF_DRV_RUNNING))
        error = ENETDOWN;
    while (!error && made < count) {
        struct qn_slot f = qn_slot_at(r, ep->wide, ep->tx_cons + made, 1);
        unsigned len = *(volatile uint16_t *)f.len;
        if (len < ETHER_HDR_LEN || (unsigned)len > qn_frame_limit(ep)) {
            error = EMSGSIZE;
            break;
        }
        sbintime_t start = ep->stats.enabled ? sbinuptime() : 0;
        /* Private storage is mandatory before returning the slot. */
        struct mbuf *m;
        if (len + ETHER_ALIGN > MCLBYTES) {
            m = qn_jumbo_copy(ep->iface, f.data, len);
        } else {
            m = len + ETHER_ALIGN <= MHLEN ? m_gethdr(M_NOWAIT, MT_DATA) :
                m_getcl(M_NOWAIT, MT_DATA, M_PKTHDR);
            if (m) {
                m->m_data += ETHER_ALIGN;
                m->m_pkthdr.rcvif = ep->iface;
                m->m_pkthdr.len = m->m_len = len;
                memcpy(mtod(m, void *), f.data, len);
            }
        }
        if (start)
            ep->stats.tx_ns += sbttons(sbinuptime() - start);
        if (!m) {
            error = ENOBUFS;
            break;
        }
        batch[made++] = m;
    }
    bool wake = !error && !ep->scheduled;
    if (!error) {
        ep->scheduled = true;
        if (!wake)
            ep->coalesced++;
        ep->peak = MAX(ep->peak, ep->queued + count);
        for (unsigned i = 0; i < count; i++) {
            ep->out[(ep->head + ep->queued) % QN_DEPTH] = batch[i];
            ep->queued++;
        }
    }
    ep->tx_cons = end;
    atomic_store_rel_int(&r->tx_cons.value, end);
    if (begin) {
        uint64_t finish = qn_runtime();
        if (finish >= begin)
            ep->tx_ticks += finish - begin;
    }
    mtx_unlock(&ep->tx_lock);
    if (error) {
        while (made)
            m_freem(batch[--made]);
    } else if (wake) {
        taskqueue_enqueue(ep->tq, &ep->tx_task);
    }
    return error;
}

static int
qn_send(struct channel *ch, unsigned index, unsigned count)
{
    struct endpoint *ep = &ch->net[index];
    char *base = (char *)ch->page;
    if (!count || count > QN_BATCH)
        return EINVAL;
    if (ch->direct)
        return qn_async(ep, count);
    if (!ch->rings) {
        struct qn_map *map = (void *)(base + index * QN_MAP);
        return qn_inject(ch, map->tx, 0, count);
    }
    struct qn_ring *r = (void *)(base + index * QN_STRIDE);
    uint32_t end = atomic_load_acq_int(&r->tx_prod.value);
    if (end - ep->tx_cons != count)
        return EINVAL;
    int error = qn_inject(ch, r->tx, ep->tx_cons, count);
    /* Even a partially injected batch must never be replayed. */
    ep->tx_cons = end;
    atomic_store_rel_int(&r->tx_cons.value, end);
    return error;
}

static int
qn_recv(struct channel *ch, unsigned index, uint32_t *done)
{
    struct endpoint *ep = ch->net;
    char *base = (char *)ch->page;
    struct qn_ring *r = NULL;
    struct qn_frame *frames;
    unsigned limit = QN_BATCH;
    if (ch->direct)
        return EOPNOTSUPP;
    ep += index;
    if (ch->rings) {
        r = (void *)(base + index * QN_STRIDE);
        /* Refill only when QEMU has released the entire previous window. */
        if (atomic_load_acq_int(&r->rx_cons.value) != ep->rx_prod)
            return EBUSY;
        frames = r->rx;
        limit = QN_SLOTS;
    } else {
        struct qn_map *map = (void *)(base + index * QN_MAP);
        frames = map->rx;
    }
    *done = 0;
    while (*done < limit) {
        mtx_lock(&ep->lock);
        if (!ep->count) {
            mtx_unlock(&ep->lock);
            break;
        }
        struct qn_frame *src = &ep->queue[ep->first];
        struct qn_frame *dst = &frames[(ep->rx_prod + *done) % QN_SLOTS];
        memcpy(dst->data, src->data, src->len);
        dst->len = src->len;
        ep->first = (ep->first + 1) % QN_DEPTH;
        ep->count--;
        mtx_unlock(&ep->lock);
        (*done)++;
    }
    if (r) {
        ep->rx_prod += *done;
        atomic_store_rel_int(&r->rx_prod.value, ep->rx_prod);
    }
    return 0;
}
