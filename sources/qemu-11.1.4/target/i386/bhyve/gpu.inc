/* Experimental secondary GPU for FreeBSD VMM. Included by bhyve-all.c. */
#include "hw/pci/pci.h"
#include "hw/pci/msi.h"
#include "migration/vmstate.h"
#include <sys/pciio.h>
#include <sys/ioctl.h>

typedef struct VmmGpu {
    PCIDevice pci;
    MemoryRegion bars[6];
    uint64_t host[6];
    struct pcisel sel;
    int fd;
    bool irq;
} VmmGpu;

static VmmGpu *assigned_gpu;
#define GPU_BDF(g) (g)->sel.pc_bus, (g)->sel.pc_dev, (g)->sel.pc_func

static bool gpu_cfg(VmmGpu *g, int reg, int width, uint32_t *value, bool write)
{
    struct pci_io io = { .pi_sel = g->sel, .pi_reg = reg, .pi_width = width };
    if (write) {
        io.pi_data = *value;
    }
    if (ioctl(g->fd, write ? PCIOCWRITE : PCIOCREAD, &io)) {
        return false;
    }
    *value = io.pi_data;
    return true;
}

/* Require a host display and exclusive reservation of the entire slot. */
static bool gpu_probe(VmmGpu *g)
{
    struct pci_conf list[64];
    struct pci_conf_io req = { .matches = list, .match_buf_len = sizeof(list) };
    bool found = false, display = false;
    do {
        if (ioctl(g->fd, PCIOCGETCONF, &req) ||
            (req.status != PCI_GETCONF_LAST_DEVICE &&
             req.status != PCI_GETCONF_MORE_DEVS)) {
            return false;
        }
        for (unsigned i = 0; i < req.num_matches; i++) {
            struct pci_conf *p = &list[i];
            if (p->pc_class == 3 && !strcmp(p->pd_name, "vgapci")) {
                display = true;
            }
            if (p->pc_sel.pc_domain || p->pc_sel.pc_bus != g->sel.pc_bus ||
                p->pc_sel.pc_dev != g->sel.pc_dev) {
                continue;
            }
            if (strcmp(p->pd_name, "ppt")) {
                return false;
            }
            if (p->pc_sel.pc_func == g->sel.pc_func && p->pc_class == 3 &&
                !(p->pc_hdr & 0x7f)) {
                found = true;
            }
        }
    } while (req.status == PCI_GETCONF_MORE_DEVS);
    return found && display;
}

static void gpu_fatal(const char *op)
{
    error_report("VMM GPU %s failed, stopping guest", op);
    exit(EXIT_FAILURE);
}

/* Never pass guest PCI addresses or arbitrary config writes to /dev/pci. */
static void gpu_config_write(PCIDevice *d, uint32_t off, uint32_t val, int len)
{
    VmmGpu *g = (VmmGpu *)d;
    uint32_t cmd;
    pci_default_write_config(d, off, val, len);
    if (off <= PCI_COMMAND + 1 && off + len > PCI_COMMAND) {
        cmd = PCI_COMMAND_INTX_DISABLE |
              (pci_get_word(d->config + PCI_COMMAND) &
               (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER));
        if (!gpu_cfg(g, PCI_COMMAND, 2, &cmd, true)) {
            gpu_fatal("command");
        }
    }
    if (off >= d->msi_cap + 14 || off + len <= d->msi_cap) {
        return;
    }
    if (msi_enabled(d)) {
        MSIMessage m = msi_get_message(d, 0);
        if (vm_setup_pptdev_msi(bhyve_mach.vm, GPU_BDF(g),
                                m.address, m.data, 1)) {
            gpu_fatal("MSI");
        }
        g->irq = true;
    } else if (g->irq) {
        if (vm_setup_pptdev_msi(bhyve_mach.vm, GPU_BDF(g), 0, 0, 0)) {
            gpu_fatal("disable MSI");
        }
        g->irq = false;
    }
}

