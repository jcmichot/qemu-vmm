/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2011 NetApp, Inc.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY NETAPP, INC ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL NETAPP, INC OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/* Adapted from FreeBSD 15.2 usr.sbin/bhyve/amd64/inout.c. */
#include "qemu/osdep.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "bhyve-internal.h"
#include <machine/vmm_instruction_emul.h>
#include <x86/psl.h>

/* Dispatch port transactions to the QEMU device model. */
static int port_access(int in, int port, int bytes, uint32_t *val)
{
    return address_space_rw(&address_space_io, port, MEMTXATTRS_UNSPECIFIED,
                            val, bytes, !in) == MEMTX_OK ? 0 : EIO;
}

int stock_io(struct vcpu *vcpu, struct vm_exit *vmexit)
{
    int addrsize, bytes, in, port, prot, rep;
    uint32_t eax, val;
	int error, fault, retval;
	enum vm_reg_name idxreg;
	uint64_t gla, index, iterations, count;
	struct vm_inout_str *vis;
	struct iovec iov[2];
    uint64_t cached_page = UINT64_MAX;
    uint8_t *page = NULL;

	bytes = vmexit->u.inout.bytes;
	in = vmexit->u.inout.in;
	port = vmexit->u.inout.port;

    if (bytes != 1 && bytes != 2 && bytes != 4) return EINVAL;
    retval = 0;
	if (vmexit->u.inout.string) {
		vis = &vmexit->u.inout_str;
		rep = vis->inout.rep;
		addrsize = vis->addrsize;
		prot = in ? PROT_WRITE : PROT_READ;
		assert(addrsize == 2 || addrsize == 4 || addrsize == 8);

		/* Index register */
		idxreg = in ? VM_REG_GUEST_RDI : VM_REG_GUEST_RSI;
		index = vis->index & vie_size2mask(addrsize);

		/* Count register */
		count = vis->count & vie_size2mask(addrsize);

		/* Limit number of back-to-back in/out emulations to one 512-byte IDE sector or less */
		iterations = MIN(count, 512 / bytes);
		while (iterations > 0) {
			assert(retval == 0);
			if (vie_calculate_gla(vis->paging.cpu_mode,
			    vis->seg_name, &vis->seg_desc, index, bytes,
			    addrsize, prot, &gla)) {
				vm_inject_gp(vcpu);
				break;
			}

			/* Translate once per page during a single REP transfer.
             * Segment bounds and alignment are still checked per element. */
            size_t offset = gla & 4095;
            if (offset + bytes <= 4096) {
                uint64_t current = gla - offset;
                error = fault = 0;
                if (current != cached_page) {
                    error = vm_copy_setup(vcpu, &vis->paging, current, 4096,
                                          prot, iov, 2, &fault);
                    if (!error && !fault) {
                        cached_page = current;
                        page = iov[0].iov_base;
                    }
                }
                if (!error && !fault) {
                    iov[0].iov_base = page + offset;
                    iov[0].iov_len = bytes;
                }
            } else {
                error = vm_copy_setup(vcpu, &vis->paging, gla, bytes,
                                      prot, iov, 2, &fault);
            }
            if (error) {
				retval = -1;  /* Unrecoverable error */
				break;
			} else if (fault) {
				retval = 0;  /* Resume guest to handle fault */
				break;
			}

			if (vie_alignment_check(vis->paging.cpl, bytes,
			    vis->cr0, vis->rflags, gla)) {
				vm_inject_ac(vcpu, 0);
				break;
			}

			val = 0;
			if (!in)
				vm_copyin(iov, &val, bytes);

			retval = port_access(in, port, bytes, &val);
			if (retval != 0)
				break;

			if (in)
				vm_copyout(&val, iov, bytes);

			/* Update index */
			if (vis->rflags & PSL_D)
				index -= bytes;
			else
				index += bytes;

			count--;
			iterations--;
		}

		/* Update index register */
		error = vie_update_register(vcpu, idxreg, index, addrsize);
		if (error) return error;

		/*
		 * Update count register only if the instruction had a repeat
		 * prefix.
		 */
		if (rep) {
			error = vie_update_register(vcpu, VM_REG_GUEST_RCX,
			    count, addrsize);
			if (error) return error;
		}

		/* Restart the instruction if more iterations remain */
		if (retval == 0 && count != 0) {
			error = vm_restart_instruction(vcpu);
			if (error) return error;
		}
	} else {
		eax = vmexit->u.inout.eax;
		val = eax & vie_size2mask(bytes);
		retval = port_access(in, port, bytes, &val);
		if (retval == 0 && in) {
			eax &= ~vie_size2mask(bytes);
			eax |= val & vie_size2mask(bytes);
			error = vm_set_register(vcpu, VM_REG_GUEST_RAX,
			    eax);
			if (error) return error;
		}
	}
	return (retval);
}

static bool open_bus(uint64_t gpa, int size)
{
    if (gpa < 0xc0000000ULL || gpa > 0x100000000ULL - size) {
        return false;
    }
    for (int i = 0; i < size; i++) {
        if (memory_region_present(get_system_memory(), gpa + i)) {
            return false;
        }
    }
    return true;
}

static int read_mmio(struct vcpu *vcpu, uint64_t gpa, uint64_t *value,
                     int size, void *arg)
{
    *value = 0;
    if (size < 1 || size > 8) {
        return EINVAL;
    }
    MemTxResult result = address_space_read(&address_space_memory, gpa,
                                           MEMTXATTRS_UNSPECIFIED, value, size);
    /* PCI firmware probes holes. Emulate an open bus only when the
     * complete access is unmapped. Preserve errors from real devices. */
    if (result == MEMTX_DECODE_ERROR &&
        open_bus(gpa, size)) {
        memset(value, 0xff, size);
        return 0;
    }
    return result == MEMTX_OK ? 0 : EIO;
}

static int write_mmio(struct vcpu *vcpu, uint64_t gpa, uint64_t value,
                      int size, void *arg)
{
    if (size < 1 || size > 8) {
        return EINVAL;
    }
    MemTxResult result = address_space_write(&address_space_memory, gpa,
                                            MEMTXATTRS_UNSPECIFIED, &value, size);
    if (result == MEMTX_DECODE_ERROR &&
        open_bus(gpa, size)) {
        return 0;
    }
    return result == MEMTX_OK ? 0 : EIO;
}

/* Follow the stock bhyve fallback for instructions not decoded in kernel. */
int stock_mmio(struct vcpu *vcpu, struct vm_exit *exit_info)
{
    struct vie *vie = &exit_info->u.inst_emul.vie;
    struct vm_guest_paging *paging = &exit_info->u.inst_emul.paging;

    if (!vie->decoded) {
        vie_restart(vie);
        if (vmm_decode_instruction(paging->cpu_mode,
                                   exit_info->u.inst_emul.cs_d, vie) ||
            vm_set_register(vcpu, VM_REG_GUEST_RIP,
                            exit_info->rip + vie->num_processed)) {
            return EINVAL;
        }
    }
    return vmm_emulate_instruction(vcpu, exit_info->u.inst_emul.gpa, vie,
                                   paging, read_mmio, write_mmio, NULL);
}

/* The user-mode decoder expects its caller to provide this fault hook. */
void vm_inject_fault(struct vcpu *vcpu, int vector, int valid, int code)
{
    if (vm_inject_exception(vcpu, vector, valid, code, 1)) {
        perror("VMM fault injection");
        exit(EXIT_FAILURE);
    }
}
