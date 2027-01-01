/* SPDX-License-Identifier: GPL-2.0-or-later
 * VirtIO TX checksum completion and IPv4 TCP segmentation for qa.
 * All packet accesses use the bounded private copy, never guest memory.
 */
#ifndef QA_SEGMENT_H
#define QA_SEGMENT_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#define QA_VHDR 10
#define QA_MTU_FRAME 1514

typedef struct QASegment {
    uint8_t bytes[65535 + 14];
    size_t size, tcp, header, offset;
    unsigned mss;
} QASegment;

static unsigned qa_be16(const uint8_t *p)
{
    return (p[0] << 8) | p[1];
}

static unsigned qa_le16(const uint8_t *p)
{
    return (p[1] << 8) | p[0];
}

static void qa_put16(uint8_t *p, unsigned value)
{
    p[0] = value >> 8;
    p[1] = value;
}

/* Return the complemented one's-complement sum in host byte order. */
static unsigned qa_sum(const uint8_t *p, size_t n, uint32_t sum)
{
    while (n >= 2) {
        sum += qa_be16(p);
        p += 2;
        n -= 2;
    }
    if (n) {
        sum += (unsigned)*p << 8;
    }
    while (sum >> 16) {
        sum = (sum & 65535) + (sum >> 16);
    }
    return (~sum) & 65535;
}

/* A partial checksum includes the pseudo-header seed supplied by VirtIO. */
static bool qa_prepare(QASegment *pkt, const uint8_t *vh, size_t size)
{
    uint8_t *p = pkt->bytes;
    unsigned start = qa_le16(vh + 6), field = qa_le16(vh + 8);
    unsigned mss = qa_le16(vh + 4);

    pkt->size = pkt->offset = 0;
    pkt->mss = 0;
    if (size < 14 || size > sizeof(pkt->bytes) || (vh[0] & ~1u)) {
        return false;
    }
    if (vh[1] == 0) {
        if (size > QA_MTU_FRAME) {
            return false;
        }
        if (vh[0] & 1) {
            if (start + field + 2 > size) {
                return false;
            }
            unsigned sum = qa_sum(p + start, size - start, 0);
            qa_put16(p + start + field, sum ? sum : 65535);
        }
        pkt->size = size;
        return true;
    }
    /* Only TCPv4 without ECN is advertised by the launcher. */
    if (vh[1] != 1 || vh[0] != 1 || !mss || size < 54 ||
        qa_be16(p + 12) != 0x0800 || (p[14] >> 4) != 4 ||
        (p[14] & 15) < 5 || p[23] != 6 || (qa_be16(p + 20) & 0x3fff) ||
        start != 14 + (unsigned)(p[14] & 15) * 4 || field != 16 ||
        start + 20 > size) {
        return false;
    }
    unsigned hlen = (p[start + 12] >> 4) * 4;
    if (hlen < 20 || start + hlen >= size || start + hlen + mss > QA_MTU_FRAME ||
        (p[start + 13] & 0x26)) { /* SYN, RST or URG */
        return false;
    }
    pkt->tcp = start;
    pkt->header = start + hlen;
    pkt->mss = mss;
    pkt->size = size;
    return true;
}

/* Emit one frame at a time so a large GSO packet can span TX batches. */
static size_t qa_next(QASegment *pkt, uint8_t *out)
{
    size_t h = pkt->header, t = pkt->tcp, off = pkt->offset;
    if (!pkt->size) {
        return 0;
    }
    if (!pkt->mss) {
        size_t len = pkt->size;
        memcpy(out, pkt->bytes, len);
        pkt->size = 0;
        return len;
    }
    size_t left = pkt->size - h - off;
    size_t n = left < pkt->mss ? left : pkt->mss;
    size_t len = h + n;
    memcpy(out, pkt->bytes, h);
    memcpy(out + h, pkt->bytes + h + off, n);
    qa_put16(out + 16, len - 14);
    qa_put16(out + 18, qa_be16(out + 18) + off / pkt->mss);
    qa_put16(out + 24, 0);
    qa_put16(out + 24, qa_sum(out + 14, t - 14, 0));
    uint32_t seq = ((uint32_t)qa_be16(out + t + 4) << 16) |
                   qa_be16(out + t + 6);
    seq += off;
    qa_put16(out + t + 4, seq >> 16);
    qa_put16(out + t + 6, seq);
    if (n < left) {
        out[t + 13] &= ~0x09; /* FIN/PSH belong to the final segment. */
    }
    if (off) {
        out[t + 13] &= ~0x80;
    }
    qa_put16(out + t + 16, 0);
    unsigned pseudo = 6 + len - t;
    for (unsigned i = 26; i < 34; i += 2) {
        pseudo += qa_be16(out + i);
    }
    qa_put16(out + t + 16, qa_sum(out + t, len - t, pseudo));
    pkt->offset += n;
    if (n == left) {
        pkt->size = 0;
    }
    return len;
}
#endif
