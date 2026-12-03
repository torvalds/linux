// SPDX-License-Identifier: GPL-2.0
/*
 * AMD Platform Management Framework Driver - TEE Interface
 *
 * Copyright (c) 2023, Advanced Micro Devices, Inc.
 * All Rights Reserved.
 *
 * Author: Shyam Sundar S K <Shyam-sundar.S-k@amd.com>
 */

#include <linux/array_size.h>
#include <linux/debugfs.h>
#include <linux/dev_printk.h>
#include <linux/overflow.h>
#include <linux/tee_drv.h>
#include <linux/unaligned.h>
#include <linux/uuid.h>
#include "pmf.h"

#define MAX_TEE_PARAM	4

/* Policy binary actions sampling frequency (in ms) */
static int pb_actions_ms = MSEC_PER_SEC;
/* Sideload policy binaries to debug policy failures */
static bool pb_side_load;

#ifdef CONFIG_AMD_PMF_DEBUG
module_param(pb_actions_ms, int, 0644);
MODULE_PARM_DESC(pb_actions_ms, "Policy binary actions sampling frequency (default = 1000ms)");
module_param(pb_side_load, bool, 0444);
MODULE_PARM_DESC(pb_side_load, "Sideload policy binaries debug policy failures");
#endif

static const char *amd_pmf_uevent_as_str(unsigned int state)
{
	switch (state) {
	case SYSTEM_STATE_S0i3:
		return "S0i3";
	case SYSTEM_STATE_S4:
		return "S4";
	case SYSTEM_STATE_SCREEN_LOCK:
		return "SCREEN_LOCK";
	default:
		return "Unknown Smart PC event";
	}
}

static void amd_pmf_prepare_args(struct amd_pmf_dev *dev, int cmd,
				 struct tee_ioctl_invoke_arg *arg,
				 struct tee_param *param)
{
	memset(arg, 0, sizeof(*arg));
	memset(param, 0, MAX_TEE_PARAM * sizeof(*param));

	arg->func = cmd;
	arg->session = dev->session_id;
	arg->num_params = MAX_TEE_PARAM;

