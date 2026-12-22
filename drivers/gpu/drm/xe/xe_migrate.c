// SPDX-License-Identifier: MIT
/*
 * Copyright © 2020 Intel Corporation
 */

#include "xe_migrate.h"

#include <linux/bitfield.h>
#include <linux/sizes.h>

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>
#include <drm/drm_pagemap.h>
#include <drm/ttm/ttm_tt.h>
#include <uapi/drm/xe_drm.h>

#include <generated/xe_wa_oob.h>

#include "instructions/xe_gpu_commands.h"
#include "instructions/xe_mi_commands.h"
#include "regs/xe_gtt_defs.h"
#include "tests/xe_test.h"
#include "xe_assert.h"
#include "xe_bb.h"
#include "xe_bo.h"
#include "xe_configfs.h"
#include "xe_exec_queue.h"
#include "xe_ggtt.h"
#include "xe_gt.h"
#include "xe_gt_printk.h"
#include "xe_hw_engine.h"
#include "xe_lrc.h"
#include "xe_map.h"
#include "xe_mem_pool.h"
#include "xe_mocs.h"
#include "xe_pat.h"
#include "xe_pm.h"
#include "xe_printk.h"
#include "xe_pt.h"
#include "xe_res_cursor.h"
#include "xe_sa.h"
#include "xe_sched_job.h"
#include "xe_sriov_vf_ccs.h"
#include "xe_svm.h"
#include "xe_sync.h"
#include "xe_trace_bo.h"
#include "xe_ttm_stolen_mgr.h"
#include "xe_validation.h"
#include "xe_vm.h"
#include "xe_vram.h"

/**
 * DOC: ULLS (Ultra Low Latency Submission) for migration jobs
 *
 * Migration jobs issued on behalf of GPU page faults and SVM prefetches sit
 * directly in the critical path of a stalled GPU workload. The dominant cost
 * of such a job is not the copy or clear itself but the submission latency:
 * the H2G round trip to GuC, the GuC scheduling decision, and the hardware
 * context switch required to place the migration LRC on an engine.
 *
 * ULLS removes that cost by keeping the migration context resident and
 * *running* on the hardware engine across jobs. Instead of the ring going
 * empty and the context being switched out between jobs, the tail of every
 * ULLS job parks the engine on a semaphore wait for the *next* job's
 * semaphore, and then advances the ring tail itself. Submitting the next job
 * therefore costs the CPU a single write to signal that semaphore - no H2G,
 * no GuC round trip, no context switch, no MMIO.
 *
 * Requirements
 * ------------
 *
 * ULLS is only used on dGFX platforms with USM support, where a hardware
 * engine is reserved exclusively for migration jobs. Because the engine
 * spins on a semaphore while ULLS is active, it cannot be shared with
 * user submissions.
 *
 * ULLS can be disabled by setting the ``migrate_ulls_period_ms`` configfs
 * attribute to 0. Otherwise, the same attribute controls how long ULLS
 * remains active before exiting, in milliseconds.
 *
 * Fixed size jobs
 * ---------------
 *
 * A job updates the ring tail to cover its successor, but it is emitted long
 * before that successor exists, so it can not know how much ring the
 * successor will occupy. Every ULLS job is therefore padded out to exactly
 * ULLS_JOB_SIZE_BYTES, which lets the next tail be computed arithmetically
 * from where the current job started.
 *
 * This is why the shorter jobs still have to reach the same size: the "last"
 * job skips the batch buffers and the postamble, and pads the difference with
 * MI_NOOP. The "first" job is not covered by any predecessor's tail update
 * and so is unconstrained, but is padded anyway to keep the arithmetic
 * uniform.
 *
 * Leaving ULLS mode always goes through a "last" job, which emits no tail
 * update, so an ordinary variable length migration job never follows a
 * prediction.
 *
 * Semaphores
 * ----------
 *
 * The semaphores live in the driver-defined portion of the migration LRC's
 * PPHWSP (see LRC_ULLS_PPHWSP_OFFSET, mutually exclusive with the parallel
 * submission area). There are LRC_MIGRATION_ULLS_SEMAPHORE_COUNT of them and
 * a job's semaphore is selected by ``seqno % COUNT``, so the semaphore ring
 * wraps with the job seqnos. To guarantee a job can never overwrite the
 * semaphore of a job still in flight, the GuC backend caps the migration
 * queue's scheduler job count at LRC_MIGRATION_ULLS_SEMAPHORE_COUNT - 1.
 *
 * Ring layout of a ULLS job
 * -------------------------
 *
 * Emitted by emit_migration_job_gen12() in xe_ring_ops.c::
 *
 *	preamble:	clear semaphore[seqno]	(reuse for a later wrap)
 *	<copy timestamp, start seqno store>
 *	<batch buffer start(s)>			(skipped on first/last job)
 *	<seqno write + user interrupt>
 *	postamble:	wait on semaphore[seqno + 1]
 *			SDI saved ring tail = end of next job
 *			LRI RING_TAIL = end of next job
 *						(skipped on the last job)
 *	pad:		MI_NOOP up to ULLS_JOB_SIZE_DW
 *
 * The preamble clears the current job's semaphore so it can be reused once
 * the seqno space wraps. The postamble is what keeps the engine busy: it
 * blocks on the next job's semaphore, which is only signaled when that job is
 * actually submitted, and then advances the ring tail over it. It advances
 * the saved tail as well as the tail register, keeping the two in step
 * without any help from the CPU, so a context save and restore can not rewind
 * the tail behind work which has already been published.
 *
 * The tail register write must be non-posted, i.e. it must not carry
 * MI_LRI_FORCE_POSTED. Posted, the new tail is free to land after the command
 * streamer has already drained the rest of the job, at which point the command
 * streamer sees head == the old tail and parks as though the ring were empty.
 * A parked context can be switched off the hardware, and the fast path below
 * has no H2G with which to ask GuC to bring it back.
 *
 * The tail must be published after the semaphore wait, not before it. The
 * command streamer fetches ring contents up to the tail while it is parked,
 * so a tail published ahead of the wait lets it fetch the next job's slot
 * before the CPU has written the job there. Once released it then executes
 * the MI_NOOPs it fetched instead of the job, that job's fence never signals,
 * and the engine drains and idles with nothing left to wake it.
 *
 * Submission fast path
 * --------------------
 *
 * In submit_exec_queue() (xe_guc_submit.c), a ULLS job that is not the first
 * one reduces to::
 *
 *	xe_lrc_set_ulls_semaphore(lrc, seqno);		release previous job
 *
 * The XE_GUC_ACTION_SCHED_CONTEXT H2G is suppressed, and so is the write of
 * the saved ring tail: the previous job's postamble is parked on this job's
 * semaphore and publishes this job's tail, both in the tail register and in
 * the context image, as soon as it is released. The semaphore signal is all
 * that is left, and the engine walks straight into this job.
 *
 * This does assume the context stays resident for as long as ULLS mode is
 * active. Nothing else is scheduled on the reserved engine, so the only ways
 * off the hardware are the "last" job below, or a reset - and a migration job
 * failing already wedges the device.
 *
 * Enter / exit
 * ------------
 *
 * xe_migrate_ulls_enter() is called from the page fault handler and from the
 * SVM prefetch path, i.e. exactly where low latency migration matters. It
 * takes a PM runtime reference (the device must not suspend while the engine
 * spins), then submits a "first" ULLS job. That first job carries no batch
 * buffer; it exists only to get the context onto the hardware through the
 * normal GuC path and to leave the engine waiting on the next semaphore,
 * pipelining the GuC/HW context switch out of the critical path.
 *
 * No forcewake reference is required. Nothing in the fast path touches MMIO,
 * and the engine keeps itself awake for as long as it is executing the ring.
 * Not needing host MMIO access is also what lets ULLS run on SRIOV VFs.
 *
 * Keeping an engine spinning costs power, so ULLS is not left enabled
 * indefinitely. Every enter and every ULLS job submission re-arms
 * @xe_migrate.ulls.exit_work with a ULLS_EXIT_JIFFIES delay. When it fires
 * with the queue idle, it submits a "last" ULLS job - again with no batch
 * buffer and, crucially, with no postamble semaphore wait or tail update -
 * which lets the ring drain so the context can be switched off the hardware.
 * The PM reference is then dropped. If the queue was not idle, the worker
 * simply re-arms itself.
 *
 * The worker waits for the "last" job to retire before dropping
 * @xe_migrate.job_mutex, so a subsequent enter is serialized behind it. A
 * "first" job is not chained, so it publishes its own ring tail with
 * xe_lrc_set_ring_tail(), which updates the saved tail in the context image
 * only. That is enough for a context which is off the hardware, since a
 * context restore loads RING_TAIL from there, but the context is only off the
 * hardware once the "last" job has retired. Submitted before then, the write
 * races the postamble of the job preceding the "last" one, which puts that
 * same saved tail - and RING_TAIL - at the end of the "last" job. The
 * postamble landing second rewinds the tail behind the "first" job, which the
 * command streamer then never executes.
 *
 * Job state
 * ---------
 *
 * The state above is communicated to the ring ops and GuC backend via
 * @xe_sched_job.ulls, set under @xe_migrate.job_mutex:
 *
 * - %ULLS_NONE: job submitted outside of ULLS mode
 * - %ULLS_ENTER: job that enters ULLS mode
 * - %ULLS_ACTIVE: job submitted while in ULLS mode
 * - %ULLS_EXIT: job that exits ULLS mode
 */

/**
 * struct xe_migrate - migrate context.
 */
struct xe_migrate {
	/** @q: Default exec queue used for migration */
	struct xe_exec_queue *q;
	/** @tile: Backpointer to the tile this struct xe_migrate belongs to. */
	struct xe_tile *tile;
	/** @job_mutex: Timeline mutex for @eng. */
	struct mutex job_mutex;
	/** @pt_bo: Page-table buffer object. */
	struct xe_bo *pt_bo;
	/** @batch_base_ofs: VM offset of the migration batch buffer */
	u64 batch_base_ofs;
	/** @usm_batch_base_ofs: VM offset of the usm batch buffer */
	u64 usm_batch_base_ofs;
	/** @cleared_mem_ofs: VM offset of @cleared_bo. */
	u64 cleared_mem_ofs;
	/** @large_page_copy_ofs: VM offset of 2M pages used for large copies */
	u64 large_page_copy_ofs;
	/**
	 * @large_page_copy_pdes: BO offset to writeout 2M pages (PDEs) used for
	 * large copies
	 */
	u64 large_page_copy_pdes;
	/**
	 * @fence: dma-fence representing the last migration job batch.
	 * Updated under @job_mutex. Readers must take a reference while holding
	 * the mutex before using the fence outside the critical section. The
	 * stored reference is released during final teardown.
	 */
	struct dma_fence *fence;
	/** @min_chunk_size: For dgfx, Minimum chunk size */
	u64 min_chunk_size;
	/** @ulls: ULLS support */
	struct {
		/** @ulls.exit_ms: ULLS exit period milliseconds */
		u32 exit_ms;
		/** @ulls.enabled: ULLS is enabled, protected by job_mutex */
		bool enabled;
		/** @ulls.exit_work: ULLS exit worker */
		struct delayed_work exit_work;
	} ulls;
};

#define ULLS_EXIT_JIFFIES(_m)	msecs_to_jiffies((_m)->ulls.exit_ms)

#define MAX_PREEMPTDISABLE_TRANSFER SZ_8M /* Around 1ms. */
#define MAX_CCS_LIMITED_TRANSFER SZ_4M /* XE_PAGE_SIZE * (FIELD_MAX(XE2_CCS_SIZE_MASK) + 1) */
#define MAX_IDENTITY_CLEAR_TRANSFER SZ_128M
#define NUM_PT_SLOTS 48
#define LEVEL0_PAGE_TABLE_ENCODE_SIZE SZ_2M
#define MAX_NUM_PTE 512
/*
 * VRAM identity map starts at 512GiB, i.e. level-3 PDE 1. Each 512GiB chunk
 * uses a dedicated level-2 PT, appended after NUM_PT_SLOTS in the PT BO.
 */
#define IDENTITY_OFFSET 512ULL

/*
 * Although MI_STORE_DATA_IMM's "length" field is 10-bits, 0x3FE is the largest
 * legal value accepted.  Since that instruction field is always stored in
 * (val-2) format, this translates to 0x400 dwords for the true maximum length
 * of the instruction.  Subtracting the instruction header (1 dword) and
 * address (2 dwords), that leaves 0x3FD dwords (0x1FE qwords) for PTE values.
 */
#define MAX_PTE_PER_SDI 0x1FEU

static bool xe_migrate_ulls_enabled(struct xe_migrate *m)
{
	lockdep_assert_held(&m->job_mutex);
	return m->ulls.enabled;
}

static void xe_migrate_ulls_toggle_enable(struct xe_migrate *m, bool enabled)
{
	lockdep_assert_held(&m->job_mutex);
	m->ulls.enabled = enabled;
}

static void xe_migrate_fence_set(struct xe_migrate *m, struct dma_fence *fence)
{
	lockdep_assert_held(&m->job_mutex);
	dma_fence_put(m->fence);
	m->fence = dma_fence_get(fence);
}

static void xe_migrate_ulls_fini(struct xe_migrate *m)
{
	struct xe_device *xe = tile_to_xe(m->tile);

	disable_delayed_work_sync(&m->ulls.exit_work);
	scoped_guard(mutex, &m->job_mutex) {
		if (xe_migrate_ulls_enabled(m)) {
			xe_pm_runtime_put(xe);
			xe_migrate_ulls_toggle_enable(m, false);
		}
	}
}

static void xe_migrate_fini(void *arg)
{
	struct xe_migrate *m = arg;

	xe_migrate_ulls_fini(m);

	xe_vm_lock(m->q->vm, false);
	xe_bo_unpin(m->pt_bo);
	xe_vm_unlock(m->q->vm);

	dma_fence_put(m->fence);
	xe_bo_put(m->pt_bo);
	mutex_destroy(&m->job_mutex);
	xe_vm_close_and_put(m->q->vm);
	xe_exec_queue_put(m->q);
}

static inline u16 xe_migrate_pat_index(struct xe_device *xe,
				       enum ttm_caching caching,
				       bool is_comp_pte)
{
	enum xe_cache_level cache_level;

	/*
	 * Select the appropriate PAT index for buffer object PTEs programmed
	 * by emit_pte(). We choose not to mess with xe_migrate_prepare_vm()
	 * yet, for simplicity.
	 */
	if (is_comp_pte && GRAPHICS_VERx100(xe) >= 2000)
		cache_level = XE_CACHE_NONE_COMPRESSION;
	else if (caching == ttm_cached)
		cache_level = XE_CACHE_WB;
	else
		cache_level = XE_CACHE_NONE;

	return xe_cache_pat_idx(xe, cache_level);
}

