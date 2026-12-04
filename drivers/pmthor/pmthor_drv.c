// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/interrupt.h>
#include <linux/clk.h>
#include <linux/vfio.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/eventfd.h>
#include <linux/irq.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/pagemap.h>
#include <linux/pmthor_gpu.h>
#include <linux/sched/mm.h>
#include <linux/xarray.h>
#include <linux/dma-mapping.h>
#include <linux/devfreq.h>
#include <linux/devfreq_cooling.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>
#include <linux/arm-smccc.h>
#include <linux/kvm.h>

#include "pmthor_drv.h"
#include <asm/rmi_smc.h>
#include <asm/sysreg.h>

#define VFIO_IRQ_CLEAN (1 << 6)

static DEFINE_MUTEX(pmthor_registry_lock);
static struct pmthor_device *pmthor_registered_gpu;

struct pmthor_gpu_session {
	struct xarray pfns;
	unsigned long pfn_count;
	unsigned int vm_refs;
	struct device *dev;
	struct pmthor_device *ptdev;
	struct mm_struct *owner_mm;
	phys_addr_t rd;
	u32 epoch;
	u32 resumed_from;
	u32 phase;
	u32 check_interval;
	u32 reset_interval;
	bool native;
	bool uncertain;
	bool retired;
	bool state_lost;
	bool file_open;
};

enum pmthor_native_phase {
	PMTHOR_NATIVE_UNUSED,
	PMTHOR_NATIVE_PARKED,
	PMTHOR_NATIVE_ACTIVE,
	PMTHOR_NATIVE_UNCERTAIN
};

static int pmthor_native_retire_locked(struct pmthor_gpu_session *session);

static void pmthor_device_free(struct kref *ref)
{
	kfree(container_of(ref, struct pmthor_device, refcount));
}

static void pmthor_device_put(void *data)
{
	struct pmthor_device *ptdev = data;

	kref_put(&ptdev->refcount, pmthor_device_free);
}

static struct pmthor_gpu_session *pmthor_session_alloc(struct pmthor_device *ptdev)
{
	struct pmthor_gpu_session *session;

	if (!try_module_get(THIS_MODULE))
		return NULL;
	session = kzalloc(sizeof(*session), GFP_KERNEL_ACCOUNT);
	if (!session) {
		module_put(THIS_MODULE);
		return NULL;
	}
	xa_init(&session->pfns);
	session->dev = get_device(ptdev->dev);
	session->ptdev = ptdev;
	session->owner_mm = current->mm;
	mmgrab(session->owner_mm);
	kref_get(&ptdev->refcount);
	return session;
}

static int pmthor_rmi_pm_call(struct pmthor_device *ptdev,
			     unsigned int operation, unsigned long argument,
			     unsigned long error, struct arm_smccc_res *output)
{
	struct arm_smccc_res res;

	arm_smccc_1_1_smc(SMC_RMI_OPENCCA_GPU_PM, operation, argument, error,
			  0, 0, 0, 0, &res);
	if (output)
		*output = res;
	if (res.a0 == RMI_SUCCESS)
		return 0;
	dev_err_ratelimited(ptdev->dev,
			    "pmthor: RMM GPU op %u argument=%lu failed status=%lu state=%lu\n",
			    operation, argument, res.a0, res.a1);
	return -EIO;
}

