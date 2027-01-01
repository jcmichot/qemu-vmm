/* SPDX-License-Identifier: BSD-2-Clause
 * QEMU-VMM: synchronous, bounded event accounting. No guest memory access. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/conf.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/capsicum.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <machine/atomic.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/event.h>
#include <sys/taskqueue.h>
#include <sys/cpuset.h>
#include <sys/smp.h>
#include <sys/mbuf.h>
#include <sys/epoch.h>
#include <sys/jail.h>
#include <net/vnet.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_types.h>
#include <net/ethernet.h>
#include "qa_net.h"

CTASSERT(sizeof(struct qa_page) <= QA_BYTES);
static MALLOC_DEFINE(M_QUALAB, "qemu_accel", "QEMU per-open queues");
static struct cdev *device;
static volatile u_int clients;
static uint64_t events, calls;
SYSCTL_NODE(_dev, OID_AUTO, qemu_accel, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "QEMU transport");
SYSCTL_U64(_dev_qemu_accel, OID_AUTO, events, CTLFLAG_RD, &events, 0, "Accepted events");
SYSCTL_U64(_dev_qemu_accel, OID_AUTO, calls, CTLFLAG_RD, &calls, 0, "Accepted batches");

struct channel {
    struct file *backing;
    struct qa_page *page;
    struct qa_stats stats;
    u_int busy;
    size_t mapsize;
    bool rings, direct, wide, prefixed;
    struct endpoint *net;
};

#include "qa_net.inc"

static void
release_channel(void *arg)
{
    struct channel *ch = arg;
    if (ch->net) {
        CURVNET_SET(vnet0);
        qn_destroy(ch->net);
        CURVNET_RESTORE();
    }
    if (ch->backing != NULL) {
        shm_unmap(ch->backing, ch->page, ch->mapsize);
        fdrop(ch->backing, curthread);
    }
    free(ch, M_QUALAB);
    atomic_subtract_int(&clients, 1);
}

static int
qa_open(struct cdev *dev, int flags, int fmt, struct thread *td)
{
    struct channel *ch;
    int error;

    if ((flags & (FREAD | FWRITE)) != (FREAD | FWRITE))
        return EACCES;
    ch = malloc(sizeof(*ch), M_QUALAB, M_WAITOK | M_ZERO);
    atomic_add_int(&clients, 1);
    error = devfs_set_cdevpriv(ch, release_channel);
    if (error != 0)
        release_channel(ch);
    return error;
}

static int
bind_page(struct channel *ch, const struct qa_bind *b, struct thread *td, bool network, unsigned queues)
{
    cap_rights_t rights;
    struct file *fp;
    void *ptr;
    int error;

    bool wide = network && b->abi == QN_WIDE_ABI;
    bool prefixed = network && b->abi == QN_PREFIX_ABI;
    bool direct = wide || prefixed || (network && b->abi == QN_FAST_ABI);
    bool rings = direct || (network && b->abi == QN_RING_ABI);
    size_t stride = wide ? QN_WIDE_STRIDE : direct ? QN_FAST_STRIDE :
        rings ? QN_STRIDE : QN_MAP;
    size_t bytes = network ? stride * queues : QA_BYTES;
    if (!rings && b->abi != (network ? QN_ABI : QA_ABI))
        return EPROGMISMATCH;
    if (ch->backing != NULL || ch->stats.events != 0)
        return EBUSY;
    error = fget(td, b->fd, cap_rights_init(&rights, CAP_MMAP_RW), &fp);
    if (error != 0)
        return error;
    if (fp->f_type != DTYPE_SHM ||
        (fp->f_flag & (FREAD | FWRITE)) != (FREAD | FWRITE))
        error = EINVAL;
    else if (shm_largepage(fp->f_data))
        error = EOPNOTSUPP;
    else
        error = shm_map(fp, bytes, 0, &ptr);
    if (error != 0) {
        fdrop(fp, td);
        return error;
    }
    /* The endpoint release-store publishes this mapping to all workers. */
    ch->rings = rings;
    ch->direct = direct;
    ch->wide = wide;
    ch->prefixed = prefixed;
    ch->page = ptr;
    if (network && (error = qn_create(ch, queues)) != 0) {
        ch->page = NULL;
        shm_unmap(fp, ptr, bytes);
        fdrop(fp, td);
        return error;
    }
    ch->mapsize = bytes;
    ch->backing = fp;
    return 0;
}

/* Validate a whole batch before committing. Counts and indices are
 * kernel-owned. Never reuse a shared field after checking its copy. */
static int
consume(struct channel *ch, const struct qa_event *copy, unsigned count)
{
    struct qa_stats next = ch->stats;
    if (count == 0 || count > QA_SLOTS)
        return EINVAL;
    for (unsigned i = 0; i < count; i++) {
        struct qa_event e;
        if (copy != NULL)
            e = copy[i];
        else {
            const volatile struct qa_event *p =
                &ch->page->slot[next.events % QA_SLOTS];
            e.seq = p->seq;
            e.kind = p->kind;
            e.value = p->value;
        }
        if (e.seq != next.events + 1 || e.kind >= nitems(next.kinds))
            return EINVAL;
        next.kinds[e.kind]++;
        next.sum += e.value;
        next.events++;
    }
    next.calls++;
    ch->stats = next;
    atomic_add_64(&calls, 1);
    atomic_add_64(&events, count);
    if (copy == NULL)
        atomic_store_rel_64(&ch->page->ack, next.events);
    return 0;
}

