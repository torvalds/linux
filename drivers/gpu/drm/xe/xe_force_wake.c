// SPDX-License-Identifier: MIT
/*
 * Copyright © 2022 Intel Corporation
 */

#include "xe_force_wake.h"

#include <drm/drm_util.h>
#include <linux/device.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>

#include "regs/xe_gt_regs.h"
#include "regs/xe_reg_defs.h"
#include "xe_gt.h"
#include "xe_gt_printk.h"
#include "xe_mmio.h"
#include "xe_pm.h"
#include "xe_sriov.h"

#define XE_FORCE_WAKE_ACK_TIMEOUT_MS	50

/* Hold time of a delayed release. */
#define XE_FORCE_WAKE_HOLD_MS		5

/* Keep the hold at two jiffies or more, so it spans a full tick on any HZ. */
static unsigned long xe_force_wake_hold_jiffies(unsigned int hold_ms)
{
	return max(msecs_to_jiffies(hold_ms), 2UL);
}

static const char *str_wake_sleep(bool wake)
{
	return wake ? "wake" : "sleep";
}

static void mark_domain_initialized(struct xe_force_wake *fw,
				    enum xe_force_wake_domain_id id)
{
	fw->initialized_domains |= BIT(id);
}

static void init_domain(struct xe_force_wake *fw,
			enum xe_force_wake_domain_id id,
			struct xe_reg reg, struct xe_reg ack)
{
	struct xe_force_wake_domain *domain = &fw->domains[id];

	domain->id = id;
	domain->reg_ctl = reg;
	domain->reg_ack = ack;
	domain->val = FORCEWAKE_MT(FORCEWAKE_KERNEL);
	domain->mask = FORCEWAKE_MT_MASK(FORCEWAKE_KERNEL);

	mark_domain_initialized(fw, id);
}

static void xe_force_wake_disable_delayed(struct xe_force_wake *fw)
{
	unsigned long flags;

	spin_lock_irqsave(&fw->lock, flags);
	fw->delayed_enabled = false;
	spin_unlock_irqrestore(&fw->lock, flags);

	/* Not under fw->lock, the worker takes it. */
	disable_delayed_work_sync(&fw->delayed_release_work);
}

static void xe_force_wake_disable_work(void *arg)
{
	xe_force_wake_disable_delayed(arg);
}

static void xe_force_wake_delayed_release_work(struct work_struct *work);

int xe_force_wake_init_gt(struct xe_gt *gt, struct xe_force_wake *fw)
{
	struct xe_device *xe = gt_to_xe(gt);

	fw->gt = gt;
	spin_lock_init(&fw->lock);
	INIT_DELAYED_WORK(&fw->delayed_release_work, xe_force_wake_delayed_release_work);
	fw->delayed_enabled = true;

	if (xe->info.graphics_verx100 >= 1270) {
		init_domain(fw, XE_FW_DOMAIN_ID_GT,
			    FORCEWAKE_GT,
			    FORCEWAKE_ACK_GT_MTL);
	} else {
		init_domain(fw, XE_FW_DOMAIN_ID_GT,
			    FORCEWAKE_GT,
			    FORCEWAKE_ACK_GT);
	}

	return devm_add_action_or_reset(xe->drm.dev, xe_force_wake_disable_work, fw);
}