/* Only map complete, page-aligned physical BARs. */
static void gpu_section(MemoryRegionSection *s, bool add)
{
    VmmGpu *g = assigned_gpu;
    if (!g) {
        return;
    }
    for (int i = 0; i < 6; i++) {
        if (s->mr == &g->bars[i]) {
            uint64_t len = memory_region_size(s->mr);
            hwaddr pa = s->offset_within_address_space;
            if (s->offset_within_region || int128_get64(s->size) != len ||
                (pa & (len - 1))) {
                gpu_fatal("partial BAR");
            }
            if (add ? vm_map_pptdev_mmio(bhyve_mach.vm, GPU_BDF(g), pa,
                                         len, g->host[i]) :
                      vm_unmap_pptdev_mmio(bhyve_mach.vm, GPU_BDF(g), pa, len)) {
                gpu_fatal("BAR mapping");
            }
            return;
        }
    }
}

static void gpu_release(void)
{
    VmmGpu *g = assigned_gpu;
    uint32_t cmd = PCI_COMMAND_INTX_DISABLE;
    if (g) {
        assigned_gpu = NULL;
        /* Stop DMA and interrupt delivery before returning the device. */
        if (!gpu_cfg(g, PCI_COMMAND, 2, &cmd, true)) {
            error_report("GPU command disable failed");
        }
        if (g->irq && vm_setup_pptdev_msi(bhyve_mach.vm, GPU_BDF(g),
                                           0, 0, 0)) {
            error_report("GPU MSI teardown failed");
        }
        g->irq = false;
        if (vm_unassign_pptdev(bhyve_mach.vm, GPU_BDF(g))) {
            error_report("GPU unassignment failed");
        }
        close(g->fd);
    }
}

/* Only VMM may access the BAR. Reject accesses from emulated devices. */
static bool gpu_reject(void *opaque, hwaddr addr, unsigned size,
                       bool write, MemTxAttrs attrs)
{
    return false;
}

static const MemoryRegionOps gpu_ops = {
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.accepts = gpu_reject,
};

