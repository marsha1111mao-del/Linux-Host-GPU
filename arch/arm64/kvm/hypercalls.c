// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2019 Arm Ltd.

#include <linux/arm-smccc.h>
#include <linux/kvm_host.h>
#include <linux/mm.h>
#include <linux/pmthor_gpu.h>
#include <linux/slab.h>

#include <asm/kvm_emulate.h>
/* OpenCCA normal-VM sharing HVCs. */
#include <asm/kvm_opencca.h>

#include <kvm/arm_hypercalls.h>
#include <kvm/arm_psci.h>

#define KVM_ARM_SMCCC_STD_FEATURES \
	GENMASK(KVM_REG_ARM_STD_BMAP_BIT_COUNT - 1, 0)
#define KVM_ARM_SMCCC_STD_HYP_FEATURES \
	GENMASK(KVM_REG_ARM_STD_HYP_BMAP_BIT_COUNT - 1, 0)
#define KVM_ARM_SMCCC_VENDOR_HYP_FEATURES \
	GENMASK(KVM_REG_ARM_VENDOR_HYP_BMAP_BIT_COUNT - 1, 0)

#define KVM_GPA_TO_HPA_MAX_ENTRIES 512

static void kvm_ptp_get_time(struct kvm_vcpu *vcpu, u64 *val)
{
	struct system_time_snapshot systime_snapshot;
	u64 cycles = ~0UL;
	u32 feature;

	/*
	 * system time and counter value must captured at the same
	 * time to keep consistency and precision.
	 */
	ktime_get_snapshot(&systime_snapshot);

	/*
	 * This is only valid if the current clocksource is the
	 * architected counter, as this is the only one the guest
	 * can see.
	 */
	if (systime_snapshot.cs_id != CSID_ARM_ARCH_COUNTER)
		return;

	/*
	 * The guest selects one of the two reference counters
	 * (virtual or physical) with the first argument of the SMCCC
	 * call. In case the identifier is not supported, error out.
	 */
	feature = smccc_get_arg1(vcpu);
	switch (feature) {
	case KVM_PTP_VIRT_COUNTER:
		cycles = systime_snapshot.cycles -
			 vcpu->kvm->arch.timer_data.voffset;
		break;
	case KVM_PTP_PHYS_COUNTER:
		cycles = systime_snapshot.cycles -
			 vcpu->kvm->arch.timer_data.poffset;
		break;
	default:
		return;
	}

	/*
	 * This relies on the top bit of val[0] never being set for
	 * valid values of system time, because that is *really* far
	 * in the future (about 292 years from 1970, and at that stage
	 * nobody will give a damn about it).
	 */
	val[0] = upper_32_bits(systime_snapshot.real);
	val[1] = lower_32_bits(systime_snapshot.real);
	val[2] = upper_32_bits(cycles);
	val[3] = lower_32_bits(cycles);
}

static bool kvm_smccc_default_allowed(u32 func_id)
{
	switch (func_id) {
	/*
	 * List of function-ids that are not gated with the bitmapped
	 * feature firmware registers, and are to be allowed for
	 * servicing the call by default.
	 */
	case ARM_SMCCC_VERSION_FUNC_ID:
	case ARM_SMCCC_ARCH_FEATURES_FUNC_ID:
		return true;
	default:
		/* PSCI 0.2 and up is in the 0:0x1f range */
		if (ARM_SMCCC_OWNER_NUM(func_id) == ARM_SMCCC_OWNER_STANDARD &&
		    ARM_SMCCC_FUNC_NUM(func_id) <= 0x1f)
			return true;

		/*
		 * KVM's PSCI 0.1 doesn't comply with SMCCC, and has
		 * its own function-id base and range
		 */
		if (func_id >= KVM_PSCI_FN(0) && func_id <= KVM_PSCI_FN(3))
			return true;

		return false;
	}
}

static bool kvm_smccc_test_fw_bmap(struct kvm_vcpu *vcpu, u32 func_id)
{
	struct kvm_smccc_features *smccc_feat = &vcpu->kvm->arch.smccc_feat;

	switch (func_id) {
	case ARM_SMCCC_TRNG_VERSION:
	case ARM_SMCCC_TRNG_FEATURES:
	case ARM_SMCCC_TRNG_GET_UUID:
	case ARM_SMCCC_TRNG_RND32:
	case ARM_SMCCC_TRNG_RND64:
		return test_bit(KVM_REG_ARM_STD_BIT_TRNG_V1_0,
				&smccc_feat->std_bmap);
	case ARM_SMCCC_HV_PV_TIME_FEATURES:
	case ARM_SMCCC_HV_PV_TIME_ST:
		return test_bit(KVM_REG_ARM_STD_HYP_BIT_PV_TIME,
				&smccc_feat->std_hyp_bmap);
	case ARM_SMCCC_VENDOR_HYP_KVM_FEATURES_FUNC_ID:
	case ARM_SMCCC_VENDOR_HYP_CALL_UID_FUNC_ID:
		return test_bit(KVM_REG_ARM_VENDOR_HYP_BIT_FUNC_FEAT,
				&smccc_feat->vendor_hyp_bmap);
	case ARM_SMCCC_VENDOR_HYP_KVM_PTP_FUNC_ID:
		return test_bit(KVM_REG_ARM_VENDOR_HYP_BIT_PTP,
				&smccc_feat->vendor_hyp_bmap);
	case ARM_SMCCC_VENDOR_HYP_GPA_TO_HPA_FUNC_ID:
		return test_bit(KVM_REG_ARM_VENDOR_HYP_BIT_GPA_TO_HPA,
				&smccc_feat->vendor_hyp_bmap);
	case ARM_SMCCC_VENDOR_HYP_OPENCCA_XSHM_FUNC_ID:
	case ARM_SMCCC_VENDOR_HYP_OPENCCA_GPU_FUNC_ID:
		return test_bit(KVM_REG_ARM_VENDOR_HYP_BIT_FUNC_FEAT,
				&smccc_feat->vendor_hyp_bmap);
	case ARM_SMCCC_VENDOR_HYP_OPENCCA_CLIENT_GPA_TO_HPA_FUNC_ID:
		return test_bit(KVM_REG_ARM_VENDOR_HYP_BIT_GPA_TO_HPA,
				&smccc_feat->vendor_hyp_bmap);
		case ARM_SMCCC_VENDOR_HYP_OPENCCA_CLIENT_GPA_EXTENTS_FUNC_ID:
			return test_bit(KVM_REG_ARM_VENDOR_HYP_BIT_GPA_TO_HPA,
					&smccc_feat->vendor_hyp_bmap);
	default:
		return false;
	}
}

