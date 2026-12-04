/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_KVM_OPENCCA_H
#define __ASM_KVM_OPENCCA_H

#include <linux/arm-smccc.h>
#include <linux/types.h>

/*
 * OpenCCA normal-VM coordination hypercalls.
 *
 * These replace the RMM xshm/GPU SMCs with KVM vendor HVCs so that normal
 * (non-Realm) KVM VMs can share memory and doorbells without EL3/RMM.
 */

#define ARM_SMCCC_KVM_FUNC_OPENCCA_XSHM		65
#define ARM_SMCCC_KVM_FUNC_OPENCCA_GPU		66
#define ARM_SMCCC_KVM_FUNC_OPENCCA_CLIENT_GPA_TO_HPA	67
#define ARM_SMCCC_KVM_FUNC_OPENCCA_CLIENT_GPA_EXTENTS	68

#define ARM_SMCCC_VENDOR_HYP_OPENCCA_XSHM_FUNC_ID				\
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64,		\
			   ARM_SMCCC_OWNER_VENDOR_HYP,				\
			   ARM_SMCCC_KVM_FUNC_OPENCCA_XSHM)

#define ARM_SMCCC_VENDOR_HYP_OPENCCA_GPU_FUNC_ID				\
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64,		\
			   ARM_SMCCC_OWNER_VENDOR_HYP,				\
			   ARM_SMCCC_KVM_FUNC_OPENCCA_GPU)

#define ARM_SMCCC_VENDOR_HYP_OPENCCA_CLIENT_GPA_TO_HPA_FUNC_ID		\
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64,		\
			   ARM_SMCCC_OWNER_VENDOR_HYP,				\
			   ARM_SMCCC_KVM_FUNC_OPENCCA_CLIENT_GPA_TO_HPA)

#define ARM_SMCCC_VENDOR_HYP_OPENCCA_CLIENT_GPA_EXTENTS_FUNC_ID		\
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64,		\
			   ARM_SMCCC_OWNER_VENDOR_HYP,				\
			   ARM_SMCCC_KVM_FUNC_OPENCCA_CLIENT_GPA_EXTENTS)

#define KVM_OPENCCA_GPA_EXTENT_MAX		256U
#define KVM_OPENCCA_GPA_EXTENT_MAX_PAGES	512U

struct kvm_opencca_gpa_extent {
	u64 gpa;
	u32 count;
	u32 reserved;
};

/* xshm commands, passed in argument 1. */
enum opencca_xshm_cmd {
	OPENCCA_XSHM_REGISTER		= 1,	/* a2 = vmid */
	OPENCCA_XSHM_IRQ_BIND		= 2,	/* a2 = vIRQ */
	OPENCCA_XSHM_NOTIFY		= 3,	/* a2 = channel, a3 = sequence */
	OPENCCA_XSHM_ACK_ARM		= 4,	/* a2 = channel */
	OPENCCA_XSHM_POOL_OFFER		= 5,	/* a2 = ipa, a3 = pages, a4 = channel */
	OPENCCA_XSHM_POOL_ATTACH	= 6,	/* a2 = channel, a3 = ipa, a4 = pages */
	OPENCCA_XSHM_POOL_RELEASE	= 7,	/* a2 = channel */
	OPENCCA_XSHM_POOL_STATUS	= 8,	/* a2 = channel */
};

#define OPENCCA_XSHM_CAP_MEMORY		(1U << 0)
#define OPENCCA_XSHM_CAP_EVENT_IRQ	(1U << 1)
#define OPENCCA_XSHM_CAP_ACK_ARM	(1U << 2)

#define OPENCCA_XSHM_MAX_VMID		8
#define OPENCCA_XSHM_MAX_CHANNEL	4
#define OPENCCA_XSHM_MAX_PAGES		(32UL * 1024UL * 1024UL / 4096UL)

struct kvm_opencca_vm;

#if IS_ENABLED(CONFIG_KVM)
int kvm_opencca_xshm_call(struct kvm_vcpu *vcpu, u64 *val);
void kvm_opencca_vm_free(struct kvm *kvm);
struct kvm *kvm_opencca_vm_kvm(u32 vmid);
int kvm_opencca_map_pages(struct kvm *kvm, u64 gpa, const kvm_pfn_t *pfns,
			  u64 pages);
#else
static inline int kvm_opencca_xshm_call(struct kvm_vcpu *vcpu, u64 *val)
{
	return -ENOSYS;
}
static inline void kvm_opencca_vm_free(struct kvm *kvm) {}
static inline struct kvm *kvm_opencca_vm_kvm(u32 vmid) { return NULL; }
static inline int kvm_opencca_map_pages(struct kvm *kvm, u64 gpa, const kvm_pfn_t *pfns, u64 pages) { return -ENOSYS; }
#endif

#endif /* __ASM_KVM_OPENCCA_H */
