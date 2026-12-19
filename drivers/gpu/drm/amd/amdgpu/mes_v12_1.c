/*
 * Copyright 2025 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include <linux/firmware.h>
#include <linux/module.h>
#include "amdgpu.h"
#include "soc15_common.h"
#include "soc_v1_0.h"
#include "gc/gc_12_1_0_offset.h"
#include "gc/gc_12_1_0_sh_mask.h"
#include "gc/gc_11_0_0_default.h"
#include "v12_structs.h"
#include "mes_v12_api_def.h"
#include "gfx_v12_1_pkt.h"
#include "sdma_v7_1_0_pkt_open.h"

MODULE_FIRMWARE("amdgpu/gc_12_1_0_uni_mes.bin");

static int mes_v12_1_hw_init(struct amdgpu_ip_block *ip_block);
static int mes_v12_1_xcc_hw_init(struct amdgpu_ip_block *ip_block, int xcc_id);
static int mes_v12_1_xcc_hw_fini(struct amdgpu_ip_block *ip_block, int xcc_id);
static int mes_v12_1_hw_fini(struct amdgpu_ip_block *ip_block);
static int mes_v12_1_kiq_hw_init(struct amdgpu_device *adev, uint32_t xcc_id);
static int mes_v12_1_kiq_hw_fini(struct amdgpu_device *adev, uint32_t xcc_id);
static int mes_v12_1_setup_coop_mode(struct amdgpu_device *adev, int xcc_id);
static int mes_v12_1_enable_dbgext_irq_xcc(struct amdgpu_mes *mes,
					   bool enable, u32 xcc_id);
static int mes_v12_1_enable_dbgext_irq(struct amdgpu_mes *mes, bool enable);

#define MES_EOP_SIZE   2048
#define MES12_HUNG_DB_OFFSET_ARRAY_SIZE 8 /* [0:3] = db offset [4:7] hqd info */
#define MES12_HUNG_HQD_INFO_OFFSET      4

#define regCP_HQD_IB_CONTROL_MES_12_1_DEFAULT 0x100000
#define XCC_MID_MASK 0x41000000

static void mes_v12_1_ring_set_wptr(struct amdgpu_ring *ring)
{
	struct amdgpu_device *adev = ring->adev;

	if (ring->use_doorbell) {
		atomic64_set((atomic64_t *)ring->wptr_cpu_addr,
			     ring->wptr);
		WDOORBELL64(ring->doorbell_index, ring->wptr);
	} else {
		dev_warn_once(adev->dev, "%s requires doorbell!\n", __func__);
	}
}

static u64 mes_v12_1_ring_get_rptr(struct amdgpu_ring *ring)
{
	return *ring->rptr_cpu_addr;
}

static u64 mes_v12_1_ring_get_wptr(struct amdgpu_ring *ring)
{
	struct amdgpu_device *adev = ring->adev;
	u64 wptr;

	if (ring->use_doorbell) {
		wptr = atomic64_read((atomic64_t *)ring->wptr_cpu_addr);
	} else {
		dev_warn_once(adev->dev, "%s requires doorbell!\n", __func__);
		wptr = 0;

	}
	return wptr;
}

static const struct amdgpu_ring_funcs mes_v12_1_ring_funcs = {
	.type = AMDGPU_RING_TYPE_MES,
	.align_mask = 1,
	.nop = 0,
	.support_64bit_ptrs = true,
	.get_rptr = mes_v12_1_ring_get_rptr,
	.get_wptr = mes_v12_1_ring_get_wptr,
	.set_wptr = mes_v12_1_ring_set_wptr,
	.insert_nop = amdgpu_ring_insert_nop,
};

static const char *mes_v12_1_opcodes[] = {
	"SET_HW_RSRC",
	"SET_SCHEDULING_CONFIG",
	"ADD_QUEUE",
	"REMOVE_QUEUE",
	"PERFORM_YIELD",
	"SET_GANG_PRIORITY_LEVEL",
	"SUSPEND",
	"RESUME",
	"RESET",
	"SET_LOG_BUFFER",
	"CHANGE_GANG_PRORITY",
	"QUERY_SCHEDULER_STATUS",
	"unused",
	"SET_DEBUG_VMID",
	"MISC",
	"UPDATE_ROOT_PAGE_TABLE",
	"AMD_LOG",
	"SET_SE_MODE",
	"SET_GANG_SUBMIT",
	"SET_HW_RSRC_1",
	"INVALIDATE_TLBS",
};

static const char *mes_v12_1_misc_opcodes[] = {
	"WRITE_REG",
	"INV_GART",
	"QUERY_STATUS",
	"READ_REG",
	"WAIT_REG_MEM",
	"SET_SHADER_DEBUGGER",
	"NOTIFY_WORK_ON_UNMAPPED_QUEUE",
	"NOTIFY_TO_UNMAP_PROCESSES",
};

static const char *mes_v12_1_get_op_string(union MESAPI__MISC *x_pkt)
{
	const char *op_str = NULL;

	if (x_pkt->header.opcode < ARRAY_SIZE(mes_v12_1_opcodes))
		op_str = mes_v12_1_opcodes[x_pkt->header.opcode];

	return op_str;
}

static const char *mes_v12_1_get_misc_op_string(union MESAPI__MISC *x_pkt)
{
	const char *op_str = NULL;

	if ((x_pkt->header.opcode == MES_SCH_API_MISC) &&
	    (x_pkt->opcode < ARRAY_SIZE(mes_v12_1_misc_opcodes)))
		op_str = mes_v12_1_misc_opcodes[x_pkt->opcode];

	return op_str;
}

static u32 mes_v12_1_hws_halt_point(union MESAPI__MISC *x_pkt)
{
	switch (x_pkt->header.opcode) {
	case MES_SCH_API_REMOVE_QUEUE:
		return AMDGPU_HWS_HALT_REMOVE_QUEUE;
	case MES_SCH_API_SUSPEND:
		return AMDGPU_HWS_HALT_MES_SUSPEND;
	case MES_SCH_API_RESET:
		return AMDGPU_HWS_HALT_QUEUE_RESET;
	default:
		return AMDGPU_HWS_HALT_MES_OTHER;
	}
}

static int mes_v12_1_submit_pkt_and_poll_completion(struct amdgpu_mes *mes,
					    int xcc_id, int pipe, void *pkt,
					    int size, int api_status_off)
{
	union MESAPI__QUERY_MES_STATUS mes_status_pkt;
	signed long timeout = 2100000; /* 2100 ms */
	struct amdgpu_device *adev = mes->adev;
	struct amdgpu_ring *ring = &mes->ring[MES_PIPE_INST(xcc_id, pipe)];
	spinlock_t *ring_lock = &mes->ring_lock[MES_PIPE_INST(xcc_id, pipe)];
	struct MES_API_STATUS *api_status;
	union MESAPI__MISC *x_pkt = pkt;
	const char *op_str, *misc_op_str;
	unsigned long flags;
	u64 status_gpu_addr;
	u32 seq, status_offset;
	u32 *status_ptr;
	signed long r;
	int ret;

	if (x_pkt->header.opcode >= MES_SCH_API_MAX)
		return -EINVAL;

	if (amdgpu_emu_mode) {
		timeout *= 1000;
	} else if (amdgpu_sriov_vf(adev)) {
		/* Worst case in sriov where all other 15 VF timeout, each VF needs about 600ms */
		timeout = 15 * 600 * 1000;
	}

	ret = amdgpu_wb_get(adev, &status_offset);
	if (ret)
		return ret;

	status_gpu_addr = adev->wb.gpu_addr + (status_offset * 4);
	status_ptr = &adev->wb.wb[status_offset];
	*status_ptr = 0;

	spin_lock_irqsave(ring_lock, flags);
	r = amdgpu_ring_alloc(ring, (size + sizeof(mes_status_pkt)) / 4);
	if (r)
		goto error_unlock_free;

	seq = ++ring->fence_drv.sync_seq;
	r = amdgpu_fence_wait_polling(ring,
				      seq - ring->fence_drv.num_fences_mask,
				      timeout);
	if (r < 1)
		goto error_undo;

	api_status = (struct MES_API_STATUS *)((char *)pkt + api_status_off);
	api_status->api_completion_fence_addr = status_gpu_addr;
	api_status->api_completion_fence_value = 1;

	amdgpu_ring_write_multiple(ring, pkt, size / 4);

	memset(&mes_status_pkt, 0, sizeof(mes_status_pkt));
	mes_status_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_status_pkt.header.opcode = MES_SCH_API_QUERY_SCHEDULER_STATUS;
	mes_status_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	mes_status_pkt.api_status.api_completion_fence_addr =
		ring->fence_drv.gpu_addr;
	mes_status_pkt.api_status.api_completion_fence_value = seq;

	amdgpu_ring_write_multiple(ring, &mes_status_pkt,
				   sizeof(mes_status_pkt) / 4);

	amdgpu_ring_commit(ring);
	spin_unlock_irqrestore(ring_lock, flags);

	op_str = mes_v12_1_get_op_string(x_pkt);
	misc_op_str = mes_v12_1_get_misc_op_string(x_pkt);

	if (misc_op_str)
		dev_dbg(adev->dev, "MES(%d, %d) msg=%s (%s) was emitted\n",
			xcc_id, pipe, op_str, misc_op_str);
	else if (op_str)
		dev_dbg(adev->dev, "MES(%d, %d) msg=%s was emitted\n",
			xcc_id, pipe, op_str);
	else
		dev_dbg(adev->dev, "MES(%d, %d) msg=%d was emitted\n",
			xcc_id, pipe, x_pkt->header.opcode);

	r = amdgpu_fence_wait_polling(ring, seq, timeout);
	if (r < 1 || !*status_ptr) {
		if (misc_op_str)
			dev_err(adev->dev,
				"MES(%d, %d) failed to respond to msg=%s (%s) fence_wait_ret=%ld status=0x%x\n",
				xcc_id, pipe, op_str, misc_op_str, r, *status_ptr);
		else if (op_str)
			dev_err(adev->dev,
				"MES(%d, %d) failed to respond to msg=%s fence_wait_ret=%ld status=0x%x\n",
				xcc_id, pipe, op_str, r, *status_ptr);
		else
			dev_err(adev->dev,
				"MES(%d, %d) failed to respond to msg=%d fence_wait_ret=%ld status=0x%x\n",
				xcc_id, pipe, x_pkt->header.opcode, r, *status_ptr);

		amdgpu_hws_hang_halt(mes_v12_1_hws_halt_point(x_pkt));

		r = -ETIMEDOUT;
		goto error_wb_free;
	}

	amdgpu_wb_free(adev, status_offset);
	return 0;

error_undo:
	dev_err(adev->dev, "MES(%d, %d) ring buffer is full.\n", xcc_id, pipe);
	amdgpu_ring_undo(ring);

error_unlock_free:
	spin_unlock_irqrestore(ring_lock, flags);

error_wb_free:
	amdgpu_wb_free(adev, status_offset);
	return r;
}