	/* Fill invoke cmd params */
	param[0].u.memref.size = dev->ta_ops->shm_size;
	param[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
	param[0].u.memref.shm = dev->fw_shm_pool;
	param[0].u.memref.shm_offs = 0;
}

static void amd_pmf_update_uevents(struct amd_pmf_dev *dev, u16 event)
{
	input_report_key(dev->pmf_idev, event, 1); /* key press */
	input_sync(dev->pmf_idev);
	input_report_key(dev->pmf_idev, event, 0); /* key release */
	input_sync(dev->pmf_idev);
}

static int amd_pmf_get_bios_output_idx(u32 action_idx)
{
	switch (action_idx) {
	case PMF_POLICY_BIOS_OUTPUT_1:
		return 0;
	case PMF_POLICY_BIOS_OUTPUT_2:
		return 1;
	case PMF_POLICY_BIOS_OUTPUT_3:
		return 2;
	case PMF_POLICY_BIOS_OUTPUT_4:
		return 3;
	case PMF_POLICY_BIOS_OUTPUT_5:
		return 4;
	case PMF_POLICY_BIOS_OUTPUT_6:
		return 5;
	case PMF_POLICY_BIOS_OUTPUT_7:
		return 6;
	case PMF_POLICY_BIOS_OUTPUT_8:
		return 7;
	case PMF_POLICY_BIOS_OUTPUT_9:
		return 8;
	case PMF_POLICY_BIOS_OUTPUT_10:
		return 9;
	default:
		return -EINVAL;
	}
}

static void amd_pmf_update_bios_output(struct amd_pmf_dev *pdev, struct ta_pmf_action *action)
{
	int bios_idx;
	int ret;

	bios_idx = amd_pmf_get_bios_output_idx(action->action_index);
	if (bios_idx < 0 || bios_idx >= ARRAY_SIZE(pdev->bios_output)) {
		dev_warn(pdev->dev, "BIOS output index %d out of bounds\n", bios_idx);
		return;
	}

	ret = amd_pmf_smartpc_apply_bios_output(pdev, action->value, BIT(bios_idx), bios_idx);
	if (!ret)
		pdev->bios_output[bios_idx] = action->value;
}

static void amd_pmf_apply_policies_v2(struct amd_pmf_dev *dev, struct ta_pmf_enact_result_v2 *out)
{
	struct ta_pmf_action *action;
	u32 val;
	int idx;

	if (out->actions_count > TA_PMF_ACTION_MAX_V2) {
		dev_err(dev->dev, "TA actions count %u exceeds max %u\n",
			out->actions_count, TA_PMF_ACTION_MAX_V2);
		return;
	}

	for (idx = 0; idx < out->actions_count; idx++) {
		action = &out->actions_list[idx];
		val = action->value;
		switch (action->action_index) {
		case PMF_POLICY_SPPT:
			if (dev->prev_data->sppt != val) {
				amd_pmf_send_cmd(dev, SET_1AH_M80H_PMF_SPPT_SPM,
						 SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update SPPT: %u\n", val);
				dev->prev_data->sppt = val;
			}
			break;

		case PMF_POLICY_FPPT:
			if (dev->prev_data->fppt != val) {
				amd_pmf_send_cmd(dev, SET_1AH_M80H_PMF_FPPT_SPM,
						 SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update FPPT: %u\n", val);
				dev->prev_data->fppt = val;
			}
			break;

		case PMF_POLICY_SPPT_APU_ONLY:
			if (dev->prev_data->sppt_apuonly != val) {
				amd_pmf_send_cmd(dev, SET_1AH_M80H_PMF_SPPT_APU_ONLY,
						 SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update SPPT_APU_ONLY: %u\n", val);
				dev->prev_data->sppt_apuonly = val;
			}
			break;

		case PMF_POLICY_STT_MIN:
			if (dev->prev_data->stt_minlimit != val) {
				amd_pmf_send_cmd(dev, SET_1AH_M80H_STT_MIN_LIMIT,
						 SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update STT_MIN: %u\n", val);
				dev->prev_data->stt_minlimit = val;
			}
			break;

		case PMF_POLICY_STT_SKINTEMP_APU:
			if (dev->prev_data->stt_skintemp_apu != val) {
				amd_pmf_send_cmd(dev, SET_1AH_M80H_STT_LIMIT_APU, SET_CMD,
						 fixp_q88_fromint(val), NULL);
				dev_dbg(dev->dev, "update STT_LIMIT_APU: %u\n", val);
				dev->prev_data->stt_skintemp_apu = val;
			}
			break;

		case PMF_POLICY_STT_SKINTEMP_HS2:
			if (dev->prev_data->stt_skintemp_hs2 != val) {
				amd_pmf_send_cmd(dev, SET_1AH_M80H_STT_LIMIT_HS2, SET_CMD,
						 fixp_q88_fromint(val), NULL);
				dev_dbg(dev->dev, "update STT_LIMIT_HS2: %u\n", val);
				dev->prev_data->stt_skintemp_hs2 = val;
			}
			break;

		case PMF_POLICY_SYSTEM_STATE:
			switch (val) {
			case SYSTEM_STATE_S0i3:
				amd_pmf_update_uevents(dev, KEY_SLEEP);
				break;
			case SYSTEM_STATE_S4:
				amd_pmf_update_uevents(dev, KEY_SUSPEND);
				break;
			case SYSTEM_STATE_SCREEN_LOCK:
				amd_pmf_update_uevents(dev, KEY_SCREENLOCK);
				break;
			default:
				dev_err(dev->dev, "Invalid PMF policy system state: %u\n", val);
			}

			dev_dbg(dev->dev, "update SYSTEM_STATE: %s\n", amd_pmf_uevent_as_str(val));
			break;

		case PMF_POLICY_BIOS_OUTPUT_1:
		case PMF_POLICY_BIOS_OUTPUT_2:
		case PMF_POLICY_BIOS_OUTPUT_3:
		case PMF_POLICY_BIOS_OUTPUT_4:
		case PMF_POLICY_BIOS_OUTPUT_5:
		case PMF_POLICY_BIOS_OUTPUT_6:
		case PMF_POLICY_BIOS_OUTPUT_7:
		case PMF_POLICY_BIOS_OUTPUT_8:
		case PMF_POLICY_BIOS_OUTPUT_9:
		case PMF_POLICY_BIOS_OUTPUT_10:
			amd_pmf_update_bios_output(dev, action);
			break;
		}
	}
}

static void amd_pmf_apply_policies(struct amd_pmf_dev *dev, struct ta_pmf_enact_result *out)
{
	struct ta_pmf_action *action;
	u32 val;
	int idx;

	for (idx = 0; idx < out->actions_count; idx++) {
		action = &out->actions_list[idx];
		val = action->value;
		switch (action->action_index) {
		case PMF_POLICY_SPL:
			if (dev->prev_data->spl != val) {
				amd_pmf_send_cmd(dev, SET_SPL, SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update SPL: %u\n", val);
				dev->prev_data->spl = val;
			}
			break;

		case PMF_POLICY_SPPT:
			if (dev->prev_data->sppt != val) {
				amd_pmf_send_cmd(dev, SET_SPPT, SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update SPPT: %u\n", val);
				dev->prev_data->sppt = val;
			}
			break;

		case PMF_POLICY_FPPT:
			if (dev->prev_data->fppt != val) {
				amd_pmf_send_cmd(dev, SET_FPPT, SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update FPPT: %u\n", val);
				dev->prev_data->fppt = val;
			}
			break;

		case PMF_POLICY_SPPT_APU_ONLY:
			if (dev->prev_data->sppt_apuonly != val) {
				amd_pmf_send_cmd(dev, SET_SPPT_APU_ONLY, SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update SPPT_APU_ONLY: %u\n", val);
				dev->prev_data->sppt_apuonly = val;
			}
			break;

		case PMF_POLICY_STT_MIN:
			if (dev->prev_data->stt_minlimit != val) {
				amd_pmf_send_cmd(dev, SET_STT_MIN_LIMIT, SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update STT_MIN: %u\n", val);
				dev->prev_data->stt_minlimit = val;
			}
			break;

		case PMF_POLICY_STT_SKINTEMP_APU:
			if (dev->prev_data->stt_skintemp_apu != val) {
				amd_pmf_send_cmd(dev, SET_STT_LIMIT_APU, SET_CMD,
						 fixp_q88_fromint(val), NULL);
				dev_dbg(dev->dev, "update STT_SKINTEMP_APU: %u\n", val);
				dev->prev_data->stt_skintemp_apu = val;
			}
			break;

		case PMF_POLICY_STT_SKINTEMP_HS2:
			if (dev->prev_data->stt_skintemp_hs2 != val) {
				amd_pmf_send_cmd(dev, SET_STT_LIMIT_HS2, SET_CMD,
						 fixp_q88_fromint(val), NULL);
				dev_dbg(dev->dev, "update STT_SKINTEMP_HS2: %u\n", val);
				dev->prev_data->stt_skintemp_hs2 = val;
			}
			break;

		case PMF_POLICY_P3T:
			if (dev->prev_data->p3t_limit != val) {
				amd_pmf_send_cmd(dev, SET_P3T, SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update P3T: %u\n", val);
				dev->prev_data->p3t_limit = val;
			}
			break;

		case PMF_POLICY_PMF_PPT:
			if (dev->prev_data->pmf_ppt != val) {
				amd_pmf_send_cmd(dev, SET_PMF_PPT, SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update PMF PPT: %u\n", val);
				dev->prev_data->pmf_ppt = val;
			}
			break;

		case PMF_POLICY_PMF_PPT_APU_ONLY:
			if (dev->prev_data->pmf_ppt_apu_only != val) {
				amd_pmf_send_cmd(dev, SET_PMF_PPT_APU_ONLY, SET_CMD, val, NULL);
				dev_dbg(dev->dev, "update PMF PPT APU ONLY: %u\n", val);
				dev->prev_data->pmf_ppt_apu_only = val;
			}
			break;

		case PMF_POLICY_SYSTEM_STATE:
			switch (val) {
			case SYSTEM_STATE_S0i3:
				amd_pmf_update_uevents(dev, KEY_SLEEP);
				break;
			case SYSTEM_STATE_S4:
				amd_pmf_update_uevents(dev, KEY_SUSPEND);
				break;
			case SYSTEM_STATE_SCREEN_LOCK:
				amd_pmf_update_uevents(dev, KEY_SCREENLOCK);
				break;
			default:
				dev_err(dev->dev, "Invalid PMF policy system state: %d\n", val);
			}

			dev_dbg(dev->dev, "update SYSTEM_STATE: %s\n",
				amd_pmf_uevent_as_str(val));
			break;

		case PMF_POLICY_BIOS_OUTPUT_1:
		case PMF_POLICY_BIOS_OUTPUT_2:
		case PMF_POLICY_BIOS_OUTPUT_3:
		case PMF_POLICY_BIOS_OUTPUT_4:
		case PMF_POLICY_BIOS_OUTPUT_5:
		case PMF_POLICY_BIOS_OUTPUT_6:
		case PMF_POLICY_BIOS_OUTPUT_7:
		case PMF_POLICY_BIOS_OUTPUT_8:
		case PMF_POLICY_BIOS_OUTPUT_9:
		case PMF_POLICY_BIOS_OUTPUT_10:
			amd_pmf_update_bios_output(dev, action);
			break;
		}
	}
}

int amd_pmf_invoke_cmd_enact_v2(struct amd_pmf_dev *dev)
{
	struct ta_pmf_shared_memory_v2 *ta_sm = NULL;
	struct ta_pmf_enact_result_v2 *out = NULL;
	struct ta_pmf_enact_table_v2 *in = NULL;
	struct tee_param param[MAX_TEE_PARAM];
	struct tee_ioctl_invoke_arg arg;
	int ret = 0;

	if (!dev->tee_ctx)
		return -ENODEV;

	ta_sm = dev->shbuf;
	in = &ta_sm->pmf_input.enact_table;
	out = &ta_sm->pmf_output.policy_apply_table;

	memset(ta_sm, 0, sizeof(*ta_sm));
	ta_sm->command_id = TA_PMF_COMMAND_POLICY_BUILDER_ENACT_POLICIES;
	ta_sm->if_version = PMF_TA_IF_VERSION_MAJOR;

	amd_pmf_populate_ta_inputs_v2(dev, in);
	amd_pmf_prepare_args(dev, TA_PMF_COMMAND_POLICY_BUILDER_ENACT_POLICIES, &arg, param);

	ret = tee_client_invoke_func(dev->tee_ctx, &arg, param);
	if (ret < 0 || arg.ret != 0) {
		dev_err(dev->dev, "TEE enact cmd failed. err: %x, ret:%d\n", arg.ret, ret);
		return ret ?: -EIO;
	}

	if (ta_sm->pmf_result == TA_PMF_TYPE_SUCCESS && out->actions_count) {
		amd_pmf_dump_ta_inputs_v2(dev, in);
		dev_dbg(dev->dev, "TA v2 action count:%u result:%x\n", out->actions_count,
			ta_sm->pmf_result);
		amd_pmf_apply_policies_v2(dev, out);
	}

	return 0;
}

int amd_pmf_invoke_cmd_enact(struct amd_pmf_dev *dev)
{
	struct ta_pmf_shared_memory *ta_sm = NULL;
	struct ta_pmf_enact_result *out = NULL;
	struct ta_pmf_enact_table *in = NULL;
	struct tee_param param[MAX_TEE_PARAM];
	struct tee_ioctl_invoke_arg arg;
	int ret = 0;

	if (!dev->tee_ctx)
		return -ENODEV;

	memset(dev->shbuf, 0, dev->policy_sz);
	ta_sm = dev->shbuf;
	out = &ta_sm->pmf_output.policy_apply_table;
	in = &ta_sm->pmf_input.enact_table;

	memset(ta_sm, 0, sizeof(*ta_sm));
	ta_sm->command_id = TA_PMF_COMMAND_POLICY_BUILDER_ENACT_POLICIES;
	ta_sm->if_version = PMF_TA_IF_VERSION_MAJOR;

	amd_pmf_populate_ta_inputs(dev, in);
	amd_pmf_prepare_args(dev, TA_PMF_COMMAND_POLICY_BUILDER_ENACT_POLICIES, &arg, param);

	ret = tee_client_invoke_func(dev->tee_ctx, &arg, param);
	if (ret < 0 || arg.ret != 0) {
		dev_err(dev->dev, "TEE enact cmd failed. err: %x, ret:%d\n", arg.ret, ret);
		return ret;
	}

	if (ta_sm->pmf_result == TA_PMF_TYPE_SUCCESS && out->actions_count) {
		amd_pmf_dump_ta_inputs(dev, in);
		dev_dbg(dev->dev, "action count:%u result:%x\n", out->actions_count,
			ta_sm->pmf_result);
		amd_pmf_apply_policies(dev, out);
	}

	return 0;
}

static int amd_pmf_invoke_cmd_init_v2(struct amd_pmf_dev *dev)
{
	struct ta_pmf_shared_memory_v2 *ta_sm = NULL;
	struct tee_param param[MAX_TEE_PARAM];
	struct ta_pmf_init_table *in = NULL;
	struct tee_ioctl_invoke_arg arg;
	int ret = 0;

	if (!dev->tee_ctx) {
		dev_err(dev->dev, "Failed to get TEE context\n");
		return -ENODEV;
	}

	dev_dbg(dev->dev, "Policy Binary size: %llu bytes\n", (unsigned long long)dev->policy_sz);
	ta_sm = dev->shbuf;
	memset(ta_sm, 0, sizeof(*ta_sm));

	ta_sm->command_id = TA_PMF_COMMAND_POLICY_BUILDER_INITIALIZE;
	ta_sm->if_version = PMF_TA_IF_VERSION_MAJOR;
	in = &ta_sm->pmf_input.init_table;

	in->metadata_macrocheck = false;
	in->sku_check = false;
	in->validate = true;
	in->frequency = pb_actions_ms;
	in->policies_table.table_size = dev->policy_sz;

	memcpy(in->policies_table.table, dev->policy_buf, dev->policy_sz);
	amd_pmf_prepare_args(dev, TA_PMF_COMMAND_POLICY_BUILDER_INITIALIZE, &arg, param);

	ret = tee_client_invoke_func(dev->tee_ctx, &arg, param);
	if (ret < 0 || arg.ret != 0) {
		dev_err(dev->dev, "Failed to invoke TEE init cmd. err: %x, ret:%d\n", arg.ret, ret);
		return ret ?: -EIO;
	}

	return ta_sm->pmf_result;
}

static int amd_pmf_invoke_cmd_init(struct amd_pmf_dev *dev)
{
	struct ta_pmf_shared_memory *ta_sm = NULL;
	struct tee_param param[MAX_TEE_PARAM];
	struct ta_pmf_init_table *in = NULL;
	struct tee_ioctl_invoke_arg arg;
	int ret = 0;

	if (!dev->tee_ctx) {
		dev_err(dev->dev, "Failed to get TEE context\n");
		return -ENODEV;
	}

	dev_dbg(dev->dev, "Policy Binary size: %llu bytes\n", (unsigned long long)dev->policy_sz);
	memset(dev->shbuf, 0, dev->policy_sz);
	ta_sm = dev->shbuf;
	in = &ta_sm->pmf_input.init_table;

	ta_sm->command_id = TA_PMF_COMMAND_POLICY_BUILDER_INITIALIZE;
	ta_sm->if_version = PMF_TA_IF_VERSION_MAJOR;

	in->metadata_macrocheck = false;
	in->sku_check = false;
	in->validate = true;
	in->frequency = pb_actions_ms;
	in->policies_table.table_size = dev->policy_sz;

	memcpy(in->policies_table.table, dev->policy_buf, dev->policy_sz);
	amd_pmf_prepare_args(dev, TA_PMF_COMMAND_POLICY_BUILDER_INITIALIZE, &arg, param);

	ret = tee_client_invoke_func(dev->tee_ctx, &arg, param);
	if (ret < 0 || arg.ret != 0) {
		dev_err(dev->dev, "Failed to invoke TEE init cmd. err: %x, ret:%d\n", arg.ret, ret);
		return ret;
	}

	return ta_sm->pmf_result;
}

static void amd_pmf_invoke_cmd(struct work_struct *work)
{
	struct amd_pmf_dev *dev = container_of(work, struct amd_pmf_dev, pb_work.work);

	dev->ta_ops->invoke_enact(dev);
	schedule_delayed_work(&dev->pb_work, msecs_to_jiffies(pb_actions_ms));
}

static int amd_pmf_get_pb_sig_size(struct amd_pmf_dev *dev, u32 *sig_size)
{
	u32 sig_alg;

	if (dev->policy_sz < POLICY_PSP_SIG_ALG_OFFSET + sizeof(sig_alg))
		return -EINVAL;

	sig_alg = get_unaligned_le32(dev->policy_buf + POLICY_PSP_SIG_ALG_OFFSET);

	switch (sig_alg) {
	case POLICY_PSP_SIG_ALG_RSA2K:
		*sig_size = POLICY_PSP_SIG_SIZE_RSA2K;
		return 0;
	case POLICY_PSP_SIG_ALG_RSA4K:
		*sig_size = POLICY_PSP_SIG_SIZE_RSA4K;
		return 0;
	case POLICY_PSP_SIG_ALG_ALT:
		*sig_size = POLICY_PSP_SIG_SIZE_ALT;
		return 0;
	default:
		dev_dbg(dev->dev, "Unknown PSP signature algorithm: %u\n", sig_alg);
		return -EINVAL;
	}
}

int amd_pmf_start_policy_engine(struct amd_pmf_dev *dev)
{
	struct cookie_header *header;
	u32 sig_size, total_sz;
	int res;

	if (dev->policy_sz < POLICY_COOKIE_OFFSET + sizeof(*header))
		return -EINVAL;

	header = (struct cookie_header *)(dev->policy_buf + POLICY_COOKIE_OFFSET);

	if (header->sign != POLICY_SIGN_COOKIE || !header->length) {
		dev_dbg(dev->dev, "cookie doesn't match\n");
		return -EINVAL;
	}

	res = amd_pmf_get_pb_sig_size(dev, &sig_size);
	if (res)
		return res;

	if (check_add_overflow(header->length, POLICY_PSP_HEADER_SIZE + sig_size, &total_sz) ||
	    dev->policy_sz < total_sz)
		return -EINVAL;

	/* Update the actual length */
	dev->policy_sz = total_sz;
	res = dev->ta_ops->invoke_init(dev);
	if (res == TA_PMF_TYPE_SUCCESS) {
		/* Now its safe to announce that smart pc is enabled */
		dev->smart_pc_enabled = true;
		/*
		 * Start collecting the data from TA FW after a small delay
		 * or else, we might end up getting stale values.
		 */
		schedule_delayed_work(&dev->pb_work, msecs_to_jiffies(pb_actions_ms * 3));
	} else {
		dev_dbg(dev->dev, "ta invoke cmd init failed err: %x\n", res);
		dev->smart_pc_enabled = false;
		return res;
	}

	return 0;
}

static inline bool amd_pmf_pb_valid(struct amd_pmf_dev *dev)
{
	return memchr_inv(dev->policy_buf, 0xff, dev->policy_sz);
}

#ifdef CONFIG_AMD_PMF_DEBUG
static void amd_pmf_hex_dump_pb(struct amd_pmf_dev *dev)
{
	print_hex_dump_debug("(pb):  ", DUMP_PREFIX_OFFSET, 16, 1, dev->policy_buf,
			     dev->policy_sz, false);
}

static ssize_t amd_pmf_get_pb_data(struct file *filp, const char __user *buf,
				   size_t length, loff_t *pos)
{
	struct amd_pmf_dev *dev = filp->private_data;
	unsigned char *new_policy_buf;
	int ret;

	/* Policy binary size cannot exceed POLICY_BUF_MAX_SZ */
	if (length > POLICY_BUF_MAX_SZ || length == 0)
		return -EINVAL;

	/* re-alloc to the new buffer length of the policy binary */
	new_policy_buf = devm_kzalloc(dev->dev, length, GFP_KERNEL);
	if (!new_policy_buf)
		return -ENOMEM;

	if (copy_from_user(new_policy_buf, buf, length)) {
		devm_kfree(dev->dev, new_policy_buf);
		return -EFAULT;
	}

	devm_kfree(dev->dev, dev->policy_buf);
	dev->policy_buf = new_policy_buf;
	dev->policy_sz = length;

	if (!amd_pmf_pb_valid(dev))
		return -EINVAL;

	amd_pmf_hex_dump_pb(dev);
	ret = amd_pmf_start_policy_engine(dev);
	if (ret < 0)
		return ret;

	return length;
}

static const struct file_operations pb_fops = {
	.write = amd_pmf_get_pb_data,
	.open = simple_open,
};

static void amd_pmf_open_pb(struct amd_pmf_dev *dev, struct dentry *debugfs_root)
{
	dev->esbin = debugfs_create_dir("pb", debugfs_root);
	debugfs_create_file("update_policy", 0644, dev->esbin, dev, &pb_fops);
}

static void amd_pmf_remove_pb(struct amd_pmf_dev *dev)
{
	debugfs_remove_recursive(dev->esbin);
}
#else
static void amd_pmf_open_pb(struct amd_pmf_dev *dev, struct dentry *debugfs_root) {}
static void amd_pmf_remove_pb(struct amd_pmf_dev *dev) {}
static void amd_pmf_hex_dump_pb(struct amd_pmf_dev *dev) {}
#endif

static int amd_pmf_amdtee_ta_match(struct tee_ioctl_version_data *ver, const void *data)
{
	return ver->impl_id == TEE_IMPL_ID_AMDTEE;
}

static int amd_pmf_ta_open_session(struct tee_context *ctx, u32 *id, const uuid_t *uuid)
{
	struct tee_ioctl_open_session_arg sess_arg = {};
	int rc;

	export_uuid(sess_arg.uuid, uuid);
	sess_arg.clnt_login = TEE_IOCTL_LOGIN_PUBLIC;
	sess_arg.num_params = 0;

	rc = tee_client_open_session(ctx, &sess_arg, NULL);
	if (rc < 0 || sess_arg.ret != 0) {
		pr_err("Failed to open TEE session err:%#x, rc:%d\n", sess_arg.ret, rc);
		return rc ?: -EINVAL;
	}

	*id = sess_arg.session;

	return 0;
}

static int amd_pmf_register_input_device(struct amd_pmf_dev *dev)
{
	int err;

	dev->pmf_idev = devm_input_allocate_device(dev->dev);
	if (!dev->pmf_idev)
		return -ENOMEM;

	dev->pmf_idev->name = "PMF-TA output events";
	dev->pmf_idev->phys = "amd-pmf/input0";

	input_set_capability(dev->pmf_idev, EV_KEY, KEY_SLEEP);
	input_set_capability(dev->pmf_idev, EV_KEY, KEY_SCREENLOCK);
	input_set_capability(dev->pmf_idev, EV_KEY, KEY_SUSPEND);

	err = input_register_device(dev->pmf_idev);
	if (err) {
		dev_err(dev->dev, "Failed to register input device: %d\n", err);
		return err;
	}

	return 0;
}

int amd_pmf_tee_init(struct amd_pmf_dev *dev, const uuid_t *uuid)
{
	u32 size;
	int ret;

	dev->tee_ctx = tee_client_open_context(NULL, amd_pmf_amdtee_ta_match, NULL, NULL);
	if (IS_ERR(dev->tee_ctx)) {
		dev_err(dev->dev, "Failed to open TEE context\n");
		ret = PTR_ERR(dev->tee_ctx);
		dev->tee_ctx = NULL;
		return ret;
	}

	ret = amd_pmf_ta_open_session(dev->tee_ctx, &dev->session_id, uuid);
	if (ret) {
		dev_err(dev->dev, "Failed to open TA session (%d)\n", ret);
		ret = -EINVAL;
		goto out_ctx;
	}

	size = dev->ta_ops->shm_size + dev->policy_sz;
	dev->fw_shm_pool = tee_shm_alloc_kernel_buf(dev->tee_ctx, size);
	if (IS_ERR(dev->fw_shm_pool)) {
		dev_err(dev->dev, "Failed to alloc TEE shared memory\n");
		ret = PTR_ERR(dev->fw_shm_pool);
		goto out_sess;
	}

	dev->shbuf = tee_shm_get_va(dev->fw_shm_pool, 0);
	if (IS_ERR(dev->shbuf)) {
		dev_err(dev->dev, "Failed to get TEE virtual address\n");
		ret = PTR_ERR(dev->shbuf);
		goto out_shm;
	}
	dev_dbg(dev->dev, "TEE init done\n");

	return 0;

out_shm:
	tee_shm_free(dev->fw_shm_pool);
out_sess:
	tee_client_close_session(dev->tee_ctx, dev->session_id);
out_ctx:
	tee_client_close_context(dev->tee_ctx);

	return ret;
}

void amd_pmf_tee_deinit(struct amd_pmf_dev *dev)
{
	if (!dev->tee_ctx)
		return;
	tee_shm_free(dev->fw_shm_pool);
	tee_client_close_session(dev->tee_ctx, dev->session_id);
	tee_client_close_context(dev->tee_ctx);
	dev->tee_ctx = NULL;
}

static const struct amd_pmf_ta_ops amd_pmf_ta_default_ops = {
	.uuids = amd_pmf_ta_uuid,
	.num_uuids = ARRAY_SIZE(amd_pmf_ta_uuid),
	.shm_size = sizeof(struct ta_pmf_shared_memory),
	.invoke_init = amd_pmf_invoke_cmd_init,
	.invoke_enact = amd_pmf_invoke_cmd_enact,
};

static const struct amd_pmf_ta_ops amd_pmf_ta_ops_v2 = {
	.uuids = amd_pmf_ta_uuid_v2,
	.num_uuids = ARRAY_SIZE(amd_pmf_ta_uuid_v2),
	.shm_size = sizeof(struct ta_pmf_shared_memory_v2),
	.invoke_enact = amd_pmf_invoke_cmd_enact_v2,
	.invoke_init = amd_pmf_invoke_cmd_init_v2,
};

static void amd_pmf_select_ta_ops(struct amd_pmf_dev *dev)
{
	switch (dev->cpu_id) {
	case PCI_DEVICE_ID_AMD_1AH_M80H_ROOT:
		dev->ta_ops = &amd_pmf_ta_ops_v2;
		break;
	default:
		dev->ta_ops = &amd_pmf_ta_default_ops;
		break;
	}
}

int amd_pmf_init_smart_pc(struct amd_pmf_dev *dev)
{
	bool status;
	int ret, i;

	ret = apmf_check_smart_pc(dev);
	if (ret) {
		/*
		 * Lets not return from here if Smart PC bit is not advertised in
		 * the BIOS. This way, there will be some amount of power savings
		 * to the user with static slider (if enabled).
		 */
		dev_info(dev->dev, "PMF Smart PC not advertised in BIOS!:%d\n", ret);
		return -ENODEV;
	}

	INIT_DELAYED_WORK(&dev->pb_work, amd_pmf_invoke_cmd);

	ret = amd_pmf_set_dram_addr(dev, true);
	if (ret)
		return ret;

	dev->policy_base = devm_ioremap_resource(dev->dev, dev->res);
	if (IS_ERR(dev->policy_base))
		return PTR_ERR(dev->policy_base);

	dev->policy_buf = devm_kzalloc(dev->dev, dev->policy_sz, GFP_KERNEL);
	if (!dev->policy_buf)
		return -ENOMEM;

	memcpy_fromio(dev->policy_buf, dev->policy_base, dev->policy_sz);

	if (!amd_pmf_pb_valid(dev)) {
		dev_info(dev->dev, "No Smart PC policy present\n");
		return -EINVAL;
	}

	amd_pmf_hex_dump_pb(dev);

	dev->prev_data = devm_kzalloc_obj(dev->dev, *dev->prev_data);
	if (!dev->prev_data)
		return -ENOMEM;

	amd_pmf_select_ta_ops(dev);

	for (i = 0; i < dev->ta_ops->num_uuids; i++) {
		ret = amd_pmf_tee_init(dev, &dev->ta_ops->uuids[i]);
		if (ret)
			return ret;

		ret = amd_pmf_start_policy_engine(dev);
		dev_dbg(dev->dev, "start policy engine ret: %d\n", ret);
		status = ret == TA_PMF_TYPE_SUCCESS;
		if (status) {
			dev->cb_flag = true;
			dev->cbi_buf.head = 0;
			dev->cbi_buf.tail = 0;
			break;
		}
		amd_pmf_tee_deinit(dev);
	}

	if (!status && !pb_side_load) {
		ret = -EINVAL;
		goto err;
	}

	if (pb_side_load)
		amd_pmf_open_pb(dev, dev->dbgfs_dir);

	ret = amd_pmf_register_input_device(dev);
	if (ret)
		goto err;

	return 0;

err:
	amd_pmf_deinit_smart_pc(dev);

	return ret;
}

void amd_pmf_deinit_smart_pc(struct amd_pmf_dev *dev)
{
	if (dev->pmf_idev)
		input_unregister_device(dev->pmf_idev);

	if (pb_side_load && dev->esbin)
		amd_pmf_remove_pb(dev);

	cancel_delayed_work_sync(&dev->pb_work);
	amd_pmf_tee_deinit(dev);
}