#define SMC32_ARCH_RANGE_BEGIN ARM_SMCCC_VERSION_FUNC_ID
#define SMC32_ARCH_RANGE_END                                         \
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32, 0, \
			   ARM_SMCCC_FUNC_MASK)

#define SMC64_ARCH_RANGE_BEGIN \
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64, 0, 0)
#define SMC64_ARCH_RANGE_END                                         \
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64, 0, \
			   ARM_SMCCC_FUNC_MASK)

static int kvm_smccc_filter_insert_reserved(struct kvm *kvm)
{
	int r;

	/*
	 * Prevent userspace from handling any SMCCC calls in the architecture
	 * range, avoiding the risk of misrepresenting Spectre mitigation status
	 * to the guest.
	 */
	r = mtree_insert_range(&kvm->arch.smccc_filter, SMC32_ARCH_RANGE_BEGIN,
			       SMC32_ARCH_RANGE_END,
			       xa_mk_value(KVM_SMCCC_FILTER_HANDLE),
			       GFP_KERNEL_ACCOUNT);
	if (r)
		goto out_destroy;

	r = mtree_insert_range(&kvm->arch.smccc_filter, SMC64_ARCH_RANGE_BEGIN,
			       SMC64_ARCH_RANGE_END,
			       xa_mk_value(KVM_SMCCC_FILTER_HANDLE),
			       GFP_KERNEL_ACCOUNT);
	if (r)
		goto out_destroy;

	return 0;
out_destroy:
	mtree_destroy(&kvm->arch.smccc_filter);
	return r;
}

static bool kvm_smccc_filter_configured(struct kvm *kvm)
{
	return !mtree_empty(&kvm->arch.smccc_filter);
}

static int kvm_smccc_set_filter(struct kvm *kvm,
				struct kvm_smccc_filter __user *uaddr)
{
	const void *zero_page = page_to_virt(ZERO_PAGE(0));
	struct kvm_smccc_filter filter;
	u32 start, end;
	int r;

	if (copy_from_user(&filter, uaddr, sizeof(filter)))
		return -EFAULT;

	if (memcmp(filter.pad, zero_page, sizeof(filter.pad)))
		return -EINVAL;

	start = filter.base;
	end = start + filter.nr_functions - 1;

	if (end < start || filter.action >= NR_SMCCC_FILTER_ACTIONS)
		return -EINVAL;

	mutex_lock(&kvm->arch.config_lock);

	if (kvm_vm_has_ran_once(kvm)) {
		r = -EBUSY;
		goto out_unlock;
	}

	if (!kvm_smccc_filter_configured(kvm)) {
		r = kvm_smccc_filter_insert_reserved(kvm);
		if (WARN_ON_ONCE(r))
			goto out_unlock;
	}

	r = mtree_insert_range(&kvm->arch.smccc_filter, start, end,
			       xa_mk_value(filter.action), GFP_KERNEL_ACCOUNT);
out_unlock:
	mutex_unlock(&kvm->arch.config_lock);
	return r;
}

static u8 kvm_smccc_filter_get_action(struct kvm *kvm, u32 func_id)
{
	unsigned long idx = func_id;
	void *val;

	if (!kvm_smccc_filter_configured(kvm))
		return KVM_SMCCC_FILTER_HANDLE;

	/*
	 * But where's the error handling, you say?
	 *
	 * mt_find() returns NULL if no entry was found, which just so happens
	 * to match KVM_SMCCC_FILTER_HANDLE.
	 */
	val = mt_find(&kvm->arch.smccc_filter, &idx, idx);
	return xa_to_value(val);
}

static u8 kvm_smccc_get_action(struct kvm_vcpu *vcpu, u32 func_id)
{
	/*
	 * Intervening actions in the SMCCC filter take precedence over the
	 * pseudo-firmware register bitmaps.
	 */
	u8 action = kvm_smccc_filter_get_action(vcpu->kvm, func_id);
	if (action != KVM_SMCCC_FILTER_HANDLE)
		return action;

	if (kvm_smccc_test_fw_bmap(vcpu, func_id) ||
	    kvm_smccc_default_allowed(func_id))
		return KVM_SMCCC_FILTER_HANDLE;

	return KVM_SMCCC_FILTER_DENY;
}