static u64 xe_migrate_vm_addr(u64 slot, u32 level)
{
	XE_WARN_ON(slot >= NUM_PT_SLOTS);

	/* First slot is reserved for mapping of PT bo and bb, start from 1 */
	return (slot + 1ULL) << xe_pt_shift(level + 1);
}

static u64 xe_migrate_vram_ofs(struct xe_device *xe, u64 addr, bool is_comp_pte)
{
	/*
	 * Remove the DPA to get a correct offset into identity table for the
	 * migrate offset
	 */
	u64 identity_offset = IDENTITY_OFFSET;

	if (GRAPHICS_VER(xe) >= 20 && is_comp_pte)
		identity_offset += DIV_ROUND_UP_ULL(xe_vram_region_actual_physical_size
							(xe->mem.vram), SZ_1G);

	addr -= xe_vram_region_dpa_base(xe->mem.vram);
	return addr + (identity_offset << xe_pt_shift(2));
}

static u32 xe_migrate_identity_num_l2_pts(struct xe_device *xe)
{
	u64 num_gb;

	if (!IS_DGFX(xe))
		return 0;

	num_gb = DIV_ROUND_UP_ULL(xe_vram_region_actual_physical_size(xe->mem.vram),
				  SZ_1G);
	if (GRAPHICS_VER(xe) >= 20 && xe_device_has_flat_ccs(xe))
		num_gb *= 2;

	return DIV_ROUND_UP_ULL(num_gb, MAX_NUM_PTE);
}

static void xe_migrate_program_identity(struct xe_device *xe, struct xe_vm *vm, struct xe_bo *bo,
					u64 l2_pt_ofs, u64 vram_offset, u16 pat_index,
					u64 pt_2m_ofs, u64 pt_4k_ofs)
{
	struct xe_vram_region *vram = xe->mem.vram;
	resource_size_t dpa_base = xe_vram_region_dpa_base(vram);
	u64 pos, ofs, flags;
	u64 entry;
	u64 vram_limit = xe_vram_region_usable_size(vram) + dpa_base;
	u32 level = 2;

	/* Identity level-2 PTs are contiguous, so this may span several PTs */
	ofs = l2_pt_ofs + (vram_offset - IDENTITY_OFFSET) * 8;
	flags = vm->pt_ops->pte_encode_addr(xe, 0, pat_index, level,
					    true, 0);

	/*
	 * Use 1GB pages when possible, last chunk always use 2M
	 * pages as mixing reserved memory (stolen, WOCPM) with a single
	 * mapping is not allowed on certain platforms.
	 */
	for (pos = dpa_base; pos < vram_limit;
	     pos += SZ_1G, ofs += 8) {
		if (pos + SZ_1G >= vram_limit) {
			entry = vm->pt_ops->pde_encode_bo(bo, pt_2m_ofs);
			xe_map_wr(xe, &bo->vmap, ofs, u64, entry);

			flags = vm->pt_ops->pte_encode_addr(xe, 0,
							    pat_index,
							    level - 1,
							    true, 0);

			for (ofs = pt_2m_ofs; pos < vram_limit;
			     pos += SZ_2M, ofs += 8) {
				if (pos + SZ_2M > vram_limit) {
					entry = vm->pt_ops->pde_encode_bo(bo, pt_4k_ofs);
					xe_map_wr(xe, &bo->vmap, ofs, u64, entry);

					flags = vm->pt_ops->pte_encode_addr(xe, 0,
									    pat_index,
									    level - 2,
									    true, 0);

					for (ofs = pt_4k_ofs; pos < vram_limit;
					     pos += SZ_4K, ofs += 8)
						xe_map_wr(xe, &bo->vmap, ofs, u64, pos | flags);
					break;
				}

				xe_map_wr(xe, &bo->vmap, ofs, u64, pos | flags);
			}
			break;	/* Ensure pos == vram_limit assert correct */
		}

		xe_map_wr(xe, &bo->vmap, ofs, u64, pos | flags);
	}

	xe_assert(xe, pos == vram_limit);
}

static int xe_migrate_pt_bo_alloc(struct xe_tile *tile, struct xe_migrate *m,
				  struct xe_vm *vm, struct drm_exec *exec)
{
	struct xe_bo *bo, *batch = tile->mem.kernel_bb_pool->bo;
	u32 num_entries = NUM_PT_SLOTS;
	u32 num_identity_pts = xe_migrate_identity_num_l2_pts(vm->xe);

	/* Can't bump NUM_PT_SLOTS too high */
	BUILD_BUG_ON(NUM_PT_SLOTS > SZ_2M/XE_PAGE_SIZE);
	/* Must be a multiple of 64K to support all platforms */
	BUILD_BUG_ON(NUM_PT_SLOTS * XE_PAGE_SIZE % SZ_64K);

	/* Need to be sure everything fits in the first PT, or create more */
	xe_tile_assert(tile, m->batch_base_ofs + xe_bo_size(batch) < SZ_2M);

	/* Level-3 PDE 0 is used for the kernel mappings */
	xe_tile_assert(tile, num_identity_pts < MAX_NUM_PTE);

	bo = xe_bo_create_pin_map(vm->xe, tile, vm,
				  num_entries * XE_PAGE_SIZE +
				  round_up((u64)num_identity_pts * XE_PAGE_SIZE, SZ_64K),
				  ttm_bo_type_kernel,
				  XE_BO_FLAG_VRAM_IF_DGFX(tile) |
				  XE_BO_FLAG_PAGETABLE, exec);
	if (IS_ERR(bo))
		return PTR_ERR(bo);

	m->pt_bo = bo;
	return 0;
}

static void xe_migrate_prepare_vm(struct xe_tile *tile, struct xe_migrate *m,
				  struct xe_vm *vm, u32 *ofs)
{
	struct xe_device *xe = tile_to_xe(tile);
	u16 pat_index = xe_cache_pat_idx(xe, XE_CACHE_WB);
	u8 id = tile->id;
	u32 num_entries = NUM_PT_SLOTS, num_level =
		xe_vm_pt_root(vm, id)->level;
#define VRAM_IDENTITY_MAP_PT_COUNT	4
	u32 num_setup = num_level + VRAM_IDENTITY_MAP_PT_COUNT;
#undef VRAM_IDENTITY_MAP_PT_COUNT
	u32 map_ofs, level, i;
	struct xe_bo *bo = m->pt_bo, *batch = tile->mem.kernel_bb_pool->bo;
	u64 entry;
	u64 pt_slots_end = NUM_PT_SLOTS * XE_PAGE_SIZE;

	/* PT44..PT47 reserved for 4K and 2M identity map */
	u64 l1_pt_ofs = pt_slots_end - 5 * XE_PAGE_SIZE;

	entry = vm->pt_ops->pde_encode_bo(bo, l1_pt_ofs);
	xe_pt_write(xe, &xe_vm_pt_root(vm, id)->bo->vmap, 0, entry);

	map_ofs = (num_entries - num_setup) * XE_PAGE_SIZE;

	/* Map the entire BO in our level 0 pt */
	for (i = 0, level = 0; i < num_entries; level++) {
		entry = vm->pt_ops->pte_encode_bo(bo, i * XE_PAGE_SIZE,
						  pat_index, 0);

		xe_map_wr(xe, &bo->vmap, map_ofs + level * 8, u64, entry);

		if (vm->flags & XE_VM_FLAG_64K)
			i += 16;
		else
			i += 1;
	}

	if (!IS_DGFX(xe)) {
		/* Write out batch too */
		m->batch_base_ofs = NUM_PT_SLOTS * XE_PAGE_SIZE;
		for (i = 0; i < xe_bo_size(batch);
		     i += vm->flags & XE_VM_FLAG_64K ? XE_64K_PAGE_SIZE :
		     XE_PAGE_SIZE) {
			entry = vm->pt_ops->pte_encode_bo(batch, i,
							  pat_index, 0);

			xe_map_wr(xe, &bo->vmap, map_ofs + level * 8, u64,
				  entry);
			level++;
		}
		if (xe->info.has_usm) {
			xe_tile_assert(tile, xe_bo_size(batch) == SZ_1M);

			batch = tile->primary_gt->usm.bb_pool->bo;
			m->usm_batch_base_ofs = m->batch_base_ofs + SZ_1M;
			xe_tile_assert(tile, xe_bo_size(batch) == SZ_512K);

			for (i = 0; i < xe_bo_size(batch);
			     i += vm->flags & XE_VM_FLAG_64K ? XE_64K_PAGE_SIZE :
			     XE_PAGE_SIZE) {
				entry = vm->pt_ops->pte_encode_bo(batch, i,
								  pat_index, 0);

				xe_map_wr(xe, &bo->vmap, map_ofs + level * 8, u64,
					  entry);
				level++;
			}
		}
	} else {
		u64 batch_addr = xe_bo_addr(batch, 0, XE_PAGE_SIZE);

		m->batch_base_ofs = xe_migrate_vram_ofs(xe, batch_addr, false);

		if (xe->info.has_usm) {
			batch = tile->primary_gt->usm.bb_pool->bo;
			batch_addr = xe_bo_addr(batch, 0, XE_PAGE_SIZE);
			m->usm_batch_base_ofs = xe_migrate_vram_ofs(xe, batch_addr, false);
		}
	}

	for (level = 1; level < num_level; level++) {
		u32 flags = 0;

		if (vm->flags & XE_VM_FLAG_64K && level == 1)
			flags = XE_PDE_64K;

		entry = vm->pt_ops->pde_encode_bo(bo, map_ofs + (u64)(level - 1) *
						  XE_PAGE_SIZE);
		xe_map_wr(xe, &bo->vmap, map_ofs + XE_PAGE_SIZE * level, u64,
			  entry | flags);
	}

	/* Write PDE's that point to our BO. */
	for (i = 0; i < map_ofs / XE_PAGE_SIZE; i++) {
		entry = vm->pt_ops->pde_encode_bo(bo, (u64)i * XE_PAGE_SIZE);

		xe_map_wr(xe, &bo->vmap, map_ofs + XE_PAGE_SIZE +
			  (i + 1) * 8, u64, entry);
	}

	/* Reserve 2M PDEs */
	level = 1;
	m->large_page_copy_ofs = NUM_PT_SLOTS << xe_pt_shift(level);
	m->large_page_copy_pdes = map_ofs + XE_PAGE_SIZE * level +
		NUM_PT_SLOTS * 8;

	/* Set up a 1GiB NULL mapping at 255GiB offset. */
	level = 2;
	xe_map_wr(xe, &bo->vmap, map_ofs + XE_PAGE_SIZE * level + 255 * 8, u64,
		  vm->pt_ops->pte_encode_addr(xe, 0, pat_index, level, IS_DGFX(xe), 0)
		  | XE_PTE_NULL);
	m->cleared_mem_ofs = (255ULL << xe_pt_shift(level));

	/* Identity map the entire vram at 512GiB offset */
	if (IS_DGFX(xe)) {
		u64 pt44_ofs = pt_slots_end - 4 * XE_PAGE_SIZE;
		u64 pt45_ofs = pt_slots_end - 3 * XE_PAGE_SIZE;
		u64 pt46_ofs = pt_slots_end - 2 * XE_PAGE_SIZE;
		u64 pt47_ofs = pt_slots_end - XE_PAGE_SIZE;
		u32 num_identity_pts = xe_migrate_identity_num_l2_pts(xe);
		resource_size_t actual_phy_size = xe_vram_region_actual_physical_size(xe->mem.vram);
		u64 identity_pts_ofs = pt_slots_end;

		xe_tile_assert(tile, num_level >= 3);
		xe_tile_assert(tile, xe_bo_size(bo) >= identity_pts_ofs +
			       (u64)num_identity_pts * XE_PAGE_SIZE);

		/* Hook identity level-2 PTs into level-3 PDEs 1..num_identity_pts */
		for (i = 0; i < num_identity_pts; i++) {
			u32 idx = IDENTITY_OFFSET / MAX_NUM_PTE + i;

			entry = vm->pt_ops->pde_encode_bo(bo, identity_pts_ofs +
							  (u64)i * XE_PAGE_SIZE);
			if (num_level == 3)
				xe_pt_write(xe, &xe_vm_pt_root(vm, id)->bo->vmap,
					    idx, entry);
			else
				xe_map_wr(xe, &bo->vmap, map_ofs + XE_PAGE_SIZE * 3 +
					  idx * 8, u64, entry);
		}

		xe_migrate_program_identity(xe, vm, bo, identity_pts_ofs,
					    IDENTITY_OFFSET, pat_index, pt46_ofs,
					    pt44_ofs);

		/*
		 * Identity map the entire vram for compressed pat_index for xe2+
		 * if flat ccs is enabled.
		 */
		if (GRAPHICS_VER(xe) >= 20 && xe_device_has_flat_ccs(xe)) {
			u16 comp_pat_index = xe_cache_pat_idx(xe, XE_CACHE_NONE_COMPRESSION);
			u64 vram_offset = IDENTITY_OFFSET +
				DIV_ROUND_UP_ULL(actual_phy_size, SZ_1G);

			xe_migrate_program_identity(xe, vm, bo, identity_pts_ofs,
						    vram_offset, comp_pat_index,
						    pt47_ofs, pt45_ofs);
		}
	}

	/*
	 * Example layout created above, with root level = 3:
	 * [PT0...PT7]: kernel PT's for copy/clear; 64 or 4KiB PTE's
	 * [PT41 = PDE 0] [PT44...PT47 = 4K and 2M vram identity maps]
	 * [PT48...]: dGPU only, level-2 PTs for the 1GiB vram identity maps,
	 *            hooked into level-3 PDE 1 onward (512GiB+ VA)
	 *
	 * This makes the lowest part of the VM point to the pagetables.
	 * Hence the lowest 2M in the vm should point to itself, with a few writes
	 * and flushes, other parts of the VM can be used either for copying and
	 * clearing.
	 *
	 * To make it easier to work, each scratch PT is put in slot (1 + PT #)
	 * everywhere, this allows lockless updates to scratch pages by using
	 * the different addresses in VM.
	 */

	if (ofs)
		*ofs = map_ofs;
}

static bool xe_migrate_needs_ccs_emit(struct xe_device *xe)
{
	return xe_device_has_flat_ccs(xe) && !(GRAPHICS_VER(xe) >= 20 && IS_DGFX(xe));
}

