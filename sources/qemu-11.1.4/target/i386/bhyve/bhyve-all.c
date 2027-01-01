#include "qemu/osdep.h"
#include "qemu/accel.h"
#include "accel/accel-ops.h"
#include "hw/core/boards.h"
#include "hw/i386/pc.h"
#include "qemu/typedefs.h"
#include "system/runstate.h"
#include "system/reset.h"
#include "system/bhyve.h"
#include "cpu.h"
#include "system/address-spaces.h"
#include "system/ioport.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "system/memory.h"
#include "qemu/units.h"
#include "qapi/qapi-types-common.h"
#include "qapi/qapi-visit-common.h"

#include "bhyve-accel-ops.h"
#include "bhyve-internal.h"

#include <signal.h>
#include <unistd.h>

#include <machine/specialreg.h>
#include <x86/apicreg.h>
#include <string.h>
#include <vmmapi.h>
#include "qa_client.h"

/* -------------------------------------------------------------------------- */

/* Guests start in real mode. A hardware HLT exit lets FreeBSD's
 * vm_handle_hlt sleep until an interrupt or a VMM event is pending.
 * VM_REINIT recreates the controls. SIPI only resets registers. */
static int bhyve_prepare_vcpu(struct vcpu *vc, int id)
{
    int enabled = 0;

    if (vm_set_capability(vc, VM_CAP_UNRESTRICTED_GUEST, 1)) {
        error_report("vCPU %d: unrestricted guest: %s", id, strerror(errno));
        return -1;
    }
    if (vm_set_capability(vc, VM_CAP_HALT_EXIT, 1) ||
        vm_get_capability(vc, VM_CAP_HALT_EXIT, &enabled)) {
        error_report("vCPU %d: VM_CAP_HALT_EXIT: %s", id, strerror(errno));
        return -1;
    }
    if (!enabled) {
        errno = EIO;
        error_report("vCPU %d: HLT interception disabled after setup", id);
        return -1;
    }
    info_report("VMM vCPU %d: unrestricted guest, HALT_EXIT=1", id);
    return 0;
}

struct AccelCPUState {
    struct vcpu *vcpu;


    /* QEMU State =/= VMM state */
    bool dirty;
};

/* -------------------------------------------------------------------------- */

static bool bhyve_allowed;
static int suspend_reported;
static bool internal_reset;
static bool trace_exits;
static bool profile_exits;
/* Per-vCPU wall times include guest execution, HLT and preemption. */
static struct {
    uint64_t calls, us, longest, errors;
} run_stats[256];

/* Each vCPU owns its producer. Events are diagnostics only. VMM retains
 * full control of all hardware exits, interrupts and guest mappings. */
static bool qa_enabled;
static struct qa_queue {
    struct qa_client client;
    uint32_t pending;
} qa_queues[8];

static void qa_configure(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    visit_type_bool(v, name, &qa_enabled, errp);
}

static int qa_prepare(unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        if (qa_connect(&qa_queues[i].client, 1) != 0) {
            int saved = errno;
            while (i > 0) {
                qa_disconnect(&qa_queues[--i].client);
            }
            error_report("qemu-accel=on: cannot initialize %s: %s",
                         QA_DEVICE, strerror(saved));
            return -saved;
        }
    }
    info_report("qemu_accel ABI %d enabled, %u queues", QA_ABI, count);
    return 0;
}

static void qa_account(unsigned cpu, const struct vm_exit *event)
{
    struct qa_queue *q = &qa_queues[cpu];
    struct qa_client *c = &q->client;
    uint32_t kind;
    uint64_t index = c->sent + q->pending;

    if (!c->page) {
        return;
    }
    switch (event->exitcode) {
    case VM_EXITCODE_INOUT:
    case VM_EXITCODE_INOUT_STR:
        kind = 0;
        break;
    case VM_EXITCODE_INST_EMUL:
        kind = 1;
        break;
    case VM_EXITCODE_RDMSR:
    case VM_EXITCODE_WRMSR:
        kind = 2;
        break;
    default:
        kind = 3;
    }
    c->page->slot[index % QA_SLOTS] = (struct qa_event) {
        .seq = index + 1, .kind = kind, .value = event->exitcode
    };
    q->pending++;
    if (q->pending == QA_SLOTS || event->exitcode == VM_EXITCODE_SUSPENDED) {
        if (qa_submit(c, NULL, q->pending) != 0) {
            /* Never retry the underlying VM exit or disturb guest I/O. */
            warn_report("qemu_accel CPU %u accounting disabled: %s",
                        cpu, strerror(errno));
            qa_disconnect(c);
        } else if (event->exitcode == VM_EXITCODE_SUSPENDED) {
            info_report("qemu_accel CPU %u acknowledged=%ju", cpu,
                        (uintmax_t)c->sent);
        }
        q->pending = 0;
    }
}


/* One vCPU thread per processor. No global lock or per-exit getenv.
 * Count VM_RUN returns, not all hardware exits handled inside vmm. */
static void profile_return(int cpu, const struct vm_exit *event)
{
    static __thread uint64_t total, pio, mmio, msr, serial, pci;
    bool io = event->exitcode == VM_EXITCODE_INOUT ||
              event->exitcode == VM_EXITCODE_INOUT_STR;
    unsigned port = io ? event->u.inout.port : 0;

    total++;
    if (trace_exits && !(total % 512)) {
        fprintf(stderr, "cpu=%d exit=%d rip=%jx port=%x count=%ju\n",
                cpu, event->exitcode, (uintmax_t)event->rip, port,
                (uintmax_t)total);
    }
    if (!profile_exits) {
        return;
    }
    pio += io;
    serial += io && port >= 0x3f8 && port <= 0x3ff;
    pci += io && port >= 0xcf8 && port <= 0xcff;
    mmio += event->exitcode == VM_EXITCODE_INST_EMUL;
    msr += event->exitcode == VM_EXITCODE_RDMSR ||
           event->exitcode == VM_EXITCODE_WRMSR;
    if (!(total % 16384) || event->exitcode == VM_EXITCODE_SUSPENDED) {
        fprintf(stderr, "VMM profile cpu=%d total=%ju pio=%ju mmio=%ju "
                "msr=%ju com1=%ju cfg=%ju\n", cpu, (uintmax_t)total,
                (uintmax_t)pio, (uintmax_t)mmio, (uintmax_t)msr,
                (uintmax_t)serial, (uintmax_t)pci);
    }
}
static int reset_pending;

/* With -no-reboot the main loop publishes a guest reset as shutdown.
 * A supervisor may then create an entirely new VMM instance. */
static void report_shutdown(Notifier *notifier, void *data)
{
    ShutdownCause cause = *(ShutdownCause *)data;

    if (cause == SHUTDOWN_CAUSE_GUEST_RESET) {
        fprintf(stderr, "bhyve: guest-reset\n");
    } else if (cause == SHUTDOWN_CAUSE_GUEST_SHUTDOWN) {
        fprintf(stderr, "bhyve: guest-shutdown\n");
    }
}

static Notifier shutdown_report = { .notify = report_shutdown };

int
bhyve_enabled(void) {
    return bhyve_allowed;
}