static void kvm_prepare_hypercall_exit(struct kvm_vcpu *vcpu, u32 func_id)
{
	u8 ec = ESR_ELx_EC(kvm_vcpu_get_esr(vcpu));
	struct kvm_run *run = vcpu->run;
	u64 flags = 0;

	if (ec == ESR_ELx_EC_SMC32 || ec == ESR_ELx_EC_SMC64)
		flags |= KVM_HYPERCALL_EXIT_SMC;

	if (!kvm_vcpu_trap_il_is32bit(vcpu))
		flags |= KVM_HYPERCALL_EXIT_16BIT;

	run->exit_reason = KVM_EXIT_HYPERCALL;
	run->hypercall = (typeof(run->hypercall)){
		.nr = func_id,
		.flags = flags,
	};
}

static void kvm_gpa_to_hpa(struct kvm_vcpu *vcpu, u64 *val)
{
	struct kvm *kvm = vcpu->kvm;
	struct kvm_host_map map = { };
	phys_addr_t gpa_array_gpa;
	u64 *gpa_hpa_array;
	u64 count;
	u64 i;
	int ret = 0;

	gpa_array_gpa = smccc_get_arg1(vcpu);
	count = smccc_get_arg2(vcpu);

	/* 基本参数校验 */
	if (count == 0 || count > KVM_GPA_TO_HPA_MAX_ENTRIES ||
	    (gpa_array_gpa & 0x7) ||
	    count > (PAGE_SIZE - offset_in_page(gpa_array_gpa)) / sizeof(*gpa_hpa_array)) {
		val[0] = SMCCC_RET_INVALID_PARAMETER;
		return;
	}

	if (kvm_mem_is_private(kvm, gpa_array_gpa >> PAGE_SHIFT)) {
		pr_err_ratelimited("[MZH]Reject GPA_TO_HPA array in private memory gpa=0x%llx\n",
				   gpa_array_gpa);
		val[0] = SMCCC_RET_INVALID_PARAMETER;
		return;
	}

	ret = kvm_vcpu_map(vcpu, gpa_array_gpa >> PAGE_SHIFT, &map);
	if (ret || !kvm_vcpu_mapped(&map)) {
		val[0] = SMCCC_RET_INVALID_PARAMETER;
		return;
	}

	gpa_hpa_array = map.hva + offset_in_page(gpa_array_gpa);

	for (i = 0; i < count; i++) {
		u64 current_gpa;
		u64 hpa;
		kvm_pfn_t pfn;
		bool writable;

		current_gpa = gpa_hpa_array[i];


		/* GPA 对齐检查 */
		if (current_gpa & ~PAGE_MASK) {
			pr_err("[MZH]Unaligned GPA 0x%llx\n", current_gpa);
			val[0] = SMCCC_RET_INVALID_PARAMETER;
			goto out_unmap;
		}

		if (kvm_mem_is_private(kvm, current_gpa >> PAGE_SHIFT)) {
			pr_err_ratelimited("[MZH]Reject GPA_TO_HPA private GPA 0x%llx\n",
					   current_gpa);
			val[0] = SMCCC_RET_INVALID_PARAMETER;
			goto out_unmap;
		}

		pfn = gfn_to_pfn_prot(kvm, current_gpa >> PAGE_SHIFT, true,
				      &writable);
		if (is_error_noslot_pfn(pfn)) {
			pr_err("[MZH]No memslot for GPA 0x%llx\n", current_gpa);
			val[0] = SMCCC_RET_INVALID_PARAMETER;
			goto out_unmap;
		}

		/*
		 * The GPU consumes raw HPAs, so keep the backing page alive
		 * until the actual device session has stopped DMA. KVM teardown
		 * can run before pmthor file release on process exit, so the
		 * VM and device both hold the containing session alive.
		 * A replaced memslot must not drop an older exposed PFN.
		 */
		mutex_lock(&kvm->arch.gpu_session_lock);
		ret = pmthor_gpu_track_pfn(&kvm->arch.gpu_session, pfn);
		mutex_unlock(&kvm->arch.gpu_session_lock);
		if (ret) {
			kvm_release_pfn_clean(pfn);
			if (ret != -EBUSY) {
				val[0] = SMCCC_RET_INVALID_PARAMETER;
				goto out_unmap;
			}
		}

		/* 3. 计算 HPA页内偏移 */
		hpa = PFN_PHYS(pfn) | (current_gpa & ~PAGE_MASK);
		gpa_hpa_array[i] = hpa;
	}

	val[0] = SMCCC_RET_SUCCESS;

out_unmap:
	kvm_vcpu_unmap(vcpu, &map, true);
}

/*
 * Translate a GPA array belonging to another (Client) VM into HPAs and pin
 * the pages in the calling (Proxy) VM's GPU session. This is the only
 * cross-VM memory primitive the normal-VM sharing path needs; the GPU
 * driver logic itself stays in the Proxy's native panthor driver.
 */