/**
 * xe_migrate_alloc - Allocate a migrate struct for a given &xe_tile
 * @tile: &xe_tile
 *
 * Allocates a &xe_migrate for a given tile.
 *
 * Return: &xe_migrate on success, or NULL when out of memory.
 */
struct xe_migrate *xe_migrate_alloc(struct xe_tile *tile)
{
	struct xe_migrate *m = drmm_kzalloc(&tile_to_xe(tile)->drm, sizeof(*m), GFP_KERNEL);

	if (m)
		m->tile = tile;
	return m;
}

static int xe_migrate_lock_prepare_vm(struct xe_tile *tile, struct xe_migrate *m, struct xe_vm *vm)
{
	struct xe_device *xe = tile_to_xe(tile);
	struct xe_validation_ctx ctx;
	struct drm_exec exec;
	u32 map_ofs;
	int err = 0;

	xe_validation_guard(&ctx, &xe->val, &exec, (struct xe_val_flags) {}, err) {
		err = xe_vm_drm_exec_lock(vm, &exec);
		if (err)
			return err;

		drm_exec_retry_on_contention(&exec);

		err = xe_migrate_pt_bo_alloc(tile, m, vm, &exec);
		if (err)
			return err;

		xe_migrate_prepare_vm(tile, m, vm, &map_ofs);
		drm_exec_retry_on_contention(&exec);
		xe_validation_retry_on_oom(&ctx, &err);
	}

	return err;
}

static struct dma_fence *__xe_migrate_job_push(struct xe_migrate *m,
					       struct xe_sched_job *job,
					       enum xe_ulls_state ulls)
{
	struct dma_fence *fence;

	lockdep_assert_held(&m->job_mutex);
	xe_tile_assert(m->tile, m->q == job->q);

	job->ulls = ulls;
	xe_sched_job_arm(job);
	fence = dma_fence_get(&job->drm.s_fence->finished);
	xe_sched_job_push(job);

	return fence;
}

/*
 * Arm and push a migration job, tagging it as a ULLS job and deferring the
 * ULLS exit while ULLS mode is active.
 *
 * Returns a reference to the job's finished fence.
 */
static struct dma_fence *xe_migrate_job_push(struct xe_migrate *m,
					     struct xe_sched_job *job)
{
	enum xe_ulls_state ulls = ULLS_NONE;

	lockdep_assert_held(&m->job_mutex);

	if (xe_migrate_ulls_enabled(m)) {
		ulls = ULLS_ACTIVE;
		mod_delayed_work(system_percpu_wq, &m->ulls.exit_work,
				 ULLS_EXIT_JIFFIES(m));
	}

	return __xe_migrate_job_push(m, job, ulls);
}

/**
 * xe_migrate_ulls_enter() - Enter ULLS mode
 * @m: The migration context.
 *
 * If DGFX, enter ULLS mode bypassing GuC / HW context switches by utilizing
 * semaphore and continuously running batches.
 */
void xe_migrate_ulls_enter(struct xe_migrate *m)
{
	struct xe_device *xe = tile_to_xe(m->tile);
	struct xe_sched_job *job = NULL;
	u64 batch_addr[2] = { 0, 0 };
	bool alloc = false;

	xe_assert(xe, xe->info.has_usm);

	if (!IS_DGFX(xe) || !m->ulls.exit_ms)
		return;

job_alloc:
	if (alloc) {
		/*
		 * Must be done outside job_mutex as that lock is tainted with
		 * reclaim.
		 */
		job = xe_sched_job_create(m->q, batch_addr);
		if (WARN_ON_ONCE(IS_ERR(job)))
			return;		/* Not fatal */
	}

	mutex_lock(&m->job_mutex);
	if (!xe_migrate_ulls_enabled(m)) {
		struct dma_fence *fence;

		if (!job) {
			alloc = true;
			mutex_unlock(&m->job_mutex);
			goto job_alloc;
		}

		/* Pairs with PM put on ULLS exit */
		xe_pm_runtime_get_noresume(xe);

		xe_sched_job_get(job);
		fence = __xe_migrate_job_push(m, job, ULLS_ENTER);
		dma_fence_put(fence);

		xe_dbg(xe, "Migrate ULLS mode enter");
		xe_migrate_ulls_toggle_enable(m, true);
	}
	if (job)
		xe_sched_job_put(job);
	if (xe_migrate_ulls_enabled(m))
		mod_delayed_work(system_percpu_wq, &m->ulls.exit_work,
				 ULLS_EXIT_JIFFIES(m));
	mutex_unlock(&m->job_mutex);
}

static void xe_migrate_ulls_exit(struct work_struct *work)
{
	struct xe_migrate *m = container_of(work, struct xe_migrate,
					    ulls.exit_work.work);
	struct xe_device *xe = tile_to_xe(m->tile);
	struct xe_sched_job *job = NULL;
	struct dma_fence *fence = NULL;
	u64 batch_addr[2] = { 0, 0 };
	int idx;

	xe_assert(xe, m->ulls.enabled);

	if (!drm_dev_enter(&xe->drm, &idx))
		return;

	/*
	 * Must be done outside job_mutex as that lock is tainted with
	 * reclaim and must be done holding a pm ref.
	 */
	job = xe_sched_job_create(m->q, batch_addr);
	if (WARN_ON_ONCE(IS_ERR(job))) {
		drm_dev_exit(idx);
		mod_delayed_work(system_percpu_wq, &m->ulls.exit_work,
				 ULLS_EXIT_JIFFIES(m));
		return;		/* Not fatal */
	}

	scoped_guard(mutex, &m->job_mutex) {
		if (xe_exec_queue_is_idle(m->q, 1)) {
			fence = __xe_migrate_job_push(m, job, ULLS_EXIT);

			/* Keep enter out until the context is off the HW */
			dma_fence_wait(fence, false);
			dma_fence_put(fence);

			xe_pm_runtime_put(xe);	/* Pairs with PM get in enter */
			xe_migrate_ulls_toggle_enable(m, false);
			cancel_delayed_work(&m->ulls.exit_work);

			xe_dbg(xe, "Migrate ULLS mode exit");
		} else {
			xe_sched_job_put(job);
			mod_delayed_work(system_percpu_wq, &m->ulls.exit_work,
					 ULLS_EXIT_JIFFIES(m));
		}
	}

	drm_dev_exit(idx);
}

/**
 * xe_migrate_flr_prepare() - Prepare migrate context for FLR
 * @m: The migration context
 */
void xe_migrate_flr_prepare(struct xe_migrate *m)
{
	struct xe_device *xe = tile_to_xe(m->tile);

	if (xe->info.has_usm) {
		flush_workqueue(xe->usm.prefetch_wq);
		flush_workqueue(xe->usm.pagefault_wq);
	}

	xe_migrate_ulls_fini(m);
}

/**
 * xe_migrate_reinit() - Re-initialize a migrate context
 * @m: The migration context
 *
 * Returns: 0 on success, negative error code otherwise.
 */
int xe_migrate_reinit(struct xe_migrate *m)
{
	int err;

	xe_migrate_prepare_vm(m->tile, m, m->q->vm, NULL);

	err = xe_exec_queue_reinit(m->q);
	if (err)
		return err;

	enable_delayed_work(&m->ulls.exit_work);
	return 0;
}

/**
 * xe_migrate_init() - Initialize a migrate context
 * @m: The migration context
 *
 * Return: 0 if successful, negative error code on failure
 */
int xe_migrate_init(struct xe_migrate *m)
{
	struct xe_tile *tile = m->tile;
	struct xe_gt *primary_gt = tile->primary_gt;
	struct xe_device *xe = tile_to_xe(tile);
	struct xe_vm *vm;
	int err;

	/* Special layout, prepared below.. */
	vm = xe_vm_create(xe, XE_VM_FLAG_MIGRATION |
			  XE_VM_FLAG_SET_TILE_ID(tile), NULL);
	if (IS_ERR(vm))
		return PTR_ERR(vm);

	err = xe_migrate_lock_prepare_vm(tile, m, vm);
	if (err)
		goto err_out;

	if (xe->info.has_usm) {
		struct xe_hw_engine *hwe0 = primary_gt->usm.paging_hwe0;
		u32 logical_mask = primary_gt->usm.paging_logical_mask;

		if (!hwe0 || !logical_mask) {
			err = -EINVAL;
			goto err_out;
		}

		/*
		 * XXX: Currently only reserving 1 (likely slow) BCS instance on
		 * PVC, may want to revisit if performance is needed.
		 */
		m->q = xe_exec_queue_create(xe, vm, logical_mask, 1, hwe0,
					    EXEC_QUEUE_FLAG_KERNEL |
					    EXEC_QUEUE_FLAG_HIGH_PRIORITY |
					    EXEC_QUEUE_FLAG_MIGRATE |
					    EXEC_QUEUE_FLAG_LOW_LATENCY, 0);
	} else {
		m->q = xe_exec_queue_create_class(xe, primary_gt, vm,
						  XE_ENGINE_CLASS_COPY,
						  EXEC_QUEUE_FLAG_KERNEL |
						  EXEC_QUEUE_FLAG_MIGRATE, 0);
	}
	if (IS_ERR(m->q)) {
		err = PTR_ERR(m->q);
		goto err_out;
	}

	mutex_init(&m->job_mutex);
	fs_reclaim_acquire(GFP_KERNEL);
	might_lock(&m->job_mutex);
	fs_reclaim_release(GFP_KERNEL);

	INIT_DELAYED_WORK(&m->ulls.exit_work, xe_migrate_ulls_exit);

	err = devm_add_action_or_reset(xe->drm.dev, xe_migrate_fini, m);
	if (err)
		return err;

	if (IS_DGFX(xe)) {
		if (xe_migrate_needs_ccs_emit(xe))
			/* min chunk size corresponds to 4K of CCS Metadata */
			m->min_chunk_size = SZ_4K * SZ_64K /
				xe_device_ccs_bytes(xe, SZ_64K);
		else
			/* Somewhat arbitrary to avoid a huge amount of blits */
			m->min_chunk_size = SZ_64K;
		m->min_chunk_size = roundup_pow_of_two(m->min_chunk_size);
		drm_dbg(&xe->drm, "Migrate min chunk size is 0x%08llx\n",
			(unsigned long long)m->min_chunk_size);
	}

	m->ulls.exit_ms =
		xe_configfs_get_migrate_ulls_period_ms(to_pci_dev(xe->drm.dev));

	return err;

err_out:
	xe_vm_close_and_put(vm);
	return err;

}

static u64 max_mem_transfer_per_pass(struct xe_device *xe)
{
	if (!IS_DGFX(xe) && xe_device_has_flat_ccs(xe))
		return MAX_CCS_LIMITED_TRANSFER;

	return MAX_PREEMPTDISABLE_TRANSFER;
}

static u64 xe_migrate_res_sizes(struct xe_migrate *m, struct xe_res_cursor *cur)
{
	struct xe_device *xe = tile_to_xe(m->tile);
	u64 size = min_t(u64, max_mem_transfer_per_pass(xe), cur->remaining);

	if (mem_type_is_vram(cur->mem_type)) {
		/*
		 * VRAM we want to blit in chunks with sizes aligned to
		 * min_chunk_size in order for the offset to CCS metadata to be
		 * page-aligned. If it's the last chunk it may be smaller.
		 *
		 * Another constraint is that we need to limit the blit to
		 * the VRAM block size, unless size is smaller than
		 * min_chunk_size.
		 */
		u64 chunk = max_t(u64, cur->size, m->min_chunk_size);

		size = min_t(u64, size, chunk);
		if (size > m->min_chunk_size)
			size = round_down(size, m->min_chunk_size);
	}

	return size;
}

static bool xe_migrate_allow_identity(u64 size, const struct xe_res_cursor *cur)
{
	/* Stolen is not mapped into identity mapping */
	if (cur->mem_type == XE_PL_STOLEN)
		return false;

	/* If the chunk is not fragmented, allow identity map. */
	return cur->size >= size;
}

#define PTE_UPDATE_FLAG_IS_VRAM		BIT(0)
#define PTE_UPDATE_FLAG_IS_COMP_PTE	BIT(1)

static u32 pte_update_size(struct xe_migrate *m,
			   u32 flags,
			   struct ttm_resource *res,
			   struct xe_res_cursor *cur,
			   u64 *L0, u64 *L0_ofs, u32 *L0_pt,
			   u32 cmd_size, u32 pt_ofs, u32 avail_pts)
{
	u32 cmds = 0;
	bool is_vram = PTE_UPDATE_FLAG_IS_VRAM & flags;
	bool is_comp_pte = PTE_UPDATE_FLAG_IS_COMP_PTE & flags;

	*L0_pt = pt_ofs;
	if (is_vram && xe_migrate_allow_identity(*L0, cur)) {
		/* Offset into identity map. */
		*L0_ofs = xe_migrate_vram_ofs(tile_to_xe(m->tile),
					      cur->start + vram_region_gpu_offset(res),
					      is_comp_pte);
		cmds += cmd_size;
	} else {
		/* Clip L0 to available size */
		u64 size = min(*L0, (u64)avail_pts * SZ_2M);
		u32 num_4k_pages = (size + XE_PAGE_SIZE - 1) >> XE_PTE_SHIFT;

		*L0 = size;
		*L0_ofs = xe_migrate_vm_addr(pt_ofs, 0);

		/* MI_STORE_DATA_IMM */
		cmds += 3 * DIV_ROUND_UP(num_4k_pages, MAX_PTE_PER_SDI);

		/* PDE qwords */
		cmds += num_4k_pages * 2;

		/* Each chunk has a single blit command */
		cmds += cmd_size;
	}

	return cmds;
}