void xe_force_wake_init_engines(struct xe_gt *gt, struct xe_force_wake *fw)
{
	int i, j;

	if (xe_gt_is_main_type(gt))
		init_domain(fw, XE_FW_DOMAIN_ID_RENDER,
			    FORCEWAKE_RENDER,
			    FORCEWAKE_ACK_RENDER);

	for (i = XE_HW_ENGINE_VCS0, j = 0; i <= XE_HW_ENGINE_VCS7; ++i, ++j) {
		if (!(gt->info.engine_mask & BIT(i)))
			continue;

		init_domain(fw, XE_FW_DOMAIN_ID_MEDIA_VDBOX0 + j,
			    FORCEWAKE_MEDIA_VDBOX(j),
			    FORCEWAKE_ACK_MEDIA_VDBOX(j));
	}

	for (i = XE_HW_ENGINE_VECS0, j = 0; i <= XE_HW_ENGINE_VECS3; ++i, ++j) {
		if (!(gt->info.engine_mask & BIT(i)))
			continue;

		init_domain(fw, XE_FW_DOMAIN_ID_MEDIA_VEBOX0 + j,
			    FORCEWAKE_MEDIA_VEBOX(j),
			    FORCEWAKE_ACK_MEDIA_VEBOX(j));
	}

	if (gt->info.engine_mask & BIT(XE_HW_ENGINE_GSCCS0))
		init_domain(fw, XE_FW_DOMAIN_ID_GSC,
			    FORCEWAKE_GSC,
			    FORCEWAKE_ACK_GSC);
}

static void __domain_ctl(struct xe_gt *gt, struct xe_force_wake_domain *domain, bool wake)
{
	if (IS_SRIOV_VF(gt_to_xe(gt)))
		return;

	xe_mmio_write32(&gt->mmio, domain->reg_ctl, domain->mask | (wake ? domain->val : 0));
}

static int __domain_wait(struct xe_gt *gt, struct xe_force_wake_domain *domain, bool wake)
{
	u32 value;
	int ret;

	if (IS_SRIOV_VF(gt_to_xe(gt)))
		return 0;

	ret = xe_mmio_wait32(&gt->mmio, domain->reg_ack, domain->val, wake ? domain->val : 0,
			     XE_FORCE_WAKE_ACK_TIMEOUT_MS * USEC_PER_MSEC,
			     &value, true);
	if (ret)
		xe_gt_err(gt, "Force wake domain %d failed to ack %s (%pe) reg[%#x] = %#x\n",
			  domain->id, str_wake_sleep(wake), ERR_PTR(ret),
			  domain->reg_ack.addr, value);
	if (value == ~0) {
		xe_gt_err(gt,
			  "Force wake domain %d: %s. MMIO unreliable (forcewake register returns 0xFFFFFFFF)!\n",
			  domain->id, str_wake_sleep(wake));
		ret = -EIO;
	}

	return ret;
}

static void domain_wake(struct xe_gt *gt, struct xe_force_wake_domain *domain)
{
	__domain_ctl(gt, domain, true);
}

static int domain_wake_wait(struct xe_gt *gt,
			    struct xe_force_wake_domain *domain)
{
	return __domain_wait(gt, domain, true);
}

static void domain_sleep(struct xe_gt *gt, struct xe_force_wake_domain *domain)
{
	__domain_ctl(gt, domain, false);
}

static int domain_sleep_wait(struct xe_gt *gt,
			     struct xe_force_wake_domain *domain)
{
	return __domain_wait(gt, domain, false);
}

/**
 * xe_force_wake_get() : Increase the domain refcount
 * @fw: struct xe_force_wake
 * @domains: forcewake domains to get refcount on
 *
 * This function wakes up @domains if they are asleep and takes references.
 * If requested domain is XE_FORCEWAKE_ALL then only applicable/initialized
 * domains will be considered for refcount and it is a caller responsibility
 * to check returned ref if it includes any specific domain by using
 * xe_force_wake_ref_has_domain() function. Caller must call
 * xe_force_wake_put() function to decrease incremented refcounts.
 *
 * When possible, scope-based forcewake (through CLASS(xe_force_wake, ...) or
 * xe_with_force_wake()) should be used instead of direct calls to this
 * function.  Direct usage of get/put should only be used when the function
 * has goto-based flows that can interfere with scope-based cleanup, or when
 * the lifetime of the forcewake reference does not match a specific scope
 * (e.g., forcewake obtained in one function and released in a different one).
 *
 * Return: opaque reference to woken domains or zero if none of requested
 * domains were awake.
 */
unsigned int __must_check xe_force_wake_get(struct xe_force_wake *fw,
					    enum xe_force_wake_domains domains)
{
	struct xe_gt *gt = fw->gt;
	struct xe_force_wake_domain *domain;
	unsigned int ref_incr = 0, awake_rqst = 0, awake_failed = 0;
	unsigned int tmp, ref_rqst;
	unsigned long flags;

