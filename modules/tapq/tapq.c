/* SPDX-License-Identifier: BSD-2-Clause
 * One-shot control of an inactive TAP. No packet hook or saved ifnet pointer.
 * Requires the private ifnet layout of the running FreeBSD kernel.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/conf.h>
#include <sys/module.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/socket.h>
#include <sys/mbuf.h>
#include <sys/jail.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_private.h>
#include <net/vnet.h>
#include "tapq.h"

static struct cdev *control;

static int
tapq_ioctl(struct cdev *dev, u_long cmd, caddr_t data, int flags,
    struct thread *td)
{
    struct tapq_request *r = (void *)data;
    struct ifnet *ifp;
    const char *driver;
    int error;

    if (cmd != TAPQ_CTL)
        return (ENOTTY);
    if (jailed(td->td_ucred) || priv_check(td, PRIV_NET_SETIFFLAGS))
        return (EPERM);
    if (r->name[sizeof(r->name)-1] != 0 || !r->index ||
        (r->requested && (r->requested < 16 || r->requested > 1024)))
        return (EINVAL);

    CURVNET_SET(TD_TO_VNET(td));
    ifp = ifunit_ref(r->name);
    error = ENXIO;
    if (ifp != NULL) {
        driver = if_getdname(ifp);
        if (driver != NULL && strcmp(driver, "tap") == 0 &&
            (unsigned)if_getindex(ifp) == r->index) {
            IFQ_LOCK(&ifp->if_snd);
            r->previous = ifp->if_snd.ifq_maxlen;
            r->queued = ifp->if_snd.ifq_len;
            error = 0;
            if (r->requested) {
                /* No purge and no change of the driver staging queue. */
                if ((ifp->if_flags & IFF_UP) ||
                    (ifp->if_drv_flags & (IFF_DRV_RUNNING | IFF_DRV_OACTIVE)) ||
                    r->queued || ifp->if_snd.ifq_drv_len ||
                    ifp->if_snd.ifq_drv_maxlen ||
                    ALTQ_IS_ENABLED(&ifp->if_snd))
                    error = EBUSY;
                else
                    IFQ_SET_MAXLEN(&ifp->if_snd, r->requested);
            }
            r->actual = ifp->if_snd.ifq_maxlen;
            IFQ_UNLOCK(&ifp->if_snd);
        }
        if_rele(ifp);
    }
    CURVNET_RESTORE();
    return (error);
}

static struct cdevsw tapq_ops = {
    .d_version = D_VERSION,
    .d_ioctl = tapq_ioctl,
    .d_name = "tapq"
};

static int
tapq_event(module_t mod, int event, void *arg)
{
    switch (event) {
    case MOD_LOAD:
        return (make_dev_p(MAKEDEV_WAITOK | MAKEDEV_CHECKNAME, &control,
            &tapq_ops, 0, UID_ROOT, GID_WHEEL, 0600, "tapq"));
    case MOD_UNLOAD:
        destroy_dev(control);
        return (0);
    default:
        return (EOPNOTSUPP);
    }
}
static moduledata_t tapq_mod = { "tapq", tapq_event, NULL };
DECLARE_MODULE(tapq, tapq_mod, SI_SUB_DRIVERS, SI_ORDER_ANY);
MODULE_VERSION(tapq, 1);