static void emit_pte(struct xe_migrate *m,
		     struct xe_bb *bb, u32 at_pt,
		     bool is_vram, bool is_comp_pte,
		     struct xe_res_cursor *cur,
		     u32 size, struct ttm_resource *res)
{
	struct xe_device *xe = tile_to_xe(m->tile);
	struct xe_vm *vm = m->q->vm;
	struct xe_bo *bo = ttm_to_xe_bo(res->bo);
	enum ttm_caching caching = ttm_cached;
	u16 pat_index;
	u32 ptes;
	u64 ofs = (u64)at_pt * XE_PAGE_SIZE;
	u64 cur_ofs;

	if (!is_vram && bo->ttm.ttm)
		caching = bo->ttm.ttm->caching;

	pat_index = xe_migrate_pat_index(xe, caching, is_comp_pte);

	ptes = DIV_ROUND_UP(size, XE_PAGE_SIZE);

	while (ptes) {
		u32 chunk = min(MAX_PTE_PER_SDI, ptes);

		bb->cs[bb->len++] = MI_STORE_DATA_IMM | MI_SDI_NUM_QW(chunk);
		bb->cs[bb->len++] = ofs;
		bb->cs[bb->len++] = 0;

		cur_ofs = ofs;
		ofs += chunk * 8;
		ptes -= chunk;

		while (chunk--) {
			u64 addr, flags = 0;

			addr = xe_res_dma(cur) & PAGE_MASK;
			/* Stolen sysmem also needs gpu offset */
			addr += vram_region_gpu_offset(res);

			if (is_vram && vm->flags & XE_VM_FLAG_64K) {
				u64 va = cur_ofs * XE_PAGE_SIZE / 8;

				xe_assert(xe, (va & (SZ_64K - 1)) ==
					  (addr & (SZ_64K - 1)));

				flags |= XE_PTE_PS64;
			}

			addr = vm->pt_ops->pte_encode_addr(m->tile->xe,
							   addr, pat_index,
							   0, is_vram, flags);
			bb->cs[bb->len++] = lower_32_bits(addr);
			bb->cs[bb->len++] = upper_32_bits(addr);

			xe_res_next(cur, min_t(u32, size, PAGE_SIZE));
			cur_ofs += 8;
		}
	}
}

#define EMIT_COPY_CCS_DW 5
static void emit_copy_ccs(struct xe_gt *gt, struct xe_bb *bb,
			  u64 dst_ofs, bool dst_is_indirect,
			  u64 src_ofs, bool src_is_indirect,
			  u32 size)
{
	struct xe_device *xe = gt_to_xe(gt);
	u32 *cs = bb->cs + bb->len;
	u32 num_ccs_blks;
	u32 num_pages;
	u32 ccs_copy_size;
	u32 mocs;

	if (GRAPHICS_VERx100(xe) >= 2000) {
		num_pages = DIV_ROUND_UP(size, XE_PAGE_SIZE);
		xe_gt_assert(gt, FIELD_FIT(XE2_CCS_SIZE_MASK, num_pages - 1));

		ccs_copy_size = REG_FIELD_PREP(XE2_CCS_SIZE_MASK, num_pages - 1);
		mocs = FIELD_PREP(XE2_XY_CTRL_SURF_MOCS_INDEX_MASK, gt->mocs.uc_index);

	} else {
		num_ccs_blks = DIV_ROUND_UP(xe_device_ccs_bytes(gt_to_xe(gt), size),
					    NUM_CCS_BYTES_PER_BLOCK);
		xe_gt_assert(gt, FIELD_FIT(CCS_SIZE_MASK, num_ccs_blks - 1));

		ccs_copy_size = REG_FIELD_PREP(CCS_SIZE_MASK, num_ccs_blks - 1);
		mocs = FIELD_PREP(XY_CTRL_SURF_MOCS_MASK, gt->mocs.uc_index);
	}

	*cs++ = XY_CTRL_SURF_COPY_BLT |
		(src_is_indirect ? 0x0 : 0x1) << SRC_ACCESS_TYPE_SHIFT |
		(dst_is_indirect ? 0x0 : 0x1) << DST_ACCESS_TYPE_SHIFT |
		ccs_copy_size;
	*cs++ = lower_32_bits(src_ofs);
	*cs++ = upper_32_bits(src_ofs) | mocs;
	*cs++ = lower_32_bits(dst_ofs);
	*cs++ = upper_32_bits(dst_ofs) | mocs;

	bb->len = cs - bb->cs;
}

static u32 blt_fast_copy_cmd_len(struct xe_device *xe)
{
	return 10;
}

static u32 blt_mem_copy_cmd_len(struct xe_device *xe)
{
	return 10;
}

static u32 emit_copy_cmd_len(struct xe_device *xe)
{
	return (xe->info.has_mem_copy_instr) ? blt_mem_copy_cmd_len(xe) :
		  blt_fast_copy_cmd_len(xe);
}

static void emit_xy_fast_copy(struct xe_gt *gt, struct xe_bb *bb, u64 src_ofs,
			      u64 dst_ofs, unsigned int size,
			      unsigned int pitch)
{
	struct xe_device *xe = gt_to_xe(gt);
	u32 mocs = 0;
	u32 tile_y = 0;
	u32 len;

	xe_gt_assert(gt, !(pitch & 3));
	xe_gt_assert(gt, size / pitch <= S16_MAX);
	xe_gt_assert(gt, pitch / 4 <= S16_MAX);
	xe_gt_assert(gt, pitch <= U16_MAX);

	if (GRAPHICS_VER(xe) >= 20)
		mocs = FIELD_PREP(XE2_XY_FAST_COPY_BLT_MOCS_INDEX_MASK, gt->mocs.uc_index);

	if (GRAPHICS_VERx100(xe) >= 1250)
		tile_y = XY_FAST_COPY_BLT_D1_SRC_TILE4 | XY_FAST_COPY_BLT_D1_DST_TILE4;

	len = blt_fast_copy_cmd_len(xe);
	bb->cs[bb->len++] = XY_FAST_COPY_BLT_CMD | (len - 2);
	bb->cs[bb->len++] = XY_FAST_COPY_BLT_DEPTH_32 | pitch | tile_y | mocs;
	bb->cs[bb->len++] = 0;
	bb->cs[bb->len++] = (size / pitch) << 16 | pitch / 4;
	bb->cs[bb->len++] = lower_32_bits(dst_ofs);
	bb->cs[bb->len++] = upper_32_bits(dst_ofs);
	bb->cs[bb->len++] = 0;
	bb->cs[bb->len++] = pitch | mocs;
	bb->cs[bb->len++] = lower_32_bits(src_ofs);
	bb->cs[bb->len++] = upper_32_bits(src_ofs);
}

#define PAGE_COPY_MODE_PS SZ_256 /* hw uses 256 bytes as the page-size */
static void emit_mem_copy(struct xe_gt *gt, struct xe_bb *bb, u64 src_ofs,
			  u64 dst_ofs, unsigned int size, unsigned int pitch)
{
	u32 mode, copy_type, width;
	u32 len;

	xe_gt_assert(gt, IS_ALIGNED(size, pitch));
	xe_gt_assert(gt, pitch <= U16_MAX);
	xe_gt_assert(gt, pitch);
	xe_gt_assert(gt, size);

	if (IS_ALIGNED(size, PAGE_COPY_MODE_PS) &&
	    IS_ALIGNED(lower_32_bits(src_ofs), PAGE_COPY_MODE_PS) &&
	    IS_ALIGNED(lower_32_bits(dst_ofs), PAGE_COPY_MODE_PS)) {
		mode = MEM_COPY_PAGE_COPY_MODE;
		copy_type = 0; /* linear copy */
		width = size / PAGE_COPY_MODE_PS;
	} else if (pitch > 1) {
		xe_gt_assert(gt, size / pitch <= U16_MAX);
		mode = 0; /* BYTE_COPY */
		copy_type = MEM_COPY_MATRIX_COPY;
		width = pitch;
	} else {
		mode = 0; /* BYTE_COPY */
		copy_type = 0; /* linear copy */
		width = size;
	}

	xe_gt_assert(gt, width <= U16_MAX);

	len = blt_mem_copy_cmd_len(gt_to_xe(gt));

	bb->cs[bb->len++] = MEM_COPY_CMD | mode | copy_type | (len - 2);
	bb->cs[bb->len++] = width - 1;
	bb->cs[bb->len++] = size / pitch - 1; /* ignored by hw for page-copy/linear above */
	bb->cs[bb->len++] = pitch - 1;
	bb->cs[bb->len++] = pitch - 1;
	bb->cs[bb->len++] = lower_32_bits(src_ofs);
	bb->cs[bb->len++] = upper_32_bits(src_ofs);
	bb->cs[bb->len++] = lower_32_bits(dst_ofs);
	bb->cs[bb->len++] = upper_32_bits(dst_ofs);
	bb->cs[bb->len++] = FIELD_PREP(MEM_COPY_SRC_MOCS_INDEX_MASK, gt->mocs.uc_index) |
			    FIELD_PREP(MEM_COPY_DST_MOCS_INDEX_MASK, gt->mocs.uc_index);
}

static void emit_copy(struct xe_gt *gt, struct xe_bb *bb,
		      u64 src_ofs, u64 dst_ofs, unsigned int size,
		      unsigned int pitch)
{
	struct xe_device *xe = gt_to_xe(gt);

	if (xe->info.has_mem_copy_instr)
		emit_mem_copy(gt, bb, src_ofs, dst_ofs, size, pitch);
	else
		emit_xy_fast_copy(gt, bb, src_ofs, dst_ofs, size, pitch);
}

static u64 xe_migrate_batch_base(struct xe_migrate *m, bool usm)
{
	return usm ? m->usm_batch_base_ofs : m->batch_base_ofs;
}

static u32 xe_migrate_ccs_copy(struct xe_migrate *m,
			       struct xe_bb *bb,
			       u64 src_ofs, bool src_is_indirect,
			       u64 dst_ofs, bool dst_is_indirect, u32 dst_size,
			       u64 ccs_ofs, bool copy_ccs)
{
	struct xe_gt *gt = m->tile->primary_gt;
	u32 flush_flags = 0;

	if (!copy_ccs && dst_is_indirect) {
		/*
		 * If the src is already in vram, then it should already
		 * have been cleared by us, or has been populated by the
		 * user. Make sure we copy the CCS aux state as-is.
		 *
		 * Otherwise if the bo doesn't have any CCS metadata attached,
		 * we still need to clear it for security reasons.
		 */
		u64 ccs_src_ofs =  src_is_indirect ? src_ofs : m->cleared_mem_ofs;

		emit_copy_ccs(gt, bb,
			      dst_ofs, true,
			      ccs_src_ofs, src_is_indirect, dst_size);

		flush_flags = MI_FLUSH_DW_CCS;
	} else if (copy_ccs) {
		if (!src_is_indirect)
			src_ofs = ccs_ofs;
		else if (!dst_is_indirect)
			dst_ofs = ccs_ofs;

		xe_gt_assert(gt, src_is_indirect || dst_is_indirect);

		emit_copy_ccs(gt, bb, dst_ofs, dst_is_indirect, src_ofs,
			      src_is_indirect, dst_size);
		if (dst_is_indirect)
			flush_flags = MI_FLUSH_DW_CCS;
	}

	return flush_flags;
}

static bool is_devmem(struct xe_bo *bo, struct ttm_resource *res)
{
	if (mem_type_is_vram(res->mem_type))
		return true;

	/*
	 * Stolen is only device memory on newer platforms.
	 *
	 * On older platforms where stolen is mapped to GGTT,
	 * it is mapped as system memory.
	 */
	if (res->mem_type != XE_PL_STOLEN ||
	    xe_ttm_stolen_cpu_access_needs_ggtt(xe_bo_device(bo)))
		return false;

	return true;
}