static int
qa_ioctl(struct cdev *dev, u_long cmd, caddr_t data, int flags, struct thread *td)
{
    struct channel *ch;
    int error = devfs_get_cdevpriv((void **)&ch);
    if (error != 0)
        return error;
    /*
     * devfs holds the open channel throughout ioctl. A successful bind is
     * immutable until close. Independent pairs can enter the network stack
     * concurrently without serialising on the control path.
     */
    if (cmd == QN_MQSEND || cmd == QN_MQRECV || cmd == QN_SEND || cmd == QN_RECV) {
        bool multi = cmd == QN_MQSEND || cmd == QN_MQRECV;
        struct qn_io *io = (void *)data;
        unsigned index = multi ? io->index : 0;
        uint32_t *count = multi ? &io->count : (uint32_t *)data;
        struct endpoint *ep;

        if (jailed(td->td_ucred))
            return EPERM;
        ep = (void *)atomic_load_acq_ptr((uintptr_t *)&ch->net);
        if (!ep)
            return multi ? EINVAL : (cmd == QN_SEND ? EINVAL : ENXIO);
        if (ch->page == NULL)
            return ENXIO;
        if (index >= ep->queues)
            return EINVAL;
        if (!atomic_cmpset_acq_int(&ep[index].io_busy, 0, 1))
            return EBUSY;
        CURVNET_SET(vnet0);
        if (cmd == QN_MQSEND || cmd == QN_SEND)
            error = qn_send(ch, index, *count);
        else
            error = qn_recv(ch, index, count);
        CURVNET_RESTORE();
        atomic_store_rel_int(&ep[index].io_busy, 0);
        return error;
    }
    if (!atomic_cmpset_acq_int(&ch->busy, 0, 1))
        return EBUSY;
    /* The prototype supports only the host VNET. */
    if ((cmd == QN_MQBIND || cmd == QN_ACTIVE || cmd == QN_BIND) && jailed(td->td_ucred)) {
        atomic_store_rel_int(&ch->busy, 0);
        return EPERM;
    }
    CURVNET_SET(vnet0);
    switch (cmd) {
    case QN_PROFILE: {
        struct qn_profile *p = (void *)data;
        if (!ch->net || !ch->direct || p->index >= ch->net->queues ||
            jailed(td->td_ucred)) {
            error = EINVAL;
            break;
        }
        struct endpoint *ep = &ch->net[p->index];
        mtx_lock(&ep->lock);
        mtx_lock(&ep->tx_lock);
        ep->stats.enabled = !!p->enabled;
        *p = ep->stats;
        mtx_unlock(&ep->tx_lock);
        mtx_unlock(&ep->lock);
        break;
    }
    case QN_MQBIND: {
        const struct qn_bind *req = (const void *)data;
        struct qa_bind base = req->base;
        bool ring = base.abi == QN_RING_ABI || base.abi == QN_FAST_ABI ||
            base.abi == QN_WIDE_ABI || base.abi == QN_PREFIX_ABI;
        if ((!ring && base.abi != QN_MQ_ABI) ||
            (!(ring && req->queues == 1) && req->queues != 2 && req->queues != 4)) {
            error = EINVAL;
            break;
        }
        if (!ring)
            base.abi = QN_ABI;
        error = bind_page(ch, &base, td, true, req->queues);
        break;
    }
    case QN_ACTIVE: {
        unsigned n = *(uint32_t *)data;
        if (!ch->net || !n || n > ch->net->queues)
            error = EINVAL;
        else
            atomic_store_rel_int(&ch->net->active, n);
        break;
    }
    case QN_BIND:
    case QA_BIND:
        error = bind_page(ch, (const struct qa_bind *)data, td, cmd == QN_BIND, 1);
        break;
    case QA_STATS:
        *(struct qa_stats *)data = ch->stats;
        break;
    case QA_KICK:
        error = ch->page == NULL || ch->net ? ENXIO :
            consume(ch, NULL, *(uint32_t *)data);
        break;
    default: {
        unsigned n = IOCPARM_LEN(cmd) / sizeof(struct qa_event);
        if (n > QA_SLOTS || n == 0 || cmd != QA_COPY(n))
            error = ENOTTY;
        else if (ch->page != NULL)
            error = EBUSY;
        else
            error = consume(ch, (const struct qa_event *)data, n);
        break;
    }
    }
    CURVNET_RESTORE();
    atomic_store_rel_int(&ch->busy, 0);
    return error;
}

static struct cdevsw qa_dev = {
    .d_version = D_VERSION, .d_open = qa_open,
    .d_kqfilter = qn_kqfilter, .d_ioctl = qa_ioctl, .d_name = "qemu_accel"
};

static int
qa_modevent(module_t mod, int event, void *arg)
{
    switch (event) {
    case MOD_LOAD:
        return make_dev_p(MAKEDEV_CHECKNAME, &device, &qa_dev, 0,
            UID_ROOT, GID_WHEEL, 0600, "qemu_accel");
    case MOD_QUIESCE:
    case MOD_UNLOAD:
        if (atomic_load_acq_int(&clients) != 0)
            return EBUSY;
        if (event == MOD_UNLOAD)
            destroy_dev(device);
        return 0;
    default:
        return EOPNOTSUPP;
    }
}
static moduledata_t qa_mod = { "qemu_accel", qa_modevent, NULL };
DECLARE_MODULE(qemu_accel, qa_mod, SI_SUB_DRIVERS, SI_ORDER_ANY);
MODULE_VERSION(qemu_accel, 1);
MODULE_DEPEND(qemu_accel, vmm, 1, 1, 1);
