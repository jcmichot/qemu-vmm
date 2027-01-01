/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef QA_TRANSPORT_H
#define QA_TRANSPORT_H
#include <sys/ioccom.h>
#define QA_ABI 9
#define QA_SLOTS 128
#define QA_BYTES 4096
#define QA_DEVICE "/dev/qemu_accel"

/* A synchronous single-producer ring. No pointers or guest addresses. */
struct qa_event {
    uint64_t seq;
    uint32_t kind;
    uint32_t value;
};
struct qa_page {
    struct qa_event slot[QA_SLOTS];
    uint64_t ack;
};
struct qa_bind { uint32_t abi; int32_t fd; };
struct qa_stats {
    uint64_t events, calls, sum, kinds[4];
};
#define QA_BIND _IOW('Q', 90, struct qa_bind)
#define QA_KICK _IOW('Q', 91, uint32_t)
#define QA_STATS _IOR('Q', 92, struct qa_stats)
#define QA_COPY(n) _IOC(IOC_IN, 'Q', 93, (n) * sizeof(struct qa_event))
#endif