static struct dma_fence *__xe_migrate_copy(struct xe_migrate *m,
					   struct xe_bo *src_bo,
					   struct xe_bo *dst_bo,
					   struct ttm_resource *src,
					   struct ttm_resource *dst,
					   bool copy_only_ccs,
					   bool is_vram_resolve,
					   bool intr)
{
	struct xe_gt *gt = m->tile->primary_gt;
	struct xe_device *xe = gt_to_xe(gt);
	struct dma_fence *fence = NULL;
	u64 size = xe_bo_size(src_bo);
	struct xe_res_cursor src_it, dst_it, ccs_it;
	u64 src_L0_ofs, dst_L0_ofs;
	u32 src_L0_pt, dst_L0_pt;
	u64 src_L0, dst_L0;
	int pass = 0;
	int err;
	bool src_is_pltt = src->mem_type == XE_PL_TT;
	bool dst_is_pltt = dst->mem_type == XE_PL_TT;
	bool src_is_vram = is_devmem(src_bo, src);
	bool dst_is_vram = is_devmem(dst_bo, dst);
	bool type_device = src_bo->ttm.type == ttm_bo_type_device;
	bool needs_ccs_emit = type_device && xe_migrate_needs_ccs_emit(xe);
	bool copy_ccs = xe_device_has_flat_ccs(xe) &&
		xe_bo_needs_ccs_pages(src_bo) && xe_bo_needs_ccs_pages(dst_bo);
	bool copy_system_ccs = copy_ccs && (!src_is_vram || !dst_is_vram);

	/*
	 * For decompression operation, always use the compression PAT index.
	 * Otherwise, only use the compression PAT index for device memory
	 * when copying from VRAM to system memory.
	 */
	bool use_comp_pat = is_vram_resolve || (type_device &&
			    xe_device_has_flat_ccs(xe) &&
			    GRAPHICS_VER(xe) >= 20 && src_is_vram && !dst_is_vram);

	/* Copying CCS between two different BOs is not supported yet. */
	if (XE_WARN_ON(copy_ccs && src_bo != dst_bo))
		return ERR_PTR(-EINVAL);

	if (src_bo != dst_bo && XE_WARN_ON(xe_bo_size(src_bo) != xe_bo_size(dst_bo)))
		return ERR_PTR(-EINVAL);

	if (!src_is_vram && src->mem_type != XE_PL_STOLEN)
		xe_res_first_sg(xe_bo_sg(src_bo), 0, size, &src_it);
	else
		xe_res_first(src, 0, size, &src_it);
	if (!dst_is_vram && dst->mem_type != XE_PL_STOLEN)
		xe_res_first_sg(xe_bo_sg(dst_bo), 0, size, &dst_it);
	else
		xe_res_first(dst, 0, size, &dst_it);

	if (copy_system_ccs)
		xe_res_first_sg(xe_bo_sg(src_bo), xe_bo_ccs_pages_start(src_bo),
				PAGE_ALIGN(xe_device_ccs_bytes(xe, size)),
				&ccs_it);

	while (size) {
		u32 batch_size = 1; /* MI_BATCH_BUFFER_END */
		struct xe_sched_job *job;
		struct xe_bb *bb;
		u32 flush_flags = 0;
		u32 update_idx;
		u64 ccs_ofs, ccs_size;
		u32 ccs_pt;
		u32 pte_flags;

		bool usm = xe->info.has_usm;
		u32 avail_pts = max_mem_transfer_per_pass(xe) / LEVEL0_PAGE_TABLE_ENCODE_SIZE;

		src_L0 = xe_migrate_res_sizes(m, &src_it);
		dst_L0 = xe_migrate_res_sizes(m, &dst_it);

		drm_dbg(&xe->drm, "Pass %u, sizes: %llu & %llu\n",
			pass++, src_L0, dst_L0);

		src_L0 = min(src_L0, dst_L0);

		pte_flags = src_is_vram ? PTE_UPDATE_FLAG_IS_VRAM : 0;
		pte_flags |= use_comp_pat ? PTE_UPDATE_FLAG_IS_COMP_PTE : 0;
		batch_size += pte_update_size(m, pte_flags, src, &src_it, &src_L0,
					      &src_L0_ofs, &src_L0_pt, 0, 0,
					      avail_pts);
		if (copy_only_ccs) {
			dst_L0_ofs = src_L0_ofs;
		} else {
			pte_flags = dst_is_vram ? PTE_UPDATE_FLAG_IS_VRAM : 0;
			batch_size += pte_update_size(m, pte_flags, dst,
						      &dst_it, &src_L0,
						      &dst_L0_ofs, &dst_L0_pt,
						      0, avail_pts, avail_pts);
		}

		if (copy_system_ccs) {
			xe_assert(xe, type_device);
			ccs_size = xe_device_ccs_bytes(xe, src_L0);
			batch_size += pte_update_size(m, 0, NULL, &ccs_it, &ccs_size,
						      &ccs_ofs, &ccs_pt, 0,
						      2 * avail_pts,
						      avail_pts);
			xe_assert(xe, IS_ALIGNED(ccs_it.start, PAGE_SIZE));
		}

		/* Add copy commands size here */
		batch_size += ((copy_only_ccs) ? 0 : emit_copy_cmd_len(xe)) +
			((needs_ccs_emit ? EMIT_COPY_CCS_DW : 0));

		bb = __xe_bb_new(gt, batch_size, usm, !fence && intr);
		if (IS_ERR(bb)) {
			err = PTR_ERR(bb);
			goto err_sync;
		}

		if (src_is_vram && xe_migrate_allow_identity(src_L0, &src_it))
			xe_res_next(&src_it, src_L0);
		else
			emit_pte(m, bb, src_L0_pt, src_is_vram, copy_system_ccs || use_comp_pat,
				 &src_it, src_L0, src);

		if (dst_is_vram && xe_migrate_allow_identity(src_L0, &dst_it))
			xe_res_next(&dst_it, src_L0);
		else if (!copy_only_ccs)
			emit_pte(m, bb, dst_L0_pt, dst_is_vram, copy_system_ccs,
				 &dst_it, src_L0, dst);

		if (copy_system_ccs)
			emit_pte(m, bb, ccs_pt, false, false, &ccs_it, ccs_size, src);

		bb->cs[bb->len++] = MI_BATCH_BUFFER_END;
		update_idx = bb->len;

		if (!copy_only_ccs)
			emit_copy(gt, bb, src_L0_ofs, dst_L0_ofs, src_L0, XE_PAGE_SIZE);

		if (needs_ccs_emit)
			flush_flags = xe_migrate_ccs_copy(m, bb, src_L0_ofs,
							  IS_DGFX(xe) ? src_is_vram : src_is_pltt,
							  dst_L0_ofs,
							  IS_DGFX(xe) ? dst_is_vram : dst_is_pltt,
							  src_L0, ccs_ofs, copy_ccs);

		job = xe_bb_create_migration_job(m->q, bb,
						 xe_migrate_batch_base(m, usm),
						 update_idx);
		if (IS_ERR(job)) {
			err = PTR_ERR(job);
			goto err;
		}

		xe_sched_job_add_migrate_flush(job, flush_flags | MI_INVALIDATE_TLB);
		if (!fence) {
			err = xe_sched_job_add_deps(job, src_bo->ttm.base.resv,
						    DMA_RESV_USAGE_BOOKKEEP);
			if (!err && src_bo->ttm.base.resv != dst_bo->ttm.base.resv)
				err = xe_sched_job_add_deps(job, dst_bo->ttm.base.resv,
							    DMA_RESV_USAGE_BOOKKEEP);
			if (err)
				goto err_job;
		}

		mutex_lock(&m->job_mutex);
		dma_fence_put(fence);
		fence = xe_migrate_job_push(m, job);

		xe_migrate_fence_set(m, fence);

		mutex_unlock(&m->job_mutex);

		xe_bb_free(bb, fence);
		size -= src_L0;
		continue;

err_job:
		xe_sched_job_put(job);
err:
		xe_bb_free(bb, NULL);

err_sync:
		/* Sync partial copy if any. FIXME: under job_mutex? */
		if (fence) {
			dma_fence_wait(fence, false);
			dma_fence_put(fence);
		}

		return ERR_PTR(err);
	}

	return fence;
}

/**
 * xe_migrate_copy() - Copy content of TTM resources.
 * @m: The migration context.
 * @src_bo: The buffer object @src is currently bound to.
 * @dst_bo: If copying between resources created for the same bo, set this to
 * the same value as @src_bo. If copying between buffer objects, set it to
 * the buffer object @dst is currently bound to.
 * @src: The source TTM resource.
 * @dst: The dst TTM resource.
 * @copy_only_ccs: If true copy only CCS metadata
 * @intr: Whether to perform any wait interruptibly
 *
 * Copies the contents of @src to @dst: On flat CCS devices,
 * the CCS metadata is copied as well if needed, or if not present,
 * the CCS metadata of @dst is cleared for security reasons.
 *
 * Return: Pointer to a dma_fence representing the last copy batch, or
 * an error pointer on failure. If there is a failure, any copy operation
 * started by the function call has been synced.
 */
struct dma_fence *xe_migrate_copy(struct xe_migrate *m,
				  struct xe_bo *src_bo,
				  struct xe_bo *dst_bo,
				  struct ttm_resource *src,
				  struct ttm_resource *dst,
				  bool copy_only_ccs,
				  bool intr)
{
	return __xe_migrate_copy(m, src_bo, dst_bo, src, dst, copy_only_ccs, false, intr);
}

/**
 * xe_migrate_resolve() - Resolve and decompress a buffer object if required.
 * @m: The migrate context
 * @bo: The buffer object to resolve
 * @res: The reservation object
 *
 * Wrapper around __xe_migrate_copy() with is_vram_resolve set to true
 * to trigger decompression if needed.
 *
 * Return: A dma_fence that signals on completion, or an ERR_PTR on failure.
 */
struct dma_fence *xe_migrate_resolve(struct xe_migrate *m,
				     struct xe_bo *bo,
				     struct ttm_resource *res)
{
	return __xe_migrate_copy(m, bo, bo, res, res, false, true, true);
}

/**
 * xe_migrate_lrc() - Get the LRC from migrate context.
 * @migrate: Migrate context.
 *
 * Return: Pointer to LRC on success, error on failure
 */
struct xe_lrc *xe_migrate_lrc(struct xe_migrate *migrate)
{
	return migrate->q->lrc[0];
}

/* XXX: With CPU binds this can be removed in a follow up */
#define NUM_KERNEL_PDE 15

static u64 migrate_vm_ppgtt_addr_tlb_inval(void)
{
	/*
	 * The migrate VM is self-referential so it can modify its own PTEs (see
	 * pte_update_size() or emit_pte() functions). We reserve NUM_KERNEL_PDE
	 * entries for kernel operations (copies, clears, CCS migrate), and
	 * suballocate the rest to user operations (binds/unbinds). With
	 * NUM_KERNEL_PDE = 15, NUM_KERNEL_PDE - 1 is already used for PTE updates,
	 * so assign NUM_KERNEL_PDE - 2 for TLB invalidation.
	 */
	return (NUM_KERNEL_PDE - 2) * XE_PAGE_SIZE;
}

static int emit_flush_invalidate(u32 *dw, int i, u32 flags)
{
	u64 addr = migrate_vm_ppgtt_addr_tlb_inval();

	dw[i++] = MI_FLUSH_DW | MI_INVALIDATE_TLB | MI_FLUSH_DW_OP_STOREDW |
		  MI_FLUSH_IMM_DW | flags;
	dw[i++] = lower_32_bits(addr);
	dw[i++] = upper_32_bits(addr);
	dw[i++] = MI_NOOP;
	dw[i++] = MI_NOOP;

	return i;
}

/**
 * xe_migrate_ccs_rw_copy() - Copy content of TTM resources.
 * @tile: Tile whose migration context to be used.
 * @q : Execution to be used along with migration context.
 * @src_bo: The buffer object @src is currently bound to.
 * @new_mem: The (not yet committed) destination resource @src_bo is being
 *          moved into; src_bo->ttm.resource is still the old resource.
 * @read_write : Creates BB commands for CCS read/write.
 *
 * Creates batch buffer instructions to copy CCS metadata from CCS pool to
 * memory and vice versa.
 *
 * This function should only be called for IGPU.
 *
 * Return: 0 if successful, negative error code on failure.
 */
int xe_migrate_ccs_rw_copy(struct xe_tile *tile, struct xe_exec_queue *q,
			   struct xe_bo *src_bo,
			   struct ttm_resource *new_mem,
			   enum xe_sriov_vf_ccs_rw_ctxs read_write)

{
	bool src_is_pltt = read_write == XE_SRIOV_VF_CCS_READ_CTX;
	bool dst_is_pltt = read_write == XE_SRIOV_VF_CCS_WRITE_CTX;
	struct ttm_resource *src = new_mem;
	struct xe_migrate *m = tile->migrate;
	struct xe_gt *gt = tile->primary_gt;
	u32 batch_size, batch_size_allocated;
	struct xe_device *xe = gt_to_xe(gt);
	struct xe_res_cursor src_it, ccs_it;
	struct xe_mem_pool *bb_pool;
	struct xe_sriov_vf_ccs_ctx *ctx;
	u64 size = xe_bo_size(src_bo);
	struct xe_mem_pool_node *bb;
	u64 src_L0, src_L0_ofs;
	struct xe_bb xe_bb_tmp;
	u32 src_L0_pt;
	int err;

	ctx = &xe->sriov.vf.ccs.contexts[read_write];

	xe_res_first_sg(xe_bo_sg(src_bo), 0, size, &src_it);

	xe_res_first_sg(xe_bo_sg(src_bo), xe_bo_ccs_pages_start(src_bo),
			PAGE_ALIGN(xe_device_ccs_bytes(xe, size)),
			&ccs_it);

	/* Calculate Batch buffer size */
	batch_size = 0;
	while (size) {
		batch_size += 10; /* Flush + ggtt addr + 2 NOP */
		u64 ccs_ofs, ccs_size;
		u32 ccs_pt;

		u32 avail_pts = max_mem_transfer_per_pass(xe) / LEVEL0_PAGE_TABLE_ENCODE_SIZE;

		src_L0 = min_t(u64, max_mem_transfer_per_pass(xe), size);

		batch_size += pte_update_size(m, false, src, &src_it, &src_L0,
					      &src_L0_ofs, &src_L0_pt, 0, 0,
					      avail_pts);

		ccs_size = xe_device_ccs_bytes(xe, src_L0);
		batch_size += pte_update_size(m, 0, NULL, &ccs_it, &ccs_size, &ccs_ofs,
					      &ccs_pt, 0, avail_pts, avail_pts);
		xe_assert(xe, IS_ALIGNED(ccs_it.start, PAGE_SIZE));

		/* Add copy commands size here */
		batch_size += EMIT_COPY_CCS_DW;

		size -= src_L0;
	}

	bb = xe_mem_pool_alloc_node();
	if (IS_ERR(bb))
		return PTR_ERR(bb);

	bb_pool = ctx->mem.ccs_bb_pool;
	scoped_guard(mutex, xe_mem_pool_bo_swap_guard(bb_pool)) {
		xe_mem_pool_swap_shadow_locked(bb_pool);

		err = xe_mem_pool_insert_node(bb_pool, bb, batch_size * sizeof(u32));
		if (err) {
			xe_gt_err(gt, "BB allocation failed.\n");
			kfree(bb);
			return err;
		}

		batch_size_allocated = batch_size;
		size = xe_bo_size(src_bo);
		batch_size = 0;

		xe_bb_tmp = (struct xe_bb){ .cs = xe_mem_pool_node_cpu_addr(bb), .len = 0 };
		/*
		 * Emit PTE and copy commands here.
		 * The CCS copy command can only support limited size. If the size to be
		 * copied is more than the limit, divide copy into chunks. So, calculate
		 * sizes here again before copy command is emitted.
		 */

		while (size) {
			batch_size += 10; /* Flush + ggtt addr + 2 NOP */
			u32 flush_flags = 0;
			u64 ccs_ofs, ccs_size;
			u32 ccs_pt;

			u32 avail_pts = max_mem_transfer_per_pass(xe) /
					LEVEL0_PAGE_TABLE_ENCODE_SIZE;

			src_L0 = xe_migrate_res_sizes(m, &src_it);

			batch_size += pte_update_size(m, false, src, &src_it, &src_L0,
						      &src_L0_ofs, &src_L0_pt, 0, 0,
						      avail_pts);

			ccs_size = xe_device_ccs_bytes(xe, src_L0);
			batch_size += pte_update_size(m, 0, NULL, &ccs_it, &ccs_size, &ccs_ofs,
						      &ccs_pt, 0, avail_pts, avail_pts);
			xe_assert(xe, IS_ALIGNED(ccs_it.start, PAGE_SIZE));
			batch_size += EMIT_COPY_CCS_DW;

			emit_pte(m, &xe_bb_tmp, src_L0_pt, false, true, &src_it, src_L0, src);

			emit_pte(m, &xe_bb_tmp, ccs_pt, false, false, &ccs_it, ccs_size, src);

			xe_bb_tmp.len = emit_flush_invalidate(xe_bb_tmp.cs, xe_bb_tmp.len,
							      flush_flags);
			flush_flags = xe_migrate_ccs_copy(m, &xe_bb_tmp, src_L0_ofs, src_is_pltt,
							  src_L0_ofs, dst_is_pltt,
							  src_L0, ccs_ofs, true);
			xe_bb_tmp.len = emit_flush_invalidate(xe_bb_tmp.cs, xe_bb_tmp.len,
							      flush_flags);

			size -= src_L0;
		}

		xe_assert(xe, (batch_size_allocated == xe_bb_tmp.len));
		xe_assert(xe, bb->sa_node.size == xe_bb_tmp.len * sizeof(u32));
		src_bo->bb_ccs[read_write] = bb;

		xe_sriov_vf_ccs_rw_update_bb_addr(ctx);
		xe_mem_pool_sync_shadow_locked(bb);
	}

	return 0;
}

/**
 * xe_migrate_ccs_rw_copy_clear() - Clear the CCS read/write batch buffer
 * content.
 * @src_bo: The buffer object @src is currently bound to.
 * @read_write : Creates BB commands for CCS read/write.
 * @bound: Device is bound
 *
 * Directly clearing the BB lacks atomicity and can lead to undefined
 * behavior if the vCPU is halted mid-operation during the clearing
 * process. To avoid this issue, we use a shadow buffer object approach.
 *
 * First swap the SA BO address with the shadow BO, perform the clearing
 * operation on the BB, update the shadow BO in the ring buffer, then
 * sync the shadow and the actual buffer to maintain consistency.
 *
 * Returns: None.
 */
