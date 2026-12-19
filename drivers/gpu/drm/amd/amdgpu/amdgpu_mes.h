/*
 * Copyright 2019 Advanced Micro Devices, Inc.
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

#ifndef __AMDGPU_MES_H__
#define __AMDGPU_MES_H__

#include "amdgpu_irq.h"
#include "kgd_kfd_interface.h"
#include "amdgpu_gfx.h"
#include "amdgpu_doorbell.h"
#include <linux/sched/mm.h>
#include <linux/workqueue.h>

#define AMDGPU_MES_MAX_COMPUTE_PIPES        8
#define AMDGPU_MES_MAX_GFX_PIPES            2
#define AMDGPU_MES_MAX_SDMA_PIPES           4

#define AMDGPU_MES_API_VERSION_SHIFT	12
#define AMDGPU_MES_FEAT_VERSION_SHIFT	24

#define AMDGPU_MES_VERSION_MASK		0x00000fff
#define AMDGPU_MES_API_VERSION_MASK	0x00fff000
#define AMDGPU_MES_FEAT_VERSION_MASK	0xff000000
#define AMDGPU_MES_MSCRATCH_SIZE	0x40000
#define AMDGPU_MES_INVALID_DB_OFFSET	0xffffffff

enum amdgpu_mes_priority_level {
	AMDGPU_MES_PRIORITY_LEVEL_LOW       = 0,
	AMDGPU_MES_PRIORITY_LEVEL_NORMAL    = 1,
	AMDGPU_MES_PRIORITY_LEVEL_MEDIUM    = 2,
	AMDGPU_MES_PRIORITY_LEVEL_HIGH      = 3,
	AMDGPU_MES_PRIORITY_LEVEL_REALTIME  = 4,
	AMDGPU_MES_PRIORITY_NUM_LEVELS
};

#define AMDGPU_MES_PROC_CTX_SIZE 0x1000 /* one page area */
#define AMDGPU_MES_GANG_CTX_SIZE 0x1000 /* one page area */
#define AMDGPU_MES_PROC_CTX_ARRAY_MAX  128
#define AMDGPU_MES_GANG_CTX_ARRAY_MAX  512
struct amdgpu_mes_funcs;

enum amdgpu_mes_pipe {
	AMDGPU_MES_PIPE_0 = 0,
	AMDGPU_MES_PIPE_1,
	AMDGPU_MAX_MES_PIPES = 2,
};

#define AMDGPU_MES_SCHED_PIPE AMDGPU_MES_PIPE_0
#define AMDGPU_MES_KIQ_PIPE AMDGPU_MES_PIPE_1

#define AMDGPU_MAX_MES_INST_PIPES \
	(AMDGPU_MAX_MES_PIPES * AMDGPU_MAX_GC_INSTANCES)

#define MES_PIPE_INST(xcc_id, pipe_id) \
	(xcc_id * AMDGPU_MAX_MES_PIPES + pipe_id)

struct amdgpu_mes {
	struct amdgpu_device            *adev;

	struct mutex                    mutex_hidden;

	struct ida                      doorbell_ida;

	spinlock_t                      queue_id_lock;

	uint32_t			sched_version;
	uint32_t			kiq_version;
	uint32_t			fw_version[AMDGPU_MAX_MES_PIPES];
	bool                            enable_legacy_queue_map;

	uint32_t                        total_max_queue;
	uint32_t                        max_doorbell_slices;

	/* GFX11 usermode queue oversubscription notify timer */
	atomic_t                        userq_hw_queue_count;
	struct delayed_work             userq_notify_unmap_work;

	uint64_t                        default_process_quantum;
	uint64_t                        default_gang_quantum;

	struct amdgpu_ring              ring[AMDGPU_MAX_MES_INST_PIPES];
	spinlock_t                      ring_lock[AMDGPU_MAX_MES_INST_PIPES];

	const struct firmware           *fw[AMDGPU_MAX_MES_PIPES];