	xe_gt_assert(gt, is_power_of_2(domains));
	xe_gt_assert(gt, domains <= XE_FORCEWAKE_ALL);
	xe_gt_assert(gt, domains == XE_FORCEWAKE_ALL || fw->initialized_domains & domains);

	ref_rqst = (domains == XE_FORCEWAKE_ALL) ? fw->initialized_domains : domains;
	spin_lock_irqsave(&fw->lock, flags);
	for_each_fw_domain_masked(domain, ref_rqst, fw, tmp) {
		if (!domain->ref++) {
			if (fw->delayed_domains & BIT(domain->id)) {
				/* Still awake from a delayed release: reuse it. */
				fw->delayed_domains &= ~BIT(domain->id);
			} else {
				awake_rqst |= BIT(domain->id);
				domain_wake(gt, domain);
			}
		}
		ref_incr |= BIT(domain->id);
	}
	for_each_fw_domain_masked(domain, awake_rqst, fw, tmp) {
		if (domain_wake_wait(gt, domain) == 0) {
			fw->awake_domains |= BIT(domain->id);
		} else {
			awake_failed |= BIT(domain->id);
			--domain->ref;
		}
	}
	ref_incr &= ~awake_failed;
	spin_unlock_irqrestore(&fw->lock, flags);

	xe_gt_WARN(gt, awake_failed, "Forcewake domain%s %#x failed to acknowledge awake request\n",
		   str_plural(hweight_long(awake_failed)), awake_failed);

	if (domains == XE_FORCEWAKE_ALL && ref_incr == fw->initialized_domains)
		ref_incr |= XE_FORCEWAKE_ALL;

	return ref_incr;
}

/*
 * Put the @mask domains to sleep and wait for the acknowledgment. Must be
 * called with fw->lock held. Returns the mask of domains that failed to
 * acknowledge.
 */
static unsigned int xe_force_wake_sleep_locked(struct xe_force_wake *fw,
					       unsigned int mask)
{
	struct xe_gt *gt = fw->gt;
	struct xe_force_wake_domain *domain;
	unsigned int tmp, ack_fail = 0;

	lockdep_assert_held(&fw->lock);

	for_each_fw_domain_masked(domain, mask, fw, tmp)
		domain_sleep(gt, domain);

	for_each_fw_domain_masked(domain, mask, fw, tmp) {
		if (domain_sleep_wait(gt, domain) == 0)
			fw->awake_domains &= ~BIT(domain->id);
		else
			ack_fail |= BIT(domain->id);
	}

	return ack_fail;
}

static void xe_force_wake_warn_sleep_fail(struct xe_gt *gt, unsigned int ack_fail)
{
	xe_gt_WARN(gt, ack_fail, "Forcewake domain%s %#x failed to acknowledge sleep request\n",
		   str_plural(hweight_long(ack_fail)), ack_fail);
}

static void __xe_force_wake_put(struct xe_force_wake *fw, unsigned int fw_ref,
				unsigned int hold_ms)
{
	struct xe_gt *gt = fw->gt;
	struct xe_force_wake_domain *domain;
	unsigned int tmp, sleep = 0, ack_fail;
	unsigned long flags;

	/*
	 * Avoid unnecessary lock and unlock when the function is called
	 * in error path of individual domains.
	 */
	if (!fw_ref)
		return;

	if (xe_force_wake_ref_has_domain(fw_ref, XE_FORCEWAKE_ALL))
		fw_ref = fw->initialized_domains;

	spin_lock_irqsave(&fw->lock, flags);
	for_each_fw_domain_masked(domain, fw_ref, fw, tmp) {
		xe_gt_assert(gt, domain->ref);

		if (--domain->ref)
			continue;

		if (hold_ms && fw->delayed_enabled) {
			unsigned long hold = xe_force_wake_hold_jiffies(hold_ms);

			domain->hold_until = jiffies + hold;
			fw->delayed_domains |= BIT(domain->id);
			/* No-op if pending, the worker requeues for the latest hold. */
			queue_delayed_work(system_percpu_wq,
					   &fw->delayed_release_work, hold);
		} else {
			sleep |= BIT(domain->id);
		}
	}
	ack_fail = xe_force_wake_sleep_locked(fw, sleep);
	spin_unlock_irqrestore(&fw->lock, flags);

	xe_force_wake_warn_sleep_fail(gt, ack_fail);
}