static enum host_vendor get_cpu_vendor(void) {
    unsigned int eax = 0;
    unsigned int regs[4];
    char vendor[13];

    __asm__ __volatile__("cpuid"
                         : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]),
                           "=d"(regs[3])
                         : "a"(eax)
    );

    memcpy(vendor, &regs[1], 4);
    memcpy(vendor + 4, &regs[3], 4);
    memcpy(vendor + 8, &regs[2], 4);
    vendor[12] = '\0';

    if (strstr(vendor, "Intel")) {
        return VENDOR_INTEL;
    } else if (strstr(vendor, "AMD")) {
        return VENDOR_AMD;
    } else {
        return VENDOR_UNKNOWN;
    }
}

/* -------------------------------------------------------------------------- */

struct bhyve_machine bhyve_mach;
#include "gpu.inc"

int segid_num = 1;

/* -------------------------------------------------------------------------- */

struct vcpu *bhyve_get_vcpu(CPUState *cpu) {
    return cpu->accel->vcpu;
}

static struct bhyve_machine *get_bhyve_mach(void) {
    return &bhyve_mach;
}

static void dump_registers(struct vcpu *vcpu) {
    uint64_t val = 0;
    int err;

    printf("\n=== Register Dump ===\n");

    const struct {
        const char *name;
        int reg;
    } regs[] = {
        { "RAX", VM_REG_GUEST_RAX },
        { "RBX", VM_REG_GUEST_RBX },
        { "RCX", VM_REG_GUEST_RCX },
        { "RDX", VM_REG_GUEST_RDX },
        { "RSI", VM_REG_GUEST_RSI },
        { "RDI", VM_REG_GUEST_RDI },
        { "RBP", VM_REG_GUEST_RBP },
        { "RSP", VM_REG_GUEST_RSP },
        { "RIP", VM_REG_GUEST_RIP },
        { "RFLAGS", VM_REG_GUEST_RFLAGS },
    };

    for (int i = 0; i < sizeof(regs)/sizeof(regs[0]); i++) {
        err = vm_get_register(vcpu, regs[i].reg, &val);
        if (err != 0) {
            printf("%s: ERROR (%d)\n", regs[i].name, err);
        } else {
            printf("%-8s = 0x%016" PRIx64 "\n", regs[i].name, val);
        }
    }

    const struct {
        const char *name;
        int reg;
    } segs[] = {
        { "CS", VM_REG_GUEST_CS },
        { "DS", VM_REG_GUEST_DS },
        { "ES", VM_REG_GUEST_ES },
        { "SS", VM_REG_GUEST_SS },
        { "FS", VM_REG_GUEST_FS },
        { "GS", VM_REG_GUEST_GS },
    };

    struct seg_desc desc;
    for (int i = 0; i < sizeof(segs)/sizeof(segs[0]); i++) {
        err = vm_get_seg_desc(vcpu, segs[i].reg, &desc);
        if (err != 0) {
            printf("%s: ERROR (%d)\n", segs[i].name, err);
        } else {
            printf("%s: base=0x%016" PRIx64 " limit=0x%08x access=0x%08x\n",
                segs[i].name, desc.base, desc.limit, desc.access);
        }
    }

    printf("======================\n\n");
}

/* -------------------------------------------------------------------------- */

/* Convert QEMU descriptor bits 8..23 into VMM access rights.
 * The two descriptor tables have no selector. */
static int sync_segments(struct vcpu *vcpu, CPUX86State *env, bool put)
{
    struct {
        int reg;
        SegmentCache *cache;
    } slots[] = {
        { VM_REG_GUEST_CS, &env->segs[R_CS] },
        { VM_REG_GUEST_DS, &env->segs[R_DS] },
        { VM_REG_GUEST_ES, &env->segs[R_ES] },
        { VM_REG_GUEST_SS, &env->segs[R_SS] },
        { VM_REG_GUEST_FS, &env->segs[R_FS] },
        { VM_REG_GUEST_GS, &env->segs[R_GS] },
        { VM_REG_GUEST_TR, &env->tr }, { VM_REG_GUEST_LDTR, &env->ldt },
        { VM_REG_GUEST_IDTR, &env->idt }, { VM_REG_GUEST_GDTR, &env->gdt },
    };

    for (size_t i = 0; i < G_N_ELEMENTS(slots); i++) {
        SegmentCache *seg = slots[i].cache;
        int reg = slots[i].reg;
        bool table = reg == VM_REG_GUEST_IDTR || reg == VM_REG_GUEST_GDTR;
        uint64_t selector, base;
        uint32_t access;

        if (put) {
            access = table ? 0 : (seg->flags >> 8) & 0xf0ff;
            if (!table && !(access & 0x80)) {
                access |= 1U << 16;
            }
            if ((!table && vm_set_register(vcpu, reg, seg->selector)) ||
                vm_set_desc(vcpu, reg, seg->base, seg->limit, access)) {
                return -1;
            }
        } else {
            if (vm_get_desc(vcpu, reg, &base, &seg->limit, &access)) {
                return -1;
            }
            seg->base = base;
            if (!table) {
                if (vm_get_register(vcpu, reg, &selector)) {
                    return -1;
                }
                seg->selector = selector;
                seg->flags = (access & 0xf0ff) << 8;
            }
        }
    }
    return 0;
}

static int vmm_set_registers(CPUState *cpu) {
    CPUX86State *env = cpu_env(cpu);
    AccelCPUState *qcpu = cpu->accel;
    struct vcpu* vcpu = qcpu->vcpu;

    /* GPRs */
    int ret;

    // General-Purpose Registers
    ret = vm_set_register(vcpu, VM_REG_GUEST_RAX, env->regs[R_EAX]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_RBX, env->regs[R_EBX]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_RCX, env->regs[R_ECX]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_RDX, env->regs[R_EDX]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_RSI, env->regs[R_ESI]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_RDI, env->regs[R_EDI]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_RBP, env->regs[R_EBP]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_RSP, env->regs[R_ESP]);
    if (ret != 0) return ret;
#ifdef TARGET_X86_64
    ret = vm_set_register(vcpu, VM_REG_GUEST_R8, env->regs[R_R8]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_R9, env->regs[R_R9]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_R10, env->regs[R_R10]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_R11, env->regs[R_R11]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_R12, env->regs[R_R12]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_R13, env->regs[R_R13]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_R14, env->regs[R_R14]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_R15, env->regs[R_R15]);
    if (ret != 0) return ret;
#endif

    // RIP and RFLAGS
    ret = vm_set_register(vcpu, VM_REG_GUEST_RIP, env->eip);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_RFLAGS, env->eflags);
    if (ret != 0) return ret;

    if (sync_segments(vcpu, env, true)) {
        return -1;
    }

    // Control Registers
    ret = vm_set_register(vcpu, VM_REG_GUEST_CR0, env->cr[0]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_CR2, env->cr[2]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_CR3, env->cr[3]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_CR4, env->cr[4]);
    if (ret != 0) return ret;
    // Debug Registers
    ret = vm_set_register(vcpu, VM_REG_GUEST_DR0, env->dr[0]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_DR1, env->dr[1]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_DR2, env->dr[2]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_DR3, env->dr[3]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_DR6, env->dr[6]);
    if (ret != 0) return ret;
    ret = vm_set_register(vcpu, VM_REG_GUEST_DR7, env->dr[7]);
    if (ret != 0) return ret;

    // MSRs
    ret = vm_set_register(vcpu, VM_REG_GUEST_EFER, env->efer);
    if (ret != 0) return ret;
