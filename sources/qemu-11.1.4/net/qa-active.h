/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QEMU_QA_ACTIVE_H
#define QEMU_QA_ACTIVE_H
bool qa_set_active(NetClientState *peer, uint32_t count);
struct VirtIODevice;
struct VirtQueue;
typedef void (*QANotify)(struct VirtIODevice *, struct VirtQueue *);
bool qa_defer_notify(NetClientState *peer, struct VirtIODevice *dev,
                     struct VirtQueue *vq, QANotify notify);
bool tap_rx_defer(NetClientState *peer, struct VirtIODevice *dev,
                  struct VirtQueue *vq, QANotify fn);
int64_t tap_tx_delay_ns(NetClientState *peer, int64_t fallback, bool rearm);
#endif