static void kvm_client_gpa_to_hpa(struct kvm_vcpu *vcpu, u64 *val)
{
	struct kvm *client_kvm;
	struct kvm_host_map map = { };
	phys_addr_t gpa_array_gpa;
	u32 client_vmid = smccc_get_arg1(vcpu);
	u64 count = smccc_get_arg3(vcpu);
	u64 *gpa_hpa_array;
	u64 i;
	int ret = 0;

	gpa_array_gpa = smccc_get_arg2(vcpu);

	if (count == 0 || count > KVM_GPA_TO_HPA_MAX_ENTRIES ||
	    (gpa_array_gpa & 0x7) ||
	    count > (PAGE_SIZE - offset_in_page(gpa_array_gpa)) / sizeof(*gpa_hpa_array)) {
		val[0] = SMCCC_RET_INVALID_PARAMETER;
		return;
	}

	client_kvm = kvm_opencca_vm_kvm(client_vmid);
	if (!client_kvm) {
		pr_err("opencca: client_gpa_to_hpa no client vmid=%u\n", client_vmid);
		val[0] = SMCCC_RET_INVALID_PARAMETER;
		return;
	}

	ret = kvm_vcpu_map(vcpu, gpa_array_gpa >> PAGE_SHIFT, &map);
	if (ret || !kvm_vcpu_mapped(&map)) {
		pr_err("opencca: client_gpa_to_hpa array map failed gpa=%pa ret=%d\n",
		       &gpa_array_gpa, ret);
		val[0] = SMCCC_RET_INVALID_PARAMETER;
		kvm_put_kvm(client_kvm);
		return;
	}

	gpa_hpa_array = map.hva + offset_in_page(gpa_array_gpa);


	for (i = 0; i < count; i++) {
		u64 current_gpa = gpa_hpa_array[i];
		u64 hpa;
		kvm_pfn_t pfn;

		if (current_gpa & ~PAGE_MASK ||
		    kvm_mem_is_private(client_kvm, current_gpa >> PAGE_SHIFT)) {
			val[0] = SMCCC_RET_INVALID_PARAMETER;
			goto out_unmap;
		}

		{
			struct page *page;
			unsigned long hva;
			int locked = 1;
			long pinned;
			int srcu = srcu_read_lock(&client_kvm->srcu);

			hva = gfn_to_hva(client_kvm, current_gpa >> PAGE_SHIFT);
			if (kvm_is_error_hva(hva)) {
				srcu_read_unlock(&client_kvm->srcu, srcu);
				val[0] = SMCCC_RET_INVALID_PARAMETER;
				goto out_unmap;
			}
			/* Unlike gfn_to_pfn_prot, this resolves the Client's HVA
			 * in its own mm instead of the Proxy's current->mm. */
			mmap_read_lock(client_kvm->mm);
			pinned = get_user_pages_remote(client_kvm->mm, hva, 1,
						       FOLL_WRITE, &page, &locked);
			if (locked)
				mmap_read_unlock(client_kvm->mm);
			srcu_read_unlock(&client_kvm->srcu, srcu);
			if (pinned != 1) {
				val[0] = SMCCC_RET_INVALID_PARAMETER;
				goto out_unmap;
			}
			pfn = page_to_pfn(page);
		}

		mutex_lock(&vcpu->kvm->arch.gpu_session_lock);
		ret = pmthor_gpu_track_pfn(&vcpu->kvm->arch.gpu_session, pfn);
		mutex_unlock(&vcpu->kvm->arch.gpu_session_lock);
		if (ret) {
			kvm_release_pfn_clean(pfn);
			if (ret != -EBUSY) {
				val[0] = SMCCC_RET_INVALID_PARAMETER;
				goto out_unmap;
			}
		}

		hpa = PFN_PHYS(pfn) | (current_gpa & ~PAGE_MASK);
		gpa_hpa_array[i] = hpa;
	}

	val[0] = SMCCC_RET_SUCCESS;

out_unmap:
	kvm_vcpu_unmap(vcpu, &map, true);
	kvm_put_kvm(client_kvm);
}

/*
 * Translate a page-aligned extent descriptor array from another VM. The
 * descriptor page is copied before its output area is rewritten. A single
 * SRCU section covers memslot lookup; GUP is batched per memslot/VMA run.
 * Successfully tracked pages retain the reference acquired by GUP until the
 * pmthor session is torn down.
 */
