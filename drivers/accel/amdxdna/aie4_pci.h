/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026, Advanced Micro Devices, Inc.
 */

#ifndef _AIE4_PCI_H_
#define _AIE4_PCI_H_

#include <linux/device.h>
#include <linux/iopoll.h>
#include <linux/list.h>
#include <linux/pci.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "aie.h"
#include "aie4_msg_priv.h"
#include "amdxdna_mailbox.h"

/* Default context switch hysteresis timeout in microseconds. */
#define AIE4_CTX_HYSTERESIS_US	1000

struct aie4_async_events;

struct cert_comp {
	struct amdxdna_dev_hdl          *ndev;
	u32                             msix_idx;
	int                             irq;
	struct kref                     kref;
	wait_queue_head_t               waitq;
};

/*
 * aie4 kernel-submission job states (stored in amdxdna_sched_job priv.aie4.state).
 * Anonymous enum - the aie4_job_state identifier is already a field-access macro.
 */
enum {
	AIE4_JOB_STATE_INIT,
	AIE4_JOB_STATE_PENDING,
	AIE4_JOB_STATE_SUBMITTING,
	AIE4_JOB_STATE_SUBMITTED,
	AIE4_JOB_STATE_DONE,
};

struct amdxdna_hwctx_priv {
	struct amdxdna_hwctx		*hwctx;
	struct amdxdna_gem_obj          *umq_bo;
	u64                             *umq_read_index;
	u64                             *umq_write_index;

	struct cert_comp                *cert_comp;
	u32                             hw_ctx_id;
	/* Number of this firmware context; see amdxdna_dev_hdl.ctx_gen. */
	u64                             gen;
	/* The firmware context was destroyed; the worker completes running jobs. */
	bool                            has_reset;
	/* A reset is in progress and creates the firmware context again. */
	bool                            resetting;
	/* The oldest drained job faulted; mark it timed out with reset_report. */
	bool                            reset_fault;
	/* Firmware report of the fault; zeroed without a firmware report. */
	struct aie4_async_ctx_error     reset_report;
	/* Attached debug buffers, held until removal or fini. */
	struct amdxdna_gem_obj          *fw_buf_bo[AMDXDNA_FW_BUF_NUM];
	/* Their configuration, sent again when the context is created. */
	struct aie4_msg_context_config_cert_logging fw_buf_cl[AMDXDNA_FW_BUF_NUM];

	/* Direct and indirect packet storage aliasing umq_bo. */
	u64                             write_index;
	struct host_queue_packet        *umq_pkts;
	struct host_indirect_packet_data *umq_indirect_pkts;
	u64                             umq_indirect_pkts_dev_addr;
	/* Transport doorbell target set by aie4_doorbell_setup(). */
	void                    __iomem *doorbell_addr;

	struct mutex                    io_lock; /* serialize submit, protect job lists */
	struct list_head                pending_job_list;
	/* Head of pending_job_list, read locklessly by wait conditions. */
	struct amdxdna_sched_job        *pending_head;
	struct list_head                running_job_list;
	wait_queue_head_t               job_list_wq;
	struct work_struct              job_work;
	struct workqueue_struct         *job_work_q;
};

/* A linked cert_comp means the context has a firmware context. */
#define AIE4_HWCTX_CONNECTED(hwctx)	(!!READ_ONCE((hwctx)->priv->cert_comp))
/* Set while a reset runs, and kept if the reset left the context dead. */
#define AIE4_HWCTX_HAS_RESET(hwctx)	READ_ONCE((hwctx)->priv->has_reset)
/* Update the time stamp of the last device activity. */
#define AIE4_UPDATE_LAST_ACTIVE_TS(ndev)	WRITE_ONCE((ndev)->last_signal_ts, jiffies)

struct amdxdna_dev_priv {
	const char              *npufw_path;
	const char              *certfw_path;
	u32			mbox_bar;
	u32			mbox_rbuf_bar;
	u64			mbox_info_off;
	u32			doorbell_off;

	struct aie_bar_off_pair	psp_regs_off[PSP_MAX_REGS];
	struct aie_bar_off_pair	smu_regs_off[SMU_MAX_REGS];