/* FS/GS bases are part of sync_segments(). */

    return 0; // Success
}

static int vmm_get_registers(CPUState *cpu) {
    CPUX86State *env = cpu_env(cpu);
    AccelCPUState *qcpu = cpu->accel;
    struct vcpu *vcpu = qcpu->vcpu;
    uint64_t val = 0;
    int ret;

    // General-Purpose Registers
    ret = vm_get_register(vcpu, VM_REG_GUEST_RAX, &val);
    if (ret != 0) return ret;
    env->regs[R_EAX] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_RBX, &val);
    if (ret != 0) return ret;
    env->regs[R_EBX] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_RCX, &val);
    if (ret != 0) return ret;
    env->regs[R_ECX] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_RDX, &val);
    if (ret != 0) return ret;
    env->regs[R_EDX] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_RSI, &val);
    if (ret != 0) return ret;
    env->regs[R_ESI] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_RDI, &val);
    if (ret != 0) return ret;
    env->regs[R_EDI] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_RBP, &val);
    if (ret != 0) return ret;
    env->regs[R_EBP] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_RSP, &val);
    if (ret != 0) return ret;
    env->regs[R_ESP] = val;

#ifdef TARGET_X86_64
    ret = vm_get_register(vcpu, VM_REG_GUEST_R8, &val);
    if (ret != 0) return ret;
    env->regs[R_R8] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_R9, &val);
    if (ret != 0) return ret;
    env->regs[R_R9] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_R10, &val);
    if (ret != 0) return ret;
    env->regs[R_R10] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_R11, &val);
    if (ret != 0) return ret;
    env->regs[R_R11] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_R12, &val);
    if (ret != 0) return ret;
    env->regs[R_R12] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_R13, &val);
    if (ret != 0) return ret;
    env->regs[R_R13] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_R14, &val);
    if (ret != 0) return ret;
    env->regs[R_R14] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_R15, &val);
    if (ret != 0) return ret;
    env->regs[R_R15] = val;
#endif

    // RIP and RFLAGS
    ret = vm_get_register(vcpu, VM_REG_GUEST_RIP, &val);
    if (ret != 0) return ret;
    env->eip = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_RFLAGS, &val);
    if (ret != 0) return ret;
    env->eflags = val;

    if (sync_segments(vcpu, env, false)) {
        return -1;
    }

    // Control Registers
    ret = vm_get_register(vcpu, VM_REG_GUEST_CR0, &val);
    if (ret != 0) return ret;
    env->cr[0] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_CR2, &val);
    if (ret != 0) return ret;
    env->cr[2] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_CR3, &val);
    if (ret != 0) return ret;
    env->cr[3] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_CR4, &val);
    if (ret != 0) return ret;
    env->cr[4] = val;

    // Debug Registers
    ret = vm_get_register(vcpu, VM_REG_GUEST_DR0, &val);
    if (ret != 0) return ret;
    env->dr[0] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_DR1, &val);
    if (ret != 0) return ret;
    env->dr[1] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_DR2, &val);
    if (ret != 0) return ret;
    env->dr[2] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_DR3, &val);
    if (ret != 0) return ret;
    env->dr[3] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_DR6, &val);
    if (ret != 0) return ret;
    env->dr[6] = val;

    ret = vm_get_register(vcpu, VM_REG_GUEST_DR7, &val);
    if (ret != 0) return ret;
    env->dr[7] = val;

    // MSRs
    ret = vm_get_register(vcpu, VM_REG_GUEST_EFER, &val);
    if (ret != 0) return ret;
    env->efer = val;

/* FS/GS bases are part of sync_segments(). */

    return 0; // Success
}

/* -------------------------------------------------------------------------- */

/* Directly copy from Bhyve */
static int bhyve_intel_rdmsr(uint32_t num, uint64_t* val) {
    int error = 0;
    switch (num) {
    case MSR_BIOS_SIGN:
    case MSR_IA32_PLATFORM_ID:
    case MSR_PKG_ENERGY_STATUS:
    case MSR_PP0_ENERGY_STATUS:
    case MSR_PP1_ENERGY_STATUS:
    case MSR_DRAM_ENERGY_STATUS:
    case MSR_MISC_FEATURE_ENABLES:
        *val = 0;
        break;
    case MSR_RAPL_POWER_UNIT:
        /*
            * Use the default value documented in section
            * "RAPL Interfaces" in Intel SDM vol3.
            */
        *val = 0x000a1003;
        break;
    case MSR_IA32_FEATURE_CONTROL:
        /*
            * Windows guests check this MSR.
            * Set the lock bit to avoid writes
            * to this MSR.
            */
        *val = IA32_FEATURE_CONTROL_LOCK;
        break;
    default:
        error = -1;
        break;
    }
    return error;
}

static int bhyve_amd_rdmsr(uint32_t num, uint64_t* val) {
    int error = 0;
    switch (num) {
    case MSR_BIOS_SIGN:
        *val = 0;
        break;
    case MSR_HWCR:
        /*
            * Bios and Kernel Developer's Guides for AMD Families
            * 12H, 14H, 15H and 16H.
            */
        *val = 0x01000010;	/* Reset value */
        *val |= 1 << 9;		/* MONITOR/MWAIT disable */
        break;

    case MSR_NB_CFG1:
    case MSR_LS_CFG:
    case MSR_IC_CFG:
        /*
            * The reset value is processor family dependent so
            * just return 0.
            */
        *val = 0;
        break;

    case MSR_PERFEVSEL0:
    case MSR_PERFEVSEL1:
    case MSR_PERFEVSEL2:
    case MSR_PERFEVSEL3:
        /*
            * PerfEvtSel MSRs are not properly virtualized so just
            * return zero.
            */
        *val = 0;
        break;

    case MSR_K7_PERFCTR0:
    case MSR_K7_PERFCTR1:
    case MSR_K7_PERFCTR2:
    case MSR_K7_PERFCTR3:
        /*
            * PerfCtr MSRs are not properly virtualized so just
            * return zero.
            */
        *val = 0;
        break;

    case MSR_SMM_ADDR:
    case MSR_SMM_MASK:
        /*
            * Return the reset value defined in the AMD Bios and
            * Kernel Developer's Guide.
            */
        *val = 0;
        break;

    case MSR_P_STATE_LIMIT:
    case MSR_P_STATE_CONTROL:
    case MSR_P_STATE_STATUS:
    case MSR_P_STATE_CONFIG(0):	/* P0 configuration */
        *val = 0;
        break;

    /*
        * OpenBSD guests test bit 0 of this MSR to detect if the
        * workaround for erratum 721 is already applied.
        * https://support.amd.com/TechDocs/41322_10h_Rev_Gd.pdf
        */
    case 0xC0011029:
        *val = 1;
        break;

    default:
        error = -1;
        break;
    }
    return error;
}

