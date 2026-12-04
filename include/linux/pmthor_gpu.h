/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PMTHOR_GPU_H
#define _LINUX_PMTHOR_GPU_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

/*
 * Transfer a normal RAM PFN reference to the current process's GPU session,
 * binding the VM to that session on its first translation.
 * Zero consumes the reference; -EBUSY means it is already tracked, and all
 * negative returns leave the caller responsible for its extra reference.
 * Each newly tracked page also receives a DMA mapping, which must equal its
 * raw HPA. Duplicate references do not repeat DMA/cache preparation. Mappings
 * are retained until the quiesced session releases the corresponding pages.
 * References remain until both the VM and the successfully reset device
 * session have released their ownership, in either teardown order. Device
 * close cannot admit a new owner while a bound VM lives; the last VM teardown
 * resets the device again before releasing pages if the file closed first.
 */
struct pmthor_gpu_session;
struct kvm_arm_gpu_context;

#if IS_REACHABLE(CONFIG_PMTHOR)
int pmthor_gpu_bind_vm(struct pmthor_gpu_session **vm_session);
int pmthor_gpu_track_pfn(struct pmthor_gpu_session **vm_session,
			 unsigned long pfn);
void pmthor_gpu_put_vm_session(struct pmthor_gpu_session *session);
bool pmthor_gpu_session_native(struct pmthor_gpu_session *session);
int pmthor_gpu_native_context(struct pmthor_gpu_session **session,
			      phys_addr_t rd, struct kvm_arm_gpu_context *request);
int pmthor_gpu_prepare_vm_release(struct pmthor_gpu_session *session);
#else
static inline int
pmthor_gpu_bind_vm(struct pmthor_gpu_session **vm_session)
{
	return -ENODEV;
}

static inline int pmthor_gpu_track_pfn(struct pmthor_gpu_session **vm_session,
				      unsigned long pfn)
{
	return -ENODEV;
}

static inline void
pmthor_gpu_put_vm_session(struct pmthor_gpu_session *session)
{
}

static inline bool pmthor_gpu_session_native(struct pmthor_gpu_session *session)
{
	return false;
}

static inline int pmthor_gpu_native_context(struct pmthor_gpu_session **session,
		phys_addr_t rd, struct kvm_arm_gpu_context *request)
{
	return -ENODEV;
}

static inline int pmthor_gpu_prepare_vm_release(struct pmthor_gpu_session *session)
{
	return -ENODEV;
}
#endif

#endif
