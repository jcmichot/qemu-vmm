/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef QA_NET_H
#define QA_NET_H
#include "qa.h"
#define QN_ABI 10
#define QN_BATCH 16
#define QN_MAX 1514
#define QN_MAP 49152
struct qn_frame {
    uint16_t len;
    unsigned char data[QN_MAX];
};
struct qn_map {
    struct qn_frame tx[QN_BATCH]; /* guest to host */
    struct qn_frame rx[QN_BATCH]; /* host to guest */
};
#define QN_BIND _IOW('Q', 94, struct qa_bind)
#define QN_SEND _IOW('Q', 95, uint32_t)
#define QN_RECV _IOR('Q', 96, uint32_t)
/* ABI 12 uses one mapping per pair within a single SHM object. */
#define QN_MAXQ 4
#define QN_MQ_ABI 12
struct qn_bind { struct qa_bind base; uint32_t queues; };
struct qn_io { uint32_t index, count; };
#define QN_MQBIND _IOW('Q', 97, struct qn_bind)
#define QN_MQSEND _IOW('Q', 98, struct qn_io)
#define QN_MQRECV _IOWR('Q', 99, struct qn_io)
#define QN_ACTIVE _IOW('Q', 100, uint32_t)
/* ABI 15. One producer and one consumer per direction. Each cursor
 * occupies its own cache line. Arithmetic wraps modulo 2^32. */
#define QN_RING_ABI 15
#define QN_STRIDE 98304
#define QN_SLOTS (2 * QN_BATCH)
struct qn_cursor { uint32_t value, pad[15]; };
struct qn_ring {
    struct qn_cursor tx_prod, tx_cons, rx_prod, rx_cons;
    struct qn_frame tx[QN_SLOTS], rx[QN_SLOTS];
};
/* ABI 16. Direct host RX, one private consumer per pair in QEMU. */
#define QN_FAST_ABI 16
#define QN_FAST_STRIDE 851968
#define QN_RX_SLOTS 512
struct qn_fast {
    struct qn_cursor tx_prod, tx_cons, rx_prod, rx_cons;
    struct qn_frame tx[QN_SLOTS], rx[QN_RX_SLOTS];
};
/* ABI 20 is opt-in. The common prefix keeps the same cursor offsets as
 * ABI 16. The normal slots remain unused on a wide link. A private MTU
 * must be set on both peers. Never expose this format to an ABI 16 fd. */
#define QN_WIDE_ABI 20
#define QN_WIDE_MTU 64000
#define QN_WIDE_MAX (QN_WIDE_MTU + 14)
#define QN_WIDE_RX 64
#define QN_WIDE_STRIDE (7U * 1024 * 1024)
struct qn_wide_frame {
    uint16_t len;
    unsigned char data[QN_WIDE_MAX];
};
struct qn_wide {
    struct qn_fast base;
    struct qn_wide_frame tx[QN_SLOTS], rx[QN_WIDE_RX];
};

/* Keep frame lengths separate from the byte span to avoid type punning.
 * Only private producer/consumer indices are allowed as arguments. */
struct qn_slot {
    uint16_t *len;
    unsigned char *data;
};
static inline struct qn_slot
qn_slot_at(struct qn_fast *base, struct qn_wide *wide, uint32_t i, int tx)
{
    if (wide) {
        struct qn_wide_frame *f = tx ? &wide->tx[i % QN_SLOTS] :
            &wide->rx[i % QN_WIDE_RX];
        return (struct qn_slot){ &f->len, f->data };
    }
    struct qn_frame *f = tx ? &base->tx[i % QN_SLOTS] :
        &base->rx[i % QN_RX_SLOTS];
    return (struct qn_slot){ &f->len, f->data };
}

/* ABI 23 keeps the ABI 16 cursors and TX slots. The remaining bytes
 * in the same wired mapping hold RX slots with virtio header space.
 * The length excludes the prefix. Only QEMU writes the prefix. */
#define QN_PREFIX_ABI 23
#define QN_PREFIX 10U
#define QN_RX_STEP (2U + QN_PREFIX + QN_MAX)
#define QN_RX_OFFSET __builtin_offsetof(struct qn_fast, rx)
static inline struct qn_slot
qn_prefixed_rx(void *mapping, uint32_t index)
{
    unsigned char *slot = (unsigned char *)mapping + QN_RX_OFFSET +
        (index % QN_RX_SLOTS) * QN_RX_STEP;
    return (struct qn_slot){ (uint16_t *)(void *)slot, slot + 2 };
}

struct qn_profile {
    uint32_t index, enabled;
    uint64_t tx_ns, rx_ns, injected, drops, runs, alerts;
};
#define QN_PROFILE _IOWR('Q', 101, struct qn_profile)
#endif