static int convert_to_mes_queue_type(int queue_type)
{
	if (queue_type == AMDGPU_RING_TYPE_GFX)
		return MES_QUEUE_TYPE_GFX;
	else if (queue_type == AMDGPU_RING_TYPE_COMPUTE)
		return MES_QUEUE_TYPE_COMPUTE;
	else if (queue_type == AMDGPU_RING_TYPE_SDMA)
		return MES_QUEUE_TYPE_SDMA;
	else if (queue_type == AMDGPU_RING_TYPE_MES)
		return MES_QUEUE_TYPE_SCHQ;
	else
		WARN(1, "Invalid queue type %d\n", queue_type);
	return MES_QUEUE_TYPE_GFX;
}

static int mes_v12_1_add_hw_queue(struct amdgpu_mes *mes,
				  struct mes_add_queue_input *input)
{
	union MESAPI__ADD_QUEUE mes_add_queue_pkt;
	int xcc_id = input->xcc_id;

	if (mes->enable_coop_mode)
		xcc_id = mes->master_xcc_ids[xcc_id];

	memset(&mes_add_queue_pkt, 0, sizeof(mes_add_queue_pkt));

	mes_add_queue_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_add_queue_pkt.header.opcode = MES_SCH_API_ADD_QUEUE;
	mes_add_queue_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_add_queue_pkt.process_id = input->process_id;
	mes_add_queue_pkt.page_table_base_addr = input->page_table_base_addr;
	mes_add_queue_pkt.process_va_start = input->process_va_start;
	mes_add_queue_pkt.process_va_end = input->process_va_end;
	mes_add_queue_pkt.process_quantum = input->process_quantum;
	mes_add_queue_pkt.process_context_addr = input->process_context_addr;
	mes_add_queue_pkt.gang_quantum = input->gang_quantum;
	mes_add_queue_pkt.gang_context_addr = input->gang_context_addr;
	mes_add_queue_pkt.inprocess_gang_priority =
		input->inprocess_gang_priority;
	mes_add_queue_pkt.gang_global_priority_level =
		input->gang_global_priority_level;
	mes_add_queue_pkt.doorbell_offset = input->doorbell_offset;
	mes_add_queue_pkt.mqd_addr = input->mqd_addr;

	mes_add_queue_pkt.wptr_addr = input->wptr_mc_addr;

	mes_add_queue_pkt.queue_type =
		convert_to_mes_queue_type(input->queue_type);
	mes_add_queue_pkt.paging = input->paging;
	mes_add_queue_pkt.vm_context_cntl = input->vm_cntx_cntl;
	mes_add_queue_pkt.gws_base = input->gws_base;
	mes_add_queue_pkt.gws_size = input->gws_size;
	mes_add_queue_pkt.trap_handler_addr = input->tba_addr;
	mes_add_queue_pkt.tma_addr = input->tma_addr;
	mes_add_queue_pkt.trap_en = input->trap_en;
	mes_add_queue_pkt.skip_process_ctx_clear = input->skip_process_ctx_clear;
	mes_add_queue_pkt.is_kfd_process = input->is_kfd_process;

	/* For KFD, gds_size is re-used for queue size (needed in MES for AQL queues) */
	mes_add_queue_pkt.is_aql_queue = input->is_aql_queue;
	mes_add_queue_pkt.gds_size = input->queue_size;

	/* For KFD, gds_size is re-used for queue size (needed in MES for AQL queues) */
	mes_add_queue_pkt.is_aql_queue = input->is_aql_queue;
	mes_add_queue_pkt.gds_size = input->queue_size;

	mes_add_queue_pkt.full_sh_mem_config_data = input->sh_mem_config_data;

	return mes_v12_1_submit_pkt_and_poll_completion(mes,
			xcc_id, AMDGPU_MES_SCHED_PIPE,
			&mes_add_queue_pkt, sizeof(mes_add_queue_pkt),
			offsetof(union MESAPI__ADD_QUEUE, api_status));
}

static int mes_v12_1_remove_hw_queue(struct amdgpu_mes *mes,
				     struct mes_remove_queue_input *input)
{
	union MESAPI__REMOVE_QUEUE mes_remove_queue_pkt;
	int xcc_id = input->xcc_id;

	if (mes->enable_coop_mode)
		xcc_id = mes->master_xcc_ids[xcc_id];

	memset(&mes_remove_queue_pkt, 0, sizeof(mes_remove_queue_pkt));

	mes_remove_queue_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_remove_queue_pkt.header.opcode = MES_SCH_API_REMOVE_QUEUE;
	mes_remove_queue_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	if (input->remove_all_process_queues) {
		mes_remove_queue_pkt.remove_all_process_queues = 1;
		mes_remove_queue_pkt.pasid = input->pasid;
	} else {
		mes_remove_queue_pkt.doorbell_offset = input->doorbell_offset;
		mes_remove_queue_pkt.gang_context_addr = input->gang_context_addr;
		mes_remove_queue_pkt.queue_type =
			convert_to_mes_queue_type(input->queue_type);
	}

	return mes_v12_1_submit_pkt_and_poll_completion(mes,
			xcc_id, AMDGPU_MES_SCHED_PIPE,
			&mes_remove_queue_pkt, sizeof(mes_remove_queue_pkt),
			offsetof(union MESAPI__REMOVE_QUEUE, api_status));
}

static int mes_v12_1_reset_hw_queue(struct amdgpu_mes *mes,
				    struct mes_reset_queue_input *input)
{
	union MESAPI__RESET mes_reset_queue_pkt;

	memset(&mes_reset_queue_pkt, 0, sizeof(mes_reset_queue_pkt));

	mes_reset_queue_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_reset_queue_pkt.header.opcode = MES_SCH_API_RESET;
	mes_reset_queue_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_reset_queue_pkt.doorbell_offset = input->doorbell_offset;
	/* mes_reset_queue_pkt.gang_context_addr = input->gang_context_addr; */
	mes_reset_queue_pkt.reset_queue_only = 1;

	return mes_v12_1_submit_pkt_and_poll_completion(mes,
			input->xcc_id, AMDGPU_MES_SCHED_PIPE,
			&mes_reset_queue_pkt, sizeof(mes_reset_queue_pkt),
			offsetof(union MESAPI__RESET, api_status));
}

static int mes_v12_1_map_legacy_queue(struct amdgpu_mes *mes,
				      struct mes_map_legacy_queue_input *input)
{
	union MESAPI__ADD_QUEUE mes_add_queue_pkt;
	int pipe;

	memset(&mes_add_queue_pkt, 0, sizeof(mes_add_queue_pkt));

	mes_add_queue_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_add_queue_pkt.header.opcode = MES_SCH_API_ADD_QUEUE;
	mes_add_queue_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_add_queue_pkt.pipe_id = input->pipe_id;
	mes_add_queue_pkt.queue_id = input->queue_id;
	mes_add_queue_pkt.doorbell_offset = input->doorbell_offset;
	mes_add_queue_pkt.mqd_addr = input->mqd_addr;
	mes_add_queue_pkt.wptr_addr = input->wptr_addr;
	mes_add_queue_pkt.queue_type =
		convert_to_mes_queue_type(input->queue_type);
	mes_add_queue_pkt.map_legacy_kq = 1;

	/* Keep scheduler queue on KIQ pipe; map all other kernel queues on sched pipe. */
	if (input->queue_type == AMDGPU_RING_TYPE_MES)
		pipe = AMDGPU_MES_KIQ_PIPE;
	else
		pipe = AMDGPU_MES_SCHED_PIPE;

	return mes_v12_1_submit_pkt_and_poll_completion(mes,
			input->xcc_id, pipe,
			&mes_add_queue_pkt, sizeof(mes_add_queue_pkt),
			offsetof(union MESAPI__ADD_QUEUE, api_status));
}

static int mes_v12_1_unmap_legacy_queue(struct amdgpu_mes *mes,
			struct mes_unmap_legacy_queue_input *input)
{
	union MESAPI__REMOVE_QUEUE mes_remove_queue_pkt;
	int pipe;

	memset(&mes_remove_queue_pkt, 0, sizeof(mes_remove_queue_pkt));

	mes_remove_queue_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_remove_queue_pkt.header.opcode = MES_SCH_API_REMOVE_QUEUE;
	mes_remove_queue_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_remove_queue_pkt.doorbell_offset = input->doorbell_offset;
	mes_remove_queue_pkt.gang_context_addr = 0;

	mes_remove_queue_pkt.pipe_id = input->pipe_id;
	mes_remove_queue_pkt.queue_id = input->queue_id;

	if (input->action == PREEMPT_QUEUES_NO_UNMAP) {
		mes_remove_queue_pkt.preempt_legacy_gfx_queue = 1;
		mes_remove_queue_pkt.tf_addr = input->trail_fence_addr;
		mes_remove_queue_pkt.tf_data =
			lower_32_bits(input->trail_fence_data);
	} else {
		mes_remove_queue_pkt.unmap_legacy_queue = 1;
		mes_remove_queue_pkt.queue_type =
			convert_to_mes_queue_type(input->queue_type);
	}

	/* Keep scheduler queue on KIQ pipe; map all other kernel queues on sched pipe. */
	if (input->queue_type == AMDGPU_RING_TYPE_MES)
		pipe = AMDGPU_MES_KIQ_PIPE;
	else
		pipe = AMDGPU_MES_SCHED_PIPE;

	return mes_v12_1_submit_pkt_and_poll_completion(mes,
			input->xcc_id, pipe,
			&mes_remove_queue_pkt, sizeof(mes_remove_queue_pkt),
			offsetof(union MESAPI__REMOVE_QUEUE, api_status));
}

static int mes_v12_1_suspend_gang(struct amdgpu_mes *mes,
				  struct mes_suspend_gang_input *input)
{
	union MESAPI__SUSPEND mes_suspend_gang_pkt;

	memset(&mes_suspend_gang_pkt, 0, sizeof(mes_suspend_gang_pkt));

	mes_suspend_gang_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_suspend_gang_pkt.header.opcode = MES_SCH_API_SUSPEND;
	mes_suspend_gang_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_suspend_gang_pkt.suspend_all_gangs = input->suspend_all_gangs;
	mes_suspend_gang_pkt.suspend_all_sdma_gangs = input->suspend_all_sdma_gangs;
	mes_suspend_gang_pkt.gang_context_addr = input->gang_context_addr;
	mes_suspend_gang_pkt.suspend_fence_addr = input->suspend_fence_addr;
	mes_suspend_gang_pkt.suspend_fence_value = input->suspend_fence_value;
	mes_suspend_gang_pkt.doorbell_offset = input->doorbell_offset;

	/* Suspend gang is handled by master MES */
	return mes_v12_1_submit_pkt_and_poll_completion(mes, input->xcc_id, AMDGPU_MES_SCHED_PIPE,
			&mes_suspend_gang_pkt, sizeof(mes_suspend_gang_pkt),
			offsetof(union MESAPI__SUSPEND, api_status));
}

static int mes_v12_1_resume_gang(struct amdgpu_mes *mes,
				 struct mes_resume_gang_input *input)
{
	union MESAPI__RESUME mes_resume_gang_pkt;

	memset(&mes_resume_gang_pkt, 0, sizeof(mes_resume_gang_pkt));

	mes_resume_gang_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_resume_gang_pkt.header.opcode = MES_SCH_API_RESUME;
	mes_resume_gang_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_resume_gang_pkt.resume_all_gangs = input->resume_all_gangs;
	mes_resume_gang_pkt.gang_context_addr = input->gang_context_addr;
	mes_resume_gang_pkt.doorbell_offset = input->doorbell_offset;