void xe_migrate_ccs_rw_copy_clear(struct xe_bo *src_bo,
				  enum xe_sriov_vf_ccs_rw_ctxs read_write,
				  bool bound)
{
	struct xe_mem_pool_node *bb = src_bo->bb_ccs[read_write];
	struct xe_device *xe = xe_bo_device(src_bo);
	struct xe_mem_pool *bb_pool;
	struct xe_sriov_vf_ccs_ctx *ctx;
	u32 *cs;

	xe_assert(xe, IS_SRIOV_VF(xe));

	ctx = &xe->sriov.vf.ccs.contexts[read_write];
	bb_pool = ctx->mem.ccs_bb_pool;

	scoped_guard(mutex, xe_mem_pool_bo_swap_guard(bb_pool)) {
		if (bound) {
			xe_mem_pool_swap_shadow_locked(bb_pool);

			cs = xe_mem_pool_node_cpu_addr(bb);
			memset(cs, MI_NOOP, bb->sa_node.size);
			xe_sriov_vf_ccs_rw_update_bb_addr(ctx);

			xe_mem_pool_sync_shadow_locked(bb);
		}
		xe_mem_pool_free_node(bb);
		src_bo->bb_ccs[read_write] = NULL;
	}
}

/**
 * xe_migrate_exec_queue() - Get the execution queue from migrate context.
 * @migrate: Migrate context.
 *
 * Return: Pointer to execution queue on success, error on failure
 */
struct xe_exec_queue *xe_migrate_exec_queue(struct xe_migrate *migrate)
{
	return migrate->q;
}

/**
 * xe_migrate_vram_copy_chunk() - Copy a chunk of a VRAM buffer object.
 * @vram_bo: The VRAM buffer object.
 * @vram_offset: The VRAM offset.
 * @sysmem_bo: The sysmem buffer object.
 * @sysmem_offset: The sysmem offset.
 * @size: The size of VRAM chunk to copy.
 * @dir: The direction of the copy operation.
 *
 * Copies a portion of a buffer object between VRAM and system memory.
 * On Xe2 platforms that support flat CCS, VRAM data is decompressed when
 * copying to system memory.
 *
 * Return: Pointer to a dma_fence representing the last copy batch, or
 * an error pointer on failure. If there is a failure, any copy operation
 * started by the function call has been synced.
 */
struct dma_fence *xe_migrate_vram_copy_chunk(struct xe_bo *vram_bo, u64 vram_offset,
					     struct xe_bo *sysmem_bo, u64 sysmem_offset,
					     u64 size, enum xe_migrate_copy_dir dir)
{
	struct xe_device *xe = xe_bo_device(vram_bo);
	struct xe_tile *tile = vram_bo->tile;
	struct xe_gt *gt = tile->primary_gt;
	struct xe_migrate *m = tile->migrate;
	struct dma_fence *fence = NULL;
	struct ttm_resource *vram = vram_bo->ttm.resource;
	struct ttm_resource *sysmem = sysmem_bo->ttm.resource;
	struct xe_res_cursor vram_it, sysmem_it;
	u64 vram_L0_ofs, sysmem_L0_ofs;
	u32 vram_L0_pt, sysmem_L0_pt;
	u64 vram_L0, sysmem_L0;
	bool to_sysmem = (dir == XE_MIGRATE_COPY_TO_SRAM);
	bool use_comp_pat = to_sysmem &&
		GRAPHICS_VER(xe) >= 20 && xe_device_has_flat_ccs(xe);
	int pass = 0;
	int err;

	xe_assert(xe, IS_ALIGNED(vram_offset | sysmem_offset | size, PAGE_SIZE));
	xe_assert(xe, xe_bo_is_vram(vram_bo));
	xe_assert(xe, !xe_bo_is_vram(sysmem_bo));
	xe_assert(xe, !range_overflows(vram_offset, size, (u64)vram_bo->ttm.base.size));
	xe_assert(xe, !range_overflows(sysmem_offset, size, (u64)sysmem_bo->ttm.base.size));

	xe_res_first(vram, vram_offset, size, &vram_it);
	xe_res_first_sg(xe_bo_sg(sysmem_bo), sysmem_offset, size, &sysmem_it);

	while (size) {
		u32 pte_flags = PTE_UPDATE_FLAG_IS_VRAM;
		u32 batch_size = 2; /* arb_clear() + MI_BATCH_BUFFER_END */
		struct xe_sched_job *job;
		struct xe_bb *bb;
		u32 update_idx;
		bool usm = xe->info.has_usm;
		u32 avail_pts = max_mem_transfer_per_pass(xe) / LEVEL0_PAGE_TABLE_ENCODE_SIZE;

		sysmem_L0 = xe_migrate_res_sizes(m, &sysmem_it);
		vram_L0 = min(xe_migrate_res_sizes(m, &vram_it), sysmem_L0);

		xe_dbg(xe, "Pass %u, size: %llu\n", pass++, vram_L0);

		pte_flags |= use_comp_pat ? PTE_UPDATE_FLAG_IS_COMP_PTE : 0;
		batch_size += pte_update_size(m, pte_flags, vram, &vram_it, &vram_L0,
					      &vram_L0_ofs, &vram_L0_pt, 0, 0, avail_pts);

		batch_size += pte_update_size(m, 0, sysmem, &sysmem_it, &vram_L0, &sysmem_L0_ofs,
					      &sysmem_L0_pt, 0, avail_pts, avail_pts);
		batch_size += emit_copy_cmd_len(xe);

		bb = xe_bb_new(gt, batch_size, usm);
		if (IS_ERR(bb)) {
			err = PTR_ERR(bb);
			return ERR_PTR(err);
		}

		if (xe_migrate_allow_identity(vram_L0, &vram_it))
			xe_res_next(&vram_it, vram_L0);
		else
			emit_pte(m, bb, vram_L0_pt, true, use_comp_pat, &vram_it, vram_L0, vram);

		emit_pte(m, bb, sysmem_L0_pt, false, false, &sysmem_it, vram_L0, sysmem);

		bb->cs[bb->len++] = MI_BATCH_BUFFER_END;
		update_idx = bb->len;

		if (to_sysmem)
			emit_copy(gt, bb, vram_L0_ofs, sysmem_L0_ofs, vram_L0, XE_PAGE_SIZE);
		else
			emit_copy(gt, bb, sysmem_L0_ofs, vram_L0_ofs, vram_L0, XE_PAGE_SIZE);

		job = xe_bb_create_migration_job(m->q, bb, xe_migrate_batch_base(m, usm),
						 update_idx);
		if (IS_ERR(job)) {
			xe_bb_free(bb, NULL);
			err = PTR_ERR(job);
			return ERR_PTR(err);
		}

		xe_sched_job_add_migrate_flush(job, MI_INVALIDATE_TLB);

		xe_assert(xe, dma_resv_test_signaled(vram_bo->ttm.base.resv,
						     DMA_RESV_USAGE_BOOKKEEP));
		xe_assert(xe, dma_resv_test_signaled(sysmem_bo->ttm.base.resv,
						     DMA_RESV_USAGE_BOOKKEEP));

		scoped_guard(mutex, &m->job_mutex) {
			dma_fence_put(fence);
			fence = xe_migrate_job_push(m, job);

			xe_migrate_fence_set(m, fence);
		}

		xe_bb_free(bb, fence);
		size -= vram_L0;
	}

	return fence;
}

static u32 blt_mem_set_cmd_len(struct xe_device *xe)
{
	return 7;
}

static void emit_clear_link_copy(struct xe_gt *gt, struct xe_bb *bb, u64 src_ofs,
				 u32 size, u32 pitch)
{
	struct xe_device *xe = gt_to_xe(gt);
	u32 *cs = bb->cs + bb->len;
	u32 len = blt_mem_set_cmd_len(xe);

	*cs++ = PVC_MEM_SET_CMD | PVC_MEM_SET_MATRIX | (len - 2);
	*cs++ = pitch - 1;
	*cs++ = (size / pitch) - 1;
	*cs++ = pitch - 1;
	*cs++ = lower_32_bits(src_ofs);
	*cs++ = upper_32_bits(src_ofs);
	if (GRAPHICS_VERx100(xe) >= 2000)
		*cs++ = FIELD_PREP(XE2_MEM_SET_MOCS_INDEX_MASK, gt->mocs.uc_index);
	else
		*cs++ = FIELD_PREP(PVC_MEM_SET_MOCS_INDEX_MASK, gt->mocs.uc_index);

	xe_gt_assert(gt, cs - bb->cs == len + bb->len);

	bb->len += len;
}

static u32 blt_fast_color_cmd_len(struct xe_device *xe)
{
	if (GRAPHICS_VERx100(xe) >= 1250)
		return 16;
	else
		return 11;
}

static void emit_clear_main_copy(struct xe_gt *gt, struct xe_bb *bb,
				 u64 src_ofs, u32 size, u32 pitch, bool is_vram)
{
	struct xe_device *xe = gt_to_xe(gt);
	u32 *cs = bb->cs + bb->len;
	u32 len = blt_fast_color_cmd_len(xe);


	*cs++ = XY_FAST_COLOR_BLT_CMD | XY_FAST_COLOR_BLT_DEPTH_32 |
		(len - 2);
	if (GRAPHICS_VERx100(xe) >= 2000)
		*cs++ = FIELD_PREP(XE2_XY_FAST_COLOR_BLT_MOCS_INDEX_MASK, gt->mocs.uc_index) |
			(pitch - 1);
	else
		*cs++ = FIELD_PREP(XY_FAST_COLOR_BLT_MOCS_MASK, gt->mocs.uc_index) |
			(pitch - 1);
	*cs++ = 0;
	*cs++ = (size / pitch) << 16 | pitch / 4;
	*cs++ = lower_32_bits(src_ofs);
	*cs++ = upper_32_bits(src_ofs);
	*cs++ = (is_vram ? 0x0 : 0x1) <<  XY_FAST_COLOR_BLT_MEM_TYPE_SHIFT;
	*cs++ = 0;
	*cs++ = 0;
	*cs++ = 0;
	*cs++ = 0;

	if (len > 11) {
		*cs++ = 0;
		*cs++ = 0;
		*cs++ = 0;
		*cs++ = 0;
		*cs++ = 0;
	}

	xe_gt_assert(gt, cs - bb->cs == len + bb->len);

	bb->len += len;
}

static u32 emit_clear_cmd_len(struct xe_gt *gt)
{
	struct xe_device *xe = gt_to_xe(gt);

	if (gt->info.has_xe2_blt_instructions)
		return blt_mem_set_cmd_len(xe);
	else
		return blt_fast_color_cmd_len(xe);
}

static void emit_clear(struct xe_gt *gt, struct xe_bb *bb, u64 src_ofs,
		       u32 size, u32 pitch, bool is_vram)
{
	if (gt->info.has_xe2_blt_instructions)
		emit_clear_link_copy(gt, bb, src_ofs, size, pitch);
	else
		emit_clear_main_copy(gt, bb, src_ofs, size, pitch,
				     is_vram);
}

/**
 * xe_migrate_clear() - Copy content of TTM resources.
 * @m: The migration context.
 * @bo: The buffer object @dst is currently bound to.
 * @dst: The dst TTM resource to be cleared.
 * @clear_flags: flags to specify which data to clear: CCS, BO, or both.
 * @intr: Whether to perform any wait interruptibly.
 *
 * Clear the contents of @dst to zero when XE_MIGRATE_CLEAR_FLAG_BO_DATA is set.
 * On flat CCS devices, the CCS metadata is cleared to zero with XE_MIGRATE_CLEAR_FLAG_CCS_DATA.
 * Set XE_MIGRATE_CLEAR_FLAG_FULL to clear bo as well as CCS metadata.
 * TODO: Eliminate the @bo argument.
 *
 * Return: Pointer to a dma_fence representing the last clear batch, or
 * an error pointer on failure. If there is a failure, any clear operation
 * started by the function call has been synced.
 */
