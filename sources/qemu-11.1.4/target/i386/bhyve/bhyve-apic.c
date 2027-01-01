#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "cpu.h"
#include "hw/i386/apic_internal.h"
#include "hw/i386/apic-msidef.h"
#include "hw/pci/msi.h"
#include "system/hw_accel.h"
#include "system/bhyve.h"
#include "bhyve-internal.h"
#include <vmmapi.h>

// Local APIC implementation with Bhyve

static int bhyve_apic_set_base(APICCommonState *s, uint64_t val)
{
    s->apicbase = val;
    return 0;
}


static void bhyve_apic_set_tpr(APICCommonState *s, uint8_t val)
{
    s->tpr = val;
}

static uint8_t bhyve_apic_get_tpr(APICCommonState *s)
{
    return s->tpr;
}

static void bhyve_apic_vapic_base_update(APICCommonState *s)
{
    /* not implemented yet */
}

static void bhyve_apic_external_nmi(APICCommonState *s)
{
}

static void bhyve_send_msi(MSIMessage *msg)
{
    uint64_t addr = msg->address;
    uint32_t data = msg->data;

    int err = vm_lapic_msi(bhyve_mach.vm, addr | 0xFEE00000ULL, data);
    if (err) {
        fprintf(stderr, "bhyve: injection failed, MSI (%" PRIx64 ", %x)",
                addr, data);
    }
}

static uint64_t bhyve_apic_mem_read(void *opaque, hwaddr addr,
                                   unsigned size)
{
    return ~(uint64_t)0;
}

static void bhyve_apic_mem_write(void *opaque, hwaddr addr,
                                uint64_t data, unsigned size)
{
    MSIMessage msg = { .address = addr, .data = data };
    bhyve_send_msi(&msg);
}

static const MemoryRegionOps bhyve_apic_io_ops = {
    .read = bhyve_apic_mem_read,
    .write = bhyve_apic_mem_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void bhyve_apic_reset(APICCommonState *s)
{
    s->wait_for_sipi = 0;

}

static void bhyve_apic_realize(DeviceState *dev, Error **errp)
{
    APICCommonState *s = APIC_COMMON(dev);

    memory_region_init_io(&s->io_memory, OBJECT(s), &bhyve_apic_io_ops, s,
                          "bhyve-apic-msi", APIC_SPACE_SIZE);

    msi_nonbroken = true;
}

static void bhyve_apic_class_init(ObjectClass *klass, const void *data)
{
    APICCommonClass *k = APIC_COMMON_CLASS(klass);

    k->realize = bhyve_apic_realize;
    k->reset = bhyve_apic_reset;
    k->set_base = bhyve_apic_set_base;
    k->set_tpr = bhyve_apic_set_tpr;
    k->get_tpr = bhyve_apic_get_tpr;
    k->vapic_base_update = bhyve_apic_vapic_base_update;
    k->external_nmi = bhyve_apic_external_nmi;
    k->send_msi = bhyve_send_msi;
}

static const TypeInfo bhyve_apic_info = {
    .name = "bhyve-apic",
    .parent = TYPE_APIC_COMMON,
    .instance_size = sizeof(APICCommonState),
    .class_init = bhyve_apic_class_init,
};

static void bhyve_apic_register_types(void)
{
    type_register_static(&bhyve_apic_info);
}

type_init(bhyve_apic_register_types)