	/* Resume gang is handled by master MES */
	return mes_v12_1_submit_pkt_and_poll_completion(mes, input->xcc_id, AMDGPU_MES_SCHED_PIPE,
			&mes_resume_gang_pkt, sizeof(mes_resume_gang_pkt),
			offsetof(union MESAPI__RESUME, api_status));
}

static int mes_v12_1_query_sched_status(struct amdgpu_mes *mes,
					  int pipe, int xcc_id)
{
	union MESAPI__QUERY_MES_STATUS mes_status_pkt;

	memset(&mes_status_pkt, 0, sizeof(mes_status_pkt));

	mes_status_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_status_pkt.header.opcode = MES_SCH_API_QUERY_SCHEDULER_STATUS;
	mes_status_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	return mes_v12_1_submit_pkt_and_poll_completion(mes, xcc_id, pipe,
			&mes_status_pkt, sizeof(mes_status_pkt),
			offsetof(union MESAPI__QUERY_MES_STATUS, api_status));
}
static uint32_t mes_v12_1_get_xcc_from_reg(uint32_t reg_offset)
{
	return ((reg_offset >> 16) & 0x7);
}

static void mes_v12_1_get_rrmt(uint32_t reg, uint32_t xcc_id,
			       struct RRMT_OPTION *rrmt_opt,
			       uint32_t *out_reg)
{
	uint32_t normalized_reg = soc_v1_0_normalize_xcc_reg_offset(reg);

	if (soc_v1_0_normalize_xcc_reg_range(normalized_reg)) {
		rrmt_opt->xcd_die_id = mes_v12_1_get_xcc_from_reg(reg);
		rrmt_opt->mode = (xcc_id == rrmt_opt->xcd_die_id) ?
			 MES_RRMT_MODE_LOCAL_XCD : MES_RRMT_MODE_REMOTE_XCD;
	} else {
		rrmt_opt->mode = MES_RRMT_MODE_REMOTE_MID;
		if (soc_v1_0_mid1_reg_range(reg))
			rrmt_opt->mid_die_id = 1;
	}

	*out_reg = soc_v1_0_normalize_reg_offset(reg);
}

static int mes_v12_1_misc_op(struct amdgpu_mes *mes,
			     struct mes_misc_op_input *input)
{
	struct amdgpu_device *adev = mes->adev;
	union MESAPI__MISC misc_pkt;
	int pipe;

	/*OP_WRM_REG_WR_WAIT is used to do tlb invalidation which need to be handled in sched pipe for gfx_12_1.*/
	if (input->op != MES_MISC_OP_WRM_REG_WR_WAIT)
		pipe = AMDGPU_MES_KIQ_PIPE;
	else
		pipe = AMDGPU_MES_SCHED_PIPE;

	memset(&misc_pkt, 0, sizeof(misc_pkt));

	misc_pkt.header.type = MES_API_TYPE_SCHEDULER;
	misc_pkt.header.opcode = MES_SCH_API_MISC;
	misc_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	switch (input->op) {
	case MES_MISC_OP_READ_REG:
		misc_pkt.opcode = MESAPI_MISC__READ_REG;
		misc_pkt.read_reg.buffer_addr = input->read_reg.buffer_addr;
		misc_pkt.read_reg.option.bits.read64Bits =
			input->read_reg.read64_bits;
		mes_v12_1_get_rrmt(input->read_reg.reg_offset,
				   GET_INST(GC, input->xcc_id),
				   &misc_pkt.read_reg.rrmt_opt,
				   &misc_pkt.read_reg.reg_offset);
		break;
	case MES_MISC_OP_WRITE_REG:
		misc_pkt.opcode = MESAPI_MISC__WRITE_REG;
		misc_pkt.write_reg.reg_value = input->write_reg.reg_value;
		mes_v12_1_get_rrmt(input->write_reg.reg_offset,
				   GET_INST(GC, input->xcc_id),
				   &misc_pkt.write_reg.rrmt_opt,
				   &misc_pkt.write_reg.reg_offset);
		break;
	case MES_MISC_OP_WRM_REG_WAIT:
		misc_pkt.opcode = MESAPI_MISC__WAIT_REG_MEM;
		misc_pkt.wait_reg_mem.op = WRM_OPERATION__WAIT_REG_MEM;
		misc_pkt.wait_reg_mem.reference = input->wrm_reg.ref;
		misc_pkt.wait_reg_mem.mask = input->wrm_reg.mask;
		misc_pkt.wait_reg_mem.reg_offset2 = 0;
		mes_v12_1_get_rrmt(input->wrm_reg.reg0,
				   GET_INST(GC, input->xcc_id),
				   &misc_pkt.wait_reg_mem.rrmt_opt1,
				   &misc_pkt.wait_reg_mem.reg_offset1);
		break;
	case MES_MISC_OP_WRM_REG_WR_WAIT:
		misc_pkt.opcode = MESAPI_MISC__WAIT_REG_MEM;
		misc_pkt.wait_reg_mem.op = WRM_OPERATION__WR_WAIT_WR_REG;
		misc_pkt.wait_reg_mem.reference = input->wrm_reg.ref;
		misc_pkt.wait_reg_mem.mask = input->wrm_reg.mask;
		mes_v12_1_get_rrmt(input->wrm_reg.reg0,
				   GET_INST(GC, input->xcc_id),
				   &misc_pkt.wait_reg_mem.rrmt_opt1,
				   &misc_pkt.wait_reg_mem.reg_offset1);
		mes_v12_1_get_rrmt(input->wrm_reg.reg1,
				   GET_INST(GC, input->xcc_id),
				   &misc_pkt.wait_reg_mem.rrmt_opt2,
				   &misc_pkt.wait_reg_mem.reg_offset2);
		break;
	case MES_MISC_OP_SET_SHADER_DEBUGGER:
		pipe = AMDGPU_MES_SCHED_PIPE;
		misc_pkt.opcode = MESAPI_MISC__SET_SHADER_DEBUGGER;
		misc_pkt.set_shader_debugger.process_context_addr =
				input->set_shader_debugger.process_context_addr;
		misc_pkt.set_shader_debugger.flags.u32all =
				input->set_shader_debugger.flags.u32all;
		misc_pkt.set_shader_debugger.spi_gdbg_per_vmid_cntl =
				input->set_shader_debugger.spi_gdbg_per_vmid_cntl;
		memcpy(misc_pkt.set_shader_debugger.tcp_watch_cntl,
				input->set_shader_debugger.tcp_watch_cntl,
				sizeof(misc_pkt.set_shader_debugger.tcp_watch_cntl));
		for (int i = 0; i < 4; i++) {
			misc_pkt.set_shader_debugger.tcp_watch_addr_lo[i] =
				lower_32_bits(input->set_shader_debugger.watch_addresses[i]);
			misc_pkt.set_shader_debugger.tcp_watch_addr_hi[i] =
				upper_32_bits(input->set_shader_debugger.watch_addresses[i]) & 0xffff;
		}
		misc_pkt.set_shader_debugger.trap_en = input->set_shader_debugger.trap_en;
		break;
	case MES_MISC_OP_CHANGE_CONFIG:
		misc_pkt.opcode = MESAPI_MISC__CHANGE_CONFIG;
		misc_pkt.change_config.opcode =
			MESAPI_MISC__CHANGE_CONFIG_OPTION_LIMIT_SINGLE_PROCESS;
		misc_pkt.change_config.option.bits.limit_single_process =
			input->change_config.option.limit_single_process;
		/* The scheduler pipe is the one that enforces this. */
		pipe = AMDGPU_MES_SCHED_PIPE;
		break;
	case MES_MISC_OP_SETUP_MES_DBGEXT:
		/* The log buffer attaches to the pipe that receives this packet. */
		if (input->setup_mes_dbgext.pipe >= AMDGPU_MAX_MES_PIPES)
			return -EINVAL;
		pipe = input->setup_mes_dbgext.pipe;
		misc_pkt.opcode = MESAPI_MISC__SETUP_MES_DBGEXT;
		misc_pkt.dbgext_init_data.dbg_ext_mc_addr =
				input->setup_mes_dbgext.log_buffer_mc_addr;
		misc_pkt.dbgext_init_data.u64_all =
				input->setup_mes_dbgext.log_options;
		break;
	default:
		DRM_ERROR("unsupported misc op (%d) \n", input->op);
		return -EINVAL;
	}

	return mes_v12_1_submit_pkt_and_poll_completion(mes,
			input->xcc_id, pipe,
			&misc_pkt, sizeof(misc_pkt),
			offsetof(union MESAPI__MISC, api_status));
}

static int mes_v12_1_set_hw_resources_1(struct amdgpu_mes *mes,
					  int pipe, int xcc_id)
{
	union MESAPI_SET_HW_RESOURCES_1 mes_set_hw_res_1_pkt;
	int master_xcc_id;

	memset(&mes_set_hw_res_1_pkt, 0, sizeof(mes_set_hw_res_1_pkt));

	mes_set_hw_res_1_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_set_hw_res_1_pkt.header.opcode = MES_SCH_API_SET_HW_RSRC_1;
	mes_set_hw_res_1_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	mes_set_hw_res_1_pkt.mes_kiq_unmap_timeout = 100;

	/* From version 0x74 above, pipe1 support use shared command buffer
 	   to distribute some tasks on individual XCCs*/
	if (mes->enable_coop_mode &&
	    ((pipe == AMDGPU_MES_SCHED_PIPE) ||
	    ((mes->kiq_version & AMDGPU_MES_VERSION_MASK) >= 0x74))) {
		master_xcc_id = mes->master_xcc_ids[xcc_id];
		mes_set_hw_res_1_pkt.mes_coop_mode = 1;
		mes_set_hw_res_1_pkt.coop_sch_shared_mc_addr =
			mes->shared_cmd_buf_gpu_addr[MES_PIPE_INST(master_xcc_id, pipe)];
	}

	dev_dbg(mes->adev->dev,
		"MES(%d, %d) SET_HW_RSRC_1 coop=%u enable_coop=%u kiq_ver=0x%x mode=%s\n",
		xcc_id, pipe, mes_set_hw_res_1_pkt.mes_coop_mode,
		mes->enable_coop_mode,
		mes->kiq_version & AMDGPU_MES_VERSION_MASK,
		amdgpu_gfx_compute_mode_desc(mes->adev->xcp_mgr ?
					     mes->adev->xcp_mgr->mode : -1));

	return mes_v12_1_submit_pkt_and_poll_completion(mes, xcc_id, pipe,
			&mes_set_hw_res_1_pkt, sizeof(mes_set_hw_res_1_pkt),
			offsetof(union MESAPI_SET_HW_RESOURCES_1, api_status));
}

