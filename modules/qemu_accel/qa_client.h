/* SPDX-License-Identifier: BSD-2-Clause
 * Shared by qemuaccelctl and the QEMU backend. One producer per channel. */
#ifndef QA_CLIENT_H
#define QA_CLIENT_H
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include "qa.h"

struct qa_client {
    int fd;
    struct qa_page *page;
    uint64_t sent;
};

static inline void
qa_disconnect(struct qa_client *c)
{
    if (c->page != NULL)
        munmap(c->page, QA_BYTES);
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->page = NULL;
}

static inline int
qa_connect(struct qa_client *c, int shared)
{
    int saved, mem = -1;
    struct qa_bind bind;
    void *ptr;

    c->page = NULL;
    c->sent = 0;
    c->fd = open(QA_DEVICE, O_RDWR | O_CLOEXEC);
    if (c->fd < 0)
        return -1;
    if (!shared)
        return 0;
    mem = shm_open(SHM_ANON, O_RDWR, 0600);
    if (mem < 0 || ftruncate(mem, QA_BYTES) < 0)
        goto fail;
    ptr = mmap(NULL, QA_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0);
    if (ptr == MAP_FAILED)
        goto fail;
    c->page = ptr;
    c->page->ack = 0;
    bind.abi = QA_ABI;
    bind.fd = mem;
    if (ioctl(c->fd, QA_BIND, &bind) < 0)
        goto fail;
    close(mem);
    return 0;
fail:
    saved = errno;
    if (mem >= 0)
        close(mem);
    qa_disconnect(c);
    errno = saved;
    return -1;
}

static inline int
qa_submit(struct qa_client *c, struct qa_event *copy, uint32_t n)
{
    int rc;
    if (c->page) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        rc = ioctl(c->fd, QA_KICK, &n);
        if (!rc && __atomic_load_n(&c->page->ack, __ATOMIC_ACQUIRE)
            != c->sent + n) {
            errno = EPROTO;
            return -1;
        }
    } else {
        rc = ioctl(c->fd, QA_COPY(n), copy);
    }
    if (!rc)
        c->sent += n;
    return rc;
}
#endif
