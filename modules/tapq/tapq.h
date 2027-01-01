/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef QEMU_VMM_TAPQ_H
#define QEMU_VMM_TAPQ_H
#include <sys/ioccom.h>
struct tapq_request {
    char name[16];
    unsigned index;
    unsigned requested; /* zero means read only */
    unsigned previous;
    unsigned actual;
    unsigned queued;
};
#define TAPQ_CTL _IOWR('Q', 33, struct tapq_request)
#endif
