// SPDX-License-Identifier: GPL-2.0-only
/*
 * OpenCCA normal-VM cross-VM shared memory and doorbell coordination.
 *
 * The RMM xshm endpoint/event service is replaced by a KVM vendor HVC:
 *  - the provider VM pins its shared pool pages and offers them;
 *  - the borrower VM attaches the pool at a local IPA and the host installs
 *    Normal-WB Stage-2 mappings;
 *  - NOTIFY injects the peer VM's vgic SPI, ACK_ARM reports pending events.
 *
 * There is deliberately no ownership/generation/authorization model: all
 * participating VMs are trusted and the host only provides the sharing
 * mechanics.
 */
#include <linux/arm-smccc.h>
#include <linux/err.h>
#include <linux/gfp.h>
#include <linux/kvm_host.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <asm/kvm_mmu.h>
#include <asm/kvm_opencca.h>
#include <asm/kvm_pgtable.h>
#include <asm/kvm_emulate.h>
#include <kvm/arm_hypercalls.h>
#include <kvm/arm_vgic.h>

#define OPENCCA_XSHM pools
#define OPENCCA_XSHM_PAGES_MAX						\
	(32UL * 1024UL * 1024UL / PAGE_SIZE)

struct opencca_pool {
	struct list_head link;
	struct kvm *provider;
	u32 provider_vmid;
	u32 channel;
	u64 pages;
	kvm_pfn_t *pfns;
	/* Borrower mappings, torn down when either VM goes away. */
	struct list_head mappings;
};

struct opencca_mapping {
	struct list_head link;
	struct list_head pool_link;
	struct kvm *kvm;
	u64 gpa;
	u64 pages;
};

struct opencca_vm {
	struct list_head link;
	struct kvm *kvm;
	u32 vmid;
	u32 notify_irq;
	bool irq_bound;
	atomic_t pending[OPENCCA_XSHM_MAX_CHANNEL];
};

static DEFINE_MUTEX(opencca_lock);

static LIST_HEAD(opencca_vms);
static LIST_HEAD(opencca_pools);

static struct opencca_vm *opencca_vm_find(u32 vmid)
{
	struct opencca_vm *vm;

	list_for_each_entry(vm, &opencca_vms, link) {
		if (vm->vmid == vmid)
			return vm;
	}
	return NULL;
}

static struct opencca_vm *opencca_vm_from_kvm(struct kvm *kvm)
{
	struct opencca_vm *vm;

	list_for_each_entry(vm, &opencca_vms, link) {
		if (vm->kvm == kvm)
			return vm;
	}
	return NULL;
}

struct kvm *kvm_opencca_vm_kvm(u32 vmid)
{
	struct opencca_vm *vm;
	struct kvm *kvm = NULL;

	mutex_lock(&opencca_lock);
	vm = opencca_vm_find(vmid);
	if (vm && kvm_get_kvm_safe(vm->kvm))
		kvm = vm->kvm;
	mutex_unlock(&opencca_lock);
	return kvm;
}

int kvm_opencca_map_pages(struct kvm *kvm, u64 gpa, const kvm_pfn_t *pfns,
			  u64 pages)
{
	struct kvm_mmu_memory_cache cache = { .gfp_zero = __GFP_ZERO };
	struct kvm_s2_mmu *mmu = &kvm->arch.mmu;
	u64 i;
	int ret;

	for (i = 0; i < pages; i++) {
		ret = kvm_mmu_topup_memory_cache(&cache,
						 kvm_mmu_cache_min_pages(mmu));
		if (ret)
			goto out;

		write_lock(&kvm->mmu_lock);
		ret = kvm_pgtable_stage2_map(mmu->pgt, gpa + i * PAGE_SIZE,
					     PAGE_SIZE, PFN_PHYS(pfns[i]),
					     KVM_PGTABLE_PROT_RW, &cache, 0);
		write_unlock(&kvm->mmu_lock);
		if (ret)
			goto out;
	}

	kvm_flush_remote_tlbs(kvm);
out:
	kvm_mmu_free_memory_cache(&cache);
	return ret;
}
EXPORT_SYMBOL_GPL(kvm_opencca_map_pages);