struct dma_fence *xe_migrate_clear(struct xe_migrate *m,
				   struct xe_bo *bo,
				   struct ttm_resource *dst,
				   u32 clear_flags,
				   bool intr)
{
	bool clear_vram = is_devmem(bo, dst);
	bool clear_bo_data = XE_MIGRATE_CLEAR_FLAG_BO_DATA & clear_flags;
	bool clear_ccs = XE_MIGRATE_CLEAR_FLAG_CCS_DATA & clear_flags;
	struct xe_gt *gt = m->tile->primary_gt;
	struct xe_device *xe = gt_to_xe(gt);
	bool clear_only_system_ccs = false;
	struct dma_fence *fence = NULL;
	u64 size = xe_bo_size(bo);
	struct xe_res_cursor src_it;
	struct ttm_resource *src = dst;
	int err;

	if (WARN_ON(!clear_bo_data && !clear_ccs))
		return NULL;

	if (!clear_bo_data && clear_ccs && !IS_DGFX(xe))
		clear_only_system_ccs = true;

	if (!clear_vram && dst->mem_type != XE_PL_STOLEN)
		xe_res_first_sg(xe_bo_sg(bo), 0, xe_bo_size(bo), &src_it);
	else
		xe_res_first(src, 0, xe_bo_size(bo), &src_it);

	while (size) {
		u64 clear_L0_ofs;
		u32 clear_L0_pt;
		u32 flush_flags = 0;
		u64 clear_L0;
		struct xe_sched_job *job;
		struct xe_bb *bb;
		u32 batch_size, update_idx;
		u32 pte_flags;

		bool usm = xe->info.has_usm;
		u32 avail_pts = max_mem_transfer_per_pass(xe) / LEVEL0_PAGE_TABLE_ENCODE_SIZE;

		clear_L0 = xe_migrate_res_sizes(m, &src_it);
		if (clear_vram && !xe_migrate_needs_ccs_emit(xe) &&
		    gt->info.has_xe2_blt_instructions &&
		    xe_migrate_allow_identity(clear_L0, &src_it))
			clear_L0 = min_t(u64, MAX_IDENTITY_CLEAR_TRANSFER,
					 src_it.size);

		/* Calculate final sizes and batch size.. */
		pte_flags = clear_vram ? PTE_UPDATE_FLAG_IS_VRAM : 0;
		batch_size = 1 +
			pte_update_size(m, pte_flags, src, &src_it,
					&clear_L0, &clear_L0_ofs, &clear_L0_pt,
					clear_bo_data ? emit_clear_cmd_len(gt) : 0, 0,
					avail_pts);

		if (xe_migrate_needs_ccs_emit(xe))
			batch_size += EMIT_COPY_CCS_DW;

		/* Clear commands */

		if (WARN_ON_ONCE(!clear_L0))
			break;

		bb = __xe_bb_new(gt, batch_size, usm, !fence && intr);
		if (IS_ERR(bb)) {
			err = PTR_ERR(bb);
			goto err_sync;
		}

		size -= clear_L0;
		/* Preemption is enabled again by the ring ops. */
		if (clear_vram && xe_migrate_allow_identity(clear_L0, &src_it)) {
			xe_res_next(&src_it, clear_L0);
		} else {
			emit_pte(m, bb, clear_L0_pt, clear_vram,
				 clear_only_system_ccs, &src_it, clear_L0, dst);
			flush_flags |= MI_INVALIDATE_TLB;
		}

		bb->cs[bb->len++] = MI_BATCH_BUFFER_END;
		update_idx = bb->len;

		if (clear_bo_data)
			emit_clear(gt, bb, clear_L0_ofs, clear_L0, XE_PAGE_SIZE, clear_vram);

		if (xe_migrate_needs_ccs_emit(xe)) {
			emit_copy_ccs(gt, bb, clear_L0_ofs, true,
				      m->cleared_mem_ofs, false, clear_L0);
			flush_flags |= MI_FLUSH_DW_CCS;
		}

		job = xe_bb_create_migration_job(m->q, bb,
						 xe_migrate_batch_base(m, usm),
						 update_idx);
		if (IS_ERR(job)) {
			err = PTR_ERR(job);
			goto err;
		}

		xe_sched_job_add_migrate_flush(job, flush_flags);
		if (!fence) {
			/*
			 * There can't be anything userspace related at this
			 * point, so we just need to respect any potential move
			 * fences, which are always tracked as
			 * DMA_RESV_USAGE_KERNEL.
			 */
			err = xe_sched_job_add_deps(job, bo->ttm.base.resv,
						    DMA_RESV_USAGE_KERNEL);
			if (err)
				goto err_job;
		}

		mutex_lock(&m->job_mutex);
		dma_fence_put(fence);
		fence = xe_migrate_job_push(m, job);

		xe_migrate_fence_set(m, fence);

		mutex_unlock(&m->job_mutex);

		xe_bb_free(bb, fence);
		continue;

err_job:
		xe_sched_job_put(job);
err:
		xe_bb_free(bb, NULL);
err_sync:
		/* Sync partial copies if any. FIXME: job_mutex? */
		if (fence) {
			dma_fence_wait(fence, false);
			dma_fence_put(fence);
		}

		return ERR_PTR(err);
	}

	if (clear_ccs)
		bo->ccs_cleared = true;

	return fence;
}

struct xe_vm *xe_migrate_get_vm(struct xe_migrate *m)
{
	return xe_vm_get(m->q->vm);
}

#if IS_ENABLED(CONFIG_DRM_XE_KUNIT_TEST)
struct migrate_test_params {
	struct xe_test_priv base;
	bool force_gpu;
};

#define to_migrate_test_params(_priv) \
	container_of(_priv, struct migrate_test_params, base)
#endif

/**
 * xe_migrate_wait() - Complete all operations using the xe_migrate context
 * @m: Migrate context to wait for.
 *
 * Waits until the GPU no longer uses the migrate context's default engine
 * or its page-table objects. FIXME: What about separate page-table update
 * engines?
 */
void xe_migrate_wait(struct xe_migrate *m)
{
	struct dma_fence *fence;

	scoped_guard(mutex, &m->job_mutex) {
		fence = dma_fence_get(m->fence);
	}

	if (fence) {
		dma_fence_wait(fence, false);
		dma_fence_put(fence);
	}
}

static u32 pte_update_cmd_size(u64 size)
{
	u32 max_pte_per_sdi = ALIGN_DOWN(MAX_PTE_PER_SDI,
					 PAGE_SIZE / XE_PAGE_SIZE);
	u64 entries = DIV_U64_ROUND_UP(size, XE_PAGE_SIZE);
	u32 num_dword;

	XE_WARN_ON(size > MAX_PREEMPTDISABLE_TRANSFER);

	/*
	 * MI_STORE_DATA_IMM command is used to update page table. Each
	 * instruction can update at most max_pte_per_sdi pte entries. To
	 * update n (n <= max_pte_per_sdi) pte entries, we need:
	 *
	 * - 1 dword for the MI_STORE_DATA_IMM command header (opcode etc)
	 * - 2 dword for the page table's physical location
	 * - 2*n dword for value of pte to fill (each pte entry is 2 dwords)
	 */
	num_dword = (1 + 2) * DIV_U64_ROUND_UP(entries, max_pte_per_sdi);
	num_dword += entries * 2;

	return num_dword;
}

static void build_pt_update_batch_sram(struct xe_migrate *m,
				       struct xe_bb *bb, u32 pt_offset,
				       struct drm_pagemap_addr *sram_addr,
				       u32 size, int level)
{
	u16 pat_index = xe_cache_pat_idx(tile_to_xe(m->tile), XE_CACHE_WB);
	u64 gpu_page_size = 0x1ull << xe_pt_shift(level);
	u32 ptes;
	int i = 0;

	xe_tile_assert(m->tile, PAGE_ALIGNED(size));

	ptes = DIV_ROUND_UP(size, gpu_page_size);
	while (ptes) {
		u32 chunk = min(MAX_PTE_PER_SDI, ptes);

		if (!level)
			chunk = ALIGN_DOWN(chunk, PAGE_SIZE / XE_PAGE_SIZE);

		bb->cs[bb->len++] = MI_STORE_DATA_IMM | MI_SDI_NUM_QW(chunk);
		bb->cs[bb->len++] = pt_offset;
		bb->cs[bb->len++] = 0;

		pt_offset += chunk * 8;
		ptes -= chunk;

		while (chunk--) {
			u64 addr = sram_addr[i].addr;
			u64 pte;

			xe_tile_assert(m->tile, sram_addr[i].proto ==
				       DRM_INTERCONNECT_SYSTEM ||
				       sram_addr[i].proto == XE_INTERCONNECT_P2P);
			xe_tile_assert(m->tile, addr);
			xe_tile_assert(m->tile, PAGE_ALIGNED(addr));

again:
			pte = m->q->vm->pt_ops->pte_encode_addr(m->tile->xe,
								addr, pat_index,
								level, false, 0);
			bb->cs[bb->len++] = lower_32_bits(pte);
			bb->cs[bb->len++] = upper_32_bits(pte);

			if (gpu_page_size < PAGE_SIZE) {
				addr += XE_PAGE_SIZE;
				if (!PAGE_ALIGNED(addr)) {
					chunk--;
					goto again;
				}
				i++;
			} else {
				i += gpu_page_size / PAGE_SIZE;
			}
		}
	}
}

static bool xe_migrate_vram_use_pde(struct drm_pagemap_addr *sram_addr,
				    unsigned long size)
{
	u32 large_size = (0x1 << xe_pt_shift(1));
	unsigned long i, incr = large_size / PAGE_SIZE;

	for (i = 0; i < DIV_ROUND_UP(size, PAGE_SIZE); i += incr)
		if (PAGE_SIZE << sram_addr[i].order != large_size)
			return false;

	return true;
}

#define XE_CACHELINE_BYTES	64ull
#define XE_CACHELINE_MASK	(XE_CACHELINE_BYTES - 1)

static u32 xe_migrate_copy_pitch(struct xe_device *xe, u32 len, u64 dst_addr)
{
	u64 align_check = len | dst_addr;
	u32 pitch;

	if (IS_ALIGNED(align_check, PAGE_SIZE))
		pitch = PAGE_SIZE;
	else if (IS_ALIGNED(align_check, SZ_4K))
		pitch = SZ_4K;
	else if (IS_ALIGNED(align_check, SZ_256))
		pitch = SZ_256;
	else if (IS_ALIGNED(align_check, 4))
		pitch = 4;
	else
		pitch = 1;

	xe_assert(xe, pitch > 1 || xe->info.has_mem_copy_instr);
	return pitch;
}

/**
 * xe_migrate_dst_pitch() - Determine max pitch supported by dst alignment
 * @dst_addr: Destination address (page offset)
 *
 * Returns the largest pitch (PAGE_SIZE, SZ_4K, SZ_256, or 4) that dst_addr
 * supports based solely on its alignment. Returns 1 if not even 4-byte aligned.
 */
static u32 xe_migrate_dst_pitch(u64 dst_addr)
{
	if (IS_ALIGNED(dst_addr, PAGE_SIZE))
		return PAGE_SIZE;
	if (IS_ALIGNED(dst_addr, SZ_4K))
		return SZ_4K;
	if (IS_ALIGNED(dst_addr, SZ_256))
		return SZ_256;
	if (IS_ALIGNED(dst_addr, 4))
		return 4;
	return 1;
}

/**
 * xe_migrate_bytes_to_align() - Calculate bytes needed to reach target alignment
 * @dst_addr: Current destination address
 * @alignment: Target alignment (PAGE_SIZE, SZ_4K, SZ_256, or 4)
 *
 * Returns: Number of bytes to copy to reach the target alignment.
 */
static u32 xe_migrate_bytes_to_align(u64 dst_addr, u32 alignment)
{
	return round_up(dst_addr, alignment) - dst_addr;
}

/**
 * xe_migrate_best_alignment() - Find the best alignment reachable within max_bytes
 * @dst_addr: Current destination address
 * @max_bytes: Maximum bytes we can copy to reach alignment (typically U16_MAX)
 *
 * Returns the largest alignment (PAGE_SIZE, SZ_4K, SZ_256, or 4) that dst_addr
 * can reach by copying at most max_bytes. Returns 0 if already at best alignment
 * or if no useful alignment can be reached.
 */
static u32 xe_migrate_best_alignment(u64 dst_addr, u32 max_bytes)
{
	u32 bytes_to_page = xe_migrate_bytes_to_align(dst_addr, PAGE_SIZE);
	u32 bytes_to_4k = xe_migrate_bytes_to_align(dst_addr, SZ_4K);
	u32 bytes_to_256 = xe_migrate_bytes_to_align(dst_addr, SZ_256);
	u32 bytes_to_4 = xe_migrate_bytes_to_align(dst_addr, 4);

	if (bytes_to_page == 0)
		return 0;

	if (bytes_to_page <= max_bytes)
		return PAGE_SIZE;

	if (bytes_to_4k > 0 && bytes_to_4k <= max_bytes)
		return SZ_4K;

	if (bytes_to_256 > 0 && bytes_to_256 <= max_bytes)
		return SZ_256;

	if (bytes_to_4 > 0 && bytes_to_4 <= max_bytes)
		return 4;

	return 0;
}

/**
 * xe_migrate_aligned_copy_len() - Calculate the aligned copy length for matrix copy
 * @len: Remaining bytes
 * @pitch: The pitch to use for matrix copy
 *
 * Returns: Length rounded down to pitch, or 0 if less than pitch.
 */
static u32 xe_migrate_aligned_copy_len(u32 len, u32 pitch)
{
	if (len < pitch)
		return 0;
	return round_down(len, pitch);
}

static struct dma_fence *xe_migrate_vram(struct xe_migrate *m,
					 unsigned long len,
					 unsigned long sram_offset,
					 struct drm_pagemap_addr *sram_addr,
					 u64 vram_addr,
					 struct dma_fence *deps,
					 const enum xe_migrate_copy_dir dir)
{
	struct xe_gt *gt = m->tile->primary_gt;
	struct xe_device *xe = gt_to_xe(gt);
	bool use_usm_batch = xe->info.has_usm;
	struct dma_fence *fence = NULL;
	u32 batch_size = 1;
	u64 src_L0_ofs, dst_L0_ofs;
	struct xe_sched_job *job;
	struct xe_bb *bb;
	u32 update_idx, pt_slot = 0;
	unsigned long npages = DIV_ROUND_UP(len + sram_offset, PAGE_SIZE);
	unsigned int pitch;
	int err;
	unsigned long i, j;
	bool use_pde = xe_migrate_vram_use_pde(sram_addr, len + sram_offset);

	xe_assert(xe, npages * PAGE_SIZE <= MAX_PREEMPTDISABLE_TRANSFER);

	batch_size += pte_update_cmd_size(npages << PAGE_SHIFT);
	batch_size += emit_copy_cmd_len(xe);

	bb = xe_bb_new(gt, batch_size, use_usm_batch);
	if (IS_ERR(bb)) {
		err = PTR_ERR(bb);
		return ERR_PTR(err);
	}

	/*
	 * If the order of a struct drm_pagemap_addr entry is greater than 0,
	 * the entry is populated by GPU pagemap but subsequent entries within
	 * the range of that order are not populated.
	 * build_pt_update_batch_sram() expects a fully populated array of
	 * struct drm_pagemap_addr. Ensure this is the case even with higher
	 * orders.
	 */
	for (i = 0; !use_pde && i < npages;) {
		unsigned int order = sram_addr[i].order;

		for (j = 1; j < NR_PAGES(order) && i + j < npages; j++)
			if (!sram_addr[i + j].addr)
				sram_addr[i + j].addr = sram_addr[i].addr + j * PAGE_SIZE;

		i += NR_PAGES(order);
	}

	if (use_pde)
		build_pt_update_batch_sram(m, bb, m->large_page_copy_pdes,
					   sram_addr, npages << PAGE_SHIFT, 1);
	else
		build_pt_update_batch_sram(m, bb, pt_slot * XE_PAGE_SIZE,
					   sram_addr, npages << PAGE_SHIFT, 0);

	if (dir == XE_MIGRATE_COPY_TO_VRAM) {
		if (use_pde)
			src_L0_ofs = m->large_page_copy_ofs + sram_offset;
		else
			src_L0_ofs = xe_migrate_vm_addr(pt_slot, 0) + sram_offset;
		dst_L0_ofs = xe_migrate_vram_ofs(xe, vram_addr, false);

	} else {
		src_L0_ofs = xe_migrate_vram_ofs(xe, vram_addr, false);
		if (use_pde)
			dst_L0_ofs = m->large_page_copy_ofs + sram_offset;
		else
			dst_L0_ofs = xe_migrate_vm_addr(pt_slot, 0) + sram_offset;
	}

	pitch = xe_migrate_copy_pitch(xe, len, dst_L0_ofs);
	if (!xe->info.has_mem_copy_instr &&
	    drm_WARN_ON(&xe->drm,
			(!IS_ALIGNED(len, pitch)) ||
			(sram_offset | vram_addr) & XE_CACHELINE_MASK)) {
		err = -EOPNOTSUPP;
		goto err;
	}

	bb->cs[bb->len++] = MI_BATCH_BUFFER_END;
	update_idx = bb->len;

	emit_copy(gt, bb, src_L0_ofs, dst_L0_ofs, len, pitch);

	job = xe_bb_create_migration_job(m->q, bb,
					 xe_migrate_batch_base(m, use_usm_batch),
					 update_idx);
	if (IS_ERR(job)) {
		err = PTR_ERR(job);
		goto err;
	}

	xe_sched_job_add_migrate_flush(job, MI_INVALIDATE_TLB);

	if (deps && !dma_fence_is_signaled(deps)) {
		dma_fence_get(deps);
		err = drm_sched_job_add_dependency(&job->drm, deps);
		if (err)
			dma_fence_wait(deps, false);
		err = 0;
	}

	scoped_guard(mutex, &m->job_mutex) {
		fence = xe_migrate_job_push(m, job);
		xe_migrate_fence_set(m, fence);
	}

	xe_bb_free(bb, fence);

	return fence;

err:
	xe_bb_free(bb, NULL);

	return ERR_PTR(err);
}