static int mes_v12_1_set_hw_resources(struct amdgpu_mes *mes,
					int pipe, int xcc_id)
{
	int i, status;
	struct amdgpu_device *adev = mes->adev;
	union MESAPI_SET_HW_RESOURCES mes_set_hw_res_pkt;

	memset(&mes_set_hw_res_pkt, 0, sizeof(mes_set_hw_res_pkt));

	mes_set_hw_res_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_set_hw_res_pkt.header.opcode = MES_SCH_API_SET_HW_RSRC;
	mes_set_hw_res_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	if (pipe == AMDGPU_MES_SCHED_PIPE) {
		mes_set_hw_res_pkt.vmid_mask_mmhub = adev->vm_manager.vmid_uq_mask_mmhub;
		mes_set_hw_res_pkt.vmid_mask_gfxhub = adev->vm_manager.vmid_uq_mask_gfxhub;
		mes_set_hw_res_pkt.gds_size = adev->gds.gds_size;
		mes_set_hw_res_pkt.paging_vmid = 0;

		for (i = 0; i < MAX_COMPUTE_PIPES; i++)
			mes_set_hw_res_pkt.compute_hqd_mask[i] =
				mes->compute_hqd_mask[i];

		for (i = 0; i < MAX_GFX_PIPES; i++)
			mes_set_hw_res_pkt.gfx_hqd_mask[i] =
				mes->gfx_hqd_mask[i];

		for (i = 0; i < MAX_SDMA_PIPES; i++)
			mes_set_hw_res_pkt.sdma_hqd_mask[i] =
				mes->sdma_hqd_mask[i];

		for (i = 0; i < AMD_PRIORITY_NUM_LEVELS; i++)
			mes_set_hw_res_pkt.aggregated_doorbells[i] =
				mes->aggregated_doorbells[i];
	}

	mes_set_hw_res_pkt.g_sch_ctx_gpu_mc_ptr =
		mes->sch_ctx_gpu_addr[pipe];
	mes_set_hw_res_pkt.query_status_fence_gpu_mc_ptr =
		mes->query_status_fence_gpu_addr[pipe];

	for (i = 0; i < 5; i++) {
		mes_set_hw_res_pkt.gc_base[i] =
			adev->reg_offset[GC_HWIP][0][i];
		mes_set_hw_res_pkt.mmhub_base[i] =
				adev->reg_offset[MMHUB_HWIP][0][i];
		mes_set_hw_res_pkt.osssys_base[i] =
		adev->reg_offset[OSSSYS_HWIP][0][i];
	}

	mes_set_hw_res_pkt.disable_reset = 1;
	mes_set_hw_res_pkt.disable_mes_log = 1;
	mes_set_hw_res_pkt.use_different_vmid_compute = 1;
	mes_set_hw_res_pkt.enable_reg_active_poll = 1;
	mes_set_hw_res_pkt.enable_level_process_quantum_check = 1;
	/* proceeds pipe reset if queue reset fails */
	mes_set_hw_res_pkt.enable_compute_pipe_reset = 1;

	/*
	 * Keep oversubscribe timer for sdma . When we have unmapped doorbell
	 * handling support, other queue will not use the oversubscribe timer.
	 * handling  mode - 0: disabled; 1: basic version; 2: basic+ version
	 */
	mes_set_hw_res_pkt.oversubscription_timer = 50;
	mes_set_hw_res_pkt.unmapped_doorbell_handling = 1;

	if (amdgpu_mes_log_enable) {
		mes_set_hw_res_pkt.enable_mes_event_int_logging = 1;
		mes_set_hw_res_pkt.event_intr_history_gpu_mc_ptr =
			mes->event_log_gpu_addr + MES_PIPE_INST(xcc_id, pipe) * AMDGPU_MES_LOG_BUFFER_SIZE;
	}

	if (adev->enforce_isolation[0] == AMDGPU_ENFORCE_ISOLATION_ENABLE)
		mes_set_hw_res_pkt.limit_single_process = 1;

	status = mes_v12_1_submit_pkt_and_poll_completion(mes, xcc_id, pipe,
			&mes_set_hw_res_pkt, sizeof(mes_set_hw_res_pkt),
			offsetof(union MESAPI_SET_HW_RESOURCES, api_status));

	/* get MES scheduler versions */
	mutex_lock(&adev->srbm_mutex);
	soc_v1_0_grbm_select(adev, 3, pipe, 0, 0, GET_INST(GC, xcc_id));

	if (pipe == AMDGPU_MES_SCHED_PIPE)
		adev->mes.sched_version = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_GP3_LO);
	else if (pipe == AMDGPU_MES_KIQ_PIPE)
		adev->mes.kiq_version = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_GP3_LO);

	soc_v1_0_grbm_select(adev, 0, 0, 0, 0, GET_INST(GC, xcc_id));
	mutex_unlock(&adev->srbm_mutex);

	return status;
}

static void mes_v12_1_init_aggregated_doorbell(struct amdgpu_mes *mes,
						 int xcc_id)
{
	struct amdgpu_device *adev = mes->adev;
	uint32_t data;

	data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL1);
	data &= ~(CP_MES_DOORBELL_CONTROL1__DOORBELL_OFFSET_MASK |
		  CP_MES_DOORBELL_CONTROL1__DOORBELL_EN_MASK |
		  CP_MES_DOORBELL_CONTROL1__DOORBELL_HIT_MASK);
	data |= mes->aggregated_doorbells[AMDGPU_MES_PRIORITY_LEVEL_LOW] <<
		CP_MES_DOORBELL_CONTROL1__DOORBELL_OFFSET__SHIFT;
	data |= 1 << CP_MES_DOORBELL_CONTROL1__DOORBELL_EN__SHIFT;
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL1, data);

	data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL2);
	data &= ~(CP_MES_DOORBELL_CONTROL2__DOORBELL_OFFSET_MASK |
		  CP_MES_DOORBELL_CONTROL2__DOORBELL_EN_MASK |
		  CP_MES_DOORBELL_CONTROL2__DOORBELL_HIT_MASK);
	data |= mes->aggregated_doorbells[AMDGPU_MES_PRIORITY_LEVEL_NORMAL] <<
		CP_MES_DOORBELL_CONTROL2__DOORBELL_OFFSET__SHIFT;
	data |= 1 << CP_MES_DOORBELL_CONTROL2__DOORBELL_EN__SHIFT;
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL2, data);

	data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL3);
	data &= ~(CP_MES_DOORBELL_CONTROL3__DOORBELL_OFFSET_MASK |
		  CP_MES_DOORBELL_CONTROL3__DOORBELL_EN_MASK |
		  CP_MES_DOORBELL_CONTROL3__DOORBELL_HIT_MASK);
	data |= mes->aggregated_doorbells[AMDGPU_MES_PRIORITY_LEVEL_MEDIUM] <<
		CP_MES_DOORBELL_CONTROL3__DOORBELL_OFFSET__SHIFT;
	data |= 1 << CP_MES_DOORBELL_CONTROL3__DOORBELL_EN__SHIFT;
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL3, data);

	data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL4);
	data &= ~(CP_MES_DOORBELL_CONTROL4__DOORBELL_OFFSET_MASK |
		  CP_MES_DOORBELL_CONTROL4__DOORBELL_EN_MASK |
		  CP_MES_DOORBELL_CONTROL4__DOORBELL_HIT_MASK);
	data |= mes->aggregated_doorbells[AMDGPU_MES_PRIORITY_LEVEL_HIGH] <<
		CP_MES_DOORBELL_CONTROL4__DOORBELL_OFFSET__SHIFT;
	data |= 1 << CP_MES_DOORBELL_CONTROL4__DOORBELL_EN__SHIFT;
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL4, data);

	data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL5);
	data &= ~(CP_MES_DOORBELL_CONTROL5__DOORBELL_OFFSET_MASK |
		  CP_MES_DOORBELL_CONTROL5__DOORBELL_EN_MASK |
		  CP_MES_DOORBELL_CONTROL5__DOORBELL_HIT_MASK);
	data |= mes->aggregated_doorbells[AMDGPU_MES_PRIORITY_LEVEL_REALTIME] <<
		CP_MES_DOORBELL_CONTROL5__DOORBELL_OFFSET__SHIFT;
	data |= 1 << CP_MES_DOORBELL_CONTROL5__DOORBELL_EN__SHIFT;
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_DOORBELL_CONTROL5, data);

	data = 1 << CP_HQD_GFX_CONTROL__DB_UPDATED_MSG_EN__SHIFT;
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_GFX_CONTROL, data);
}


static void mes_v12_1_enable_unmapped_doorbell_handling(
	struct amdgpu_mes *mes, bool enable, int xcc_id)
{
	struct amdgpu_device *adev = mes->adev;
	uint32_t data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_UNMAPPED_DOORBELL);

	/*
	 * The default PROC_LSB settng is 0xc which means doorbell
	 * addr[16:12] gives the doorbell page number. For kfd, each
	 * process will use 2 pages of doorbell, we need to change the
	 * setting to 0xd
	 */
	data &= ~CP_UNMAPPED_DOORBELL__PROC_LSB_MASK;
	data |= 0xd <<  CP_UNMAPPED_DOORBELL__PROC_LSB__SHIFT;

	data |= (enable ? 1 : 0) << CP_UNMAPPED_DOORBELL__ENABLE__SHIFT;

	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_UNMAPPED_DOORBELL, data);
}

#if 0
static int mes_v12_1_reset_legacy_queue(struct amdgpu_mes *mes,
					struct mes_reset_legacy_queue_input *input)
{
	union MESAPI__RESET mes_reset_queue_pkt;
	int pipe;

	memset(&mes_reset_queue_pkt, 0, sizeof(mes_reset_queue_pkt));

	mes_reset_queue_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_reset_queue_pkt.header.opcode = MES_SCH_API_RESET;
	mes_reset_queue_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_reset_queue_pkt.queue_type =
		convert_to_mes_queue_type(input->queue_type);

	if (mes_reset_queue_pkt.queue_type == MES_QUEUE_TYPE_GFX) {
		mes_reset_queue_pkt.reset_legacy_gfx = 1;
		mes_reset_queue_pkt.pipe_id_lp = input->pipe_id;
		mes_reset_queue_pkt.queue_id_lp = input->queue_id;
		mes_reset_queue_pkt.mqd_mc_addr_lp = input->mqd_addr;
		mes_reset_queue_pkt.doorbell_offset_lp = input->doorbell_offset;
		mes_reset_queue_pkt.wptr_addr_lp = input->wptr_addr;
		mes_reset_queue_pkt.vmid_id_lp = input->vmid;
	} else {
		mes_reset_queue_pkt.reset_queue_only = 1;
		mes_reset_queue_pkt.doorbell_offset = input->doorbell_offset;
	}

	pipe = AMDGPU_MES_KIQ_PIPE;

	return mes_v12_1_submit_pkt_and_poll_completion(mes,
			input->xcc_id, pipe,
			&mes_reset_queue_pkt, sizeof(mes_reset_queue_pkt),
			offsetof(union MESAPI__RESET, api_status));
}
#endif

static int mes_v12_1_detect_and_reset_hung_queues(struct amdgpu_mes *mes,
						  struct mes_detect_and_reset_queue_input *input)
{
	union MESAPI__RESET mes_reset_queue_pkt;

	memset(&mes_reset_queue_pkt, 0, sizeof(mes_reset_queue_pkt));

	mes_reset_queue_pkt.header.type = MES_API_TYPE_SCHEDULER;
	mes_reset_queue_pkt.header.opcode = MES_SCH_API_RESET;
	mes_reset_queue_pkt.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_reset_queue_pkt.queue_type =
		convert_to_mes_queue_type(input->queue_type);
	mes_reset_queue_pkt.doorbell_offset_addr =
		mes->hung_queue_db_array_gpu_addr;