static void opencca_unmap_pages(struct kvm *kvm, u64 gpa, u64 pages)
{
	struct kvm_s2_mmu *mmu = &kvm->arch.mmu;
	u64 i;

	for (i = 0; i < pages; i++) {
		write_lock(&kvm->mmu_lock);
		kvm_pgtable_stage2_unmap(mmu->pgt, gpa + i * PAGE_SIZE,
					 PAGE_SIZE);
		write_unlock(&kvm->mmu_lock);
	}
	kvm_flush_remote_tlbs(kvm);
}

static int opencca_register(struct kvm_vcpu *vcpu, u32 vmid, u64 *val)
{
	struct opencca_vm *vm;
	int ret = 0;

	if (vmid >= OPENCCA_XSHM_MAX_VMID)
		return -EINVAL;

	mutex_lock(&opencca_lock);
	vm = opencca_vm_from_kvm(vcpu->kvm);
	if (vm) {
		if (vm->vmid != vmid)
			ret = -EEXIST;
		goto out;
	}
	if (opencca_vm_find(vmid)) {
		ret = -EEXIST;
		goto out;
	}

	vm = kzalloc(sizeof(*vm), GFP_KERNEL);
	if (!vm) {
		ret = -ENOMEM;
		goto out;
	}
	vm->kvm = vcpu->kvm;
	vm->vmid = vmid;
	INIT_LIST_HEAD(&vm->link);
	list_add(&vm->link, &opencca_vms);

	val[0] = SMCCC_RET_SUCCESS;
	val[1] = OPENCCA_XSHM_CAP_MEMORY | OPENCCA_XSHM_CAP_EVENT_IRQ |
		 OPENCCA_XSHM_CAP_ACK_ARM;
	val[2] = OPENCCA_XSHM_MAX_CHANNEL;
	val[3] = PAGE_SIZE;
out:
	mutex_unlock(&opencca_lock);
	return ret;
}

static int opencca_irq_bind(struct kvm_vcpu *vcpu, u32 virq, u64 *val)
{
	struct opencca_vm *vm;
	int ret = 0;

	mutex_lock(&opencca_lock);
	vm = opencca_vm_from_kvm(vcpu->kvm);
	if (!vm) {
		ret = -ENODEV;
		goto out;
	}
	/* Only SPIs are supported for cross-VM notifications. */
	if (virq < VGIC_NR_PRIVATE_IRQS || virq >= 1020) {
		ret = -EINVAL;
		goto out;
	}
	vm->notify_irq = virq;
	vm->irq_bound = true;
	val[0] = SMCCC_RET_SUCCESS;
out:
	mutex_unlock(&opencca_lock);
	return ret;
}

static struct opencca_vm *opencca_peer(struct opencca_vm *vm, u32 channel,
				       u32 *target_channel)
{
	if (vm->vmid == 0) {
		/* Proxy channels are numbered by the client VMID. */
		*target_channel = channel;
		return opencca_vm_find(channel);
	}
	*target_channel = vm->vmid;
	return opencca_vm_find(0);
}

static int opencca_notify(struct kvm_vcpu *vcpu, u32 channel, u64 *val)
{
	struct opencca_vm *vm, *peer;
	u32 target_channel;
	int ret = 0;

	mutex_lock(&opencca_lock);
	vm = opencca_vm_from_kvm(vcpu->kvm);
	if (!vm) {
		ret = -ENODEV;
		goto out;
	}
	peer = opencca_peer(vm, channel, &target_channel);
	if (!peer) {
		ret = -ENODEV;
		goto out;
	}
	if (!peer->irq_bound) {
		ret = -EAGAIN;
		goto out;
	}
	if (target_channel >= OPENCCA_XSHM_MAX_CHANNEL) {
		ret = -EINVAL;
		goto out;
	}

	atomic_inc(&peer->pending[target_channel]);
	kvm_vgic_inject_irq(peer->kvm, NULL, peer->notify_irq, true, NULL);
	val[0] = SMCCC_RET_SUCCESS;
out:
	mutex_unlock(&opencca_lock);
	return ret;
}

static int opencca_ack_arm(struct kvm_vcpu *vcpu, u32 channel, u64 *val)
{
	struct opencca_vm *vm;
	int ret = 0;

	mutex_lock(&opencca_lock);
	vm = opencca_vm_from_kvm(vcpu->kvm);
	if (!vm) {
		ret = -ENODEV;
		goto out;
	}
	if (channel >= OPENCCA_XSHM_MAX_CHANNEL) {
		ret = -EINVAL;
		goto out;
	}
	/* Return 1 when a notification raced the caller's queue recheck. */
	val[0] = SMCCC_RET_SUCCESS;
	val[1] = atomic_xchg(&vm->pending[channel], 0) ? 1 : 0;
out:
	mutex_unlock(&opencca_lock);
	return ret;
}

