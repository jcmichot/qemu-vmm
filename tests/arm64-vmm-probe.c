#include <sys/types.h>
#include <sys/cpuset.h>
#include <sys/mman.h>
#include <machine/vmm.h>
#include <machine/vmm_dev.h>
#include <vmmapi.h>
#include <err.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
int main(void)
{
    char name[32];
    snprintf(name, sizeof(name), "armprobe-%d", getpid());
    if (vm_create(name)) err(1, "vm_create");
    struct vmctx *vm = vm_open(name);
    if (!vm) err(1, "vm_open");
    int rc = 1;
    struct vm_exit x = {0};
    cpuset_t mask;
    struct vm_run run = { .cpuset=&mask, .cpusetsize=sizeof(mask), .vm_exit=&x };
    uint32_t code[] = {0xd2800b40, 0xd4000002}; /* mov x0,#90; hvc #0 */
    struct vcpu *vc = vm_vcpu_open(vm,0);
    if (!vc || vm_set_topology(vm,1,1,1,0) ||
        vm_setup_memory(vm, 16*1024*1024, VM_MMAP_ALL) ||
        vm_attach_vgic(vm,0x08000000,0x10000,0x080a0000,0x20000)) {
        warn("setup"); goto out;
    }
    uint64_t base = vm_get_highmem_base(vm);
    void *p = vm_map_gpa(vm,base,sizeof(code));
    if (!p) { warnx("map"); goto out; }
    memcpy(p,code,sizeof(code));
    if (vm_set_register(vc,VM_REG_GUEST_PC,base) ||
        vm_activate_cpu(vc) || vm_run(vc,&run)) { warn("run"); goto out; }
    printf("ARM64 VM_RUN exit=%d PC=%#jx x0=%#jx\n",x.exitcode,
           (uintmax_t)x.pc,(uintmax_t)x.u.smccc_call.func_id);
    rc = !(x.exitcode == VM_EXITCODE_SMCCC && x.u.smccc_call.func_id==90);
    if (!rc) puts("PASS stock ARM64 VMM");
out:
    vm_destroy(vm); return rc;
}