static void kvm_client_gpa_to_hpa_extents(struct kvm_vcpu *vcpu, u64 *val)
{
	struct kvm_opencca_gpa_extent *descs = NULL;
	struct kvm_host_map map = { };
	struct kvm_memslots *slots;
	struct kvm *client_kvm = NULL;
	struct page **pages = NULL;
	phys_addr_t desc_gpa = smccc_get_arg2(vcpu);
	u32 client_vmid = smccc_get_arg1(vcpu);
	u32 extent_count = smccc_get_arg3(vcpu);
	u64 total_pages = 0;
	u64 *out;
	u32 i, out_index = 0;
	int srcu = -1;
	bool mmap_locked = false;
	const char *reason = "descriptor";
	int ret = 0;

	val[0] = SMCCC_RET_INVALID_PARAMETER;
	if (!extent_count || extent_count > KVM_OPENCCA_GPA_EXTENT_MAX ||
	    (desc_gpa & ~PAGE_MASK))
		return;

	client_kvm = kvm_opencca_vm_kvm(client_vmid);
	if (!client_kvm) {
		pr_err("opencca: client_gpa_extents no client vmid=%u\n",
		       client_vmid);
		return;
	}

	ret = kvm_vcpu_map(vcpu, desc_gpa >> PAGE_SHIFT, &map);
	if (ret || !kvm_vcpu_mapped(&map)) {
		pr_err("opencca: client_gpa_extents descriptor map failed gpa=%pa ret=%d\n",
		       &desc_gpa, ret);
		goto out_put_kvm;
	}

	descs = kmalloc_array(extent_count, sizeof(*descs), GFP_KERNEL);
	if (!descs)
		goto out_unmap;
	memcpy(descs, map.hva + offset_in_page(desc_gpa),
	       extent_count * sizeof(*descs));

	for (i = 0; i < extent_count; i++) {
		if (!descs[i].count || descs[i].reserved ||
		    descs[i].gpa & ~PAGE_MASK ||
		    descs[i].gpa > U64_MAX -
		    (((u64)descs[i].count - 1) << PAGE_SHIFT) ||
		    descs[i].count >
		    KVM_OPENCCA_GPA_EXTENT_MAX_PAGES - total_pages)
			goto out_unmap;
		total_pages += descs[i].count;
	}

	srcu = srcu_read_lock(&client_kvm->srcu);
	slots = kvm_memslots(client_kvm);
	for (i = 0; i < extent_count; i++) {
		u64 gfn = descs[i].gpa >> PAGE_SHIFT;
		u32 p;

		for (p = 0; p < descs[i].count; p++) {
			if (kvm_mem_is_private(client_kvm, gfn + p)) {
				reason = "private-memory";
				goto out_unlock;
			}
		}
	}

	pages = kvcalloc(total_pages, sizeof(*pages), GFP_KERNEL);
	if (!pages) {
		reason = "page-array-alloc";
		goto out_unlock;
	}
	out = map.hva + offset_in_page(desc_gpa);

	for (i = 0; i < extent_count; i++) {
		u64 gfn = descs[i].gpa >> PAGE_SHIFT;
		u32 remaining = descs[i].count;

		while (remaining) {
			struct kvm_memory_slot *slot;
			struct vm_area_struct *vma;
			unsigned long hva;
			u64 slot_pages, vma_pages;
			u32 chunk, j;
			bool writable = false;
			int locked = 1;
			long pinned;

			slot = __gfn_to_memslot(slots, gfn);
			if (!slot) {
				reason = "memslot";
				goto out_unlock;
			}
			slot_pages = slot->npages - (gfn - slot->base_gfn);
			if (!slot_pages) {
				reason = "empty-memslot";
				goto out_unlock;
			}
			chunk = min_t(u64, remaining, slot_pages);
			hva = gfn_to_hva_memslot_prot(slot, gfn, &writable);
			if (kvm_is_error_hva(hva) || !writable) {
				reason = "hva";
				goto out_unlock;
			}

			if (!mmap_locked) {
				mmap_read_lock(client_kvm->mm);
				mmap_locked = true;
			}
			vma = find_vma(client_kvm->mm, hva);
			if (!vma || vma->vm_start > hva) {
				reason = "vma";
				goto out_unlock;
			}
			vma_pages = (vma->vm_end - hva) >> PAGE_SHIFT;
			if (!vma_pages) {
				reason = "empty-vma";
				goto out_unlock;
			}
			if (vma_pages < chunk)
				chunk = vma_pages;

			pinned = get_user_pages_remote(client_kvm->mm, hva, chunk,
						       FOLL_WRITE,
						       pages + out_index, &locked);
			if (locked) {
				mmap_read_unlock(client_kvm->mm);
				mmap_locked = false;
			}
			if (pinned < 0) {
				ret = (int)pinned;
				reason = "gup-error";
				goto out_unlock;
			}
			if (pinned != chunk) {
				for (j = 0; j < pinned; j++)
					put_page(pages[out_index + j]);
				ret = -EFAULT;
				reason = "gup-short";
				goto out_unlock;
			}

			unsigned long dup[8] = { 0 };
			u32 err_idx = chunk;

			mutex_lock(&vcpu->kvm->arch.gpu_session_lock);
			for (j = 0; j < chunk; j++) {
				struct page *page = pages[out_index + j];
				kvm_pfn_t pfn = page_to_pfn(page);

				ret = pmthor_gpu_track_pfn(
					&vcpu->kvm->arch.gpu_session, pfn);
				if (ret == -EBUSY) {
					set_bit(j, dup);
					ret = 0;
				} else if (ret) {
					err_idx = j;
					break;
				}
				out[out_index + j] = PFN_PHYS(pfn);
			}
			mutex_unlock(&vcpu->kvm->arch.gpu_session_lock);
			for (j = 0; j < chunk; j++)
				if (test_bit(j, dup))
					put_page(pages[out_index + j]);
			if (ret) {
				put_page(pages[out_index + err_idx]);
				reason = "track-pfn";
				for (u32 k = err_idx + 1; k < chunk; k++)
					put_page(pages[out_index + k]);
				goto out_unlock;
			}
			out_index += chunk;
			gfn += chunk;
			remaining -= chunk;
		}
	}
	val[0] = SMCCC_RET_SUCCESS;

out_unlock:
	if (val[0] != SMCCC_RET_SUCCESS)
		pr_err("opencca: client_gpa_extents failed vmid=%u extents=%u pages=%llu out=%u reason=%s ret=%d\n",
		       client_vmid, extent_count, total_pages, out_index,
		       reason, ret);
	if (mmap_locked)
		mmap_read_unlock(client_kvm->mm);
	if (srcu >= 0)
		srcu_read_unlock(&client_kvm->srcu, srcu);
	kvfree(pages);
	kfree(descs);
out_unmap:
	if (kvm_vcpu_mapped(&map))
		kvm_vcpu_unmap(vcpu, &map, true);
out_put_kvm:
	if (client_kvm)
		kvm_put_kvm(client_kvm);
}

