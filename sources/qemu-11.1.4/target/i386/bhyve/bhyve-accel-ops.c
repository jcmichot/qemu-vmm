#include <string.h>
#include <unistd.h>
#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "accel/accel-cpu-ops.h"
#include "qemu/main-loop.h"
#include "qemu/guest-random.h"

#include "system/bhyve.h"
#include "bhyve-accel-ops.h"
#include <sys/cpuset.h>
#include "qemu/error-report.h"

/* Optional laboratory setting. Preserve the inherited CPU restrictions. */
static void pin_vcpu(CPUState *cpu)
{
    cpuset_t allowed, selected;
    unsigned index = cpu->cpu_index;
    int id;

    if (!g_strcmp0(g_getenv("QEMU_BHYVE_PIN"), "1")) {
        if (cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1,
                               sizeof(allowed), &allowed)) {
            error_report("Cannot query CPU affinity: %s", strerror(errno));
            exit(EXIT_FAILURE);
        }
        CPU_FOREACH_ISSET(id, &allowed) {
            if (index-- != 0) {
                continue;
            }
            CPU_ZERO(&selected);
            CPU_SET(id, &selected);
            if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1,
                                   sizeof(selected), &selected)) {
                error_report("Cannot pin vCPU: %s", strerror(errno));
                exit(EXIT_FAILURE);
            }
            info_report("VMM vCPU %d pinned to CPU %d", cpu->cpu_index, id);
            return;
        }
        error_report("Not enough permitted CPUs for vCPU %d", cpu->cpu_index);
        exit(EXIT_FAILURE);
    }
}

static void *qemu_bhyve_cpu_thread_fn(void *arg) {
    CPUState *cpu = arg;
    int r;

    // Verify Bhyve is enabled
    assert(bhyve_enabled());

    // RCU subsystem needs to be aware of all threads that can act as RCU readers
    rcu_register_thread();

    // Acquire Big Qemu Lock
    bql_lock();

    qemu_thread_get_self(cpu->thread);
    // Set the CPUState thread ID to the Posix TID
    cpu->thread_id = qemu_get_thread_id();
    current_cpu = cpu;
    pin_vcpu(cpu);

    /* TODO: Initialize vCPU */
    r = bhyve_init_vcpu(cpu);
    if (r < 0) {
        fprintf(stderr, "bhyve_init_vcpu failed: %s\n", strerror(-r));
    }
    /* End Initialize */

    cpu_thread_signal_created(cpu);
    // Deterministic mode seed
    qemu_guest_random_seed_thread_part2(cpu->random_seed);

    /* vCPU Loop */
    do {
        qemu_process_cpu_events(cpu);
        if (cpu_can_run(cpu)) {
            r = bhyve_vcpu_exec(cpu);
            if (r == EXCP_DEBUG) {
                cpu_handle_guest_debug(cpu);
            }
        }
    } while (!cpu->unplug || cpu_can_run(cpu));
    /* End vCPU Loop */


    bhyve_destroy_vcpu(cpu);
    cpu_thread_signal_destroyed(cpu);
    bql_unlock();
    rcu_unregister_thread();
    return NULL;
}

/* One QEMU thread per VMM vCPU. */
static void bhyve_start_vcpu_thread(CPUState *cpu) {
    char thread_name[VCPU_THREAD_NAME_SIZE];

    snprintf(thread_name, VCPU_THREAD_NAME_SIZE, "CPU %d/Bhyve",
             cpu->cpu_index);

    qemu_thread_create(cpu->thread, thread_name, qemu_bhyve_cpu_thread_fn,
                       cpu, QEMU_THREAD_JOINABLE);
}

static void bhyve_kick_vcpu_thread(CPUState *cpu) {
    qatomic_set(&cpu->exit_request, 1);
    cpus_kick_thread(cpu);
}


/* Sleeping in QEMU would deadlock VMM's INIT rendezvous. The kernel
 * handles HLT and suspended application processors inside VM_RUN. */
static bool bhyve_thread_idle(CPUState *cpu)
{
    return false;
}

static void bhyve_accel_ops_class_init(ObjectClass *oc, const void *data)
{
    AccelOpsClass *ops = ACCEL_OPS_CLASS(oc);

    // VCPU Thread Management
    ops->create_vcpu_thread = bhyve_start_vcpu_thread;
    ops->kick_vcpu_thread = bhyve_kick_vcpu_thread;
    ops->cpu_thread_is_idle = bhyve_thread_idle;
    ops->handle_interrupt = generic_handle_interrupt;

    // CPU State Synchronization
    ops->synchronize_post_reset = bhyve_cpu_synchronize_post_reset;
    ops->synchronize_post_init = bhyve_cpu_synchronize_post_init;
    ops->synchronize_state = bhyve_cpu_synchronize_state;
    ops->synchronize_pre_loadvm = bhyve_cpu_synchronize_pre_loadvm;
}

static const TypeInfo bhyve_accel_ops_type = {
    .name = ACCEL_OPS_NAME("bhyve"), // Changed to "bhyve"

    .parent = TYPE_ACCEL_OPS,
    .class_init = bhyve_accel_ops_class_init,
    .abstract = true,
};

static void bhyve_accel_ops_register_types(void)
{
    type_register_static(&bhyve_accel_ops_type);
}

type_init(bhyve_accel_ops_register_types);