/**
 * xe_force_wake_put - Decrement the refcount and put domain to sleep if refcount becomes 0
 * @fw: Pointer to the force wake structure
 * @fw_ref: return of xe_force_wake_get()
 *
 * This function reduces the reference counts for domains in fw_ref. If
 * refcount for any of the specified domain reaches 0, it puts the domain to sleep
 * and waits for acknowledgment for domain to sleep within 50 milisec timeout.
 * Warns in case of timeout of ack from domain.
 */
void xe_force_wake_put(struct xe_force_wake *fw, unsigned int fw_ref)
{
	__xe_force_wake_put(fw, fw_ref, 0);
}

/**
 * xe_force_wake_put_delay - Decrement the refcount, delaying the sleep request
 * @fw: Pointer to the force wake structure
 * @fw_ref: return of xe_force_wake_get()
 *
 * Like xe_force_wake_put(), but a domain whose refcount reaches 0 is kept
 * awake for a short hold time instead of being put to sleep right away. An
 * xe_force_wake_get() during that time reuses the awake domain without a
 * wake request, which makes repeated short accesses cheaper. The domain is
 * put to sleep by a worker once the hold time expires without a new user.
 *
 * Meant for opt-in hot paths that are expected to be repeated shortly after.
 *
 * Any path that makes the GT MMIO inaccessible must call
 * xe_force_wake_flush() or xe_force_wake_stop().
 */
void xe_force_wake_put_delay(struct xe_force_wake *fw, unsigned int fw_ref)
{
	__xe_force_wake_put(fw, fw_ref, XE_FORCE_WAKE_HOLD_MS);
}

/*
 * Put the delayed domains whose hold time expired to sleep, and requeue for
 * the remaining ones.
 */
static void xe_force_wake_delayed_release_work(struct work_struct *work)
{
	struct xe_force_wake *fw = container_of(to_delayed_work(work),
						struct xe_force_wake, delayed_release_work);
	struct xe_gt *gt = fw->gt;
	struct xe_device *xe = gt_to_xe(gt);
	struct xe_force_wake_domain *domain;
	unsigned int tmp, expired = 0, ack_fail;
	unsigned long flags, next = 0;
	bool remaining = false;
	int rpm;

	/*
	 * Never resume from here. If a runtime suspend is in progress, retry
	 * later. Without runtime PM the device stays powered.
	 */
	rpm = pm_runtime_get_if_active(xe->drm.dev);
	if (!rpm) {
		queue_delayed_work(system_percpu_wq, &fw->delayed_release_work,
				   xe_force_wake_hold_jiffies(XE_FORCE_WAKE_HOLD_MS));
		return;
	}

	spin_lock_irqsave(&fw->lock, flags);
	for_each_fw_domain_masked(domain, fw->delayed_domains, fw, tmp) {
		if (time_before(jiffies, domain->hold_until)) {
			if (!remaining || time_before(domain->hold_until, next))
				next = domain->hold_until;
			remaining = true;
			continue;
		}

		expired |= BIT(domain->id);
		fw->delayed_domains &= ~BIT(domain->id);
	}

	ack_fail = xe_force_wake_sleep_locked(fw, expired);

	if (remaining)
		queue_delayed_work(system_percpu_wq, &fw->delayed_release_work,
				   next - jiffies);
	spin_unlock_irqrestore(&fw->lock, flags);

	xe_force_wake_warn_sleep_fail(gt, ack_fail);
	if (rpm > 0)
		xe_pm_runtime_put(xe);
}