	if (input->detect_only)
		mes_reset_queue_pkt.hang_detect_only = 1;
	else
		mes_reset_queue_pkt.hang_detect_then_reset = 1;

	return mes_v12_1_submit_pkt_and_poll_completion(mes,
			input->xcc_id, AMDGPU_MES_SCHED_PIPE,
			&mes_reset_queue_pkt, sizeof(mes_reset_queue_pkt),
			offsetof(union MESAPI__RESET, api_status));
}

static int mes_v12_inv_tlb_convert_hub_id(uint8_t id)
{
	/*
	 * MES doesn't support invalidate gc_hub on slave xcc individually
	 * master xcc will invalidate all gc_hub for the partition
	 */
	if (AMDGPU_IS_GFXHUB(id))
		return 0;
	else if (AMDGPU_IS_MMHUB0(id))
		return 1;
	else if (AMDGPU_IS_MMHUB1(id))
		return 2;
	return -EINVAL;

}

static int mes_v12_1_inv_tlbs_pasid(struct amdgpu_mes *mes,
				    struct mes_inv_tlbs_pasid_input *input)
{
	union MESAPI__INV_TLBS mes_inv_tlbs;
	int xcc_id = input->xcc_id;
	int ret;

	/* See mes_v12_1_add_hw_queue() for the indexing rationale. */
	if (mes->enable_coop_mode)
		xcc_id = mes->master_xcc_ids[xcc_id];

	memset(&mes_inv_tlbs, 0, sizeof(mes_inv_tlbs));

	mes_inv_tlbs.header.type = MES_API_TYPE_SCHEDULER;
	mes_inv_tlbs.header.opcode = MES_SCH_API_INV_TLBS;
	mes_inv_tlbs.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	mes_inv_tlbs.invalidate_tlbs.inv_sel = 0;
	mes_inv_tlbs.invalidate_tlbs.flush_type = input->flush_type;
	mes_inv_tlbs.invalidate_tlbs.inv_sel_id = input->pasid;

	/*convert amdgpu_mes_hub_id to mes expected hub_id */
	ret = mes_v12_inv_tlb_convert_hub_id(input->hub_id);
	if (ret < 0)
		return -EINVAL;
	mes_inv_tlbs.invalidate_tlbs.hub_id = ret;
	return mes_v12_1_submit_pkt_and_poll_completion(mes, xcc_id, AMDGPU_MES_SCHED_PIPE,
			&mes_inv_tlbs, sizeof(mes_inv_tlbs),
			offsetof(union MESAPI__INV_TLBS, api_status));

}

/*
 * Enable/disable delivery of the MES firmware host interrupts at the CP.  The
 * MES firmware debug-message ("mes_dbgext") interrupt is delivered to the IH
 * as a CP EOP (src_id 181) on the MES scheduler pipe (me 3) and handled in
 * gfx_v12_1_eop_irq(); it is gated by CPC_INT_CNTL in the me3/MES pipe context,
 * selected via GRBM_GFX_CNTL.  Must run in process context (takes srbm_mutex).
 *
 * Although the firmware C code passes Rs64HostIntrGeneric1IntEnable, the RS64
 * library routine that actually raises the interrupt (AsmRs64SetHostIntr)
 * hardcodes the TIME_STAMP assertion bit (CP_INT_STAT_DEBUG bit 26).  So
 * TIME_STAMP_INT_ENABLE - not GENERIC1_INT_ENABLE - is the CPC_INT_CNTL bit
 * that lets the CP forward the assertion to the host IH.  CPC_INT_CNTL is
 * per-(me,pipe); the enable must be set on both me3 pipes (0 and 1)
 * - setting it only on the scheduler pipe is not sufficient.
 * xcc_id selects the logical XCC.  That XCC runs its own MES, and both
 * of its ME3 pipes are updated because either pipe can raise the
 * debug-message interrupt.
 */
static int mes_v12_1_enable_dbgext_irq_xcc(struct amdgpu_mes *mes,
					   bool enable, u32 xcc_id)
{
	struct amdgpu_device *adev = mes->adev;
	int num_xcc = NUM_XCC(adev->gfx.xcc_mask);
	u32 cp_int_cntl;
	int pipe, inst;

	if (xcc_id >= num_xcc)
		return -EINVAL;

	mutex_lock(&adev->srbm_mutex);

	inst = GET_INST(GC, xcc_id);

	for (pipe = 0; pipe < 2; pipe++) {
		soc_v1_0_grbm_select(adev, 3, pipe, 0, 0, inst);

		cp_int_cntl = RREG32_SOC15(GC, inst, regCPC_INT_CNTL);
		cp_int_cntl = REG_SET_FIELD(cp_int_cntl, CPC_INT_CNTL,
					    TIME_STAMP_INT_ENABLE, enable ? 1 : 0);
		WREG32_SOC15(GC, inst, regCPC_INT_CNTL, cp_int_cntl);
	}

	soc_v1_0_grbm_select(adev, 0, 0, 0, 0, inst);

	mutex_unlock(&adev->srbm_mutex);

	return 0;
}

static int mes_v12_1_enable_dbgext_irq(struct amdgpu_mes *mes, bool enable)
{
	u32 num_xcc = NUM_XCC(mes->adev->gfx.xcc_mask);
	u32 xcc_id;
	int r;

	for (xcc_id = 0; xcc_id < num_xcc; xcc_id++) {
		r = mes_v12_1_enable_dbgext_irq_xcc(mes, enable, xcc_id);
		if (r)
			return r;
	}

	return 0;
}

static const struct amdgpu_mes_funcs mes_v12_1_funcs = {
	.add_hw_queue = mes_v12_1_add_hw_queue,
	.remove_hw_queue = mes_v12_1_remove_hw_queue,
	.map_legacy_queue = mes_v12_1_map_legacy_queue,
	.unmap_legacy_queue = mes_v12_1_unmap_legacy_queue,
	.suspend_gang = mes_v12_1_suspend_gang,
	.resume_gang = mes_v12_1_resume_gang,
	.misc_op = mes_v12_1_misc_op,
	.reset_hw_queue = mes_v12_1_reset_hw_queue,
	.detect_and_reset_hung_queues = mes_v12_1_detect_and_reset_hung_queues,
	.invalidate_tlbs_pasid = mes_v12_1_inv_tlbs_pasid,
	.enable_dbgext_irq = mes_v12_1_enable_dbgext_irq,
	.enable_dbgext_irq_xcc = mes_v12_1_enable_dbgext_irq_xcc,
};

static int mes_v12_1_allocate_ucode_buffer(struct amdgpu_device *adev,
					     enum amdgpu_mes_pipe pipe,
					     int xcc_id)
{
	int r, inst = MES_PIPE_INST(xcc_id, pipe);
	const struct mes_firmware_header_v1_0 *mes_hdr;
	const __le32 *fw_data;
	unsigned fw_size;

	mes_hdr = (const struct mes_firmware_header_v1_0 *)
		adev->mes.fw[pipe]->data;

	fw_data = (const __le32 *)(adev->mes.fw[pipe]->data +
		   le32_to_cpu(mes_hdr->mes_ucode_offset_bytes));
	fw_size = le32_to_cpu(mes_hdr->mes_ucode_size_bytes);

	r = amdgpu_bo_create_reserved(adev, fw_size,
				      PAGE_SIZE,
				      AMDGPU_GEM_DOMAIN_VRAM,
				      &adev->mes.ucode_fw_obj[inst],
				      &adev->mes.ucode_fw_gpu_addr[inst],
				      (void **)&adev->mes.ucode_fw_ptr[inst]);
	if (r) {
		dev_err(adev->dev, "(%d) failed to create mes fw bo\n", r);
		return r;
	}

	memcpy(adev->mes.ucode_fw_ptr[inst], fw_data, fw_size);

	amdgpu_bo_kunmap(adev->mes.ucode_fw_obj[inst]);
	amdgpu_bo_unreserve(adev->mes.ucode_fw_obj[inst]);

	return 0;
}

static int mes_v12_1_allocate_ucode_data_buffer(struct amdgpu_device *adev,
						  enum amdgpu_mes_pipe pipe,
						  int xcc_id)
{
	int r, inst = MES_PIPE_INST(xcc_id, pipe);
	const struct mes_firmware_header_v1_0 *mes_hdr;
	const __le32 *fw_data;
	unsigned fw_size;

	mes_hdr = (const struct mes_firmware_header_v1_0 *)
		adev->mes.fw[pipe]->data;

	fw_data = (const __le32 *)(adev->mes.fw[pipe]->data +
		   le32_to_cpu(mes_hdr->mes_ucode_data_offset_bytes));
	fw_size = le32_to_cpu(mes_hdr->mes_ucode_data_size_bytes);

	r = amdgpu_bo_create_reserved(adev, fw_size,
				      64 * 1024,
				      AMDGPU_GEM_DOMAIN_VRAM,
				      &adev->mes.data_fw_obj[inst],
				      &adev->mes.data_fw_gpu_addr[inst],
				      (void **)&adev->mes.data_fw_ptr[inst]);
	if (r) {
		dev_err(adev->dev, "(%d) failed to create mes data fw bo\n", r);
		return r;
	}

	memcpy(adev->mes.data_fw_ptr[inst], fw_data, fw_size);

	amdgpu_bo_kunmap(adev->mes.data_fw_obj[inst]);
	amdgpu_bo_unreserve(adev->mes.data_fw_obj[inst]);

	return 0;
}

static void mes_v12_1_free_ucode_buffers(struct amdgpu_device *adev,
					   enum amdgpu_mes_pipe pipe,
					   int xcc_id)
{
	int inst = MES_PIPE_INST(xcc_id, pipe);

	amdgpu_bo_free_kernel(&adev->mes.data_fw_obj[inst],
			      &adev->mes.data_fw_gpu_addr[inst],
			      (void **)&adev->mes.data_fw_ptr[inst]);

	amdgpu_bo_free_kernel(&adev->mes.ucode_fw_obj[inst],
			      &adev->mes.ucode_fw_gpu_addr[inst],
			      (void **)&adev->mes.ucode_fw_ptr[inst]);
}

static void mes_v12_1_enable(struct amdgpu_device *adev,
			       bool enable, int xcc_id)
{
	uint64_t ucode_addr;
	uint32_t pipe, data = 0;

	if (enable) {
		data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_CNTL);
		data = REG_SET_FIELD(data, CP_MES_CNTL, MES_PIPE0_RESET, 1);
		data = REG_SET_FIELD(data, CP_MES_CNTL, MES_PIPE1_RESET, 1);
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_CNTL, data);

		mutex_lock(&adev->srbm_mutex);
		for (pipe = 0; pipe < AMDGPU_MAX_MES_PIPES; pipe++) {
			soc_v1_0_grbm_select(adev, 3, pipe, 0, 0,
					     GET_INST(GC, xcc_id));

			ucode_addr = adev->mes.uc_start_addr[pipe] >> 2;
			WREG32_SOC15(GC, GET_INST(GC, xcc_id),
				     regCP_MES_PRGRM_CNTR_START,
				     lower_32_bits(ucode_addr));
			WREG32_SOC15(GC, GET_INST(GC, xcc_id),
				     regCP_MES_PRGRM_CNTR_START_HI,
				     upper_32_bits(ucode_addr));
		}
		soc_v1_0_grbm_select(adev, 0, 0, 0, 0, GET_INST(GC, xcc_id));
		mutex_unlock(&adev->srbm_mutex);

		/* unhalt MES and activate pipe0 */
		data = REG_SET_FIELD(0, CP_MES_CNTL, MES_PIPE0_ACTIVE, 1);
		data = REG_SET_FIELD(data, CP_MES_CNTL, MES_PIPE1_ACTIVE, 1);
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_CNTL, data);

		if (amdgpu_emu_mode)
			msleep(500);
		else
			udelay(500);
	} else {
		data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_CNTL);
		data = REG_SET_FIELD(data, CP_MES_CNTL, MES_PIPE0_ACTIVE, 0);
		data = REG_SET_FIELD(data, CP_MES_CNTL, MES_PIPE1_ACTIVE, 0);
		data = REG_SET_FIELD(data, CP_MES_CNTL,
				     MES_INVALIDATE_ICACHE, 1);
		data = REG_SET_FIELD(data, CP_MES_CNTL, MES_PIPE0_RESET, 1);
		data = REG_SET_FIELD(data, CP_MES_CNTL, MES_PIPE1_RESET, 1);
		data = REG_SET_FIELD(data, CP_MES_CNTL, MES_HALT, 1);
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_CNTL, data);
	}
}