static int opencca_pool_offer(struct kvm_vcpu *vcpu, u64 ipa, u64 pages,
			      u32 channel, u64 *val)
{
	struct opencca_pool *pool;
	struct opencca_vm *vm;
	kvm_pfn_t *pfns;
	u64 i;
	int ret = 0;

	if (!pages || pages > OPENCCA_XSHM_PAGES_MAX || (ipa & ~PAGE_MASK) ||
	    channel >= OPENCCA_XSHM_MAX_CHANNEL)
		return -EINVAL;

	pfns = kcalloc(pages, sizeof(*pfns), GFP_KERNEL);
	if (!pfns)
		return -ENOMEM;

	mutex_lock(&opencca_lock);
	vm = opencca_vm_from_kvm(vcpu->kvm);
	if (!vm) {
		ret = -ENODEV;
		goto out;
	}

	/* Pin the provider's pages for the lifetime of the pool. */
	for (i = 0; i < pages; i++) {
		bool writable;

		pfns[i] = gfn_to_pfn_prot(vcpu->kvm, (ipa >> PAGE_SHIFT) + i,
					  true, &writable);
		if (is_error_noslot_pfn(pfns[i])) {
			ret = -ENOMEM;
			goto out_release;
		}
	}

	pool = kzalloc(sizeof(*pool), GFP_KERNEL);
	if (!pool) {
		ret = -ENOMEM;
		goto out_release;
	}
	pool->provider = vcpu->kvm;
	pool->provider_vmid = vm->vmid;
	pool->channel = channel;
	pool->pages = pages;
	pool->pfns = pfns;
	INIT_LIST_HEAD(&pool->link);
	INIT_LIST_HEAD(&pool->mappings);
	list_add(&pool->link, &opencca_pools);

	val[0] = SMCCC_RET_SUCCESS;
	val[1] = pages;
	mutex_unlock(&opencca_lock);
	return 0;

out_release:
	while (i--)
		kvm_release_pfn_clean(pfns[i]);
out:
	mutex_unlock(&opencca_lock);
	kfree(pfns);
	return ret;
}

static struct opencca_pool *opencca_pool_find(u32 provider_vmid, u32 channel)
{
	struct opencca_pool *pool;

	list_for_each_entry(pool, &opencca_pools, link) {
		if (pool->provider_vmid == provider_vmid &&
		    pool->channel == channel)
			return pool;
	}
	return NULL;
}

static int opencca_pool_attach(struct kvm_vcpu *vcpu, u32 channel, u64 ipa,
			       u64 pages, u64 *val)
{
	struct opencca_mapping *mapping;
	struct opencca_pool *pool;
	struct opencca_vm *vm;
	u32 key;
	int ret = 0;

	if (!pages || (ipa & ~PAGE_MASK))
		return -EINVAL;

	mutex_lock(&opencca_lock);
	vm = opencca_vm_from_kvm(vcpu->kvm);
	if (!vm) {
		ret = -ENODEV;
		goto out;
	}
	/* Clients attach the proxy pool keyed by their own VMID. */
	key = vm->vmid == 0 ? channel : vm->vmid;
	pool = opencca_pool_find(0, key);
	if (!pool) {
		ret = -ENOENT;
		goto out;
	}
	if (pages > pool->pages || (ipa & ~PAGE_MASK)) {
		ret = -EINVAL;
		goto out;
	}

	mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
	if (!mapping) {
		ret = -ENOMEM;
		goto out;
	}

	ret = kvm_opencca_map_pages(vcpu->kvm, ipa, pool->pfns, pages);
	if (ret) {
		kfree(mapping);
		goto out;
	}

	mapping->kvm = vcpu->kvm;
	mapping->gpa = ipa;
	mapping->pages = pages;
	INIT_LIST_HEAD(&mapping->link);
	INIT_LIST_HEAD(&mapping->pool_link);
	list_add(&mapping->link, &pool->mappings);

	val[0] = SMCCC_RET_SUCCESS;
	val[1] = pages;
	val[2] = pool->channel;
out:
	mutex_unlock(&opencca_lock);
	return ret;
}