	const struct dpm_clk_freq	*dpm_clk_tbl;
	const struct aie_hw_ops		*hw_ops;
};

/*
 * struct aie4_msg_buf - DMA buffer shared with firmware
 * @vaddr: CPU address, NULL when not allocated
 * @dma_addr: device address
 * @size: allocated size, rounded up by aie4_alloc_msg_buffer()
 */
struct aie4_msg_buf {
	void		*vaddr;
	dma_addr_t	dma_addr;
	u32		size;
};

struct amdxdna_dev_hdl {
	struct aie_device		aie;
	const struct amdxdna_dev_priv	*priv;
	void			__iomem *mbox_base;
	void			__iomem *rbuf_base;
	void			__iomem *doorbell_base;

	struct mailbox			*mbox;
	u32				partition_id;
	u32				total_col;
	u32				max_aieclk_level;
	u32				max_npuhclk_level;
	u32				num_vfs;

	struct dpm_clk_freq		dpm_clk_tbl[AIE4_MAX_DPM_LEVEL_COUNT];

	struct xarray                   cert_comp_xa; /* device level indexed by msix id */
	struct mutex                    cert_comp_lock; /* protects cert_comp operations*/

	struct aie4_msg_buf		work_buf;
	struct aie4_msg_buf		fw_log_buf;
	struct aie4_async_events	*async_events;

	u8				pw_mode;

	/* Context switch hysteresis timeout in microseconds. */
	u32				ctx_switch_hysteresis_us;

	/* jiffies of the last device activity: job completion, start or reset */
	unsigned long			last_signal_ts;
	/* Bumped on each firmware context creation, under dev_lock. */
	u64				ctx_gen;
	/* Last context error reported by firmware, under dev_lock. */
	struct amdxdna_async_error	last_async_err;

	struct amdxdna_drm_query_firmware_version cert_version;
};

enum aie4_fw_feature {
	AIE4_HSA_COMMAND = 5,
	AIE4_FEATURE_MAX
};

/* aie4_error.c */
int aie4_async_events_alloc(struct amdxdna_dev_hdl *ndev, u32 num_events);
void aie4_async_events_free(struct amdxdna_dev_hdl *ndev);
int aie4_async_events_register(struct amdxdna_dev_hdl *ndev, u32 num_events);
void aie4_async_events_stop(struct amdxdna_dev_hdl *ndev);
void aie4_ctx_hung_queue(struct amdxdna_hwctx *hwctx, u64 seq);
int aie4_async_note_cb(void *handle, u32 opcode, void __iomem *data, size_t size);

/* aie4_message.c */
int aie4_query_aie_metadata(struct amdxdna_dev_hdl *ndev,
			    struct amdxdna_drm_query_aie_metadata *metadata);
int aie4_query_aie_version(struct amdxdna_dev_hdl *ndev,
			   struct amdxdna_drm_query_aie_version *version);
int aie4_suspend_fw(struct amdxdna_dev_hdl *ndev);
int aie4_attach_work_buffer(struct amdxdna_dev_hdl *ndev);
int aie4_start_fw_log(struct amdxdna_dev_hdl *ndev, u32 level);
int aie4_query_npu_firmware_version(struct amdxdna_dev_hdl *ndev,
				    struct amdxdna_drm_query_firmware_version *fw_version);
int aie4_query_cert_firmware_version(struct amdxdna_dev_hdl *ndev,
				     struct amdxdna_drm_query_firmware_version *cert_version);
int aie4_init_dpm_freq_table(struct amdxdna_dev_hdl *ndev);
int aie4_query_dpm_level(struct amdxdna_dev_hdl *ndev,
			 u32 *aieclk_dpm_level, u32 *npuhclk_dpm_level);
int aie4_msg_set_power_mode(struct amdxdna_dev_hdl *ndev, u8 power_mode);
int aie4_set_runtime_cfg(struct amdxdna_dev_hdl *ndev, u32 type,
			 const void *data, size_t size);
int aie4_set_ctx_hysteresis(struct amdxdna_dev_hdl *ndev, u32 timeout_us);
int aie4_configure_hw_context_cert_log(struct amdxdna_dev_hdl *ndev,
				       u32 hw_context_id, u32 property,
				       const struct aie4_msg_context_config_cert_logging *cl);