int kvm_smccc_call_handler(struct kvm_vcpu *vcpu)
{
	struct kvm_smccc_features *smccc_feat = &vcpu->kvm->arch.smccc_feat;
	u32 func_id = smccc_get_function(vcpu);
	u64 val[4] = { SMCCC_RET_NOT_SUPPORTED };
	u32 feature;
	u8 action;
	gpa_t gpa;

	action = kvm_smccc_get_action(vcpu, func_id);
	switch (action) {
	case KVM_SMCCC_FILTER_HANDLE:
		break;
	case KVM_SMCCC_FILTER_DENY:
		goto out;
	case KVM_SMCCC_FILTER_FWD_TO_USER:
		kvm_prepare_hypercall_exit(vcpu, func_id);
		return 0;
	default:
		WARN_RATELIMIT(1, "Unhandled SMCCC filter action: %d\n",
			       action);
		goto out;
	}

	switch (func_id) {
	case ARM_SMCCC_VERSION_FUNC_ID:
		val[0] = ARM_SMCCC_VERSION_1_1;
		break;
	case ARM_SMCCC_ARCH_FEATURES_FUNC_ID:
		feature = smccc_get_arg1(vcpu);
		switch (feature) {
		case ARM_SMCCC_ARCH_WORKAROUND_1:
			switch (arm64_get_spectre_v2_state()) {
			case SPECTRE_VULNERABLE:
				break;
			case SPECTRE_MITIGATED:
				val[0] = SMCCC_RET_SUCCESS;
				break;
			case SPECTRE_UNAFFECTED:
				val[0] = SMCCC_ARCH_WORKAROUND_RET_UNAFFECTED;
				break;
			}
			break;
		case ARM_SMCCC_ARCH_WORKAROUND_2:
			switch (arm64_get_spectre_v4_state()) {
			case SPECTRE_VULNERABLE:
				break;
			case SPECTRE_MITIGATED:
				/*
				 * SSBS everywhere: Indicate no firmware
				 * support, as the SSBS support will be
				 * indicated to the guest and the default is
				 * safe.
				 *
				 * Otherwise, expose a permanent mitigation
				 * to the guest, and hide SSBS so that the
				 * guest stays protected.
				 */
				if (kvm_has_feat(vcpu->kvm, ID_AA64PFR1_EL1,
						 SSBS, IMP))
					break;
				fallthrough;
			case SPECTRE_UNAFFECTED:
				val[0] = SMCCC_RET_NOT_REQUIRED;
				break;
			}
			break;
		case ARM_SMCCC_ARCH_WORKAROUND_3:
			switch (arm64_get_spectre_bhb_state()) {
			case SPECTRE_VULNERABLE:
				break;
			case SPECTRE_MITIGATED:
				val[0] = SMCCC_RET_SUCCESS;
				break;
			case SPECTRE_UNAFFECTED:
				val[0] = SMCCC_ARCH_WORKAROUND_RET_UNAFFECTED;
				break;
			}
			break;
		case ARM_SMCCC_HV_PV_TIME_FEATURES:
			if (test_bit(KVM_REG_ARM_STD_HYP_BIT_PV_TIME,
				     &smccc_feat->std_hyp_bmap))
				val[0] = SMCCC_RET_SUCCESS;
			break;
		}
		break;
	case ARM_SMCCC_HV_PV_TIME_FEATURES:
		val[0] = kvm_hypercall_pv_features(vcpu);
		break;
	case ARM_SMCCC_HV_PV_TIME_ST:
		gpa = kvm_init_stolen_time(vcpu);
		if (gpa != INVALID_GPA)
			val[0] = gpa;
		break;
	case ARM_SMCCC_VENDOR_HYP_CALL_UID_FUNC_ID:
		val[0] = ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_0;
		val[1] = ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_1;
		val[2] = ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_2;
		val[3] = ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_3;
		break;
	case ARM_SMCCC_VENDOR_HYP_KVM_FEATURES_FUNC_ID:
		val[0] = smccc_feat->vendor_hyp_bmap;
		break;
	case ARM_SMCCC_VENDOR_HYP_KVM_PTP_FUNC_ID:
		kvm_ptp_get_time(vcpu, val);
		break;
	case ARM_SMCCC_VENDOR_HYP_GPA_TO_HPA_FUNC_ID:
		kvm_gpa_to_hpa(vcpu, val);
		break;
	case ARM_SMCCC_VENDOR_HYP_OPENCCA_XSHM_FUNC_ID:
		return kvm_opencca_xshm_call(vcpu, val);
	case ARM_SMCCC_VENDOR_HYP_OPENCCA_CLIENT_GPA_TO_HPA_FUNC_ID:
		kvm_client_gpa_to_hpa(vcpu, val);
		break;
		case ARM_SMCCC_VENDOR_HYP_OPENCCA_CLIENT_GPA_EXTENTS_FUNC_ID:
			kvm_client_gpa_to_hpa_extents(vcpu, val);
			break;
	case ARM_SMCCC_TRNG_VERSION:
	case ARM_SMCCC_TRNG_FEATURES:
	case ARM_SMCCC_TRNG_GET_UUID:
	case ARM_SMCCC_TRNG_RND32:
	case ARM_SMCCC_TRNG_RND64:
		return kvm_trng_call(vcpu);
	default:
		return kvm_psci_call(vcpu);
	}

out:
	smccc_set_retval(vcpu, val[0], val[1], val[2], val[3]);
	return 1;
}