static void xe_force_wake_settle_delayed(struct xe_force_wake *fw)
{
	unsigned int ack_fail;
	unsigned long flags;

	spin_lock_irqsave(&fw->lock, flags);
	ack_fail = xe_force_wake_sleep_locked(fw, fw->delayed_domains);
	fw->delayed_domains = 0;
	spin_unlock_irqrestore(&fw->lock, flags);

	xe_force_wake_warn_sleep_fail(fw->gt, ack_fail);
}

/**
 * xe_force_wake_flush - Put all delayed domains to sleep now
 * @fw: Pointer to the force wake structure
 *
 * Cancel the pending delayed release and put the domains it was holding awake
 * to sleep right away. Delayed release stays enabled, so it can be used again
 * after resume.
 *
 * Used before powering the device off, once no forcewake reference is held
 * and no new delayed release can start.
 */
void xe_force_wake_flush(struct xe_force_wake *fw)
{
	cancel_delayed_work_sync(&fw->delayed_release_work);
	xe_force_wake_settle_delayed(fw);
}

/**
 * xe_force_wake_stop - Stop delayed release for good
 * @fw: Pointer to the force wake structure
 *
 * Like xe_force_wake_flush(), but also disable delayed release, so it cannot
 * start again. Used on device removal and shutdown, once no forcewake
 * user that may release with xe_force_wake_put_delay() is left.
 */
void xe_force_wake_stop(struct xe_force_wake *fw)
{
	xe_force_wake_disable_delayed(fw);
	xe_force_wake_settle_delayed(fw);
}

/**
 * xe_force_wake_assert_settled - Warn if a delayed release is outstanding
 * @fw: Pointer to the force wake structure
 *
 * To be called once the GT MMIO is about to become inaccessible, after
 * xe_force_wake_flush() or xe_force_wake_stop(). Warns once if a domain is
 * still held by a delayed release, or if its work is still pending.
 */
void xe_force_wake_assert_settled(struct xe_force_wake *fw)
{
	unsigned long flags;
	unsigned int delayed;

	spin_lock_irqsave(&fw->lock, flags);
	delayed = fw->delayed_domains;
	spin_unlock_irqrestore(&fw->lock, flags);

	xe_gt_WARN_ONCE(fw->gt,
			delayed || delayed_work_pending(&fw->delayed_release_work),
			"delayed forcewake release not flushed (domains %#x)\n",
			delayed);
}

const char *xe_force_wake_domain_to_str(enum xe_force_wake_domain_id id)
{
	switch (id) {
	case XE_FW_DOMAIN_ID_GT:
		return "GT";
	case XE_FW_DOMAIN_ID_RENDER:
		return "Render";
	case XE_FW_DOMAIN_ID_MEDIA:
		return "Media";
	case XE_FW_DOMAIN_ID_MEDIA_VDBOX0:
		return "VDBox0";
	case XE_FW_DOMAIN_ID_MEDIA_VDBOX1:
		return "VDBox1";
	case XE_FW_DOMAIN_ID_MEDIA_VDBOX2:
		return "VDBox2";
	case XE_FW_DOMAIN_ID_MEDIA_VDBOX3:
		return "VDBox3";
	case XE_FW_DOMAIN_ID_MEDIA_VDBOX4:
		return "VDBox4";
	case XE_FW_DOMAIN_ID_MEDIA_VDBOX5:
		return "VDBox5";
	case XE_FW_DOMAIN_ID_MEDIA_VDBOX6:
		return "VDBox6";
	case XE_FW_DOMAIN_ID_MEDIA_VDBOX7:
		return "VDBox7";
	case XE_FW_DOMAIN_ID_MEDIA_VEBOX0:
		return "VEBox0";
	case XE_FW_DOMAIN_ID_MEDIA_VEBOX1:
		return "VEBox1";
	case XE_FW_DOMAIN_ID_MEDIA_VEBOX2:
		return "VEBox2";
	case XE_FW_DOMAIN_ID_MEDIA_VEBOX3:
		return "VEBox3";
	case XE_FW_DOMAIN_ID_GSC:
		return "GSC";
	default:
		return "Unknown";
	}
}