int pmthor_gpu_bind_vm(struct pmthor_gpu_session **vm_session)
{
	struct pmthor_device *ptdev;
	struct pmthor_gpu_session *session;
	int ret = -ENODEV;

	mutex_lock(&pmthor_registry_lock);
	ptdev = pmthor_registered_gpu;
	if (!ptdev)
		goto out_registry;

	mutex_lock(&ptdev->owner_lock);
	if (!ptdev->opened || ptdev->owner_mm != current->mm) {
		ret = -EPERM;
		goto out_owner;
	}
	session = ptdev->gpu_session;
	if (!session || (session->native &&
	    (session->phase != PMTHOR_NATIVE_ACTIVE || session->uncertain ||
	     session->retired || session->state_lost))) {
		ret = -EIO;
		goto out_owner;
	}
	if (*vm_session && *vm_session != session) {
		ret = -EPERM;
		goto out_owner;
	}
	if (!*vm_session) {
		session->vm_refs++;
		*vm_session = session;
	}
	ret = 0;

out_owner:
	mutex_unlock(&ptdev->owner_lock);
out_registry:
	mutex_unlock(&pmthor_registry_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(pmthor_gpu_bind_vm);

static int pmthor_gpu_quiesce_coordinated(struct pmthor_device *ptdev,
					 const char *reason, bool release)
{
	int ret = pmthor_rmi_pm_call(ptdev, release ? RMI_OPENCCA_GPU_RELEASE :
				    RMI_OPENCCA_GPU_RESET, 0, 0, NULL);

	if (!ret)
		dev_info(ptdev->dev, "pmthor: RMM hardware quiesced for %s\n", reason);
	return ret;
}

/* Caller has reset the GPU after both the device and all VMs stopped. */
static void pmthor_gpu_session_free(struct pmthor_device *ptdev,
				    struct pmthor_gpu_session *session)
{
	unsigned long pfn, released = 0;
	void *entry;

	lockdep_assert_held(&ptdev->owner_lock);
	if (!session)
		return;
	if (WARN_ON_ONCE(session->file_open || session->vm_refs))
		return;

	xa_for_each(&session->pfns, pfn, entry) {
		struct page *page = pfn_to_page(pfn);

		/* All accepted mappings have DMA address == raw HPA. The GPU
		 * has been reset and both device/VM owners are gone here.
		 */
		dma_unmap_page(session->dev, PFN_PHYS(pfn), PAGE_SIZE,
			       DMA_BIDIRECTIONAL);
		set_page_dirty_lock(page);
		put_page(page);
		if (!(++released % 1024))
			cond_resched();
	}
	xa_destroy(&session->pfns);
	dev_info(session->dev, "pmthor: released GPU page references=%lu\n",
		 released);
	if (ptdev->gpu_session == session) {
		ptdev->gpu_session = NULL;
		ptdev->owner_mm = NULL;
		ptdev->opened = false;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(ptdev->native_sessions); i++) {
		if (ptdev->native_sessions[i] == session)
			ptdev->native_sessions[i] = NULL;
	}
	mmdrop(session->owner_mm);
	put_device(session->dev);
	kfree(session);
	pmthor_device_put(ptdev);
	module_put(THIS_MODULE);
}

static void pmthor_gpu_session_release(struct pmthor_device *ptdev)
{
	pmthor_gpu_session_free(ptdev, ptdev->gpu_session);
}

void pmthor_gpu_put_vm_session(struct pmthor_gpu_session *session)
{
	struct pmthor_device *ptdev;
	int ret;

	if (!session)
		return;
	mutex_lock(&pmthor_registry_lock);
	ptdev = pmthor_registered_gpu;
	/* Active platform unbind is unsupported: retain pages fail-closed. */
	if (!ptdev || ptdev->dev != session->dev)
		goto out_registry;
	mutex_lock(&ptdev->owner_lock);
	if (session->native) {
		if (WARN_ON_ONCE(!session->vm_refs))
			goto out_owner;
		ret = pmthor_native_retire_locked(session);
		session->vm_refs--;
		if (ret)
			session->uncertain = true;
		if (!ret && !session->vm_refs && !session->file_open)
			pmthor_gpu_session_free(ptdev, session);
		goto out_owner;
	}
	if (WARN_ON_ONCE(ptdev->gpu_session != session || !session->vm_refs))
		goto out_owner;
	session->vm_refs--;
	if (!session->vm_refs) {
		/*
		 * A still-running VM could write GPU MMIO after device close.
		 * Reset again after the last VM is gone, before releasing HPAs.
		 * A failure leaves the session for a later open/reset to retry.
		 */
		ret = pmthor_gpu_quiesce_coordinated(ptdev, "last VM teardown", true);
		if (!ret && !ptdev->opened)
			pmthor_gpu_session_release(ptdev);
	}
out_owner:
	mutex_unlock(&ptdev->owner_lock);
out_registry:
	mutex_unlock(&pmthor_registry_lock);
}
EXPORT_SYMBOL_GPL(pmthor_gpu_put_vm_session);

int pmthor_gpu_track_pfn(struct pmthor_gpu_session **vm_session,
			 unsigned long pfn)
{
	struct pmthor_device *ptdev;
	struct pmthor_gpu_session *session;
	dma_addr_t dma_addr;
	int ret = -ENODEV;

	if (!pfn_valid(pfn) || PageReserved(pfn_to_page(pfn)))
		return -EINVAL;

	/* Registry lock keeps remove from freeing the device during lookup. */
	mutex_lock(&pmthor_registry_lock);
	ptdev = pmthor_registered_gpu;
	if (!ptdev)
		goto out_registry;

	mutex_lock(&ptdev->owner_lock);
	if (!ptdev->opened || ptdev->owner_mm != current->mm) {
		ret = -EPERM;
		goto out_owner;
	}
	session = ptdev->gpu_session;
	if (!session || (session->native &&
	    (session->phase != PMTHOR_NATIVE_ACTIVE || session->uncertain ||
	     session->retired || session->state_lost))) {
		ret = -EIO;
		goto out_owner;
	}
	if (*vm_session && *vm_session != session) {
		ret = -EPERM;
		goto out_owner;
	}
	if (!*vm_session) {
		session->vm_refs++;
		*vm_session = session;
	}

	/* Never repeat cache ownership transitions for a live GPU page. */
	if (xa_load(&session->pfns, pfn)) {
		ret = -EBUSY;
		goto out_owner;
	}

	/* Pinning a memfd page does not prepare it for noncoherent DMA.
	 * Map it before exposing its HPA and retain that mapping until reset.
	 * The raw-HPA ABI cannot represent an IOMMU or bounce-buffer address.
	 */
	dma_addr = dma_map_page(session->dev, pfn_to_page(pfn), 0, PAGE_SIZE,
				DMA_BIDIRECTIONAL);
	if (dma_mapping_error(session->dev, dma_addr)) {
		ret = -EIO;
		goto out_owner;
	}
	if (dma_addr != PFN_PHYS(pfn)) {
		dma_unmap_page(session->dev, dma_addr, PAGE_SIZE, DMA_BIDIRECTIONAL);
		ret = -EOPNOTSUPP;
		goto out_owner;
	}

	ret = xa_insert(&session->pfns, pfn, xa_mk_value(1),
			GFP_KERNEL_ACCOUNT);
	if (!ret)
		session->pfn_count++;
	else
		dma_unmap_page(session->dev, dma_addr, PAGE_SIZE, DMA_BIDIRECTIONAL);

out_owner:
	mutex_unlock(&ptdev->owner_lock);
out_registry:
	mutex_unlock(&pmthor_registry_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(pmthor_gpu_track_pfn);

static bool pmthor_irq_stats;
module_param_named(irq_stats, pmthor_irq_stats, bool, 0644);
MODULE_PARM_DESC(irq_stats,
		 "Collect low-overhead pmthor IRQ forwarding timing stats");

static void pmthor_irq_stats_reset_locked(struct pmthor_irq *irq)
{
	if (!pmthor_irq_stats)
		return;

	memset(&irq->stats, 0, sizeof(irq->stats));
}

static void pmthor_irq_stats_dump_snapshot(struct pmthor_irq *irq,
					   const struct pmthor_irq_stats *stats)
{
	u64 avg_ns = 0;

	if (!pmthor_irq_stats)
		return;

	if (stats->masked_samples)
		avg_ns = div64_u64(stats->masked_total_ns,
				   stats->masked_samples);

	pr_info("pmthor: [MZH][PMTHOR_IRQ_STATS] label=%s signals=%llu unmask_events=%llu masked_samples=%llu unmask_without_signal=%llu ignored=%llu enable_calls=%llu disable_calls=%llu masked_avg_ns=%llu masked_max_ns=%llu pending=%u\n",
		irq->label, stats->signals, stats->unmask_events,
		stats->masked_samples, stats->unmask_without_signal,
		stats->ignored, stats->enable_calls, stats->disable_calls,
		avg_ns, stats->masked_max_ns, stats->signal_pending);
}

static void pmthor_irq_enable_locked(struct pmthor_irq *irq)
{
	if (!irq->enabled) {
		enable_irq(irq->irq);
		irq->enabled = true;
		if (pmthor_irq_stats)
			irq->stats.enable_calls++;
	}
}

static void pmthor_irq_disable_locked(struct pmthor_irq *irq)
{
	if (irq->enabled) {
		disable_irq_nosync(irq->irq);
		irq->enabled = false;
		if (pmthor_irq_stats)
			irq->stats.disable_calls++;
	}
}

static void pmthor_irq_release_trigger(struct pmthor_irq *irq)
{
	struct eventfd_ctx *trigger;
	struct pmthor_irq_stats stats;
	bool dump_stats = false;
	unsigned long flags;

	spin_lock_irqsave(&irq->lock, flags);
	trigger = irq->trigger;
	irq->trigger = NULL;
	irq->masked = false;
	if (trigger && pmthor_irq_stats) {
		stats = irq->stats;
		dump_stats = true;
	}
	pmthor_irq_disable_locked(irq);
	spin_unlock_irqrestore(&irq->lock, flags);

	if (!trigger) {
		synchronize_irq(irq->irq);
		return;
	}

	synchronize_irq(irq->irq);

	if (dump_stats)
		pmthor_irq_stats_dump_snapshot(irq, &stats);
	pr_debug("pmthor: irq %s trigger fd cleared\n", irq->label);
	eventfd_ctx_put(trigger);
}

static void pmthor_irq_release_session(struct pmthor_irq *irq)
{
	vfio_virqfd_disable(&irq->mask);
	vfio_virqfd_disable(&irq->unmask);
	pmthor_irq_release_trigger(irq);
}

static void pmthor_irq_detach_all(struct pmthor_device *ptdev)
{
	struct pmthor_irq *irqs[3] = { &ptdev->job_irq, &ptdev->mmu_irq,
				       &ptdev->gpu_irq };

	for (int i = 0; i < 3; i++) {
		if (irqs[i]->irq >= 0)
			pmthor_irq_release_session(irqs[i]);
	}
}

static int pmthor_vfio_irq_release_session(struct pmthor_device *ptdev)
{
	pmthor_irq_detach_all(ptdev);
	return pmthor_gpu_quiesce_coordinated(ptdev, "session release",
					     !ptdev->gpu_session || !ptdev->gpu_session->vm_refs);
}

static void pmthor_native_clear_owner(struct pmthor_gpu_session *session)
{
	struct pmthor_device *ptdev = session->ptdev;

	if (ptdev->gpu_session != session)
		return;
	ptdev->gpu_session = NULL;
	ptdev->owner_mm = NULL;
	ptdev->opened = false;
}

static int pmthor_native_smc_locked(struct pmthor_gpu_session *session,
				     struct kvm_arm_gpu_context *request)
{
	struct arm_smccc_res reply;
	unsigned int selector = request->action == KVM_ARM_GPU_CONTEXT_QUERY ?
		request->selector : request->check_interval;
	unsigned long packed = (unsigned long)request->epoch << 32U;
	u32 status, phase;

	lockdep_assert_held(&session->ptdev->owner_lock);
	packed |= request->action | ((unsigned long)selector << 8U) |
		  ((unsigned long)request->reset_interval << 16U);
	arm_smccc_1_1_smc(SMC_RMI_OPENCCA_GPU_PM, RMI_OPENCCA_GPU_NATIVE_CONTEXT,
			  session->rd, packed, 0, 0, 0, 0, &reply);
	status = reply.a1 & 255UL;
	phase = (reply.a1 >> 8U) & 255UL;
	if ((reply.a0 != RMI_SUCCESS && reply.a0 != RMI_ERROR_INPUT) ||
	    (reply.a1 & ~0x1ffffUL) || status > 6U || phase > PMTHOR_NATIVE_UNCERTAIN ||
	    reply.a2 > U32_MAX || ((reply.a0 == RMI_SUCCESS) != (status == 0U)) ||
	    (reply.a0 == RMI_SUCCESS && request->action != KVM_ARM_GPU_CONTEXT_RETIRE &&
	     (!reply.a2 || phase == PMTHOR_NATIVE_UNUSED)) ||
	    (reply.a0 == RMI_SUCCESS && request->action == KVM_ARM_GPU_CONTEXT_RETIRE &&
	     (reply.a2 || phase != PMTHOR_NATIVE_UNUSED)) ||
	    (reply.a0 == RMI_SUCCESS && request->action == KVM_ARM_GPU_CONTEXT_RESUME &&
	     phase != PMTHOR_NATIVE_ACTIVE) ||
	    (reply.a0 == RMI_SUCCESS &&
	     (request->action == KVM_ARM_GPU_CONTEXT_PARK ||
	      request->action == KVM_ARM_GPU_CONTEXT_RECOVER) && phase != PMTHOR_NATIVE_PARKED)) {
		session->uncertain = true;
		request->status = 255U;
		request->phase = PMTHOR_NATIVE_UNCERTAIN;
		request->epoch = session->epoch;
		return -EPROTO;
	}
	request->status = status;
	request->phase = phase;
	request->epoch = reply.a2;
	request->flags = (reply.a1 >> 16U) & KVM_ARM_GPU_CONTEXT_LOST;
	request->value = reply.a3;
	if (reply.a2) {
		session->epoch = reply.a2;
		session->phase = phase;
		session->state_lost |= request->flags & KVM_ARM_GPU_CONTEXT_LOST;
		session->uncertain = phase == PMTHOR_NATIVE_UNCERTAIN;
	}
	if (session->state_lost)
		request->flags |= KVM_ARM_GPU_CONTEXT_LOST;
	switch (status) {
	case 0: return 0;
	case 1: return -EINVAL;
	case 2: return -ESTALE;
	case 3: return -EBUSY;
	case 4: return -EOPNOTSUPP;
	case 5: return -EIO;
	case 6: return -EOVERFLOW;
	default: return -EPROTO;
	}
}

static int pmthor_native_retire_locked(struct pmthor_gpu_session *session)
{
	struct pmthor_device *ptdev = session->ptdev;
	struct kvm_arm_gpu_context request = {
		.version = KVM_ARM_GPU_CONTEXT_VERSION,
		.action = KVM_ARM_GPU_CONTEXT_QUERY,
	};
	int ret;

	if (session->retired)
		return 0;
	/* A last-VM failure retains pins, but the RD can later be retired by
	 * RMM teardown. Never query a possibly recycled RD from an old fd.
	 */
	if (!session->vm_refs)
		return -EIO;
	if (ptdev->removing)
		return -ENODEV;
	if (ptdev->gpu_session == session)
		pmthor_irq_detach_all(ptdev);
	ret = pmthor_native_smc_locked(session, &request);
	if (ret) {
		/* A failed initial CREATE cannot have exposed RAM or MMIO. Its
		 * parked metadata, if any, is also retired by RMM RD destruction.
		 */
		if (!session->epoch && !session->pfn_count && !session->file_open &&
		    (ret == -EINVAL || ret == -EOPNOTSUPP)) {
			session->retired = true;
			pmthor_native_clear_owner(session);
			return 0;
		}
		return ret;
	}
	if (session->phase == PMTHOR_NATIVE_ACTIVE || session->phase == PMTHOR_NATIVE_UNCERTAIN) {
		if (ptdev->gpu_session && ptdev->gpu_session != session)
			return -EPROTO;
		request = (struct kvm_arm_gpu_context) {
			.version = KVM_ARM_GPU_CONTEXT_VERSION,
			.action = KVM_ARM_GPU_CONTEXT_RECOVER,
			.epoch = session->epoch,
		};
		ret = pmthor_native_smc_locked(session, &request);
		if (ret)
			return ret;
	}
	if (session->phase != PMTHOR_NATIVE_PARKED)
		return -EPROTO;
	pmthor_native_clear_owner(session);
	request = (struct kvm_arm_gpu_context) {
		.version = KVM_ARM_GPU_CONTEXT_VERSION,
		.action = KVM_ARM_GPU_CONTEXT_RETIRE,
		.epoch = session->epoch,
	};
	ret = pmthor_native_smc_locked(session, &request);
	if (!ret) {
		session->retired = true;
		session->phase = PMTHOR_NATIVE_UNUSED;
	}
	return ret;
}

bool pmthor_gpu_session_native(struct pmthor_gpu_session *session)
{
	return session && session->native;
}
EXPORT_SYMBOL_GPL(pmthor_gpu_session_native);

int pmthor_gpu_prepare_vm_release(struct pmthor_gpu_session *session)
{
	struct pmthor_device *ptdev;
	int ret = 0;

	if (!session || !session->native)
		return 0;
	ptdev = session->ptdev;
	mutex_lock(&pmthor_registry_lock);
	mutex_lock(&ptdev->owner_lock);
	ret = pmthor_native_retire_locked(session);
	mutex_unlock(&ptdev->owner_lock);
	mutex_unlock(&pmthor_registry_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(pmthor_gpu_prepare_vm_release);

int pmthor_gpu_native_context(struct pmthor_gpu_session **vm_session,
			      phys_addr_t rd, struct kvm_arm_gpu_context *request)
{
	struct pmthor_gpu_session *session;
	struct pmthor_device *ptdev;
	unsigned int slot;
	u32 previous_epoch;
	bool allocated = false;
	int ret = -ENODEV;

	BUILD_BUG_ON(sizeof(*request) != 64U);
	if (!rd || !IS_ALIGNED(rd, PAGE_SIZE) || !current->mm ||
	    request->version != KVM_ARM_GPU_CONTEXT_VERSION ||
	    request->action > KVM_ARM_GPU_CONTEXT_RECOVER ||
	    request->status || request->phase || request->flags || request->value ||
	    request->reserved0 || request->reserved[0] || request->reserved[1])
		return -EINVAL;
	if (request->action == KVM_ARM_GPU_CONTEXT_CREATE) {
		if (request->epoch || request->selector || !request->check_interval ||
		    request->check_interval > 255U || !request->reset_interval ||
		    request->reset_interval > 255U)
			return -EINVAL;
	} else if (request->check_interval || request->reset_interval ||
		   (request->action == KVM_ARM_GPU_CONTEXT_QUERY ? request->selector > 11U :
								 request->selector != 0U)) {
		return -EINVAL;
	}
	mutex_lock(&pmthor_registry_lock);
	ptdev = pmthor_registered_gpu;
	if (!ptdev)
		goto out_registry;
	mutex_lock(&ptdev->owner_lock);
	session = *vm_session;
	if (ptdev->removing)
		goto out_owner;
	if (session && (!session->native || session->ptdev != ptdev ||
			 session->rd != rd || !session->vm_refs || session->owner_mm != current->mm)) {
		ret = -EPERM;
		goto out_owner;
	}
	if (!session) {
		if (request->action != KVM_ARM_GPU_CONTEXT_CREATE) {
			ret = -ENOENT;
			goto out_owner;
		}
		if (ptdev->gpu_session && !ptdev->gpu_session->native) {
			if (ptdev->opened || ptdev->gpu_session->vm_refs) {
				ret = -EBUSY;
				goto out_owner;
			}
			ret = pmthor_gpu_quiesce_coordinated(ptdev, "native reserve", true);
			if (ret)
				goto out_owner;
			pmthor_gpu_session_release(ptdev);
		}
		for (slot = 0; slot < ARRAY_SIZE(ptdev->native_sessions); slot++) {
			if (!ptdev->native_sessions[slot])
				break;
		}
		if (slot == ARRAY_SIZE(ptdev->native_sessions)) {
			ret = -ENOSPC;
			goto out_owner;
		}
		session = pmthor_session_alloc(ptdev);
		if (!session) {
			ret = -ENOMEM;
			goto out_owner;
		}
		session->native = true;
		session->rd = rd;
		session->vm_refs = 1;
		session->check_interval = request->check_interval;
		session->reset_interval = request->reset_interval;
		ptdev->native_sessions[slot] = session;
		*vm_session = session;
		allocated = true;
	}
	if (session->retired) {
		ret = -ENODEV;
		goto out_owner;
	}
	if (request->action == KVM_ARM_GPU_CONTEXT_CREATE) {
		if (request->check_interval != session->check_interval ||
		    request->reset_interval != session->reset_interval) {
			ret = -EINVAL;
			goto out_owner;
		}
	} else if (request->action != KVM_ARM_GPU_CONTEXT_QUERY &&
		   (!request->epoch || (request->epoch != session->epoch &&
		    !(request->action == KVM_ARM_GPU_CONTEXT_RESUME &&
		      request->epoch == session->resumed_from)))) {
		ret = -ESTALE;
		goto out_owner;
	}
	if (request->action == KVM_ARM_GPU_CONTEXT_RESUME) {
		if ((ptdev->gpu_session && ptdev->gpu_session != session) ||
		    (session->file_open && session->phase != PMTHOR_NATIVE_ACTIVE)) {
			ret = -EBUSY;
			goto out_owner;
		}
		/* Reserve the physical session before an action that may succeed
		 * even if its reply is malformed. Keep this reservation on doubt.
		 */
		ptdev->gpu_session = session;
		ptdev->owner_mm = session->owner_mm;
	}
	if ((request->action == KVM_ARM_GPU_CONTEXT_PARK ||
	     request->action == KVM_ARM_GPU_CONTEXT_RECOVER) && ptdev->gpu_session == session)
		pmthor_irq_detach_all(ptdev);
	previous_epoch = session->epoch;
	ret = pmthor_native_smc_locked(session, request);
	if (!ret && request->action == KVM_ARM_GPU_CONTEXT_RESUME &&
	    session->epoch != previous_epoch)
		session->resumed_from = previous_epoch;
	if (!ret && request->action == KVM_ARM_GPU_CONTEXT_RETIRE) {
		session->retired = true;
		session->phase = PMTHOR_NATIVE_UNUSED;
		pmthor_native_clear_owner(session);
	} else if (!session->uncertain && session->phase == PMTHOR_NATIVE_PARKED) {
		if (ptdev->gpu_session == session)
			pmthor_irq_detach_all(ptdev);
		pmthor_native_clear_owner(session);
	}
	if (ret && allocated && !session->epoch && !session->uncertain &&
	    !session->pfn_count && !session->file_open) {
		session->vm_refs = 0;
		*vm_session = NULL;
		pmthor_gpu_session_free(ptdev, session);
	}
out_owner:
	mutex_unlock(&ptdev->owner_lock);
out_registry:
	mutex_unlock(&pmthor_registry_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(pmthor_gpu_native_context);

static int pmthor_vfio_irq_cleanup(struct pmthor_device *ptdev)
{
	struct pmthor_irq *irqs[3] = { &ptdev->job_irq, &ptdev->mmu_irq,
				       &ptdev->gpu_irq };

	int ret = pmthor_vfio_irq_release_session(ptdev);

	for (int i = 0; i < 3; i++) {
		if (irqs[i]->irq >= 0) {
			free_irq(irqs[i]->irq, irqs[i]);
			irqs[i]->irq = -1;
		}
		kfree(irqs[i]->name);
		irqs[i]->name = NULL;
	}
	return ret;
}

int pmthor_clk_init(struct pmthor_device *ptdev)
{
	ptdev->clks.core = devm_clk_get(ptdev->dev, NULL);
	if (IS_ERR(ptdev->clks.core))
		return dev_err_probe(ptdev->dev, PTR_ERR(ptdev->clks.core),
				     "get 'core' clock failed");

	ptdev->clks.stacks = devm_clk_get_optional(ptdev->dev, "stacks");
	if (IS_ERR(ptdev->clks.stacks))
		return dev_err_probe(ptdev->dev, PTR_ERR(ptdev->clks.stacks),
				     "get 'stacks' clock failed");

	ptdev->clks.coregroup = devm_clk_get_optional(ptdev->dev, "coregroup");
	if (IS_ERR(ptdev->clks.coregroup))
		return dev_err_probe(ptdev->dev, PTR_ERR(ptdev->clks.coregroup),
				     "get 'coregroup' clock failed");

	pr_info("clock rate = %lu\n", clk_get_rate(ptdev->clks.core));

	return 0;
}

static int pmthor_devfreq_target(struct device *dev, unsigned long *freq,
				 u32 flags)
{
	struct pmthor_device *ptdev = dev_get_drvdata(dev);
	struct dev_pm_opp *opp;
	int ret;

	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	*freq = dev_pm_opp_get_freq(opp);
	dev_pm_opp_put(opp);

	/* Serialize rate changes with owner teardown and hardware reset. */
	mutex_lock(&ptdev->owner_lock);
	ret = ptdev->clks_enabled ?
		pmthor_rmi_pm_call(ptdev, RMI_OPENCCA_GPU_OPP_BEGIN, *freq, 0, NULL) : -ENODEV;
	if (!ret) {
		ret = dev_pm_opp_set_rate(dev, *freq);
		ret = pmthor_rmi_pm_call(ptdev, RMI_OPENCCA_GPU_OPP_END,
					 *freq, ret != 0, NULL) ? -EIO : ret;
	}
	mutex_unlock(&ptdev->owner_lock);
	return ret;
}

static void pmthor_cooling_unregister(void *data)
{
	devfreq_cooling_unregister(data);
}

static void pmthor_clks_disable(void *data)
{
	struct pmthor_device *ptdev = data;

	mutex_lock(&ptdev->owner_lock);
	if (!ptdev->clks_enabled)
		goto out;
	if (pmthor_rmi_pm_call(ptdev, RMI_OPENCCA_GPU_POWER_OFF, 0, 0, NULL)) {
		dev_err(ptdev->dev, "pmthor: retaining clocks after rejected power-off\n");
		goto out;
	}
	clk_disable_unprepare(ptdev->clks.coregroup);
	clk_disable_unprepare(ptdev->clks.stacks);
	clk_disable_unprepare(ptdev->clks.core);
	ptdev->clks_enabled = false;
out:
	mutex_unlock(&ptdev->owner_lock);
}

static int pmthor_clks_enable(struct pmthor_device *ptdev)
{
	int ret;

	ret = clk_prepare_enable(ptdev->clks.core);
	if (ret)
		return ret;
	ret = clk_prepare_enable(ptdev->clks.stacks);
	if (ret)
		goto disable_core;
	ret = clk_prepare_enable(ptdev->clks.coregroup);
	if (ret)
		goto disable_stacks;
	ptdev->clks_enabled = true;
	ret = pmthor_rmi_pm_call(ptdev, RMI_OPENCCA_GPU_POWER_ON, 0, 0, NULL);
	if (ret)
		return ret;
	return devm_add_action_or_reset(ptdev->dev, pmthor_clks_disable, ptdev);

disable_stacks:
	clk_disable_unprepare(ptdev->clks.stacks);
disable_core:
	clk_disable_unprepare(ptdev->clks.core);
	return ret;
}

static void pmthor_supplies_release(void *data)
{
	struct pmthor_device *ptdev = data;

	if (ptdev->clks_enabled)
		return;
	if (ptdev->sram_supply) {
		regulator_disable(ptdev->sram_supply);
		regulator_put(ptdev->sram_supply);
	}
	dev_pm_opp_put_regulators(ptdev->opp_regulators);
}

static int pmthor_devfreq_init(struct pmthor_device *ptdev)
{
	/* SRAM is coupled to mali for voltage changes, but needs its own enable
	 * reference, as in the native Panthor driver. Retain both until remove.
	 */
	static const char * const supplies[] = { "mali", NULL };
	struct device *dev = ptdev->dev;
	struct devfreq_dev_profile *profile;
	struct thermal_cooling_device *cooling;
	struct dev_pm_opp *opp;
	unsigned long freq = clk_get_rate(ptdev->clks.core);
	int ret;

	ret = dev_pm_opp_set_regulators(dev, supplies);
	if (ret < 0)
		return ret;
	ptdev->opp_regulators = ret;
	ptdev->sram_supply = regulator_get_optional(dev, "sram");
	if (IS_ERR(ptdev->sram_supply)) {
		ret = PTR_ERR(ptdev->sram_supply);
		ptdev->sram_supply = NULL;
		if (ret != -ENODEV) {
			dev_pm_opp_put_regulators(ptdev->opp_regulators);
			return ret;
		}
	} else {
		ret = regulator_enable(ptdev->sram_supply);
		if (ret) {
			regulator_put(ptdev->sram_supply);
			dev_pm_opp_put_regulators(ptdev->opp_regulators);
			return ret;
		}
	}
	ret = devm_add_action_or_reset(dev, pmthor_supplies_release, ptdev);
	if (ret)
		return ret;
	ret = devm_pm_opp_of_add_table(dev);
	if (ret)
		return ret;

	opp = devfreq_recommended_opp(dev, &freq, 0);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	freq = dev_pm_opp_get_freq(opp);
	mutex_lock(&ptdev->owner_lock);
	ret = pmthor_rmi_pm_call(ptdev, RMI_OPENCCA_GPU_OPP_BEGIN, freq, 0, NULL);
	if (!ret) {
		ret = dev_pm_opp_set_opp(dev, opp);
		ret = pmthor_rmi_pm_call(ptdev, RMI_OPENCCA_GPU_OPP_END,
					 freq, ret != 0, NULL) ? -EIO : ret;
	}
	mutex_unlock(&ptdev->owner_lock);
	dev_pm_opp_put(opp);
	if (ret)
		return ret;
	/* Enable clocks after supplies, before registering rate-changing
	 * callbacks. Reverse devres cleanup then has the same safe order.
	 */
	ret = pmthor_clks_enable(ptdev);
	if (ret)
		return ret;

	profile = devm_kzalloc(dev, sizeof(*profile), GFP_KERNEL);
	if (!profile)
		return -ENOMEM;
	profile->initial_freq = freq;
	profile->target = pmthor_devfreq_target;
	/* Actual scheduler utilization lives in the Proxy. Provide explicit OPP
	 * control, not fabricated busy counters for an ondemand governor.
	 */
	ptdev->devfreq = devm_devfreq_add_device(dev, profile,
					       DEVFREQ_GOV_USERSPACE, NULL);
	if (IS_ERR(ptdev->devfreq))
		return PTR_ERR(ptdev->devfreq);
	ret = devm_devfreq_register_opp_notifier(dev, ptdev->devfreq);
	if (ret)
		return ret;

	if (IS_ENABLED(CONFIG_DEVFREQ_THERMAL)) {
		cooling = of_devfreq_cooling_register(dev->of_node, ptdev->devfreq);
		if (IS_ERR(cooling))
			return PTR_ERR(cooling);
		ret = devm_add_action_or_reset(dev, pmthor_cooling_unregister, cooling);
		if (ret)
			return ret;
	}

	dev_info(dev, "pmthor: userspace OPP control ready, initial_hz=%lu actual_hz=%lu\n",
		 freq, clk_get_rate(ptdev->clks.core));
	return 0;
}

/* ====================== IRQ 基础操作 ====================== */

static void pmthor_mask(struct pmthor_irq *irq)
{
	unsigned long flags;

	spin_lock_irqsave(&irq->lock, flags);
	irq->masked = true;
	pmthor_irq_disable_locked(irq);
	spin_unlock_irqrestore(&irq->lock, flags);
}

static void pmthor_unmask(struct pmthor_irq *irq)
{
	unsigned long flags;
	u64 now = 0, delta;

	spin_lock_irqsave(&irq->lock, flags);
	if (pmthor_irq_stats) {
		now = ktime_get_ns();
		irq->stats.unmask_events++;
		if (irq->stats.signal_pending) {
			delta = now - irq->stats.last_signal_ns;
			irq->stats.masked_samples++;
			irq->stats.masked_total_ns += delta;
			if (delta > irq->stats.masked_max_ns)
				irq->stats.masked_max_ns = delta;
			irq->stats.signal_pending = false;
		} else {
			irq->stats.unmask_without_signal++;
		}
	}
	if (irq->trigger) {
		irq->masked = false;
		pmthor_irq_enable_locked(irq);
	}
	spin_unlock_irqrestore(&irq->lock, flags);
}

static int pmthor_mask_handler(void *opaque, void *unused)
{
	pmthor_mask(opaque);
	return 0;
}
static int pmthor_unmask_handler(void *opaque, void *unused)
{
	pmthor_unmask(opaque);
	return 0;
}

static irqreturn_t pmthor_automasked_irq_handler(int irq, void *dev_id)
{
	struct pmthor_irq *irq_ctx = dev_id;
	struct eventfd_ctx *trigger = NULL;
	unsigned long flags;

	spin_lock_irqsave(&irq_ctx->lock, flags);
	if (irq_ctx->trigger && !irq_ctx->masked) {
		pmthor_irq_disable_locked(irq_ctx);
		irq_ctx->masked = true;
		trigger = irq_ctx->trigger;
		if (pmthor_irq_stats) {
			irq_ctx->stats.signals++;
			irq_ctx->stats.last_signal_ns = ktime_get_ns();
			irq_ctx->stats.signal_pending = true;
		}
	} else if (pmthor_irq_stats) {
		irq_ctx->stats.ignored++;
	}
	spin_unlock_irqrestore(&irq_ctx->lock, flags);

	if (trigger)
		eventfd_signal(trigger);

	return IRQ_HANDLED;
}

/* ====================== VFIO 风格设置接口 ====================== */

static int pmthor_set_trigger(struct pmthor_irq *irq, int fd)
{
	struct eventfd_ctx *trigger;
	unsigned long flags;

	pmthor_irq_release_trigger(irq);

	if (fd < 0)
		return 0;

	trigger = eventfd_ctx_fdget(fd);
	if (IS_ERR(trigger))
		return PTR_ERR(trigger);

	pr_debug("pmthor: irq %s trigger fd installed\n", irq->label);

	spin_lock_irqsave(&irq->lock, flags);
	irq->trigger = trigger;
	irq->masked = false;
	pmthor_irq_stats_reset_locked(irq);
	pmthor_irq_enable_locked(irq);
	spin_unlock_irqrestore(&irq->lock, flags);

	return 0;
}

static int pmthor_set_irq_mask(struct pmthor_irq *irq, int fd)
{
	if (fd >= 0) {
		pr_debug("pmthor: irq %s mask fd installed\n", irq->label);
		return vfio_virqfd_enable(irq, pmthor_mask_handler, NULL, NULL,
					  &irq->mask, fd);
	}

	if (fd < 0) {
		pr_debug("pmthor: irq %s mask fd cleared\n", irq->label);
		vfio_virqfd_disable(&irq->mask);
	}

	return 0;
}

static int pmthor_set_irq_unmask(struct pmthor_irq *irq, int fd)
{
	if (fd >= 0) {
		pr_debug("pmthor: irq %s unmask fd installed\n", irq->label);
		return vfio_virqfd_enable(irq, pmthor_unmask_handler, NULL,
					  NULL, &irq->unmask, fd);
	}

	if (fd < 0) {
		pr_debug("pmthor: irq %s unmask fd cleared\n", irq->label);
		vfio_virqfd_disable(&irq->unmask);
	}

	return 0;
}

/* ====================== IOCTL 处理 ====================== */

static long pmthor_misc_ioctl_locked(struct pmthor_gpu_session *session,
				    unsigned int cmd, unsigned long arg)
{
	struct pmthor_device *ptdev = session->ptdev;
	struct vfio_irq_set hdr;
	struct pmthor_irq *irq;
	int32_t fd = -1;

	if (cmd != PMTHOR_IOCTL_SET_IRQS)
		return -ENOTTY;
	if (copy_from_user(&hdr, (void __user *)arg, sizeof(hdr)))
		return -EFAULT;

	if (hdr.flags & VFIO_IRQ_CLEAN) {
		if (session->native) {
			if (ptdev->gpu_session == session)
				pmthor_irq_detach_all(ptdev);
			return 0;
		}
		if (ptdev->gpu_session != session || !ptdev->opened)
			return -EPERM;
		dev_dbg(ptdev->dev, "pmthor: clean irq session\n");
		return pmthor_vfio_irq_release_session(ptdev);
	}

	if (hdr.index > 2)
		return -EINVAL;

	irq = (hdr.index == 0) ? &ptdev->job_irq :
	      (hdr.index == 1) ? &ptdev->mmu_irq :
				 &ptdev->gpu_irq;

	if (hdr.count != 1) {
		if (!hdr.count &&
		    (hdr.flags & VFIO_IRQ_SET_ACTION_TYPE_MASK) ==
			    VFIO_IRQ_SET_ACTION_TRIGGER) {
			if (session->native && ptdev->gpu_session != session)
				return 0;
			return pmthor_set_trigger(irq, -1);
		}
		return -EINVAL;
	}

	if (hdr.flags & VFIO_IRQ_SET_DATA_EVENTFD) {
		if (copy_from_user(&fd, (void __user *)(arg + sizeof(hdr)),
				   sizeof(fd)))
			return -EFAULT;
	}
	if (ptdev->gpu_session != session || !ptdev->opened ||
	    (session->native && (session->phase != PMTHOR_NATIVE_ACTIVE ||
				 session->uncertain || session->retired || session->state_lost))) {
		/* Cleanup of a parked old FD is idempotent and cannot alter the
		 * new owner's trigger or resample eventfds.
		 */
		if (session->native && (hdr.flags & VFIO_IRQ_SET_DATA_EVENTFD) && fd < 0)
			return 0;
		return -EPERM;
	}

	switch (hdr.flags & VFIO_IRQ_SET_ACTION_TYPE_MASK) {
	case VFIO_IRQ_SET_ACTION_TRIGGER:
		return pmthor_set_trigger(irq, fd);
	case VFIO_IRQ_SET_ACTION_MASK:
		if (hdr.flags & VFIO_IRQ_SET_DATA_EVENTFD)
			return pmthor_set_irq_mask(irq, fd);
		pmthor_mask(irq);
		return 0;
	case VFIO_IRQ_SET_ACTION_UNMASK:
		if (hdr.flags & VFIO_IRQ_SET_DATA_EVENTFD)
			return pmthor_set_irq_unmask(irq, fd);
		pmthor_unmask(irq);
		return 0;
	}
	return -EINVAL;
}

static long pmthor_misc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pmthor_gpu_session *session = file->private_data;
	struct pmthor_device *ptdev = session->ptdev;
	long ret;

	mutex_lock(&ptdev->owner_lock);
	if (ptdev->removing)
		ret = -ENODEV;
	else if (session->owner_mm != current->mm)
		ret = -EPERM;
	else
		ret = pmthor_misc_ioctl_locked(session, cmd, arg);
	mutex_unlock(&ptdev->owner_lock);
	return ret;
}

static int pmthor_open_session(struct pmthor_device *ptdev, struct file *file,
			       bool native)
{
	struct pmthor_gpu_session *session;
	int ret = 0;

	if (!current->mm)
		return -EINVAL;

	mutex_lock(&ptdev->owner_lock);
	if (ptdev->removing) {
		ret = -ENODEV;
		goto out_unlock;
	}
	if (native) {
		session = ptdev->gpu_session;
		if (!session || !session->native || session->owner_mm != current->mm ||
		    session->phase != PMTHOR_NATIVE_ACTIVE || session->uncertain ||
		    session->retired || session->state_lost || session->file_open || ptdev->opened) {
			ret = -EBUSY;
			goto out_unlock;
		}
		session->file_open = true;
		ptdev->opened = true;
		file->private_data = session;
		goto out_unlock;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(ptdev->native_sessions); i++) {
		if (ptdev->native_sessions[i]) {
			ret = -EBUSY;
			goto out_unlock;
		}
	}
	if (ptdev->opened ||
	    (ptdev->gpu_session && ptdev->gpu_session->vm_refs)) {
		ret = -EBUSY;
		goto out_unlock;
	}

	ret = pmthor_gpu_quiesce_coordinated(ptdev, "open", true);
	if (ret)
		goto out_unlock;

	/* A failed reset at a previous close kept its references fail-closed. */
	pmthor_gpu_session_release(ptdev);
	session = pmthor_session_alloc(ptdev);
	if (!session) {
		ret = -ENOMEM;
		goto out_unlock;
	}
	session->file_open = true;
	ptdev->gpu_session = session;
	ptdev->owner_mm = session->owner_mm;
	WRITE_ONCE(ptdev->opened, true);

	dev_dbg(ptdev->dev, "pmthor: /dev/pmthor opened\n");
	file->private_data = session;
out_unlock:
	mutex_unlock(&ptdev->owner_lock);
	return ret;
}

static int pmthor_misc_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct pmthor_device *ptdev = container_of(misc, struct pmthor_device, miscdev);

	return pmthor_open_session(ptdev, file, false);
}

static int pmthor_native_misc_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct pmthor_device *ptdev = container_of(misc, struct pmthor_device, native_miscdev);

	return pmthor_open_session(ptdev, file, true);
}

static int pmthor_misc_release(struct inode *inode, struct file *file)
{
	struct pmthor_gpu_session *session = file->private_data;
	struct pmthor_device *ptdev = session->ptdev;
	struct device *dev = get_device(ptdev->dev);
	int ret = 0;

	kref_get(&ptdev->refcount);
	mutex_lock(&ptdev->owner_lock);
	if (ptdev->removing) {
		session->file_open = false;
		if (session->native && session->retired && !session->vm_refs)
			pmthor_gpu_session_free(ptdev, session);
		goto out_unlock;
	}
	if (session->native) {
		if (ptdev->gpu_session == session) {
			if (session->vm_refs)
				ret = pmthor_native_retire_locked(session);
			else {
				pmthor_irq_detach_all(ptdev);
				ret = -EIO;
			}
		}
		session->file_open = false;
		if (ptdev->gpu_session == session) {
			ptdev->opened = false;
			ptdev->owner_mm = NULL;
		}
		if (!ret && session->retired && !session->vm_refs)
			pmthor_gpu_session_free(ptdev, session);
		goto out_unlock;
	}
	ret = pmthor_vfio_irq_release_session(ptdev);
	dev_info(ptdev->dev,
		 "pmthor: GPU session closed pages=%lu vm_refs=%u\n",
		 session->pfn_count, session->vm_refs);
	session->file_open = false;
	ptdev->owner_mm = NULL;
	WRITE_ONCE(ptdev->opened, false);
	/* A live VM keeps the session exclusive and requires another reset. */
	if (!ret && !session->vm_refs)
		pmthor_gpu_session_release(ptdev);
out_unlock:
	mutex_unlock(&ptdev->owner_lock);

	dev_dbg(dev, "pmthor: device fd released\n");
	put_device(dev);
	pmthor_device_put(ptdev);
	return ret;
}

static const struct file_operations pmthor_misc_fops = {
	.owner = THIS_MODULE,
	.open = pmthor_misc_open,
	.release = pmthor_misc_release,
	.unlocked_ioctl = pmthor_misc_ioctl,
	.compat_ioctl = pmthor_misc_ioctl,
};

static const struct file_operations pmthor_native_misc_fops = {
	.owner = THIS_MODULE,
	.open = pmthor_native_misc_open,
	.release = pmthor_misc_release,
	.unlocked_ioctl = pmthor_misc_ioctl,
	.compat_ioctl = pmthor_misc_ioctl,
};

/* ====================== 初始化与清理 ====================== */

static int pmthor_vfio_irq_init(struct pmthor_device *ptdev)
{
	struct pmthor_irq *irqs[3] = { &ptdev->job_irq, &ptdev->mmu_irq,
				       &ptdev->gpu_irq };
	const char *names[3] = { "job", "mmu", "gpu" };
	int i, ret;

	for (i = 0; i < 3; i++) {
		struct pmthor_irq *irq = irqs[i];
		spin_lock_init(&irq->lock);

		irq->irq = platform_get_irq_byname(
			to_platform_device(ptdev->dev), names[i]);
		if (irq->irq < 0) {
			pr_err("pmthor: Failed to get IRQ by name '%s', error: %d\n",
			       names[i], irq->irq);
			return irq->irq;
		}
		irq->label = names[i];
		irq->masked = false;
		irq->enabled = false;

		irq->name = kasprintf(GFP_KERNEL, "pmthor-%s[%d]", names[i],
				      irq->irq);
		if (!irq->name) {
			ret = -ENOMEM;
			goto err;
		}

		// 添加 IRQF_TRIGGER_HIGH 标志
		ret = request_irq(irq->irq, pmthor_automasked_irq_handler,
				  IRQF_NO_AUTOEN, irq->name, irq);
		if (ret) {
			pr_err("pmthor: request_irq failed for %s (irq %d), error: %d\n",
			       names[i], irq->irq, ret);
			kfree(irq->name);
			goto err;
		}

		struct irq_data *d = irq_get_irq_data(irq->irq);
		irq->hwintid = d ? d->hwirq : 0;
		pr_info("pmthor: registered IRQ %s at %d (hwirq: %lu)\n",
			names[i], irq->irq, irq->hwintid);
	}
	return 0;
err:
	while (--i >= 0) {
		free_irq(irqs[i]->irq, irqs[i]);
		kfree(irqs[i]->name);
	}
	return ret;
}


/* ====================== Probe / Remove ====================== */
static int pmthor_probe(struct platform_device *pdev)
{
	struct pmthor_device *ptdev;
	struct resource *res;
	u32 pa_bits;
	int ret;

	pr_info("pmthor: probe starting...\n");

	ptdev = kzalloc(sizeof(*ptdev), GFP_KERNEL);
	if (!ptdev)
		return -ENOMEM;
	kref_init(&ptdev->refcount);
	ret = devm_add_action_or_reset(&pdev->dev, pmthor_device_put, ptdev);
	if (ret)
		return ret;
	ptdev->dev = &pdev->dev;
	mutex_init(&ptdev->owner_lock);
	platform_set_drvdata(pdev, ptdev);

	// 1. 硬件资源初始化
	ret = pmthor_clk_init(ptdev);
	if (ret) {
		pr_err("pmthor: pmthor_clk_init failed: %d\n", ret);
		return ret;
	}

	/* Runtime registers are exclusively mapped into the designated Proxy.
	 * Host only retains the resource identity for PM and IRQ forwarding.
	 */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0xfb000000 || resource_size(res) != 0x200000)
		return -EINVAL;
	ptdev->phys_addr = res->start;

	/* Complete managed power setup before IRQ registration, so even an
	 * immediate devres-action failure can gate clocks without IRQ cleanup
	 * subsequently accessing an unclocked device.
	 */
	ret = pmthor_devfreq_init(ptdev);
	if (ret) {
		dev_err_probe(&pdev->dev, ret, "initialize OPP controls failed\n");
		goto err_power_off;
	}
	{
		struct arm_smccc_res status;

		ret = pmthor_rmi_pm_call(ptdev, RMI_OPENCCA_GPU_STATUS, 0, 0, &status);
		if (ret)
			goto err_power_off;
		pa_bits = status.a2;
	}
	if (pa_bits < 32 || pa_bits > 64) {
		ret = -EINVAL;
		goto err_power_off;
	}
	ret = dma_set_mask_and_coherent(ptdev->dev, DMA_BIT_MASK(pa_bits));
	if (ret)
		goto err_power_off;

	// 2. 中断初始化
	ret = pmthor_vfio_irq_init(ptdev);
	if (ret) {
		pr_err("pmthor: pmthor_vfio_irq_init failed: %d\n", ret);
		goto err_power_off;
	}

	// 3. 注册 MISC 设备
	ptdev->miscdev.minor = MISC_DYNAMIC_MINOR;
	ptdev->miscdev.name = DRV_NAME;
	ptdev->miscdev.fops = &pmthor_misc_fops;
	ptdev->miscdev.mode = 0666;

	ret = misc_register(&ptdev->miscdev);
	if (ret) {
		pr_err("pmthor: misc_register failed: %d\n", ret);
		pmthor_vfio_irq_cleanup(ptdev);
		goto err_power_off;
	}
	ptdev->native_miscdev.minor = MISC_DYNAMIC_MINOR;
	ptdev->native_miscdev.name = "pmthor-context";
	ptdev->native_miscdev.fops = &pmthor_native_misc_fops;
	ptdev->native_miscdev.mode = 0666;
	ret = misc_register(&ptdev->native_miscdev);
	if (ret) {
		misc_deregister(&ptdev->miscdev);
		pmthor_vfio_irq_cleanup(ptdev);
		goto err_power_off;
	}

	platform_set_drvdata(pdev, ptdev);
	mutex_lock(&pmthor_registry_lock);
	pmthor_registered_gpu = ptdev;
	mutex_unlock(&pmthor_registry_lock);
	dev_info(&pdev->dev, "pmthor successfully initialized at 0x%pa\n",
		 &ptdev->phys_addr);
	return 0;

err_power_off:
	pmthor_clks_disable(ptdev);
	return ret;
}

static void pmthor_remove(struct platform_device *pdev)
{
	struct pmthor_device *ptdev = platform_get_drvdata(pdev);
	int ret;

	if (!ptdev)
		return;

	mutex_lock(&pmthor_registry_lock);
	mutex_lock(&ptdev->owner_lock);
	ptdev->removing = true;
	pmthor_registered_gpu = NULL;
	mutex_unlock(&ptdev->owner_lock);
	mutex_unlock(&pmthor_registry_lock);
	misc_deregister(&ptdev->miscdev);
	misc_deregister(&ptdev->native_miscdev);
	mutex_lock(&ptdev->owner_lock);
	ret = pmthor_vfio_irq_cleanup(ptdev);
	if (!ret && !ptdev->opened && ptdev->gpu_session &&
	    !ptdev->gpu_session->vm_refs)
		pmthor_gpu_session_release(ptdev);
	if (ptdev->gpu_session || ret)
		dev_warn(ptdev->dev,
			 "pmthor: removing active/unquiesced GPU; retaining page references\n");
	mutex_unlock(&ptdev->owner_lock);
	pmthor_clks_disable(ptdev);
}

static const struct of_device_id pmthor_of_match[] = {
	{ .compatible = "rockchip,rk3588-mali" },
	{ .compatible = "arm,mali-valhall-csf" },
	{}
};
MODULE_DEVICE_TABLE(of, pmthor_of_match);

static struct platform_driver pmthor_driver = {
	.probe = pmthor_probe,
	.remove = pmthor_remove,
	.driver = { .name = DRV_NAME, .of_match_table = pmthor_of_match },
};

module_platform_driver(pmthor_driver);
MODULE_LICENSE("GPL");