static const u64 kvm_arm_fw_reg_ids[] = {
	KVM_REG_ARM_PSCI_VERSION,
	KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_1,
	KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2,
	KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_3,
	KVM_REG_ARM_STD_BMAP,
	KVM_REG_ARM_STD_HYP_BMAP,
	KVM_REG_ARM_VENDOR_HYP_BMAP,
};

void kvm_arm_init_hypercalls(struct kvm *kvm)
{
	struct kvm_smccc_features *smccc_feat = &kvm->arch.smccc_feat;

	smccc_feat->std_bmap = KVM_ARM_SMCCC_STD_FEATURES;
	smccc_feat->std_hyp_bmap = KVM_ARM_SMCCC_STD_HYP_FEATURES;
	smccc_feat->vendor_hyp_bmap = KVM_ARM_SMCCC_VENDOR_HYP_FEATURES;

	mt_init(&kvm->arch.smccc_filter);
	kvm->arch.gpu_session = NULL;
}

void kvm_arm_teardown_hypercalls(struct kvm *kvm)
{
	pmthor_gpu_put_vm_session(kvm->arch.gpu_session);
	mtree_destroy(&kvm->arch.smccc_filter);
}

int kvm_arm_get_fw_num_regs(struct kvm_vcpu *vcpu)
{
	return kvm_is_realm(vcpu->kvm) ? 0 : ARRAY_SIZE(kvm_arm_fw_reg_ids);
}

int kvm_arm_copy_fw_reg_indices(struct kvm_vcpu *vcpu, u64 __user *uindices)
{
	int i;

	for (i = 0; i < kvm_arm_get_fw_num_regs(vcpu); i++) {
		if (put_user(kvm_arm_fw_reg_ids[i], uindices++))
			return -EFAULT;
	}

	return 0;
}

#define KVM_REG_FEATURE_LEVEL_MASK GENMASK(3, 0)

/*
 * Convert the workaround level into an easy-to-compare number, where higher
 * values mean better protection.
 */
static int get_kernel_wa_level(struct kvm_vcpu *vcpu, u64 regid)
{
	switch (regid) {
	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_1:
		switch (arm64_get_spectre_v2_state()) {
		case SPECTRE_VULNERABLE:
			return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_1_NOT_AVAIL;
		case SPECTRE_MITIGATED:
			return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_1_AVAIL;
		case SPECTRE_UNAFFECTED:
			return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_1_NOT_REQUIRED;
		}
		return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_1_NOT_AVAIL;
	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2:
		switch (arm64_get_spectre_v4_state()) {
		case SPECTRE_MITIGATED:
			/*
			 * As for the hypercall discovery, we pretend we
			 * don't have any FW mitigation if SSBS is there at
			 * all times.
			 */
			if (kvm_has_feat(vcpu->kvm, ID_AA64PFR1_EL1, SSBS, IMP))
				return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_NOT_AVAIL;
			fallthrough;
		case SPECTRE_UNAFFECTED:
			return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_NOT_REQUIRED;
		case SPECTRE_VULNERABLE:
			return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_NOT_AVAIL;
		}
		break;
	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_3:
		switch (arm64_get_spectre_bhb_state()) {
		case SPECTRE_VULNERABLE:
			return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_3_NOT_AVAIL;
		case SPECTRE_MITIGATED:
			return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_3_AVAIL;
		case SPECTRE_UNAFFECTED:
			return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_3_NOT_REQUIRED;
		}
		return KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_3_NOT_AVAIL;
	}

	return -EINVAL;
}

int kvm_arm_get_fw_reg(struct kvm_vcpu *vcpu, const struct kvm_one_reg *reg)
{
	struct kvm_smccc_features *smccc_feat = &vcpu->kvm->arch.smccc_feat;
	void __user *uaddr = (void __user *)(long)reg->addr;
	u64 val;

	switch (reg->id) {
	case KVM_REG_ARM_PSCI_VERSION:
		val = kvm_psci_version(vcpu);
		break;
	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_1:
	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2:
	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_3:
		val = get_kernel_wa_level(vcpu, reg->id) &
		      KVM_REG_FEATURE_LEVEL_MASK;
		break;
	case KVM_REG_ARM_STD_BMAP:
		val = READ_ONCE(smccc_feat->std_bmap);
		break;
	case KVM_REG_ARM_STD_HYP_BMAP:
		val = READ_ONCE(smccc_feat->std_hyp_bmap);
		break;
	case KVM_REG_ARM_VENDOR_HYP_BMAP:
		val = READ_ONCE(smccc_feat->vendor_hyp_bmap);
		break;
	default:
		return -ENOENT;
	}

	if (copy_to_user(uaddr, &val, KVM_REG_SIZE(reg->id)))
		return -EFAULT;

	return 0;
}