static int opencca_pool_status(struct kvm_vcpu *vcpu, u32 channel, u64 *val)
{
	struct opencca_pool *pool;
	struct opencca_vm *vm;
	u32 key;
	int ret = 0;

	mutex_lock(&opencca_lock);
	vm = opencca_vm_from_kvm(vcpu->kvm);
	if (!vm) {
		ret = -ENODEV;
		goto out;
	}
	key = vm->vmid == 0 ? channel : vm->vmid;
	pool = opencca_pool_find(0, key);
	if (!pool) {
		ret = -ENOENT;
		goto out;
	}
	val[0] = SMCCC_RET_SUCCESS;
	val[1] = pool->pages;
	val[2] = pool->channel;
out:
	mutex_unlock(&opencca_lock);
	return ret;
}

static void opencca_pool_free(struct opencca_pool *pool)
{
	struct opencca_mapping *mapping, *tmp;

	list_for_each_entry_safe(mapping, tmp, &pool->mappings, link) {
		list_del(&mapping->link);
		/*
		 * Do not touch the borrower's stage-2 page tables here: the
		 * borrower may be in the middle of its own MMU teardown, and
		 * unmapping it from the provider's teardown races that path.
		 * The mappings die with the borrower's page tables; the test
		 * flow destroys all VMs together. (Proxy must outlive Clients
		 * for a clean handover.)
		 */
		kfree(mapping);
	}

	if (pool->pfns) {
		u64 i;

		for (i = 0; i < pool->pages; i++)
			kvm_release_pfn_clean(pool->pfns[i]);
		kfree(pool->pfns);
	}
	list_del(&pool->link);
	kfree(pool);
}

int kvm_opencca_xshm_call(struct kvm_vcpu *vcpu, u64 *val)
{
	u32 cmd = smccc_get_arg1(vcpu);
	u64 a2 = smccc_get_arg2(vcpu);
	u64 a3 = smccc_get_arg3(vcpu);
	u64 a4 = vcpu_get_reg(vcpu, 4);
	int ret;

	val[0] = SMCCC_RET_NOT_SUPPORTED;

	switch (cmd) {
	case OPENCCA_XSHM_REGISTER:
		ret = opencca_register(vcpu, a2, val);
		break;
	case OPENCCA_XSHM_IRQ_BIND:
		ret = opencca_irq_bind(vcpu, a2, val);
		break;
	case OPENCCA_XSHM_NOTIFY:
		ret = opencca_notify(vcpu, a2, val);
		break;
	case OPENCCA_XSHM_ACK_ARM:
		ret = opencca_ack_arm(vcpu, a2, val);
		break;
	case OPENCCA_XSHM_POOL_OFFER:
		ret = opencca_pool_offer(vcpu, a2, a3, a4, val);
		break;
	case OPENCCA_XSHM_POOL_ATTACH:
		ret = opencca_pool_attach(vcpu, a2, a3, a4, val);
		break;
	case OPENCCA_XSHM_POOL_STATUS:
		ret = opencca_pool_status(vcpu, a2, val);
		break;
	default:
		return -ENOSYS;
	}

	if (ret)
		val[0] = ret;
	smccc_set_retval(vcpu, val[0], val[1], val[2], val[3]);
	return 1;
}

void kvm_opencca_vm_free(struct kvm *kvm)
{
	struct opencca_pool *pool, *ptmp;
	struct opencca_vm *vm;

	mutex_lock(&opencca_lock);

	/* Remove this VM from the registry first: cross-VM teardown must not
	 * touch a VM whose stage-2 page tables are already gone. */
	vm = opencca_vm_from_kvm(kvm);
	if (vm) {
		list_del(&vm->link);
		kfree(vm);
	}

	/* Borrower S2 teardown removes the alias. Keep the backing pinned
	 * across provider exit until the last borrower also exits. */
	list_for_each_entry_safe(pool, ptmp, &opencca_pools, link) {
		struct opencca_mapping *mapping, *next;

		list_for_each_entry_safe(mapping, next, &pool->mappings, link) {
			if (mapping->kvm != kvm)
				continue;
			list_del(&mapping->link);
			kfree(mapping);
		}
		if (pool->provider == kvm)
			pool->provider = NULL;
		if (!pool->provider && list_empty(&pool->mappings)) {
			opencca_pool_free(pool);
		}
	}
	mutex_unlock(&opencca_lock);
}