	/* mes ucode */
	struct amdgpu_bo		*ucode_fw_obj[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t			ucode_fw_gpu_addr[AMDGPU_MAX_MES_INST_PIPES];
	uint32_t			*ucode_fw_ptr[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t                        uc_start_addr[AMDGPU_MAX_MES_PIPES];

	/* mes ucode data */
	struct amdgpu_bo		*data_fw_obj[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t			data_fw_gpu_addr[AMDGPU_MAX_MES_INST_PIPES];
	uint32_t			*data_fw_ptr[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t                        data_start_addr[AMDGPU_MAX_MES_PIPES];

	/* eop gpu obj */
	struct amdgpu_bo		*eop_gpu_obj[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t                        eop_gpu_addr[AMDGPU_MAX_MES_INST_PIPES];

	void                            *mqd_backup[AMDGPU_MAX_MES_INST_PIPES];
	struct amdgpu_irq_src	        irq[AMDGPU_MAX_MES_INST_PIPES];

	uint32_t                        gfx_hqd_mask[AMDGPU_MES_MAX_GFX_PIPES];
	uint32_t                        compute_hqd_mask[AMDGPU_MES_MAX_COMPUTE_PIPES];
	uint32_t                        sdma_hqd_mask[AMDGPU_MES_MAX_SDMA_PIPES];
	uint32_t                        aggregated_doorbells[AMDGPU_MES_PRIORITY_NUM_LEVELS];

	uint32_t                        sch_ctx_offs[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t                        sch_ctx_gpu_addr[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t                        *sch_ctx_ptr[AMDGPU_MAX_MES_INST_PIPES];
	uint32_t                        query_status_fence_offs[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t                        query_status_fence_gpu_addr[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t                        *query_status_fence_ptr[AMDGPU_MAX_MES_INST_PIPES];

	uint32_t			saved_flags;

	/* initialize kiq pipe */
	int                             (*kiq_hw_init)(struct amdgpu_device *adev,
                                                   uint32_t xcc_id);
	int                             (*kiq_hw_fini)(struct amdgpu_device *adev,
                                                   uint32_t xcc_id);

	/* MES doorbells */
	uint32_t			db_start_dw_offset;
	uint32_t			num_mes_dbs;
	unsigned long			*doorbell_bitmap;

	/* MES event log buffer */
	uint32_t			event_log_size;
	struct amdgpu_bo	*event_log_gpu_obj;
	uint64_t			event_log_gpu_addr;
	void				*event_log_cpu_addr;

	/* MES firmware debug extension ("mes_dbgext") log buffer */
	uint32_t			dbgext_log_size;	/* per-region size */
	uint64_t			dbgext_log_options;
	struct amdgpu_bo		*dbgext_log_gpu_obj;
	uint64_t			dbgext_log_gpu_addr;
	void				*dbgext_log_cpu_addr;
	bool				dbgext_use_irq;

	/*
	 * The buffer above holds dbgext_num_xcc * dbgext_num_pipes back-to-back
	 * log regions of dbgext_log_size bytes, one per (xcc, MES pipe), at
	 * index xcc * dbgext_num_pipes + pipe.  dbgext_num_pipes is 2 under
	 * unified MES (scheduler + KIQ pipe each run firmware), else 1.
	 */
	uint32_t			dbgext_num_xcc;
	uint32_t			dbgext_num_pipes;

	/*
	 * One bit per (xcc, pipe) region, at xcc * dbgext_num_pipes + pipe.
	 * Cleared while that XCC's MES is reset so the drain skips a region
	 * whose zone header is being rebuilt.  dbgext_active stays set for
	 * the whole device while selected XCCs restart.
	 */
	DECLARE_BITMAP(dbgext_armed_regions, AMDGPU_MAX_MES_INST_PIPES);

	/* armed: FW attached + reader/irq running */
	bool					dbgext_active;

	struct work_struct		dbgext_work;
	struct task_struct		*dbgext_reader;		/* polling fallback */
	struct mutex			dbgext_lock;		/* serializes runtime start/stop */
	/* serializes region drain vs reseed */
	struct mutex			dbgext_drain_lock;
	/* publishes use_irq to the IH path */
	spinlock_t			dbgext_notify_lock;

	/* runtime-requested size (KB); 0 = follow module param */
	uint32_t			dbgext_runtime_kb;

	/* ip specific functions */
	const struct amdgpu_mes_funcs   *funcs;

	/* mes resource_1 bo*/
	struct amdgpu_bo    *resource_1[AMDGPU_MAX_MES_PIPES];
	uint64_t            resource_1_gpu_addr[AMDGPU_MAX_MES_PIPES];
	void                *resource_1_addr[AMDGPU_MAX_MES_PIPES];

	int				hung_queue_db_array_size;
	int				hung_queue_hqd_info_offset;
	struct amdgpu_bo		*hung_queue_db_array_gpu_obj;
	uint64_t			hung_queue_db_array_gpu_addr;
	void				*hung_queue_db_array_cpu_addr;

	/* cooperative dispatch */
	bool                enable_coop_mode;
	int                 master_xcc_ids[AMDGPU_MAX_MES_INST_PIPES];
	struct amdgpu_bo    *shared_cmd_buf_obj[AMDGPU_MAX_MES_INST_PIPES];
	uint64_t            shared_cmd_buf_gpu_addr[AMDGPU_MAX_MES_INST_PIPES];

	bool			compute_pipe_reset_enabled;
	bool			gfx_pipe_reset_enabled;

	bool				use_rs64mem;
	struct amdgpu_bo		*ctx_array_size_bo;
	uint64_t			ctx_array_size_gpu_addr;
	uint32_t			*ctx_array_size_cpu_ptr;

	uint32_t			proc_ctx_array_size;
	unsigned long			*proc_ctx_bitmap;
	uint32_t			gang_ctx_array_size;
	uint32_t			gang_ctx_array_index;
	unsigned long			*gang_ctx_bitmap;
};

struct amdgpu_mes_hung_queue_hqd_info {
	union {
		struct {
			u32 queue_type: 3; // queue type
			u32 pipe_index: 4; // pipe index
			u32 queue_index: 8; // queue index
			u32 reserved: 17;
		};

		u32 bit0_31;
	};
};

struct amdgpu_mes_gang {
	int 				gang_id;
	int 				priority;
	int 				inprocess_gang_priority;
	int 				global_priority_level;
	struct list_head 		list;
	struct amdgpu_mes_process 	*process;
	struct amdgpu_bo 		*gang_ctx_bo;
	uint64_t 			gang_ctx_gpu_addr;
	void 				*gang_ctx_cpu_ptr;
	uint64_t 			gang_quantum;
	struct list_head 		queue_list;
};

struct amdgpu_mes_queue {
	struct list_head 		list;
	struct amdgpu_mes_gang 		*gang;
	int 				queue_id;
	uint64_t 			doorbell_off;
	struct amdgpu_bo		*mqd_obj;
	void				*mqd_cpu_ptr;
	uint64_t 			mqd_gpu_addr;
	uint64_t 			wptr_gpu_addr;
	int 				queue_type;
	int 				paging;
	struct amdgpu_ring 		*ring;
};

struct amdgpu_mes_queue_properties {
	int 			queue_type;
	uint64_t                hqd_base_gpu_addr;
	uint64_t                rptr_gpu_addr;
	uint64_t                wptr_gpu_addr;
	uint64_t                wptr_mc_addr;
	uint32_t                queue_size;
	uint64_t                eop_gpu_addr;
	uint32_t                hqd_pipe_priority;
	uint32_t                hqd_queue_priority;
	bool 			paging;
	struct amdgpu_ring 	*ring;
	/* out */
	uint64_t       		doorbell_off;
};

struct amdgpu_mes_gang_properties {
	uint32_t 	priority;
	uint32_t 	gang_quantum;
	uint32_t 	inprocess_gang_priority;
	uint32_t 	priority_level;
	int 		global_priority_level;
};

struct mes_add_queue_input {
	uint32_t        xcc_id;
	uint32_t	process_id;
	uint64_t	page_table_base_addr;
	uint64_t	process_va_start;
	uint64_t	process_va_end;
	uint64_t	process_quantum;
	uint64_t	process_context_addr;
	uint64_t	gang_quantum;
	uint64_t	gang_context_addr;
	uint32_t	inprocess_gang_priority;
	uint32_t	gang_global_priority_level;
	uint32_t	doorbell_offset;
	uint64_t	mqd_addr;
	uint64_t	wptr_addr;
	uint64_t	wptr_mc_addr;
	uint32_t	queue_type;
	uint32_t	paging;
	uint32_t        gws_base;
	uint32_t        gws_size;
	uint64_t	tba_addr;
	uint64_t	tma_addr;
	uint32_t	trap_en;
	uint32_t	skip_process_ctx_clear;
	uint32_t	is_kfd_process;
	uint32_t	is_aql_queue;
	uint32_t	queue_size;
	uint32_t	exclusively_scheduled;
	uint32_t	sh_mem_config_data;
	uint32_t	vm_cntx_cntl;
	uint32_t	process_context_array_index;
	uint32_t	gang_context_array_index;
};

struct mes_remove_queue_input {
	uint32_t        xcc_id;
	uint32_t	doorbell_offset;
	uint64_t	gang_context_addr;
	uint32_t	queue_type;
	bool		remove_queue_after_reset;
	uint32_t	gang_context_array_index;
	bool		remove_all_process_queues;
	uint32_t	pasid;
};

struct mes_map_legacy_queue_input {
	uint32_t			   xcc_id;
	uint32_t                           queue_type;
	uint32_t                           doorbell_offset;
	uint32_t                           pipe_id;
	uint32_t                           queue_id;
	uint64_t                           mqd_addr;
	uint64_t                           wptr_addr;
};

struct mes_unmap_legacy_queue_input {
	uint32_t                           xcc_id;
	enum amdgpu_unmap_queues_action    action;
	uint32_t                           queue_type;
	uint32_t                           doorbell_offset;
	uint32_t                           pipe_id;
	uint32_t                           queue_id;
	uint64_t                           trail_fence_addr;
	uint64_t                           trail_fence_data;
};

struct mes_suspend_gang_input {
	uint32_t        xcc_id;
	bool		suspend_all_gangs;
	bool		suspend_all_sdma_gangs;
	uint64_t	gang_context_addr;
	uint64_t	suspend_fence_addr;
	uint32_t	suspend_fence_value;
	uint32_t	doorbell_offset;
};

struct mes_resume_gang_input {
	uint32_t	xcc_id;
	bool		resume_all_gangs;
	uint64_t	gang_context_addr;
	uint32_t	doorbell_offset;
};

struct mes_reset_queue_input {
	uint32_t			   xcc_id;
	uint32_t                           queue_type;
	uint32_t                           doorbell_offset;
	bool                               use_mmio;
	uint32_t                           me_id;
	uint32_t                           pipe_id;
	uint32_t                           queue_id;
	uint64_t                           mqd_addr;
	uint64_t                           wptr_addr;
	uint32_t                           vmid;
	bool                               legacy_gfx;
	bool                               is_kq;
};

struct mes_detect_and_reset_queue_input {
	u32	queue_type;
	bool		detect_only;
	u32	xcc_id;
};

struct mes_inv_tlbs_pasid_input {
	uint32_t        xcc_id;
	uint16_t        pasid;
	uint8_t         hub_id;
	uint8_t         flush_type;
};

enum mes_misc_opcode {
	MES_MISC_OP_WRITE_REG,
	MES_MISC_OP_READ_REG,
	MES_MISC_OP_WRM_REG_WAIT,
	MES_MISC_OP_WRM_REG_WR_WAIT,
	MES_MISC_OP_SET_SHADER_DEBUGGER,
	MES_MISC_OP_CHANGE_CONFIG,
	MES_MISC_OP_NOTIFY_WORK_ON_UNMAPPED_QUEUE,
	MES_MISC_OP_SETUP_MES_DBGEXT,
};

struct mes_misc_op_input {
	uint32_t                 xcc_id;
	enum mes_misc_opcode     op;

	union {
		struct {
			uint32_t                  reg_offset;
			uint64_t                  buffer_addr;
			bool                      read64_bits;
		} read_reg;

		struct {
			uint32_t                  reg_offset;
			uint32_t                  reg_value;
		} write_reg;

		struct {
			uint32_t                   ref;
			uint32_t                   mask;
			uint32_t                   reg0;
			uint32_t                   reg1;
		} wrm_reg;

		struct {
			uint64_t process_context_addr;
			union {
				struct {
					uint32_t single_memop : 1;
					uint32_t single_alu_op : 1;
					uint32_t reserved: 29;
					uint32_t process_ctx_flush: 1;
				};
				uint32_t u32all;
			} flags;
			uint32_t spi_gdbg_per_vmid_cntl;
			uint32_t tcp_watch_cntl[4];
			uint64_t watch_addresses[4];
			uint32_t trap_en;
			uint32_t process_context_array_index;
		} set_shader_debugger;

		struct {
			union {
				struct {
					uint32_t limit_single_process : 1;
					uint32_t enable_hws_logging_buffer : 1;
					uint32_t reserved : 30;
				};
				uint32_t all;
			} option;
			struct {
				uint32_t tdr_level;
				uint32_t tdr_delay;
			} tdr_config;
		} change_config;

		struct {
			uint64_t log_buffer_mc_addr;
			uint64_t log_options;
			uint32_t pipe;
		} setup_mes_dbgext;
	};
};

struct amdgpu_mes_funcs {
	int (*add_hw_queue)(struct amdgpu_mes *mes,
			    struct mes_add_queue_input *input);

	int (*remove_hw_queue)(struct amdgpu_mes *mes,
			       struct mes_remove_queue_input *input);

	int (*map_legacy_queue)(struct amdgpu_mes *mes,
				struct mes_map_legacy_queue_input *input);

	int (*unmap_legacy_queue)(struct amdgpu_mes *mes,
				  struct mes_unmap_legacy_queue_input *input);

	int (*suspend_gang)(struct amdgpu_mes *mes,
			    struct mes_suspend_gang_input *input);

	int (*resume_gang)(struct amdgpu_mes *mes,
			   struct mes_resume_gang_input *input);

	int (*misc_op)(struct amdgpu_mes *mes,
		       struct mes_misc_op_input *input);

	/*
	 * Enable/disable the MES firmware debug-extension host interrupt at the
	 * hardware level.  Runs in process context (may take srbm_mutex), unlike
	 * the atomic irq .set callback.
	 */
	int (*enable_dbgext_irq)(struct amdgpu_mes *mes, bool enable);

	/*
	 * Per-XCC variant used when one MES instance restarts.
	 * xcc_id is the logical XCC.
	 */
	int (*enable_dbgext_irq_xcc)(struct amdgpu_mes *mes, bool enable,
				     u32 xcc_id);

	int (*reset_hw_queue)(struct amdgpu_mes *mes,
			      struct mes_reset_queue_input *input);

	int (*detect_and_reset_hung_queues)(struct amdgpu_mes *mes,
			      struct mes_detect_and_reset_queue_input *input);


	int (*invalidate_tlbs_pasid)(struct amdgpu_mes *mes,
			      struct mes_inv_tlbs_pasid_input *input);
};

enum amdgpu_mqd_update_flag {
	AMDGPU_UPDATE_FLAG_DBG_WA_ENABLE = 1,
	AMDGPU_UPDATE_FLAG_DBG_WA_DISABLE = 2,
	AMDGPU_UPDATE_FLAG_IS_GWS = 4, /* quirk for gfx9 IP */
};

struct amdgpu_mqd_prop {
	uint64_t mqd_gpu_addr;
	uint64_t hqd_base_gpu_addr;
	uint64_t rptr_gpu_addr;
	uint64_t wptr_gpu_addr;
	uint32_t queue_size;
	bool use_doorbell;
	uint32_t doorbell_index;
	uint64_t eop_gpu_addr;
	uint32_t hqd_pipe_priority;
	uint32_t hqd_queue_priority;
	uint32_t mqd_stride_size;
	bool allow_tunneling;
	bool hqd_active;
	uint64_t shadow_addr;
	uint64_t gds_bkup_addr;
	uint64_t csa_addr;
	uint64_t fence_address;
	bool tmz_queue;
	bool kernel_queue;
	uint32_t *cu_mask;
	uint32_t cu_mask_count;
	uint32_t cu_flags;
	bool is_user_cu_masked;
	bool aql_queue;
	u32 queue_percentage;
	/* used in gfx9 and gfx12.1 */
	u32 pm4_target_xcc;
	/* cwsr params */
	u64 ctx_save_area_addr;
	u32 ctx_save_area_size;
	u32 ctl_stack_size;
};

struct amdgpu_mqd {
	unsigned mqd_size;
	int (*init_mqd)(struct amdgpu_device *adev, void *mqd,
			struct amdgpu_mqd_prop *p);
};

/*
 * MES FW uses address(mqd_addr + sizeof(struct mqd) + 3*sizeof(uint32_t))
 * as fence address and writes a 32 bit fence value to this address.
 * Driver needs to allocate at least 4 DWs extra memory in addition to
 * sizeof(struct mqd). Add 8 DWs and align to AMDGPU_GPU_PAGE_SIZE for safety.
 */
#define AMDGPU_MQD_SIZE_ALIGN(mqd_size) AMDGPU_GPU_PAGE_ALIGN(((mqd_size) + 32))

#define amdgpu_mes_kiq_hw_init(adev, xcc_id) \
	(adev)->mes.kiq_hw_init((adev), (xcc_id))
#define amdgpu_mes_kiq_hw_fini(adev, xcc_id) \
	(adev)->mes.kiq_hw_fini((adev), (xcc_id))

int amdgpu_mes_init_microcode(struct amdgpu_device *adev, int pipe);
void amdgpu_mes_validate_fw_version(struct amdgpu_device *adev);
int amdgpu_mes_init(struct amdgpu_device *adev);
void amdgpu_mes_fini(struct amdgpu_device *adev);

int amdgpu_mes_dbgext_start(struct amdgpu_device *adev);
void amdgpu_mes_dbgext_stop(struct amdgpu_device *adev);
void amdgpu_mes_dbgext_notify(struct amdgpu_device *adev, u32 context_data);

/*
 * Drop or restore dbgext for one logical XCC without tearing down the
 * device-wide reader or the other XCCs' regions.  Disarm before that XCC's
 * MES is reset; rearm after both MES pipes on the XCC can accept API packets
 * again.
 */
void amdgpu_mes_dbgext_disarm_xcc(struct amdgpu_device *adev, u32 xcc_id);
int amdgpu_mes_dbgext_rearm_xcc(struct amdgpu_device *adev, u32 xcc_id);

/*
 * MES host-interrupt context dword (IH src_data[0]), same overlay as KMD
 * IRQMGR_INTERRUPT_CONTEXTDATA_MES and firmware MES_INT_CONTEXT_DATA:
 *   bits 25:0  payload (doorbell / reserved)
 *   bits 31:26 interrupt type (MES_DBGMSG = 7)
 */
#define AMDGPU_MES_IH_INT_TYPE_SHIFT	26
#define AMDGPU_MES_IH_INT_TYPE_MASK	0x3f
#define AMDGPU_MES_IH_INT_TYPE_DBGMSG	7

static inline uint32_t amdgpu_mes_ih_int_type(uint32_t context_data)
{
	return (context_data >> AMDGPU_MES_IH_INT_TYPE_SHIFT) &
	       AMDGPU_MES_IH_INT_TYPE_MASK;
}

int amdgpu_mes_suspend(struct amdgpu_device *adev, u32 xcc_id);
int amdgpu_mes_resume(struct amdgpu_device *adev, u32 xcc_id);

int amdgpu_mes_map_legacy_queue(struct amdgpu_device *adev,
				struct amdgpu_ring *ring, uint32_t xcc_id);
int amdgpu_mes_unmap_legacy_queue(struct amdgpu_device *adev,
				  struct amdgpu_ring *ring,
				  enum amdgpu_unmap_queues_action action,
				  u64 gpu_addr, u64 seq, uint32_t xcc_id);
int amdgpu_mes_reset_legacy_queue(struct amdgpu_device *adev,
				  struct amdgpu_ring *ring,
				  unsigned int vmid,
				  bool use_mmio,
				  uint32_t xcc_id);
int amdgpu_mes_reset_queue_mmio(struct amdgpu_device *adev,
				int queue_type,
				unsigned int vmid,
				unsigned int me,
				unsigned int pipe,
				unsigned int queue,
				uint32_t xcc_id);
int amdgpu_mes_reset_user_queue(struct amdgpu_device *adev,
				int queue_type,
				unsigned int doorbell_index,
				unsigned int xcc_id);

int amdgpu_mes_get_hung_queue_db_array_size(struct amdgpu_device *adev);
int amdgpu_mes_detect_and_reset_hung_queues(struct amdgpu_device *adev,
					    int queue_type,
					    bool detect_only,
					    unsigned int *hung_db_num,
					    u32 *hung_db_array,
					    uint32_t xcc_id);

uint32_t amdgpu_mes_rreg(struct amdgpu_device *adev, uint32_t reg,
			 uint32_t xcc_id);
int amdgpu_mes_rreg64(struct amdgpu_device *adev, uint32_t reg,
		      uint32_t xcc_id, uint64_t *val);
int amdgpu_mes_wreg(struct amdgpu_device *adev,
		    uint32_t reg, uint32_t val, uint32_t xcc_id);
int amdgpu_mes_reg_write_reg_wait(struct amdgpu_device *adev,
				  uint32_t reg0, uint32_t reg1,
				  uint32_t ref, uint32_t mask, uint32_t xcc_id);
int amdgpu_mes_hdp_flush(struct amdgpu_device *adev);
int amdgpu_mes_set_shader_debugger(struct amdgpu_device *adev,
				uint64_t process_context_addr,
				uint32_t process_context_array_index,
				uint32_t spi_gdbg_per_vmid_cntl,
				const uint32_t *tcp_watch_cntl,
				const uint64_t *watch_addresses,
				uint32_t flags,
				bool trap_en,
				uint32_t xcc_id);
int amdgpu_mes_flush_shader_debugger(struct amdgpu_device *adev,
				uint64_t process_context_addr,
				uint32_t process_context_array_index, uint32_t xcc_id);

uint32_t amdgpu_mes_get_aggregated_doorbell_index(struct amdgpu_device *adev,
						   enum amdgpu_mes_priority_level prio);

int amdgpu_mes_doorbell_process_slice(struct amdgpu_device *adev);

/*
 * MES lock can be taken in MMU notifiers.
 *
 * A bit more detail about why to set no-FS reclaim with MES lock:
 *
 * The purpose of the MMU notifier is to stop GPU access to memory so
 * that the Linux VM subsystem can move pages around safely. This is
 * done by preempting user mode queues for the affected process. When
 * MES is used, MES lock needs to be taken to preempt the queues.
 *
 * The MMU notifier callback entry point in the driver is
 * amdgpu_mn_invalidate_range_start_hsa. The relevant call chain from
 * there is:
 * amdgpu_amdkfd_evict_userptr -> kgd2kfd_quiesce_mm ->
 * kfd_process_evict_queues -> pdd->dev->dqm->ops.evict_process_queues
 *
 * The last part of the chain is a function pointer where we take the
 * MES lock.
 *
 * The problem with taking locks in the MMU notifier is, that MMU
 * notifiers can be called in reclaim-FS context. That's where the
 * kernel frees up pages to make room for new page allocations under
 * memory pressure. While we are running in reclaim-FS context, we must
 * not trigger another memory reclaim operation because that would
 * recursively reenter the reclaim code and cause a deadlock. The
 * memalloc_nofs_save/restore calls guarantee that.
 *
 * In addition we also need to avoid lock dependencies on other locks taken
 * under the MES lock, for example reservation locks. Here is a possible
 * scenario of a deadlock:
 * Thread A: takes and holds reservation lock | triggers reclaim-FS |
 * MMU notifier | blocks trying to take MES lock
 * Thread B: takes and holds MES lock | blocks trying to take reservation lock
 *
 * In this scenario Thread B gets involved in a deadlock even without
 * triggering a reclaim-FS operation itself.
 * To fix this and break the lock dependency chain you'd need to either:
 * 1. protect reservation locks with memalloc_nofs_save/restore, or
 * 2. avoid taking reservation locks under the MES lock.
 *
 * Reservation locks are taken all over the kernel in different subsystems, we
 * have no control over them and their lock dependencies.So the only workable
 * solution is to avoid taking other locks under the MES lock.
 * As a result, make sure no reclaim-FS happens while holding this lock anywhere
 * to prevent deadlocks when an MMU notifier runs in reclaim-FS context.
 */
static inline void amdgpu_mes_lock(struct amdgpu_mes *mes)
{
	mutex_lock(&mes->mutex_hidden);
	mes->saved_flags = memalloc_noreclaim_save();
}

static inline void amdgpu_mes_unlock(struct amdgpu_mes *mes)
{
	memalloc_noreclaim_restore(mes->saved_flags);
	mutex_unlock(&mes->mutex_hidden);
}

bool amdgpu_mes_suspend_resume_all_supported(struct amdgpu_device *adev);
bool amdgpu_mes_queue_reset_by_mes_supported(struct amdgpu_device *adev);
bool amdgpu_mes_remove_all_process_queues_supported(struct amdgpu_device *adev);

int amdgpu_mes_update_enforce_isolation(struct amdgpu_device *adev);

int amdgpu_mes_rs64mem_init(struct amdgpu_mes *mes);
void amdgpu_mes_rs64mem_fini(struct amdgpu_mes *mes);
int amdgpu_mes_rs64mem_setup_bitmaps(struct amdgpu_mes *mes);
int amdgpu_mes_alloc_proc_ctx_index(struct amdgpu_mes *mes,
				    uint32_t *index);
void amdgpu_mes_free_proc_ctx_index(struct amdgpu_mes *mes,
				    uint32_t index);
int amdgpu_mes_alloc_gang_ctx_index(struct amdgpu_mes *mes,
				    uint32_t *index);
void amdgpu_mes_free_gang_ctx_index(struct amdgpu_mes *mes,
				    uint32_t index);

int amdgpu_mes_notify_unmap_queue(struct amdgpu_device *adev);
void amdgpu_mes_userq_queue_mapped(struct amdgpu_device *adev);
void amdgpu_mes_userq_queue_unmapped(struct amdgpu_device *adev);

#endif /* __AMDGPU_MES_H__ */
