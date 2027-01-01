/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Per-TAP controller. No background timer and no cross-queue state.
 * All updates happen in QEMU's serialized TAP / VirtIO execution path.
 * Units are nanoseconds, Ethernet bytes, frames and callbacks.
 */
#ifndef QEMU_QA_AUTOTUNE_H
#define QEMU_QA_AUTOTUNE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct QATune {
    int64_t start_ns, last_ns;
    uint64_t tx_bytes, rx_bytes;
    unsigned tx_frames, tx_kicks, rx_frames, rx_calls;
    unsigned tx_us, rx_batch;
    unsigned proposed_tx, proposed_rx, tx_votes, rx_votes;
    uint64_t tx_changes, rx_changes, windows, pauses;
    uint64_t no_delay, delayed, sum_us, rx_small, rx_large;
    unsigned max_us, max_batch;
    bool started;
} QATune;

/* Require two consecutive decisions before changing level. */
static inline void qa_vote(unsigned target, unsigned *level, unsigned *pending,
                           unsigned *votes, uint64_t *changes)
{
    if (target == *level) {
        *votes = 0;
    } else if (*pending != target || !*votes) {
        *pending = target;
        *votes = 1;
    } else {
        *level = target;
        *votes = 0;
        (*changes)++;
    }
}

static inline void qa_clear_sample(QATune *t, int64_t now)
{
    t->start_ns = now;
    t->tx_bytes = t->rx_bytes = 0;
    t->tx_frames = t->tx_kicks = t->rx_frames = t->rx_calls = 0;
}

/* Called at the start of a TAP read callback or when arming TX.
 * Change the RX limit only when the caller begins its NEXT read loop. */
static inline void qa_tick(QATune *t, int64_t now)
{
    unsigned tx, rx;

    if (!t->started || now < t->last_ns || now - t->last_ns >= 12000000) {
        if (t->started) {
            t->pauses++;
        }
        t->started = true;
        t->last_ns = now;
        t->tx_us = 0;
        t->rx_batch = 1;
        t->tx_votes = t->rx_votes = 0;
        qa_clear_sample(t, now);
        return;
    }
    t->last_ns = now;
    if (now - t->start_ns < 4000000) {
        return;
    }
    t->windows++;

    /* Keep short control traffic and RX-dominated exchanges responsive.
     * Byte balance is a heuristic, not TCP header classification. */
    if (t->tx_frames < 16 || t->tx_bytes <= 160ULL * t->tx_frames ||
        t->rx_bytes > 2 * t->tx_bytes) {
        tx = 0;
    } else if (t->tx_frames < 64) {
        tx = 8;
    } else if (t->tx_frames > 16ULL * t->tx_kicks && t->tx_kicks) {
        tx = 16;
    } else {
        tx = 25;
    }
    /* Leave dead bands between steps so oscillations near a boundary
     * do not alternate the group size for each callback. */
    rx = t->rx_batch;
    if (t->rx_frames < 16 || t->rx_frames <= 2 * t->rx_calls) {
        rx = 1;
    } else if (t->rx_frames >= 32 * t->rx_calls) {
        rx = 16;
    } else if (t->rx_frames >= 14 * t->rx_calls) {
        if (rx != 16 || t->rx_frames < 24 * t->rx_calls) {
            rx = 8;
        }
    } else if (t->rx_frames < 10 * t->rx_calls || rx < 4) {
        rx = 4;
    } else if (rx > 8) {
        rx = 8;
    }
    qa_vote(tx, &t->tx_us, &t->proposed_tx, &t->tx_votes, &t->tx_changes);
    qa_vote(rx, &t->rx_batch, &t->proposed_rx, &t->rx_votes, &t->rx_changes);
    if (t->tx_us > t->max_us) {
        t->max_us = t->tx_us;
    }
    if (t->rx_batch > t->max_batch) {
        t->max_batch = t->rx_batch;
    }
    qa_clear_sample(t, now);
}

static inline int64_t qa_delay_ns(QATune *t, bool rearm)
{
    /* A timer that rearms itself at now can starve the event loop. */
    unsigned us = rearm && !t->tx_us ? 1 : t->tx_us;
    t->tx_kicks++;
    t->sum_us += us;
    if (us) {
        t->delayed++;
    } else {
        t->no_delay++;
    }
    return us * 1000LL;
}
#endif