/**
 * xe_migrate_to_vram() - Migrate to VRAM
 * @m: The migration context.
 * @npages: Number of pages to migrate.
 * @src_addr: Array of DMA information (source of migrate)
 * @dst_addr: Device physical address of VRAM (destination of migrate)
 * @deps: struct dma_fence representing the dependencies that need
 * to be signaled before migration.
 *
 * Copy from an array dma addresses to a VRAM device physical address
 *
 * Return: dma fence for migrate to signal completion on success, ERR_PTR on
 * failure
 */
struct dma_fence *xe_migrate_to_vram(struct xe_migrate *m,
				     unsigned long npages,
				     struct drm_pagemap_addr *src_addr,
				     u64 dst_addr,
				     struct dma_fence *deps)
{
	return xe_migrate_vram(m, npages * PAGE_SIZE, 0, src_addr, dst_addr,
			       deps, XE_MIGRATE_COPY_TO_VRAM);
}

/**
 * xe_migrate_from_vram() - Migrate from VRAM
 * @m: The migration context.
 * @npages: Number of pages to migrate.
 * @src_addr: Device physical address of VRAM (source of migrate)
 * @dst_addr: Array of DMA information (destination of migrate)
 * @deps: struct dma_fence representing the dependencies that need
 * to be signaled before migration.
 *
 * Copy from a VRAM device physical address to an array dma addresses
 *
 * Return: dma fence for migrate to signal completion on success, ERR_PTR on
 * failure
 */
struct dma_fence *xe_migrate_from_vram(struct xe_migrate *m,
				       unsigned long npages,
				       u64 src_addr,
				       struct drm_pagemap_addr *dst_addr,
				       struct dma_fence *deps)
{
	return xe_migrate_vram(m, npages * PAGE_SIZE, 0, dst_addr, src_addr,
			       deps, XE_MIGRATE_COPY_TO_SRAM);
}

static void xe_migrate_dma_unmap(struct xe_device *xe,
				 struct drm_pagemap_addr *pagemap_addr,
				 int len, int write)
{
	unsigned long i, npages = DIV_ROUND_UP(len, PAGE_SIZE);

	for (i = 0; i < npages; ++i) {
		if (!pagemap_addr[i].addr)
			break;

		dma_unmap_page(xe->drm.dev, pagemap_addr[i].addr, PAGE_SIZE,
			       write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
	}
	kfree(pagemap_addr);
}

static struct drm_pagemap_addr *xe_migrate_dma_map(struct xe_device *xe,
						   void *buf, int len,
						   int write)
{
	struct drm_pagemap_addr *pagemap_addr;
	unsigned long i, npages = DIV_ROUND_UP(len, PAGE_SIZE);

	pagemap_addr = kzalloc_objs(*pagemap_addr, npages);
	if (!pagemap_addr)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < npages; ++i) {
		dma_addr_t addr;
		struct page *page;
		enum dma_data_direction dir = write ? DMA_TO_DEVICE :
						      DMA_FROM_DEVICE;

		if (is_vmalloc_addr(buf))
			page = vmalloc_to_page(buf);
		else
			page = virt_to_page(buf);

		addr = dma_map_page(xe->drm.dev, page, 0, PAGE_SIZE, dir);
		if (dma_mapping_error(xe->drm.dev, addr))
			goto err_fault;

		pagemap_addr[i] =
			drm_pagemap_addr_encode(addr,
						DRM_INTERCONNECT_SYSTEM,
						0, dir);
		buf += PAGE_SIZE;
	}

	return pagemap_addr;

err_fault:
	xe_migrate_dma_unmap(xe, pagemap_addr, len, write);
	return ERR_PTR(-EFAULT);
}

/**
 * xe_migrate_access_memory - Access memory of a BO via GPU
 *
 * @m: The migration context.
 * @bo: buffer object
 * @offset: access offset into buffer object
 * @buf: pointer to caller memory to read into or write from
 * @len: length of access
 * @write: write access
 *
 * Access memory of a BO via GPU either reading in or writing from a passed in
 * pointer. Pointer is dma mapped for GPU access and GPU commands are issued to
 * read to or write from pointer.
 *
 * Returns:
 * 0 if successful, negative error code on failure.
 */
int xe_migrate_access_memory(struct xe_migrate *m, struct xe_bo *bo,
			     unsigned long offset, void *buf, int len,
			     int write)
{
	struct xe_tile *tile = m->tile;
	struct xe_device *xe = tile_to_xe(tile);
	struct xe_res_cursor cursor;
	struct dma_fence *fence = NULL;
	struct drm_pagemap_addr *pagemap_addr;
	unsigned long page_offset = (unsigned long)buf & ~PAGE_MASK;
	int bytes_left = len, current_page = 0;
	void *orig_buf = buf;

	xe_bo_assert_held(bo);

	/* Use bounce buffer for small access and unaligned access */
	if (!xe->info.has_mem_copy_instr &&
	    (!IS_ALIGNED(len, 4) ||
	     !IS_ALIGNED(page_offset, XE_CACHELINE_BYTES) ||
	     !IS_ALIGNED(offset, XE_CACHELINE_BYTES))) {
		int buf_offset = 0;
		void *bounce;
		int err;

		BUILD_BUG_ON(!is_power_of_2(XE_CACHELINE_BYTES));
		bounce = kmalloc(XE_CACHELINE_BYTES, GFP_KERNEL);
		if (!bounce)
			return -ENOMEM;

		/*
		 * Less than ideal for large unaligned access but this should be
		 * fairly rare, can fixup if this becomes common.
		 */
		do {
			int copy_bytes = min_t(int, bytes_left,
					       XE_CACHELINE_BYTES -
					       (offset & XE_CACHELINE_MASK));
			int ptr_offset = offset & XE_CACHELINE_MASK;

			err = xe_migrate_access_memory(m, bo,
						       offset &
						       ~XE_CACHELINE_MASK,
						       bounce,
						       XE_CACHELINE_BYTES, 0);
			if (err)
				break;

			if (write) {
				memcpy(bounce + ptr_offset, buf + buf_offset, copy_bytes);

				err = xe_migrate_access_memory(m, bo,
							       offset & ~XE_CACHELINE_MASK,
							       bounce,
							       XE_CACHELINE_BYTES, write);
				if (err)
					break;
			} else {
				memcpy(buf + buf_offset, bounce + ptr_offset,
				       copy_bytes);
			}

			bytes_left -= copy_bytes;
			buf_offset += copy_bytes;
			offset += copy_bytes;
		} while (bytes_left);

		kfree(bounce);
		return err;
	}

	pagemap_addr = xe_migrate_dma_map(xe, buf, len + page_offset, write);
	if (IS_ERR(pagemap_addr))
		return PTR_ERR(pagemap_addr);

	xe_res_first(bo->ttm.resource, offset, xe_bo_size(bo) - offset, &cursor);

	do {
		struct dma_fence *__fence;
		u64 vram_addr = vram_region_gpu_offset(bo->ttm.resource) +
			cursor.start;
		unsigned long sram_offset = (unsigned long)buf & ~PAGE_MASK;
		int current_bytes;

		if (cursor.size > MAX_PREEMPTDISABLE_TRANSFER)
			current_bytes = min_t(int, bytes_left,
					      MAX_PREEMPTDISABLE_TRANSFER);
		else
			current_bytes = min_t(int, bytes_left, cursor.size);

		current_bytes = min_t(int, current_bytes,
				      MAX_PREEMPTDISABLE_TRANSFER - sram_offset);

		{
			/*
			 * Optimized copy strategy to minimize number of jobs:
			 * 1. Linear copy to align dst to best reachable alignment
			 * 2. Matrix copy for bulk data copy
			 * 3. Single linear copy for remaining bytes
			 *
			 * The phase logic controls transfer chunking; emit_copy() selects
			 * MEM_COPY_CMD or XY_FAST_COPY_BLT based on hardware support.
			 */
			u64 dst_addr = write ? vram_addr :
					       (unsigned long)buf & ~PAGE_MASK;
			u32 max_linear = xe->info.has_mem_copy_instr ? U16_MAX :
					 round_down(S16_MAX, XE_CACHELINE_BYTES);
			u32 best_align = xe_migrate_best_alignment(dst_addr, max_linear);
			u32 bytes_to_align = best_align ?
					     xe_migrate_bytes_to_align(dst_addr, best_align) : 0;

			if (bytes_to_align > 0 && bytes_to_align <= (u32)current_bytes) {
				/*
				 * Phase 1: Linear copy to reach best alignment.
				 * Copy just enough bytes to align dst_addr.
				 */
				current_bytes = min_t(int, bytes_to_align, max_linear);
			} else if (IS_ALIGNED(dst_addr, 4)) {
				/*
				 * Phase 2: Matrix copy for aligned bulk data.
				 * Use the best pitch that dst alignment supports,
				 * then round down len to that pitch.
				 */
				u32 dst_pitch = xe_migrate_dst_pitch(dst_addr);
				u32 aligned_len = xe_migrate_aligned_copy_len(current_bytes,
								      dst_pitch);

				if (aligned_len >= dst_pitch) {
					u32 max_bytes = xe->info.has_mem_copy_instr ?
							U16_MAX * dst_pitch :
							round_down(S16_MAX * dst_pitch,
								   XE_CACHELINE_BYTES);

					current_bytes = min_t(int, aligned_len, max_bytes);
				} else {
					/*
					 * Phase 3: Linear copy for remainder.
					 * Not enough for matrix copy - do single linear copy.
					 */
					current_bytes = min_t(int, current_bytes, max_linear);
				}
			} else {
				/*
				 * Phase 3: Linear copy for remainder.
				 * dst not 4-aligned and can't reach alignment - linear copy.
				 */
				current_bytes = min_t(int, current_bytes, max_linear);
			}
		}

		__fence = xe_migrate_vram(m, current_bytes, sram_offset,
					  &pagemap_addr[current_page],
					  vram_addr, NULL, write ?
					  XE_MIGRATE_COPY_TO_VRAM :
					  XE_MIGRATE_COPY_TO_SRAM);
		if (IS_ERR(__fence)) {
			if (fence) {
				dma_fence_wait(fence, false);
				dma_fence_put(fence);
			}
			fence = __fence;
			goto out_err;
		}

		dma_fence_put(fence);
		fence = __fence;

		buf += current_bytes;
		offset += current_bytes;
		current_page = (int)(buf - orig_buf + page_offset) / PAGE_SIZE;
		bytes_left -= current_bytes;
		if (bytes_left)
			xe_res_next(&cursor, current_bytes);
	} while (bytes_left);

	dma_fence_wait(fence, false);
	dma_fence_put(fence);

out_err:
	xe_migrate_dma_unmap(xe, pagemap_addr, len + page_offset, write);
	return IS_ERR(fence) ? PTR_ERR(fence) : 0;
}

#if IS_ENABLED(CONFIG_DRM_XE_KUNIT_TEST)
#include "tests/xe_migrate.c"
#endif

#if IS_ENABLED(CONFIG_DRM_XE_DEBUG_MEM)
int xe_migrate_debug_ccs_overlap(struct xe_migrate *m,
				 struct xe_bo *scratch_bo,
				 bool write_to_ccs)
{
	struct xe_device *xe = tile_to_xe(m->tile);
	struct xe_gt *gt = m->tile->primary_gt;
	struct dma_fence *fence;
	struct xe_bb *bb;
	struct xe_sched_job *job;
	u64 first_page_dpa, clear_L0_ofs, scratch_dpa, scratch_L0_ofs;

	if (!xe_device_has_flat_ccs(xe))
		return -EINVAL;

	first_page_dpa = xe_vram_region_dpa_base(m->tile->mem.vram);
	clear_L0_ofs = xe_migrate_vram_ofs(xe, first_page_dpa, true);

	scratch_dpa = xe_bo_addr(scratch_bo, 0, XE_PAGE_SIZE);
	scratch_L0_ofs = xe_migrate_vram_ofs(xe, scratch_dpa, false);

	bb = xe_bb_new(gt, EMIT_COPY_CCS_DW + 1, xe->info.has_usm);
	if (IS_ERR(bb)) {
		drm_warn(&xe->drm, "Failed to create bb for VRAM overlap check\n");
		return PTR_ERR(bb);
	}

	/* 4MB payload = 8KB CCS metadata */
	if (write_to_ccs) {
		emit_copy_ccs(gt, bb, clear_L0_ofs, true,
			      scratch_L0_ofs, false, SZ_4M);
	} else {
		emit_copy_ccs(gt, bb, scratch_L0_ofs, false,
			      clear_L0_ofs, true, SZ_4M);
	}

	bb->cs[bb->len++] = MI_BATCH_BUFFER_END;

	job = xe_bb_create_migration_job(m->q, bb,
					 xe_migrate_batch_base(m, xe->info.has_usm),
					 0);
	if (!IS_ERR(job)) {
		xe_sched_job_add_migrate_flush(job, MI_FLUSH_DW_CCS);

		mutex_lock(&m->job_mutex);
		fence = xe_migrate_job_push(m, job);
		mutex_unlock(&m->job_mutex);

		dma_fence_wait(fence, false);
		dma_fence_put(fence);
	} else {
		drm_warn(&xe->drm, "Failed to create job for VRAM overlap check\n");
		xe_bb_free(bb, NULL);
		return PTR_ERR(job);
	}

	xe_bb_free(bb, NULL);
	return 0;
}
#endif