int aie4_register_async_event_msg(struct amdxdna_dev_hdl *ndev, dma_addr_t addr,
				  u32 size, void *handle,
				  int (*cb)(void *, void __iomem *, size_t));
u32 aie4_msg_pasid(struct amdxdna_client *client);
int aie4_alloc_msg_buffer(struct amdxdna_dev *xdna, struct aie4_msg_buf *buf, u32 size);
void aie4_free_msg_buffer(struct amdxdna_dev *xdna, struct aie4_msg_buf *buf);

/* aie4_ctx.c */
enum aie4_hwctx_flags {
	AIE4_HWCTX_NORMAL = 0,
	AIE4_HWCTX_GRACEFUL,
	AIE4_HWCTX_DISCONNECT, /* sets has_reset, do not destroy context */
	AIE4_HWCTX_ERROR, /* sets has_reset, destroy context */
};

int aie4_hwctx_init(struct amdxdna_hwctx *hwctx);
void aie4_hwctx_stop(struct amdxdna_hwctx *hwctx);
void aie4_hwctx_fini(struct amdxdna_hwctx *hwctx);
int aie4_cmd_wait(struct amdxdna_hwctx *hwctx, u64 seq, u32 timeout);
int aie4_cmd_submit(struct amdxdna_hwctx *hwctx, struct amdxdna_sched_job *job, u64 *seq);
int aie4_hwctx_create(struct amdxdna_hwctx *hwctx);
void aie4_hwctx_destroy(struct amdxdna_hwctx *hwctx, enum aie4_hwctx_flags);
int aie4_hwctx_wait_for_running(struct amdxdna_hwctx *hwctx);
void aie4_hwctx_resume_jobs(struct amdxdna_hwctx *hwctx);
int aie4_hwctx_config(struct amdxdna_hwctx *hwctx, u32 type, u64 value,
		      void *buf, u32 size);
int aie4_hwctx_sync_debug_bo(struct amdxdna_hwctx *hwctx, u32 debug_bo_hdl);
void aie4_hwctx_reset(struct amdxdna_hwctx *hwctx,
		      const struct aie4_async_ctx_error *ctx_err);
bool aie4_hwctx_job_hung(struct amdxdna_hwctx *hwctx, u64 seq);

/* aie4_pci.c */
void aie4_hwctx_suspend_all(struct amdxdna_dev_hdl *ndev, int clean_jobs);
int aie4_hwctx_resume_all(struct amdxdna_dev_hdl *ndev);
int aie4_restore_power_mode(struct amdxdna_dev_hdl *ndev);

/*
 * Transport hooks implemented by PCI backend. Doorbell hooks are wired during
 * kernel queue creation and command submission in later patches in the series.
 */
struct aie4_msg_create_hw_context_resp;
int aie4_doorbell_setup(struct amdxdna_hwctx *hwctx,
			const struct aie4_msg_create_hw_context_resp *resp);
void aie4_doorbell_ring(struct amdxdna_hwctx *hwctx);
int aie4_request_notification(struct cert_comp *comp);
void aie4_free_notification(struct cert_comp *comp);

/* aie4_sriov.c */
#if IS_ENABLED(CONFIG_PCI_IOV)
int aie4_create_vfs(struct amdxdna_dev_hdl *ndev, int num_vfs);
int aie4_sriov_configure(struct amdxdna_dev *xdna, int num_vfs);
int aie4_sriov_stop(struct amdxdna_dev_hdl *ndev);
#else
static inline int aie4_create_vfs(struct amdxdna_dev_hdl *ndev, int num_vfs)
{
	return 0;
}

#define aie4_sriov_configure NULL

static inline int aie4_sriov_stop(struct amdxdna_dev_hdl *ndev)
{
	return 0;
}
#endif

extern const struct amdxdna_dev_ops aie4_pf_ops;
extern const struct amdxdna_dev_ops aie4_vf_ops;
extern const struct amdxdna_dev_ops aie4_classic_ops;

#endif /* _AIE4_PCI_H_ */