static int kvm_arm_set_fw_reg_bmap(struct kvm_vcpu *vcpu, u64 reg_id, u64 val)
{
	int ret = 0;
	struct kvm *kvm = vcpu->kvm;
	struct kvm_smccc_features *smccc_feat = &kvm->arch.smccc_feat;
	unsigned long *fw_reg_bmap, fw_reg_features;

	switch (reg_id) {
	case KVM_REG_ARM_STD_BMAP:
		fw_reg_bmap = &smccc_feat->std_bmap;
		fw_reg_features = KVM_ARM_SMCCC_STD_FEATURES;
		break;
	case KVM_REG_ARM_STD_HYP_BMAP:
		fw_reg_bmap = &smccc_feat->std_hyp_bmap;
		fw_reg_features = KVM_ARM_SMCCC_STD_HYP_FEATURES;
		break;
	case KVM_REG_ARM_VENDOR_HYP_BMAP:
		fw_reg_bmap = &smccc_feat->vendor_hyp_bmap;
		fw_reg_features = KVM_ARM_SMCCC_VENDOR_HYP_FEATURES;
		break;
	default:
		return -ENOENT;
	}

	/* Check for unsupported bit */
	if (val & ~fw_reg_features)
		return -EINVAL;

	mutex_lock(&kvm->arch.config_lock);

	if (kvm_vm_has_ran_once(kvm) && val != *fw_reg_bmap) {
		ret = -EBUSY;
		goto out;
	}

	WRITE_ONCE(*fw_reg_bmap, val);
out:
	mutex_unlock(&kvm->arch.config_lock);
	return ret;
}

int kvm_arm_set_fw_reg(struct kvm_vcpu *vcpu, const struct kvm_one_reg *reg)
{
	void __user *uaddr = (void __user *)(long)reg->addr;
	u64 val;
	int wa_level;

	if (KVM_REG_SIZE(reg->id) != sizeof(val))
		return -ENOENT;
	if (copy_from_user(&val, uaddr, KVM_REG_SIZE(reg->id)))
		return -EFAULT;

	switch (reg->id) {
	case KVM_REG_ARM_PSCI_VERSION: {
		bool wants_02;

		wants_02 = vcpu_has_feature(vcpu, KVM_ARM_VCPU_PSCI_0_2);

		switch (val) {
		case KVM_ARM_PSCI_0_1:
			if (wants_02)
				return -EINVAL;
			vcpu->kvm->arch.psci_version = val;
			return 0;
		case KVM_ARM_PSCI_0_2:
		case KVM_ARM_PSCI_1_0:
		case KVM_ARM_PSCI_1_1:
			if (!wants_02)
				return -EINVAL;
			vcpu->kvm->arch.psci_version = val;
			return 0;
		}
		break;
	}

	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_1:
	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_3:
		if (val & ~KVM_REG_FEATURE_LEVEL_MASK)
			return -EINVAL;

		if (get_kernel_wa_level(vcpu, reg->id) < val)
			return -EINVAL;

		return 0;

	case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2:
		if (val & ~(KVM_REG_FEATURE_LEVEL_MASK |
			    KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_ENABLED))
			return -EINVAL;

		/* The enabled bit must not be set unless the level is AVAIL. */
		if ((val & KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_ENABLED) &&
		    (val & KVM_REG_FEATURE_LEVEL_MASK) !=
			    KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_AVAIL)
			return -EINVAL;

		/*
		 * Map all the possible incoming states to the only two we
		 * really want to deal with.
		 */
		switch (val & KVM_REG_FEATURE_LEVEL_MASK) {
		case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_NOT_AVAIL:
		case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_UNKNOWN:
			wa_level =
				KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_NOT_AVAIL;
			break;
		case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_AVAIL:
		case KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_NOT_REQUIRED:
			wa_level =
				KVM_REG_ARM_SMCCC_ARCH_WORKAROUND_2_NOT_REQUIRED;
			break;
		default:
			return -EINVAL;
		}

		/*
		 * We can deal with NOT_AVAIL on NOT_REQUIRED, but not the
		 * other way around.
		 */
		if (get_kernel_wa_level(vcpu, reg->id) < wa_level)
			return -EINVAL;

		return 0;
	case KVM_REG_ARM_STD_BMAP:
	case KVM_REG_ARM_STD_HYP_BMAP:
	case KVM_REG_ARM_VENDOR_HYP_BMAP:
		return kvm_arm_set_fw_reg_bmap(vcpu, reg->id, val);
	default:
		return -ENOENT;
	}

	return -EINVAL;
}

int kvm_vm_smccc_has_attr(struct kvm *kvm, struct kvm_device_attr *attr)
{
	switch (attr->attr) {
	case KVM_ARM_VM_SMCCC_FILTER:
		return 0;
	default:
		return -ENXIO;
	}
}

int kvm_vm_smccc_set_attr(struct kvm *kvm, struct kvm_device_attr *attr)
{
	void __user *uaddr = (void __user *)attr->addr;

	switch (attr->attr) {
	case KVM_ARM_VM_SMCCC_FILTER:
		return kvm_smccc_set_filter(kvm, uaddr);
	default:
		return -ENXIO;
	}
}
