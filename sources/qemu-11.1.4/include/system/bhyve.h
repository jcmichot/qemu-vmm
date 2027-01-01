#ifndef QEMU_BHYVE_H
#define QEMU_BHYVE_H

#include "exec/cpu-common.h"

#ifdef COMPILING_PER_TARGET
# ifdef CONFIG_BHYVE
#  define BHYVE_AVAILABLE
# endif
#elif defined(CONFIG_BHYVE_HOST)
# define BHYVE_AVAILABLE
#endif
#ifdef BHYVE_AVAILABLE
int bhyve_enabled(void);
bool bhyve_apic_in_platform(void);
#else
#define bhyve_enabled() false
#define bhyve_apic_in_platform() false
#endif

void *bhyve_ram_alloc(size_t mr, uint64_t* alignment, int flags, const char* name);

struct vcpu* bhyve_get_vcpu(CPUState* cpu);
#endif /* QEMU_BHYVE_H */
