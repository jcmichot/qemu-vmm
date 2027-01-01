#pragma once
#define TAP_RX_BUDGET 64U
/* Only the synchronous TAP consumer owns this stack frame. */
typedef struct VmmRxBatch {
    void *peer, *queue, *device;
    void (*commit)(struct VmmRxBatch *);
    unsigned pending, flags;
    uint64_t groups, descriptors, copies, headers, packets, cuts;
} VmmRxBatch;

#ifdef DEFINE_VMM_RX
__thread VmmRxBatch *vmm_rx_current;
static unsigned vmm_rx_flags;
static void __attribute__((constructor)) vmm_rx_configure(void)
{
    const char *s = getenv("QEMU_VMM_RX_FLAGS");
    if (s && s[0] >= '0' && s[0] <= '7' && !s[1]) {
        vmm_rx_flags = s[0] - '0';
    }
}
#else
extern __thread VmmRxBatch *vmm_rx_current;
#endif

static inline void vmm_rx_finish(VmmRxBatch *r)
{
    if (r && r->pending) {
        r->commit(r);
    }
}