static void mes_v12_1_set_ucode_start_addr(struct amdgpu_device *adev,
					     int xcc_id)
{
	uint64_t ucode_addr;
	int pipe;

	mes_v12_1_enable(adev, false, xcc_id);

	mutex_lock(&adev->srbm_mutex);
	for (pipe = 0; pipe < AMDGPU_MAX_MES_PIPES; pipe++) {
		/* me=3, queue=0 */
		soc_v1_0_grbm_select(adev, 3, pipe, 0, 0, GET_INST(GC, xcc_id));

		/* set ucode start address */
		ucode_addr = adev->mes.uc_start_addr[pipe] >> 2;
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_PRGRM_CNTR_START,
				lower_32_bits(ucode_addr));
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_PRGRM_CNTR_START_HI,
				upper_32_bits(ucode_addr));

		soc_v1_0_grbm_select(adev, 0, 0, 0, 0, GET_INST(GC, xcc_id));
	}
	mutex_unlock(&adev->srbm_mutex);
}

/* This function is for backdoor MES firmware */
static int mes_v12_1_load_microcode(struct amdgpu_device *adev,
				      enum amdgpu_mes_pipe pipe,
				      bool prime_icache, int xcc_id)
{
	int r, inst = MES_PIPE_INST(xcc_id, pipe);
	uint32_t data;

	mes_v12_1_enable(adev, false, xcc_id);

	if (!adev->mes.fw[pipe])
		return -EINVAL;

	r = mes_v12_1_allocate_ucode_buffer(adev, pipe, xcc_id);
	if (r)
		return r;

	r = mes_v12_1_allocate_ucode_data_buffer(adev, pipe, xcc_id);
	if (r) {
		mes_v12_1_free_ucode_buffers(adev, pipe, xcc_id);
		return r;
	}

	mutex_lock(&adev->srbm_mutex);
	/* me=3, pipe=0, queue=0 */
	soc_v1_0_grbm_select(adev, 3, pipe, 0, 0, GET_INST(GC, xcc_id));

	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_IC_BASE_CNTL, 0);

	/* set ucode fimrware address */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_IC_BASE_LO,
		     lower_32_bits(adev->mes.ucode_fw_gpu_addr[inst]));
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_IC_BASE_HI,
		     upper_32_bits(adev->mes.ucode_fw_gpu_addr[inst]));

	/* set ucode instruction cache boundary to 2M-1 */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_MIBOUND_LO, 0x1FFFFF);

	/* set ucode data firmware address */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_MDBASE_LO,
		     lower_32_bits(adev->mes.data_fw_gpu_addr[inst]));
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_MDBASE_HI,
		     upper_32_bits(adev->mes.data_fw_gpu_addr[inst]));

	/* Set data cache boundary CP_MES_MDBOUND_LO */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_MDBOUND_LO, 0x7FFFF);

	if (prime_icache) {
		/* invalidate ICACHE */
		data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_IC_OP_CNTL);
		data = REG_SET_FIELD(data, CP_MES_IC_OP_CNTL, PRIME_ICACHE, 0);
		data = REG_SET_FIELD(data, CP_MES_IC_OP_CNTL, INVALIDATE_CACHE, 1);
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_IC_OP_CNTL, data);

		/* prime the ICACHE. */
		data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_IC_OP_CNTL);
		data = REG_SET_FIELD(data, CP_MES_IC_OP_CNTL, PRIME_ICACHE, 1);
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MES_IC_OP_CNTL, data);
	}

	soc_v1_0_grbm_select(adev, 0, 0, 0, 0, GET_INST(GC, xcc_id));
	mutex_unlock(&adev->srbm_mutex);

	return 0;
}

static int mes_v12_1_allocate_eop_buf(struct amdgpu_device *adev,
					enum amdgpu_mes_pipe pipe,
					int xcc_id)
{
	int r, inst = MES_PIPE_INST(xcc_id, pipe);
	u32 *eop;

	r = amdgpu_bo_create_reserved(adev, MES_EOP_SIZE, PAGE_SIZE,
			      AMDGPU_GEM_DOMAIN_GTT,
			      &adev->mes.eop_gpu_obj[inst],
			      &adev->mes.eop_gpu_addr[inst],
			      (void **)&eop);
	if (r) {
		dev_warn(adev->dev, "(%d) create EOP bo failed\n", r);
		return r;
	}

	memset(eop, 0,
	       adev->mes.eop_gpu_obj[inst]->tbo.base.size);

	amdgpu_bo_kunmap(adev->mes.eop_gpu_obj[inst]);
	amdgpu_bo_unreserve(adev->mes.eop_gpu_obj[inst]);

	return 0;
}

static int mes_v12_1_allocate_shared_cmd_buf(struct amdgpu_device *adev,
					     enum amdgpu_mes_pipe pipe,
					     int xcc_id)
{
	int r, inst = MES_PIPE_INST(xcc_id, pipe);

	r = amdgpu_bo_create_kernel(adev, PAGE_SIZE, PAGE_SIZE,
				    AMDGPU_GEM_DOMAIN_VRAM,
				    &adev->mes.shared_cmd_buf_obj[inst],
				    &adev->mes.shared_cmd_buf_gpu_addr[inst],
				    NULL);
	if (r) {
		dev_err(adev->dev,
			"(%d) failed to create shared cmd buf bo\n", r);
		return r;
	}

	return 0;
}

static int mes_v12_1_mqd_init(struct amdgpu_ring *ring)
{
	struct v12_1_mes_mqd *mqd = ring->mqd_ptr;
	uint64_t hqd_gpu_addr, wb_gpu_addr, eop_base_addr;
	uint32_t tmp;

	mqd->header = 0xC0310800;
	mqd->compute_pipelinestat_enable = 0x00000001;
	mqd->compute_static_thread_mgmt_se0 = 0xffffffff;
	mqd->compute_static_thread_mgmt_se1 = 0xffffffff;
	mqd->compute_static_thread_mgmt_se2 = 0xffffffff;
	mqd->compute_static_thread_mgmt_se3 = 0xffffffff;
	mqd->compute_misc_reserved = 0x00000007;

	eop_base_addr = ring->eop_gpu_addr >> 8;

	/* set the EOP size, register value is 2^(EOP_SIZE+1) dwords */
	tmp = regCP_HQD_EOP_CONTROL_DEFAULT;
	tmp = REG_SET_FIELD(tmp, CP_HQD_EOP_CONTROL, EOP_SIZE,
			(order_base_2(MES_EOP_SIZE / 4) - 1));

	mqd->cp_hqd_eop_base_addr_lo = lower_32_bits(eop_base_addr);
	mqd->cp_hqd_eop_base_addr_hi = upper_32_bits(eop_base_addr);
	mqd->cp_hqd_eop_control = tmp;

	/* disable the queue if it's active */
	ring->wptr = 0;
	mqd->cp_hqd_pq_rptr = 0;
	mqd->cp_hqd_pq_wptr_lo = 0;
	mqd->cp_hqd_pq_wptr_hi = 0;

	/* set the pointer to the MQD */
	mqd->cp_mqd_base_addr_lo = ring->mqd_gpu_addr & 0xfffffffc;
	mqd->cp_mqd_base_addr_hi = upper_32_bits(ring->mqd_gpu_addr);

	/* set MQD vmid to 0 */
	tmp = regCP_MQD_CONTROL_DEFAULT;
	tmp = REG_SET_FIELD(tmp, CP_MQD_CONTROL, VMID, 0);
	mqd->cp_mqd_control = tmp;

	/* set the pointer to the HQD, this is similar CP_RB0_BASE/_HI */
	hqd_gpu_addr = ring->gpu_addr >> 8;
	mqd->cp_hqd_pq_base_lo = lower_32_bits(hqd_gpu_addr);
	mqd->cp_hqd_pq_base_hi = upper_32_bits(hqd_gpu_addr);

	/* set the wb address whether it's enabled or not */
	wb_gpu_addr = ring->rptr_gpu_addr;
	mqd->cp_hqd_pq_rptr_report_addr_lo = wb_gpu_addr & 0xfffffffc;
	mqd->cp_hqd_pq_rptr_report_addr_hi =
		upper_32_bits(wb_gpu_addr) & 0xffff;

	/* only used if CP_PQ_WPTR_POLL_CNTL.CP_PQ_WPTR_POLL_CNTL__EN_MASK=1 */
	wb_gpu_addr = ring->wptr_gpu_addr;
	mqd->cp_hqd_pq_wptr_poll_addr_lo = wb_gpu_addr & 0xfffffff8;
	mqd->cp_hqd_pq_wptr_poll_addr_hi = upper_32_bits(wb_gpu_addr) & 0xffff;

	/* set up the HQD, this is similar to CP_RB0_CNTL */
	tmp = regCP_HQD_PQ_CONTROL_DEFAULT;
	tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, QUEUE_SIZE,
			    (order_base_2(ring->ring_size / 4) - 1));
	tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE,
			    ((order_base_2(AMDGPU_GPU_PAGE_SIZE / 4) - 1) << 8));
	tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 1);
	tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, SCOPE, 3);
	tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, 0);
	tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
	tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
	tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, NO_UPDATE_RPTR, 1);
	mqd->cp_hqd_pq_control = tmp;

	/* enable doorbell */
	tmp = 0;
	if (ring->use_doorbell) {
		tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL,
				    DOORBELL_OFFSET, ring->doorbell_index);
		tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL,
				    DOORBELL_EN, 1);
		tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL,
				    DOORBELL_SOURCE, 0);
		tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL,
				    DOORBELL_HIT, 0);
	} else {
		tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL,
				    DOORBELL_EN, 0);
	}
	mqd->cp_hqd_pq_doorbell_control = tmp;

	mqd->cp_hqd_vmid = 0;
	/* activate the queue */
	mqd->cp_hqd_active = 1;

	tmp = regCP_HQD_PERSISTENT_STATE_DEFAULT;
	tmp = REG_SET_FIELD(tmp, CP_HQD_PERSISTENT_STATE,
			    PRELOAD_SIZE, 0x63);
	mqd->cp_hqd_persistent_state = tmp;

	mqd->cp_hqd_ib_control = regCP_HQD_IB_CONTROL_MES_12_1_DEFAULT;
	mqd->cp_hqd_iq_timer = regCP_HQD_IQ_TIMER_DEFAULT;
	mqd->cp_hqd_quantum = regCP_HQD_QUANTUM_DEFAULT;

	/*
	 * Set CP_HQD_GFX_CONTROL.DB_UPDATED_MSG_EN[15] to enable unmapped
	 * doorbell handling. This is a reserved CP internal register can
	 * not be accesss by others
	 */
	mqd->cp_hqd_gfx_control = BIT(15);

	return 0;
}