/* rdmsr & wrmsr */
static int bhyve_rdmsr(struct vcpu* vcpu, struct vm_exit *vme) {
    struct bhyve_machine* mach = get_bhyve_mach();
    int error;
    uint32_t num = vme->u.msr.code;
    uint64_t val = 0;

    switch (mach->cpu_vendor) {
    case VENDOR_INTEL:
        error = bhyve_intel_rdmsr(num, &val);
        goto finish;
    case VENDOR_AMD:
        error = bhyve_amd_rdmsr(num, &val);
        goto finish;
    case VENDOR_UNKNOWN:
        return -1;
    }

finish:
    if (error) {
        vm_inject_gp(vcpu);
        return 0;
    }
    error = vm_set_register(vcpu, VM_REG_GUEST_RAX, (uint32_t)val);
    if (error) {
        return error;
    }
    error = vm_set_register(vcpu, VM_REG_GUEST_RDX, val >> 32);

    return error;
}

static int bhyve_intel_wrmsr(uint32_t num) {
    switch (num) {
    case 0xd04:		/* Sandy Bridge uncore PMCs */
    case 0xc24:
        return (0);
    case MSR_BIOS_UPDT_TRIG:
        return (0);
    case MSR_BIOS_SIGN:
        return (0);
    default:
        break;
    }
    return 0;
}

static int bhyve_amd_wrmsr(uint32_t num) {
    switch (num) {
    case MSR_HWCR:
        /*
            * Ignore writes to hardware configuration MSR.
            */
        return (0);

    case MSR_NB_CFG1:
    case MSR_LS_CFG:
    case MSR_IC_CFG:
        return (0);	/* Ignore writes */

    case MSR_PERFEVSEL0:
    case MSR_PERFEVSEL1:
    case MSR_PERFEVSEL2:
    case MSR_PERFEVSEL3:
        /* Ignore writes to the PerfEvtSel MSRs */
        return (0);

    case MSR_K7_PERFCTR0:
    case MSR_K7_PERFCTR1:
    case MSR_K7_PERFCTR2:
    case MSR_K7_PERFCTR3:
        /* Ignore writes to the PerfCtr MSRs */
        return (0);

    case MSR_P_STATE_CONTROL:
        /* Ignore write to change the P-state */
        return (0);

    default:
        break;
    }
    return 0;
}

static int bhyve_wrmsr(struct vm_exit *vme) {
    struct bhyve_machine* mach = get_bhyve_mach();
    int error;
    uint32_t num = vme->u.msr.code;
    switch (mach->cpu_vendor) {
    case VENDOR_INTEL:
        error = bhyve_intel_wrmsr(num);
        return error;
    case VENDOR_AMD:
        error = bhyve_amd_wrmsr(num);
        return error;
    case VENDOR_UNKNOWN:
        return -1;
    }
    return -1;
}

/* -------------------------------------------------------------------------- */

/* Let the kernel LAPIC own TPR and interrupt delivery. */
static void bhyve_vcpu_pre_run(CPUState *cpu)
{
    bql_lock();
    if (cpu->interrupt_request & CPU_INTERRUPT_NMI) {
        cpu->interrupt_request &= ~CPU_INTERRUPT_NMI;
        vm_inject_nmi(cpu->accel->vcpu);
    }
    bql_unlock();
}

/* The stock VMM supplies a destination mask with each INIT or SIPI.
 * APs start suspended. Only the first SIPI following INIT starts an AP. */
static bool waiting_for_sipi[8];

static int handle_ipi(const struct vm_exit *event, cpuset_t *targets)
{
    int id, error = 0;

    bql_lock();
    CPU_FOREACH_ISSET(id, targets) {
        CPUState *target = qemu_get_cpu(id);
        struct vcpu *ap;
        uint64_t base;
        uint32_t limit, access;

        if (!target || !target->accel || id <= 0 ||
            id >= G_N_ELEMENTS(waiting_for_sipi)) {
            error = EINVAL;
            break;
        }
        ap = target->accel->vcpu;
        if (event->u.ipi.mode == APIC_DELMODE_INIT) {
            if (!waiting_for_sipi[id] && vm_suspend_cpu(ap)) {
                error = errno;
                break;
            }
            info_report("VMM AP %d INIT, waiting for SIPI", id);
            waiting_for_sipi[id] = true;
        } else if (event->u.ipi.mode == APIC_DELMODE_STARTUP) {
            uint64_t address = (uint64_t)event->u.ipi.vector << 12;

            if (!waiting_for_sipi[id]) {
                continue;
            }
            if (vcpu_reset(ap) ||
                vm_get_desc(ap, VM_REG_GUEST_CS, &base, &limit, &access) ||
                vm_set_desc(ap, VM_REG_GUEST_CS, address, limit, access) ||
                vm_set_register(ap, VM_REG_GUEST_CS, address >> 4) ||
                vm_set_register(ap, VM_REG_GUEST_RIP, 0) ||
                vm_resume_cpu(ap)) {
                error = errno;
                break;
            }
            waiting_for_sipi[id] = false;
            info_report("VMM AP %d started at 0x%jx", id, (uintmax_t)address);
        } else {
            error = EINVAL;
            break;
        }
    }
    bql_unlock();
    return error;
}