static void gpu_realize(PCIDevice *d, Error **errp)
{
    VmmGpu *g = (VmmGpu *)d;
    const char *bdf = getenv("QEMU_VMM_GPU");
    unsigned bus, slot, fn;
    char extra;
    uint32_t ptr, id, type, sub, cmd = PCI_COMMAND_INTX_DISABLE;
    bool msi = false, bar = false;
    if (!bhyve_mach.vm || assigned_gpu || internal_reset || !bdf ||
        sscanf(bdf, "%3u/%2u/%1u%c", &bus, &slot, &fn, &extra) != 3 ||
        !bus || bus > 255 || slot > 31 || fn > 7 ||
        !(vm_get_memflags(bhyve_mach.vm) & VM_MEM_F_WIRED)) {
        error_setg(errp, "Use vm.sh --uefi FILE --gpu BUS/SLOT/FUNCTION");
        return;
    }
    g->sel = (struct pcisel){ .pc_bus = bus, .pc_dev = slot, .pc_func = fn };
    g->fd = open("/dev/pci", O_RDWR | O_CLOEXEC);
    /* Validate the slot, interrupt capabilities and all BARs before
     * asking VMM to change ownership or writing physical PCI config. */
    uint64_t sizes[6] = { 0 };
    uint32_t attrs[6] = { 0 };
    const char *reason = "cannot read PCI configuration";

    if (g->fd < 0 || !gpu_probe(g)) {
        reason = "check /dev/pci, secondary display and whole-slot ppt ownership";
        goto fail;
    }
    if (!gpu_cfg(g, 0, 4, &id, false) || !gpu_cfg(g, 8, 4, &type, false) ||
        !gpu_cfg(g, 0x2c, 4, &sub, false) ||
        !gpu_cfg(g, PCI_CAPABILITY_LIST, 1, &ptr, false)) {
        goto fail;
    }
    reason = "invalid capability chain or unsupported MSI-X";
    for (int n = 0; ptr; n++) {
        uint32_t cap;
        if (n >= 48 || ptr < 64 || (ptr & 3) ||
            !gpu_cfg(g, ptr, 2, &cap, false) || (cap & 255) == PCI_CAP_ID_MSIX) {
            goto fail;
        }
        msi |= (cap & 255) == PCI_CAP_ID_MSI;
        ptr = cap >> 8;
    }
    reason = "single-vector MSI required";
    if (!msi) {
        goto fail;
    }
    reason = "missing, misaligned or unsupported memory BAR";
    for (int i = 0; i < 6; i++) {
        struct pci_bar_io b = { .pbi_sel = g->sel, .pbi_reg = 0x10 + i * 4 };
        uint32_t flags;
        if (!gpu_cfg(g, b.pbi_reg, 4, &flags, false)) {
            goto fail;
        }
        if (!flags || (flags & PCI_BASE_ADDRESS_SPACE_IO)) {
            continue;
        }
        if (((flags & 6) != 0 && (flags & 6) != 4) ||
            ioctl(g->fd, PCIOCGETBAR, &b) || b.pbi_length < 4096 ||
            !is_power_of_2(b.pbi_length) || ((flags & 4) && i == 5)) {
            goto fail;
        }
        g->host[i] = b.pbi_base & ~UINT64_C(15);
        if (!g->host[i] || (g->host[i] & (b.pbi_length - 1))) {
            goto fail;
        }
        sizes[i] = b.pbi_length;
        attrs[i] = flags & 12;
        bar = true;
        if (flags & 4) {
            i++;
        }
    }
    if (!bar) {
        goto fail;
    }
    if (!gpu_probe(g) || vm_assign_pptdev(bhyve_mach.vm, GPU_BDF(g))) {
        reason = "assignment failed, check ppt reservation and IOMMU";
        goto fail;
    }
    assigned_gpu = g;
    if (!gpu_cfg(g, PCI_COMMAND, 2, &cmd, true)) {
        reason = "cannot disable bus mastering";
        goto fail;
    }
    pci_set_long(d->config, id);
    pci_set_long(d->config + 8, type);
    pci_set_long(d->config + 0x2c, sub);
    for (int i = 0; i < 6; i++) {
        if (sizes[i]) {
            memory_region_init_io(&g->bars[i], OBJECT(d), &gpu_ops, g,
                                  "vmm-gpu-bar", sizes[i]);
            pci_register_bar(d, i, attrs[i], &g->bars[i]);
        }
    }
    if (msi_init(d, 0, 1, true, false, errp)) {
        gpu_release();
    }
    return;
fail:
    if (assigned_gpu == g) {
        gpu_release();
    } else if (g->fd >= 0) {
        close(g->fd);
    }
    error_setg(errp, "GPU %s: %s", bdf, reason);
}

static void gpu_exit(PCIDevice *d)
{
    gpu_release();
    msi_uninit(d);
}

static const VMStateDescription gpu_state = {
    .name = "vmm-gpu", .unmigratable = 1,
};

static void gpu_class(ObjectClass *oc, const void *data)
{
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(oc);
    pc->realize = gpu_realize;
    pc->exit = gpu_exit;
    pc->config_write = gpu_config_write;
    pc->class_id = 0x0380;
    DEVICE_CLASS(oc)->hotpluggable = false;
    DEVICE_CLASS(oc)->vmsd = &gpu_state;
}

static const TypeInfo gpu_types[] = {
    { .name = "vmm-gpu", .parent = TYPE_PCI_DEVICE,
      .instance_size = sizeof(VmmGpu), .class_init = gpu_class,
      .interfaces = (const InterfaceInfo[]) {
          { INTERFACE_CONVENTIONAL_PCI_DEVICE }, { }
      } },
};
DEFINE_TYPES(gpu_types)