static void mes_v12_1_queue_init_register(struct amdgpu_ring *ring,
					    int xcc_id)
{
	struct v12_1_mes_mqd *mqd = ring->mqd_ptr;
	struct amdgpu_device *adev = ring->adev;
	uint32_t data = 0;

	mutex_lock(&adev->srbm_mutex);
	soc_v1_0_grbm_select(adev, 3, ring->pipe, 0, 0, GET_INST(GC, xcc_id));

	/* set CP_HQD_VMID.VMID = 0. */
	data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_VMID);
	data = REG_SET_FIELD(data, CP_HQD_VMID, VMID, 0);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_VMID, data);

	/* set CP_HQD_PQ_DOORBELL_CONTROL.DOORBELL_EN=0 */
	data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_DOORBELL_CONTROL);
	data = REG_SET_FIELD(data, CP_HQD_PQ_DOORBELL_CONTROL,
			     DOORBELL_EN, 0);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_DOORBELL_CONTROL, data);

	/* set CP_MQD_BASE_ADDR/HI with the MQD base address */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MQD_BASE_ADDR, mqd->cp_mqd_base_addr_lo);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MQD_BASE_ADDR_HI, mqd->cp_mqd_base_addr_hi);

	/* set CP_MQD_CONTROL.VMID=0 */
	data = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MQD_CONTROL);
	data = REG_SET_FIELD(data, CP_MQD_CONTROL, VMID, 0);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_MQD_CONTROL, 0);

	/* set CP_HQD_PQ_BASE/HI with the ring buffer base address */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_BASE, mqd->cp_hqd_pq_base_lo);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_BASE_HI, mqd->cp_hqd_pq_base_hi);

	/* set CP_HQD_PQ_RPTR_REPORT_ADDR/HI */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_RPTR_REPORT_ADDR,
		     mqd->cp_hqd_pq_rptr_report_addr_lo);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_RPTR_REPORT_ADDR_HI,
		     mqd->cp_hqd_pq_rptr_report_addr_hi);

	/* set CP_HQD_PQ_CONTROL */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_CONTROL, mqd->cp_hqd_pq_control);

	/* set CP_HQD_PQ_WPTR_POLL_ADDR/HI */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_WPTR_POLL_ADDR,
		     mqd->cp_hqd_pq_wptr_poll_addr_lo);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_WPTR_POLL_ADDR_HI,
		     mqd->cp_hqd_pq_wptr_poll_addr_hi);

	/* set CP_HQD_PQ_DOORBELL_CONTROL */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_DOORBELL_CONTROL,
		     mqd->cp_hqd_pq_doorbell_control);

	/* set CP_HQD_PERSISTENT_STATE.PRELOAD_SIZE=0x53 */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PERSISTENT_STATE, mqd->cp_hqd_persistent_state);

	/* set CP_HQD_ACTIVE.ACTIVE=1 */
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_ACTIVE, mqd->cp_hqd_active);

	soc_v1_0_grbm_select(adev, 0, 0, 0, 0, GET_INST(GC, xcc_id));
	mutex_unlock(&adev->srbm_mutex);
}

static int mes_v12_1_queue_init(struct amdgpu_device *adev,
				  enum amdgpu_mes_pipe pipe,
				  int xcc_id)
{
	struct amdgpu_ring *ring;
	int r;

	ring = &adev->mes.ring[MES_PIPE_INST(xcc_id, pipe)];

	if (amdgpu_in_reset(adev) || adev->in_suspend) {
		*(ring->wptr_cpu_addr) = 0;
		*(ring->rptr_cpu_addr) = 0;
		amdgpu_ring_clear_ring(ring);
	}

	r = mes_v12_1_mqd_init(ring);
	if (r)
		return r;

	if (pipe == AMDGPU_MES_SCHED_PIPE) {
		r = amdgpu_mes_map_legacy_queue(adev, ring, xcc_id);
		if (r)
			return r;
	} else {
		mes_v12_1_queue_init_register(ring, xcc_id);
	}

	return 0;
}

static int mes_v12_1_ring_init(struct amdgpu_device *adev,
				 int xcc_id, int pipe)
{
	struct amdgpu_ring *ring;
	int inst = MES_PIPE_INST(xcc_id, pipe);

	ring = &adev->mes.ring[inst];

	ring->funcs = &mes_v12_1_ring_funcs;

	ring->me = 3;
	ring->pipe = pipe;
	ring->queue = 0;
	ring->xcc_id = xcc_id;
	ring->vm_hub = AMDGPU_GFXHUB(xcc_id);

	ring->ring_obj = NULL;
	ring->use_doorbell = true;
	ring->eop_gpu_addr = adev->mes.eop_gpu_addr[inst];
	ring->no_scheduler = true;
	snprintf(ring->name, sizeof(ring->name), "mes_%hhu.%hhu.%hhu.%hhu",
		 (unsigned char)xcc_id, (unsigned char)ring->me,
		 (unsigned char)ring->pipe, (unsigned char)ring->queue);

	if (pipe == AMDGPU_MES_SCHED_PIPE)
		ring->doorbell_index =
			(adev->doorbell_index.mes_ring0 +
			 xcc_id * adev->doorbell_index.xcc_doorbell_range)
			<< 1;
	else
		ring->doorbell_index =
			(adev->doorbell_index.mes_ring1 +
			 xcc_id * adev->doorbell_index.xcc_doorbell_range)
			<< 1;

	return amdgpu_ring_init(adev, ring, 1024, NULL, 0,
				AMDGPU_RING_PRIO_DEFAULT, NULL);
}

static int mes_v12_1_mqd_sw_init(struct amdgpu_device *adev,
				   enum amdgpu_mes_pipe pipe,
				   int xcc_id)
{
	int r, mqd_size = sizeof(struct v12_1_mes_mqd);
	struct amdgpu_ring *ring;
	int inst = MES_PIPE_INST(xcc_id, pipe);

	ring = &adev->mes.ring[inst];

	if (ring->mqd_obj)
		return 0;

	r = amdgpu_bo_create_kernel(adev, mqd_size, PAGE_SIZE,
				    AMDGPU_GEM_DOMAIN_GTT, &ring->mqd_obj,
				    &ring->mqd_gpu_addr, &ring->mqd_ptr);
	if (r) {
		dev_warn(adev->dev, "failed to create ring mqd bo (%d)", r);
		return r;
	}

	memset(ring->mqd_ptr, 0, mqd_size);

	/* prepare MQD backup */
	adev->mes.mqd_backup[inst] = kmalloc(mqd_size, GFP_KERNEL);
	if (!adev->mes.mqd_backup[inst])
		dev_warn(adev->dev,
			 "no memory to create MQD backup for ring %s\n",
			 ring->name);

	return 0;
}

static int mes_v12_1_sw_init(struct amdgpu_ip_block *ip_block)
{
	struct amdgpu_device *adev = ip_block->adev;
	int pipe, r, xcc_id, num_xcc = NUM_XCC(adev->gfx.xcc_mask);

	adev->mes.funcs = &mes_v12_1_funcs;
	adev->mes.kiq_hw_init = &mes_v12_1_kiq_hw_init;
	adev->mes.kiq_hw_fini = &mes_v12_1_kiq_hw_fini;
	adev->mes.enable_legacy_queue_map = true;

	/*
	 * Enable mes_dbgext by default on mes12.1: seed an 8 KB runtime
	 * request so hw_init() -> amdgpu_mes_dbgext_start() brings the log up at
	 * boot with no mes_dbgext_buffer_size module param needed.  The
	 * collection mode still follows mes_dbgext_options (default bit0 = 1,
	 * interrupt-driven).  Both module params continue to override this.
	 */
	adev->mes.dbgext_runtime_kb = 8;

	adev->mes.event_log_size = AMDGPU_MAX_MES_PIPES *
				   AMDGPU_MES_LOG_BUFFER_SIZE * num_xcc;

	r = amdgpu_mes_init(adev);
	if (r)
		return r;

	for (xcc_id = 0; xcc_id < num_xcc; xcc_id++) {
		for (pipe = 0; pipe < AMDGPU_MAX_MES_PIPES; pipe++) {
			r = mes_v12_1_allocate_eop_buf(adev, pipe, xcc_id);
			if (r)
				return r;

			r = mes_v12_1_mqd_sw_init(adev, pipe, xcc_id);
			if (r)
				return r;

			r = mes_v12_1_ring_init(adev, xcc_id, pipe);
			if (r)
				return r;

			if (num_xcc > 1) {
				r = mes_v12_1_allocate_shared_cmd_buf(adev,
							      pipe, xcc_id);
				if (r)
					return r;
			}
		}
	}

	return 0;
}

static int mes_v12_1_sw_fini(struct amdgpu_ip_block *ip_block)
{
	struct amdgpu_device *adev = ip_block->adev;
	int pipe, inst, xcc_id, num_xcc = NUM_XCC(adev->gfx.xcc_mask);

	for (xcc_id = 0; xcc_id < num_xcc; xcc_id++) {
		for (pipe = 0; pipe < AMDGPU_MAX_MES_PIPES; pipe++) {
			inst = MES_PIPE_INST(xcc_id, pipe);

			amdgpu_bo_free_kernel(&adev->mes.shared_cmd_buf_obj[inst],
					      &adev->mes.shared_cmd_buf_gpu_addr[inst],
					      NULL);

			kfree(adev->mes.mqd_backup[inst]);

			amdgpu_bo_free_kernel(&adev->mes.eop_gpu_obj[inst],
					      &adev->mes.eop_gpu_addr[inst],
					      NULL);

			amdgpu_bo_free_kernel(&adev->mes.ring[inst].mqd_obj,
					      &adev->mes.ring[inst].mqd_gpu_addr,
					      &adev->mes.ring[inst].mqd_ptr);
			amdgpu_ring_fini(&adev->mes.ring[inst]);
		}
	}

	for (pipe = 0; pipe < AMDGPU_MAX_MES_PIPES; pipe++)
		amdgpu_ucode_release(&adev->mes.fw[pipe]);

	for (xcc_id = 0; xcc_id < num_xcc; xcc_id++) {
		if (adev->firmware.load_type == AMDGPU_FW_LOAD_DIRECT) {
			mes_v12_1_free_ucode_buffers(adev,
				       AMDGPU_MES_KIQ_PIPE, xcc_id);
			mes_v12_1_free_ucode_buffers(adev,
				       AMDGPU_MES_SCHED_PIPE, xcc_id);
		}
	}

	amdgpu_mes_fini(adev);
	return 0;
}