static int bhyve_vcpu_run(CPUState *cpu) {
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;
    AccelCPUState* qcpu = cpu->accel;

	struct vm_exit vme;
	struct vm_run vmrun = { 0 };
	int error, rc = 0;
	enum vm_exitcode exitcode;
    enum vm_suspend_how how;
	cpuset_t dmask;

	vmrun.vm_exit = &vme;
	vmrun.cpuset = &dmask;
	vmrun.cpusetsize = sizeof(dmask);

    if (cpu->interrupt_request & CPU_INTERRUPT_INIT) {
        bhyve_cpu_synchronize_state(cpu);
        do_cpu_init(x86_cpu);
    }
    if (cpu->interrupt_request & CPU_INTERRUPT_POLL) {
        cpu->interrupt_request &= ~CPU_INTERRUPT_POLL;
        apic_poll_irq(x86_cpu->apic_state);
    }
    if (((cpu->interrupt_request & CPU_INTERRUPT_HARD) &&
         (env->eflags & IF_MASK)) ||
        (cpu->interrupt_request & CPU_INTERRUPT_NMI)) {
        cpu->halted = false;
    }
    if (cpu->interrupt_request & CPU_INTERRUPT_SIPI) {
        bhyve_cpu_synchronize_state(cpu);
        do_cpu_sipi(x86_cpu);
    }

    if (cpu->interrupt_request & CPU_INTERRUPT_TPR) {
        cpu->interrupt_request &= ~CPU_INTERRUPT_TPR;
        bhyve_cpu_synchronize_state(cpu);
        apic_handle_tpr_access_report(x86_cpu->apic_state, env->eip,
                                      env->tpr_access_type);
    }

    bql_unlock();
    cpu_exec_start(cpu);

	while (rc == 0 && !qatomic_read(&cpu->exit_request)) {
        /* VM_RUN returns EINVAL after the kernel suspension barrier.
         * Let the QEMU main loop reset or stop this CPU first. */
        if (qatomic_read(&suspend_reported)) {
            break;
        }
        if (qcpu->dirty) {
            if (vmm_set_registers(cpu)) {
                error_report("Cannot write VMM registers: %s", strerror(errno));
                exit(EXIT_FAILURE);
            }
            qcpu->dirty = false;
        }

        bhyve_vcpu_pre_run(cpu);

        smp_rmb();
		int64_t start_us = profile_exits ? g_get_monotonic_time() : 0;
        error = vm_run(qcpu->vcpu, &vmrun);
        if (unlikely(profile_exits && (unsigned)cpu->cpu_index < ARRAY_SIZE(run_stats))) {
            int saved = errno;
            uint64_t elapsed = g_get_monotonic_time() - start_us;
            typeof(run_stats[0]) *r = &run_stats[cpu->cpu_index];
            qatomic_inc(&r->calls);
            qatomic_add(&r->us, elapsed);
            if (elapsed > qatomic_read(&r->longest)) {
                qatomic_set(&r->longest, elapsed);
            }
            if (error) {
                qatomic_inc(&r->errors);
            }
            errno = saved;
        }

        if (error) {
            if (errno == EINTR) {
                break;
            }
            error_report("VM_RUN failed: %s", strerror(errno));
            exit(EXIT_FAILURE);
        }
        exitcode = vme.exitcode;
        if (unlikely(qa_enabled)) {
            qa_account(cpu->cpu_index, &vme);
        }
        if (unlikely(trace_exits || profile_exits)) {
            profile_return(cpu->cpu_index, &vme);
        }
        switch (exitcode) {
        case VM_EXITCODE_HLT:
            printf("System Halted\n");
            bql_lock();
            cpu->exception_index = EXCP_HLT;
            cpu->halted = true;
            rc = 1;
            bql_unlock();
            break;
        case VM_EXITCODE_DEBUG:
            usleep(1000);
            /* Suspended APs still participate in VMM rendezvous. */
            break;
        case VM_EXITCODE_INOUT:
        case VM_EXITCODE_INOUT_STR:
            /* PC reset ports must first rendezvous all active vCPUs.
             * A plain QEMU reset would leave VMM's LAPICs running. */
            if (internal_reset && exitcode == VM_EXITCODE_INOUT &&
                !vme.u.inout.in && vme.u.inout.bytes == 1 &&
                ((vme.u.inout.port == 0xcf9 && (vme.u.inout.eax & 4)) ||
                 (vme.u.inout.port == 0x64 && (vme.u.inout.eax & 255) == 0xfe))) {
                rc = vm_suspend(bhyve_mach.vm, VM_SUSPEND_RESET);
            } else {
                rc = stock_io(qcpu->vcpu, &vme);
            }
            break;
        case VM_EXITCODE_INST_EMUL:
            rc = stock_mmio(qcpu->vcpu, &vme);
            if (rc) {
                error_report("MMIO GPA=%#jx decoded=%d error=%d",
                             (uintmax_t)vme.u.inst_emul.gpa,
                             vme.u.inst_emul.vie.decoded, rc);
            }
            break;
        case VM_EXITCODE_RDMSR:
            rc = bhyve_rdmsr(qcpu->vcpu, &vme);

            break;
        case VM_EXITCODE_WRMSR:
            rc = bhyve_wrmsr(&vme);
            if (rc) {
                vm_inject_gp(qcpu->vcpu);
                rc = 0;
            }
            break;
        case VM_EXITCODE_REQIDLE:
        case VM_EXITCODE_RENDEZVOUS:
        case VM_EXITCODE_BOGUS:
            break;
        case VM_EXITCODE_SUSPENDED:
            how = vme.u.suspended.how;

            /* All vCPUs can leave VM_RUN on the same suspend event. */
            if (qatomic_cmpxchg(&suspend_reported, 0, 1) == 0) {
                switch (how) {
                case VM_SUSPEND_RESET:
                    if (internal_reset) {
                        qatomic_set(&reset_pending, 1);
                        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
                    } else {
                        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_RESET);
                    }
                    break;
                case VM_SUSPEND_POWEROFF:
                case VM_SUSPEND_HALT:
                    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
                    break;
                default:
                    error_report("VMM suspended, reason %d", how);
                    qemu_system_shutdown_request_with_code(
                        SHUTDOWN_CAUSE_GUEST_PANIC, EXIT_FAILURE);
                    break;
                }
            }
            rc = 1;
            break;
        case VM_EXITCODE_VMX:
            /* VMX instruction errors and VM exits use different fields. */
            if (vme.u.vmx.status) {
                error_report("VMX status=%d type=%d error=%d", vme.u.vmx.status,
                             vme.u.vmx.inst_type, vme.u.vmx.inst_error);
            } else {
                error_report("VMX reason=%#x qualification=%#jx",
                             vme.u.vmx.exit_reason,
                             (uintmax_t)vme.u.vmx.exit_qualification);
            }
            dump_registers(qcpu->vcpu);
            rc = -1;
            break;
        case VM_EXITCODE_SVM:
            rc = -1;
            break;
        case VM_EXITCODE_PAUSE:
            continue;
        case VM_EXITCODE_IPI:
            rc = handle_ipi(&vme, &dmask);
            break;
        default:
            error_report("Unexpected VM exit %d", exitcode);
            exit(EXIT_FAILURE);
        }
        if (rc && exitcode != VM_EXITCODE_HLT &&
            exitcode != VM_EXITCODE_SUSPENDED) {
            error_report("VMM exit %d failed at RIP 0x%jx", exitcode,
                         (uintmax_t)vme.rip);
            exit(EXIT_FAILURE);
        }
    }

    cpu_exec_end(cpu);
    bql_lock();

    qatomic_set(&cpu->exit_request, false);

    return rc;
}
/* End vCPU functions */

static void
bhyve_ipi_signal(int sigcpu)
{
    /* Break VM_RUN without performing an ioctl from a signal handler. */
}

static void
bhyve_init_cpu_signals(void)
{
    struct sigaction sigact;
    sigset_t set;

    /* Install the IPI handler. */
    memset(&sigact, 0, sizeof(sigact));
    sigact.sa_handler = bhyve_ipi_signal;
    sigaction(SIG_IPI, &sigact, NULL);

    /* Allow IPIs on the current thread. */
    sigprocmask(SIG_BLOCK, NULL, &set);
    sigdelset(&set, SIG_IPI);
    pthread_sigmask(SIG_SETMASK, &set, NULL);
}

/* vCPU initialization functions */
int bhyve_init_vcpu(CPUState *cpu)
{
    struct bhyve_machine* mach = get_bhyve_mach();

    AccelCPUState *qcpu;


    qcpu = g_new0(AccelCPUState, 1);
    bhyve_init_cpu_signals();

    // Create vCPU
    qcpu->vcpu = vm_vcpu_open(mach->vm, cpu->cpu_index); // cpu_index 0 is BSP

    if (!qcpu->vcpu || vm_set_x2apic_state(qcpu->vcpu, X2APIC_DISABLED) ||
        bhyve_prepare_vcpu(qcpu->vcpu, cpu->cpu_index) ||
        vcpu_reset(qcpu->vcpu) || vm_activate_cpu(qcpu->vcpu)) {
        error_report("Cannot initialize vCPU: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }
    if (current_machine->smp.cpus > 1 &&
        (vm_set_capability(qcpu->vcpu, VM_CAP_IPI_EXIT, 1) ||
         (cpu->cpu_index && vm_suspend_cpu(qcpu->vcpu)))) {
        error_report("VMM AP initialization: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }
    waiting_for_sipi[cpu->cpu_index] = cpu->cpu_index != 0;
    /* Leave HLT in the kernel so virtual interrupts can wake the guest. */
    // Sync registers on exec
    qcpu->dirty = true;
    cpu->accel = qcpu;


    return 0; // Return success
}

void bhyve_destroy_vcpu(CPUState *cpu) {

    AccelCPUState *qcpu = cpu->accel;

    vm_vcpu_close(qcpu->vcpu);
    g_free(qcpu);
    cpu->accel = NULL;
}

int bhyve_vcpu_exec(CPUState *cpu)
{
    bhyve_vcpu_run(cpu);
    return EXCP_INTERRUPT;
}

static void
do_bhyve_cpu_synchronize_state(CPUState *cpu, run_on_cpu_data arg)
{
    if (vmm_get_registers(cpu)) {
        error_report("Cannot read VMM registers: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }
    cpu->accel->dirty = true;
}

static void
do_bhyve_cpu_synchronize_post_reset(CPUState *cpu, run_on_cpu_data arg)
{
    if (vmm_set_registers(cpu)) {
        error_report("Cannot write VMM registers: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }
    cpu->accel->dirty = false;
}

static void
do_bhyve_cpu_synchronize_pre_loadvm(CPUState *cpu, run_on_cpu_data arg)
{
    cpu->accel->dirty = true;
}

/* State Synchronization */
void bhyve_cpu_synchronize_state(CPUState *cpu)
{
    if (!cpu->accel->dirty) {
        run_on_cpu(cpu, do_bhyve_cpu_synchronize_state, RUN_ON_CPU_NULL);
    }
}

void bhyve_cpu_synchronize_post_reset(CPUState *cpu)
{
    run_on_cpu(cpu, do_bhyve_cpu_synchronize_post_reset, RUN_ON_CPU_NULL);
}

void bhyve_cpu_synchronize_post_init(CPUState *cpu)
{
    run_on_cpu(cpu, do_bhyve_cpu_synchronize_post_reset, RUN_ON_CPU_NULL);
}

void bhyve_cpu_synchronize_pre_loadvm(CPUState *cpu)
{
    run_on_cpu(cpu, do_bhyve_cpu_synchronize_pre_loadvm, RUN_ON_CPU_NULL);
}
/* End State Syncrhonization */

/* Memory Support */
struct bhyve_seg_and_off {
    struct bhyve_host_seg seg;
    size_t offset;
};

static struct bhyve_seg_and_off calc_segoff_from_vmap(GArray *host_vmap, void* host_va) {
    struct bhyve_seg_and_off ret = { 0 };
    struct bhyve_host_seg seg;
    for (size_t i = 0; i < host_vmap->len; i++) {
        seg = g_array_index(host_vmap, struct bhyve_host_seg, i);
        if (IN_MEMRANGE((char *)seg.seg_start, seg.size, (char *)host_va)) {
            ret.offset = (char*)host_va - (char*)seg.seg_start;
            ret.seg = seg;
            return ret;
        }
    }

    ret.offset = SIZE_MAX;
    return ret;
}

static void bhyve_update_mapping(hwaddr start_pa, ram_addr_t size,
                                 void *host_va, int add, int rom,
                                 const char *name)
{
    struct bhyve_machine *mach = get_bhyve_mach();
    struct bhyve_seg_and_off segoff;
    int prot, ret;
    segoff = calc_segoff_from_vmap(mach->host_vmap, host_va);

    if (segoff.offset == SIZE_MAX || size > segoff.seg.size - segoff.offset) {
        error_report("Invalid VMM mapping for %s", name);
        exit(EXIT_FAILURE);
    }
    if (add) {
        prot = PROT_READ | PROT_EXEC;
        if (!rom) {
            prot |= PROT_WRITE;
        }
        ret = vm_mmap_memseg(mach->vm, start_pa, segoff.seg.segid, segoff.offset, size, prot);
    } else {
        ret = vm_munmap_memseg(mach->vm, start_pa, size);
    }
    if (ret) {
        error_report("VMM map %s at 0x%jx: %s", name, (uintmax_t)start_pa,
                     strerror(errno));
        exit(EXIT_FAILURE);
    }
}

static void bhyve_process_section(MemoryRegionSection *section, int add)
{
    MemoryRegion *mr = section->mr;
    hwaddr start_pa = section->offset_within_address_space;
    ram_addr_t size = int128_get64(section->size);
    unsigned int delta;
    uint64_t host_va;

    /* Map the executable pflash bank read-only. The variables bank
     * must use QEMU CFI callbacks, including during flash programming. */
    bool firmware = mr->rom_device &&
                    !strcmp(mr->name, "system.flash0");
    if (!memory_region_is_ram(mr) && !firmware) {
        return;
    }

    /* OVMF probes the CFI command register at bank offset 0x10.
     * Keep the header page on the emulated bus. A write to a mapped
     * read-only VMM page would otherwise fail inside VM_RUN. Use the
     * same range on add and delete, even if ROMD has just changed. */
    if (firmware && section->offset_within_region < qemu_real_host_page_size()) {
        size_t skip = qemu_real_host_page_size() - section->offset_within_region;
        if (size <= skip) {
            return;
        }
        start_pa += skip;
        size -= skip;
    }

    // Ensure MemoryRegion is aligned on page boundary and size is multiple of page size
    delta = qemu_real_host_page_size() - (start_pa & ~qemu_real_host_page_mask());
    delta &= ~qemu_real_host_page_mask();
    if (delta > size) {
        return;
    }
    start_pa += delta;
    size -= delta;
    size &= qemu_real_host_page_mask();
    if (!size || (start_pa & ~qemu_real_host_page_mask())) {
        return;
    }

    host_va = (uintptr_t)memory_region_get_ram_ptr(mr) +
        section->offset_within_region +
        (start_pa - section->offset_within_address_space);

    bhyve_update_mapping(start_pa, size, (void*)(uintptr_t)host_va, add,
        firmware || memory_region_is_rom(mr), mr->name);
    return;
}

static void bhyve_region_add(MemoryListener *listener,
                             MemoryRegionSection *section)
{
    memory_region_ref(section->mr);
    gpu_section(section, true);
    bhyve_process_section(section, 1);
}

static void bhyve_region_del(MemoryListener *listener,
                             MemoryRegionSection *section)
{
    gpu_section(section, false);
    bhyve_process_section(section, 0);
    memory_region_unref(section->mr);
}

static void bhyve_transaction_begin(MemoryListener *listener)
{
}

static void bhyve_transaction_commit(MemoryListener *listener)
{
}

static void bhyve_log_sync(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    MemoryRegion *mr = section->mr;

    if (!memory_region_is_ram(mr)) {
        return;
    }

    memory_region_set_dirty(mr, 0, int128_get64(section->size));
}

static MemoryListener bhyve_memory_listener = {
    .name = "bhyve",
    .begin = bhyve_transaction_begin,
    .commit = bhyve_transaction_commit,
    .region_add = bhyve_region_add,
    .region_del = bhyve_region_del,
    .log_sync = bhyve_log_sync,
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
};

static void bhyve_memory_init(void)
{
    memory_listener_register(&bhyve_memory_listener, &address_space_memory);
}

/* Allocate memory */
/* libvmmapi provides a sparse GPA view used by vm_copy_setup().
 * QEMU needs one linear RAMBlock. Map the same pages in a second,
 * contiguous VA range before the listener takes over GPA mappings. */
static void *allocate_pc_ram(struct vmctx *vm, size_t size, int *segid)
{
    vm_paddr_t gpa = 0, highbase;
    vm_ooffset_t off;
    size_t len, low, high;
    int prot, flags, highid, fd;
    char *linear;

    if (getenv("QEMU_VMM_GPU")) {
        vm_set_memflags(vm, vm_get_memflags(vm) | VM_MEM_F_WIRED);
    }
    if (!size || vm_setup_memory(vm, size, VM_MMAP_ALL)) {
        return NULL;
    }
    low = vm_get_lowmem_size(vm);
    high = vm_get_highmem_size(vm);
#if VMMAPI_VERSION >= 0300
    highbase = vm_get_highmem_base(vm);
#else
    /* FreeBSD 14 amd64 maps high RAM at 4 GiB. Verify below. */
    highbase = UINT64_C(1) << 32;
#endif
    if (!low || low > size || high != size - low ||
        vm_mmap_getnext(vm, &gpa, segid, &off, &len, &prot, &flags) ||
        gpa || off || len != low) {
        return NULL;
    }
    if (!high) {
        if (vm_munmap_memseg(vm, 0, low)) {
            return NULL;
        }
        return vm_map_gpa(vm, 0, low);
    }
    gpa = highbase;
    if (vm_mmap_getnext(vm, &gpa, &highid, &off, &len, &prot, &flags) ||
        gpa != highbase || highid != *segid || off != low || len != high) {
        error_report("VMM high RAM is not the expected single domain");
        return NULL;
    }
    fd = vm_get_device_fd(vm);
    linear = mmap(NULL, size, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (linear == MAP_FAILED) {
        return NULL;
    }
    flags = MAP_SHARED | MAP_FIXED | MAP_NOCORE;
    prot = PROT_READ | PROT_WRITE;
    if (mmap(linear, low, prot, flags, fd, 0) == MAP_FAILED ||
        mmap(linear + low, high, prot, flags, fd, highbase) == MAP_FAILED ||
        vm_munmap_memseg(vm, highbase, high) ||
        vm_munmap_memseg(vm, 0, low)) {
        error_report("VMM RAM alias: %s", strerror(errno));
        munmap(linear, size);
        return NULL;
    }
    info_report("VMM RAM low=%zu high=%zu base=%#jx", low, high,
                (uintmax_t)highbase);
    return linear;
}

void *bhyve_ram_alloc(size_t mr_size, uint64_t *alignment, int flags, const char* name) {
    struct bhyve_machine *mach = get_bhyve_mach();
    struct bhyve_host_seg ram_memseg;
    /* One VM per process, as for segid_num. Never recycle live pages. */
    static uint8_t *next_page;
    static size_t remaining;
    const size_t page = qemu_real_host_page_size();
    const bool device = strcmp(name, "pc.ram") != 0;

    *alignment = page;
    if (device && (!mr_size || mr_size % page)) {
        error_report("Invalid VMM device size for %s: %zu", name, mr_size);
        exit(4);
    }
    if (device && mr_size <= remaining) {
        uint8_t *base = next_page;
        next_page += mr_size;
        remaining -= mr_size;
        return base;
    }

    ram_memseg.mmap_flags = MAP_SHARED;
    ram_memseg.segid = segid_num;
    ram_memseg.size = mr_size;
    ram_memseg.name = g_strdup_printf("qmem%d", segid_num);
    if (!device) {
        ram_memseg.seg_start = allocate_pc_ram(mach->vm, mr_size,
                                               &ram_memseg.segid);
    } else {
        /* VMM segment IDs are scarce. Share backing for VRAM and ROMs. */
        ram_memseg.size = MAX(mr_size, (size_t)32 * 1024 * 1024);
        ram_memseg.seg_start = vm_create_devmem(mach->vm, segid_num++,
                                                ram_memseg.name, ram_memseg.size);
    }
    if (!ram_memseg.seg_start || ram_memseg.seg_start == (void*)SIZE_MAX) {
        int saved_errno = errno;
        error_report("VMM allocation failed for %s (segment %d, %zu bytes): %s",
                     name, ram_memseg.segid, ram_memseg.size, strerror(saved_errno));
        exit(4);
    }
    if (device) {
        next_page = (uint8_t *)ram_memseg.seg_start + mr_size;
        remaining = ram_memseg.size - mr_size;
    }
    /* Register the full segment once so calc_segoff_from_vmap keeps offsets. */
    g_array_append_val(mach->host_vmap, ram_memseg);
    return ram_memseg.seg_start;

}
/* End Memory Support */

/* Kernel IRQchip Processing */
static void bhyve_set_kernel_irqchip(Object *obj, Visitor *v,
                                   const char *name, void *opaque,
                                   Error **errp)
{
    struct bhyve_machine *mach = &bhyve_mach;
    OnOffSplit mode;

    if (!visit_type_OnOffSplit(v, name, &mode, errp)) {
        return;
    }

    switch (mode) {
    case ON_OFF_SPLIT_ON:
        /* In kernel LAPIC */
        mach->kernel_irqchip_required = true;
        break;

    case ON_OFF_SPLIT_OFF:
        /* QEMU userspace emulated LAPIC */
        mach->kernel_irqchip_required = false;
        break;

    case ON_OFF_SPLIT_SPLIT:
        error_setg(errp, "Bhyve: split irqchip currently not supported");
        error_append_hint(errp,
            "Try without kernel-irqchip or with kernel-irqchip=on|off");
        break;

    default:
        /*
         * The value was checked in visit_type_OnOffSplit() above. If
         * we get here, then something is wrong in QEMU.
         */
        abort();
    }
}

bool bhyve_apic_in_platform(void) {
    return bhyve_mach.kernel_irqchip_required;
}
/* End Kernel IRQchip Processing */

/* Never destroy or reinitialize a pre-existing bhyve guest. */
static void cleanup_vm(void)
{
    if (profile_exits) {
        for (unsigned i = 0; i < ARRAY_SIZE(run_stats); i++) {
            typeof(run_stats[0]) *r = &run_stats[i];
            if (qatomic_read(&r->calls)) {
                fprintf(stderr, "VM_RUN cpu=%u calls=%ju us=%ju max_us=%ju errors=%ju\n",
                        i, (uintmax_t)qatomic_read(&r->calls), (uintmax_t)qatomic_read(&r->us),
                        (uintmax_t)qatomic_read(&r->longest), (uintmax_t)qatomic_read(&r->errors));
            }
        }
    }
    if (bhyve_mach.vm) {
        gpu_release();
        vm_destroy(bhyve_mach.vm);
        bhyve_mach.vm = NULL;
    }
}

/* Program the layout before activation, including after VM_REINIT.
 * QEMU's -cpu option does not intercept the kernel CPUID handler. */
static bool configure_topology(struct vmctx *vm, unsigned n)
{
    uint16_t sockets, cores, threads, limit;

    if (vm_set_topology(vm, 1, n, 1, 0) ||
        vm_get_topology(vm, &sockets, &cores, &threads, &limit)) {
        error_report("VMM topology for %u vCPUs: %s", n, strerror(errno));
        return false;
    }
    info_report("VMM topology sockets=%u cores=%u threads=%u max=%u",
                sockets, cores, threads, limit);
    return sockets == 1 && cores == n && threads == 1;
}

/* Executed by the main loop with vCPUs paused. Unregistering the
 * listener detaches GPA ranges only. The backing objects stay mapped
 * in QEMU and are reused when the listener is registered again. */
static void reset_vmm(void *opaque)
{
    CPUState *cpu;
    struct vmctx *vm = bhyve_mach.vm;
    time_t now;

    if (!qatomic_xchg(&reset_pending, 0)) {
        return;
    }
    memory_listener_unregister(&bhyve_memory_listener);
    now = time(NULL);
    if (vm_reinit(vm) || now == (time_t)-1 || vm_rtc_settime(vm, now)) {
        error_report("VMM reinitialization: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }
    if (!configure_topology(vm, current_machine->smp.cpus)) {
        exit(EXIT_FAILURE);
    }
    bhyve_memory_init();
    CPU_FOREACH(cpu) {
        struct vcpu *vc = cpu->accel->vcpu;
        if (vm_set_x2apic_state(vc, X2APIC_DISABLED) ||
            bhyve_prepare_vcpu(vc, cpu->cpu_index) ||
            vcpu_reset(vc) ||
            vm_activate_cpu(vc) ||
            (current_machine->smp.cpus > 1 &&
             (vm_set_capability(vc, VM_CAP_IPI_EXIT, 1) ||
              (cpu->cpu_index && vm_suspend_cpu(vc))))) {
            error_report("VMM reset CPU %d: %s", cpu->cpu_index, strerror(errno));
            exit(EXIT_FAILURE);
        }
        waiting_for_sipi[cpu->cpu_index] = cpu->cpu_index != 0;
    }
    qatomic_set(&suspend_reported, 0);
    info_report("VMM internal reset completed pid=%ld", (long)getpid());
}

static int bhyve_accel_init(AccelState *as, MachineState *ms)
{
    char name[32];

    if (ms->smp.max_cpus > 8 || ms->smp.cpus != ms->smp.max_cpus ||
        ms->smp.threads != 1 || ms->smp.sockets != 1 || !bhyve_mach.kernel_irqchip_required) {
        error_report("QEMU-VMM requires one socket, 1-8 cores, one thread per core and kernel-irqchip=on");
        return -EINVAL;
    }
    if (qa_enabled) {
        int rc = qa_prepare(ms->smp.cpus);
        if (rc) {
            return rc;
        }
    }
    snprintf(name, sizeof(name), "qemu-vmm-%ld", (long)getpid());
    if (vm_create(name) || !(bhyve_mach.vm = vm_open(name))) {
        error_report("VMM create/open %s: %s", name, strerror(errno));
        return -EIO;
    }
    atexit(cleanup_vm);
    /* Match the GPA hole used by libvmmapi, including string I/O. */
    if (!object_dynamic_cast(OBJECT(ms), TYPE_PC_MACHINE)) {
        error_report("bhyve requires a PC machine");
        return -EINVAL;
    }
    PCMachineState *pc = PC_MACHINE(ms);
    uint64_t limit = vm_get_lowmem_limit(bhyve_mach.vm);
    if (pc->max_ram_below_4g && pc->max_ram_below_4g != limit) {
        error_report("max-ram-below-4g must match the VMM limit");
        return -EINVAL;
    }
    pc->max_ram_below_4g = limit;
    trace_exits = g_getenv("QEMU_BHYVE_TRACE") != NULL;
    profile_exits = !g_strcmp0(g_getenv("QEMU_BHYVE_PROFILE"), "1");
    internal_reset = !g_strcmp0(g_getenv("QEMU_BHYVE_RESET"), "1");
    if (internal_reset) {
        qemu_register_reset(reset_vmm, NULL);
    }
    qemu_register_shutdown_notifier(&shutdown_report);
    /* The kernel emulates CMOS ports 0x70/0x71. Seed its RTC in UTC. */
    time_t now = time(NULL);
    if (now == (time_t)-1 || vm_rtc_settime(bhyve_mach.vm, now)) {
        error_report("VMM RTC initialization failed: %s", strerror(errno));
        return -EIO;
    }
    if (ms->smp.cores != ms->smp.cpus ||
        !configure_topology(bhyve_mach.vm, ms->smp.cpus)) {
        error_report("Expected one socket and one thread per core");
        return -EINVAL;
    }
    info_report("FreeBSD VMM guest %s", name);
    /* Setup Memory */
    bhyve_memory_init();
    return 0;
}

static void
bhyve_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelClass *ac = ACCEL_CLASS(oc);
    ac->name = "Bhyve";
    ac->init_machine = bhyve_accel_init;
    ac->allowed = &bhyve_allowed;

    object_class_property_add(oc, "qemu-accel", "bool", NULL,
                              qa_configure, NULL, NULL);
    object_class_property_set_description(oc, "qemu-accel",
        "Use optional FreeBSD shared exit accounting (default off)");
    object_class_property_add(oc, "kernel-irqchip", "on|off|split",
        NULL, bhyve_set_kernel_irqchip,
        NULL, NULL);
    object_class_property_set_description(oc, "kernel-irqchip",
        "Configure Bhyve in-kernel irqchip");
}

static void bhyve_accel_instance_init(Object *obj)
{
    struct bhyve_machine *bhyvep = &bhyve_mach;

    memset(bhyvep, 0, sizeof(struct bhyve_machine));
    bhyvep->host_vmap = g_array_new(FALSE, FALSE, sizeof(struct bhyve_host_seg));

    /* The stock kernel owns the irqchip */
    bhyvep->kernel_irqchip_required = true;
    bhyvep->cpu_vendor = get_cpu_vendor();
}

static const TypeInfo bhyve_accel_type = {
    .name = ACCEL_CLASS_NAME("bhyve"),
    .parent = TYPE_ACCEL,
    // Initializes instance specific data
    .instance_init = bhyve_accel_instance_init,
    // Called once when first loaded
    .class_init = bhyve_accel_class_init,
};

static void
bhyve_type_init(void)
{
    type_register_static(&bhyve_accel_type);
}

type_init(bhyve_type_init);