static void mes_v12_1_kiq_dequeue(struct amdgpu_device *adev, int xcc_id)
{
	int i;

	mutex_lock(&adev->srbm_mutex);
	soc_v1_0_grbm_select(adev, 3, AMDGPU_MES_KIQ_PIPE, 0, 0,
			     GET_INST(GC, xcc_id));

	/* disable the queue if it's active */
	if (RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_ACTIVE) & 1) {
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_DEQUEUE_REQUEST, 1);
		for (i = 0; i < adev->usec_timeout; i++) {
			if (!(RREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_ACTIVE) & 1))
				break;
			udelay(1);
		}
		WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_DEQUEUE_REQUEST, 0);
	}

	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_DOORBELL_CONTROL, 0);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_WPTR_LO, 0);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_WPTR_HI, 0);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regCP_HQD_PQ_RPTR, 0);

	soc_v1_0_grbm_select(adev, 0, 0, 0, 0, GET_INST(GC, xcc_id));
	mutex_unlock(&adev->srbm_mutex);
}

static void mes_v12_1_kiq_setting(struct amdgpu_ring *ring, int xcc_id)
{
	uint32_t tmp;
	struct amdgpu_device *adev = ring->adev;

	/* tell RLC which is KIQ queue */
	tmp = RREG32_SOC15(GC, GET_INST(GC, xcc_id), regRLC_CP_SCHEDULERS);
	tmp &= 0xffffff00;
	tmp |= (ring->me << 5) | (ring->pipe << 3) | (ring->queue);
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regRLC_CP_SCHEDULERS, tmp);
	tmp |= 0x80;
	WREG32_SOC15(GC, GET_INST(GC, xcc_id), regRLC_CP_SCHEDULERS, tmp);
}

static int mes_v12_1_kiq_hw_init(struct amdgpu_device *adev, uint32_t xcc_id)
{
	int inst = MES_PIPE_INST(xcc_id, AMDGPU_MES_KIQ_PIPE);
	int r = 0;
	struct amdgpu_ip_block *ip_block;

	mes_v12_1_kiq_setting(&adev->mes.ring[inst], xcc_id);

	if (adev->firmware.load_type == AMDGPU_FW_LOAD_DIRECT) {

		r = mes_v12_1_load_microcode(adev, AMDGPU_MES_SCHED_PIPE,
					       false, xcc_id);
		if (r) {
			DRM_ERROR("failed to load MES fw, r=%d\n", r);
			return r;
		}

		r = mes_v12_1_load_microcode(adev, AMDGPU_MES_KIQ_PIPE,
					       true, xcc_id);
		if (r) {
			DRM_ERROR("failed to load MES kiq fw, r=%d\n", r);
			return r;
		}

		mes_v12_1_set_ucode_start_addr(adev, xcc_id);

	} else if (adev->firmware.load_type == AMDGPU_FW_LOAD_RLC_BACKDOOR_AUTO)
		mes_v12_1_set_ucode_start_addr(adev, xcc_id);

	mes_v12_1_enable(adev, true, xcc_id);

	ip_block = amdgpu_device_ip_get_ip_block(adev, AMD_IP_BLOCK_TYPE_MES);
	if (unlikely(!ip_block)) {
		dev_err(adev->dev, "Failed to get MES handle\n");
		return -EINVAL;
	}

	r = mes_v12_1_queue_init(adev, AMDGPU_MES_KIQ_PIPE, xcc_id);
	if (r)
		goto failure;

	r = mes_v12_1_setup_coop_mode(adev, xcc_id);
	if (r)
		goto failure;

	r = mes_v12_1_set_hw_resources(&adev->mes,
				       AMDGPU_MES_KIQ_PIPE, xcc_id);
	if (r)
		goto failure;

	mes_v12_1_set_hw_resources_1(&adev->mes,
				     AMDGPU_MES_KIQ_PIPE, xcc_id);

	if (adev->mes.enable_legacy_queue_map) {
		r = mes_v12_1_xcc_hw_init(ip_block, xcc_id);
		if (r)
			goto failure;
	}

	/*
	 * Partition resume restarts this XCC here and does not run
	 * mes_v12_1_hw_init(), where dbgext is first armed.  Rearm only this
	 * XCC.  Boot and full-device resume no-op: dbgext_stop() has cleared
	 * dbgext_active, and hw_init() arms every XCC afterwards.
	 */
	r = amdgpu_mes_dbgext_rearm_xcc(adev, xcc_id);
	if (r)
		goto failure;

	return r;

failure:
	mes_v12_1_xcc_hw_fini(ip_block, xcc_id);
	return r;
}

static int mes_v12_1_kiq_hw_fini(struct amdgpu_device *adev, uint32_t xcc_id)
{
	int inst = MES_PIPE_INST(xcc_id, AMDGPU_MES_SCHED_PIPE);

	/*
	 * Drain this XCC and stop reading it before its MES is halted.
	 * A full suspend or unload has already cleared dbgext_active, so
	 * this returns immediately there.
	 */
	amdgpu_mes_dbgext_disarm_xcc(adev, xcc_id);

	if (adev->mes.ring[inst].sched.ready) {
		amdgpu_mes_unmap_legacy_queue(adev, &adev->mes.ring[inst],
					      RESET_QUEUES, 0, 0, xcc_id);

		adev->mes.ring[inst].sched.ready = false;
	}

	/* dequeue KIQ HQD on unbind to clear stale rptr/wptr on rebind */
	if (!amdgpu_in_reset(adev) && !adev->in_suspend)
		mes_v12_1_kiq_dequeue(adev, xcc_id);

	mes_v12_1_enable(adev, false, xcc_id);

	return 0;
}

static int mes_v12_1_setup_coop_mode(struct amdgpu_device *adev, int xcc_id)
{
	u32 num_xcc_per_xcp, num_xcc = NUM_XCC(adev->gfx.xcc_mask);
	int r = 0;

	if (num_xcc == 1)
		return r;

	if (adev->gfx.funcs &&
	    adev->gfx.funcs->get_xccs_per_xcp)
		num_xcc_per_xcp = adev->gfx.funcs->get_xccs_per_xcp(adev);
	else
		return -EINVAL;

	switch (adev->xcp_mgr->mode) {
	case AMDGPU_SPX_PARTITION_MODE:
		adev->mes.enable_coop_mode = 1;
		adev->mes.master_xcc_ids[xcc_id] = 0;
		break;
	case AMDGPU_DPX_PARTITION_MODE:
		adev->mes.enable_coop_mode = 1;
		adev->mes.master_xcc_ids[xcc_id] =
			(xcc_id/num_xcc_per_xcp) * (num_xcc / 2);
		break;
	case AMDGPU_QPX_PARTITION_MODE:
		adev->mes.enable_coop_mode = 1;
		adev->mes.master_xcc_ids[xcc_id] =
			(xcc_id/num_xcc_per_xcp) * (num_xcc / 4);
		break;
	case AMDGPU_CPX_PARTITION_MODE:
		adev->mes.enable_coop_mode = 0;
		break;
	default:
		r = -EINVAL;
		break;
	}
	return r;
}

static int mes_v12_1_xcc_hw_init(struct amdgpu_ip_block *ip_block, int xcc_id)
{
	int r;
	struct amdgpu_device *adev = ip_block->adev;

	if (adev->mes.ring[MES_PIPE_INST(xcc_id, 0)].sched.ready)
		goto out;

	/* Enable the MES to handle doorbell ring on unmapped queue */
	mes_v12_1_enable_unmapped_doorbell_handling(&adev->mes, true, xcc_id);

	r = mes_v12_1_queue_init(adev, AMDGPU_MES_SCHED_PIPE, xcc_id);
	if (r)
		goto failure;

	r = mes_v12_1_set_hw_resources(&adev->mes,
					 AMDGPU_MES_SCHED_PIPE, xcc_id);
	if (r)
		goto failure;

	mes_v12_1_set_hw_resources_1(&adev->mes, AMDGPU_MES_SCHED_PIPE, xcc_id);
	mes_v12_1_init_aggregated_doorbell(&adev->mes, xcc_id);

	r = mes_v12_1_query_sched_status(&adev->mes,
					   AMDGPU_MES_SCHED_PIPE, xcc_id);
	if (r) {
		DRM_ERROR("MES is busy\n");
		goto failure;
	}

	amdgpu_mes_validate_fw_version(adev);
out:
	adev->mes.ring[MES_PIPE_INST(xcc_id, 0)].sched.ready = true;

	return 0;

failure:
	/*
	 * Fini this XCC only.  hw_fini() stops dbgext for every XCC, which
	 * must not happen when one scheduler pipe fails.
	 */
	mes_v12_1_xcc_hw_fini(ip_block, xcc_id);
	return r;
}

static int mes_v12_1_hw_init(struct amdgpu_ip_block *ip_block)
{
	struct amdgpu_device *adev = ip_block->adev;
	int r, xcc_id, num_xcc = NUM_XCC(adev->gfx.xcc_mask);

	for (xcc_id = 0; xcc_id < num_xcc; xcc_id++) {
		r = mes_v12_1_xcc_hw_init(ip_block, xcc_id);
		if (r)
			return r;
	}

	amdgpu_mes_dbgext_start(adev);

	return 0;
}

static int mes_v12_1_xcc_hw_fini(struct amdgpu_ip_block *ip_block, int xcc_id)
{
	return 0;
}

static int mes_v12_1_hw_fini(struct amdgpu_ip_block *ip_block)
{
	struct amdgpu_device *adev = ip_block->adev;
	int xcc_id, num_xcc = NUM_XCC(adev->gfx.xcc_mask);

	amdgpu_mes_dbgext_stop(adev);

	for (xcc_id = 0; xcc_id < num_xcc; xcc_id++)
		mes_v12_1_xcc_hw_fini(ip_block, xcc_id);

	return 0;
}

static int mes_v12_1_suspend(struct amdgpu_ip_block *ip_block)
{
	return mes_v12_1_hw_fini(ip_block);
}

static int mes_v12_1_resume(struct amdgpu_ip_block *ip_block)
{
	return mes_v12_1_hw_init(ip_block);
}

static int mes_v12_1_early_init(struct amdgpu_ip_block *ip_block)
{
	struct amdgpu_device *adev = ip_block->adev;
	int pipe, r;

	adev->mes.hung_queue_db_array_size = MES12_HUNG_DB_OFFSET_ARRAY_SIZE;
	adev->mes.hung_queue_hqd_info_offset = MES12_HUNG_HQD_INFO_OFFSET;

	for (pipe = 0; pipe < AMDGPU_MAX_MES_PIPES; pipe++) {
		r = amdgpu_mes_init_microcode(adev, pipe);
		if (r)
			return r;
	}

	return 0;
}

static const struct amd_ip_funcs mes_v12_1_ip_funcs = {
	.name = "mes_v12_1",
	.early_init = mes_v12_1_early_init,
	.late_init = NULL,
	.sw_init = mes_v12_1_sw_init,
	.sw_fini = mes_v12_1_sw_fini,
	.hw_init = mes_v12_1_hw_init,
	.hw_fini = mes_v12_1_hw_fini,
	.suspend = mes_v12_1_suspend,
	.resume = mes_v12_1_resume,
};

const struct amdgpu_ip_block_version mes_v12_1_ip_block = {
	.type = AMD_IP_BLOCK_TYPE_MES,
	.major = 12,
	.minor = 1,
	.rev = 0,
	.funcs = &mes_v12_1_ip_funcs,
};
