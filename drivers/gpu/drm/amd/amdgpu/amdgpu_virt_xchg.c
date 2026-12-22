// SPDX-License-Identifier: MIT
/*
 * Copyright 2026 Advanced Micro Devices, Inc.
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

#include "amdgpu.h"
#include "amdgpu_reset.h"

#define POPULATE_UCODE_INFO(vf2pf_info, ucode, ver) \
	do { \
		vf2pf_info->ucode_info[ucode].id = ucode; \
		vf2pf_info->ucode_info[ucode].version = ver; \
	} while (0)

#define mmRCC_CONFIG_MEMSIZE    0xde3
#define mmRCC_HW_DEBUG          0x10c01

const char *amdgpu_virt_table_name[] = {
	"IP DISCOVERY",
	"VBIOS IMG",
	"RAS TELEMETRY",
	"DATA EXCHANGE",
	"BAD PAGE INFO",
	"INIT HEADER",
	"LAST",
};

void amdgpu_virt_xchg_access(struct amdgpu_device *adev,
				     uint64_t offset, void *buf,
				     size_t size, bool write)
{
	if (adev->virt.xchg.sysmem) {
		void *vaddr = memremap(adev->virt.xchg.pa + offset, size, MEMREMAP_WC);

		if (!vaddr) {
			dev_err(adev->dev, "memremap failed for xchg offset 0x%llx\n", offset);
			return;
		}
		if (write)
			memcpy(vaddr, buf, size);
		else
			memcpy(buf, vaddr, size);
		memunmap(vaddr);
	} else {
		amdgpu_device_vram_access(adev, offset, buf, size, write);
	}
}

static uint8_t amdgpu_virt_calc_checksum(uint8_t *buf_start, uint8_t *buf_end)
{
	uint32_t sum = 0;

	if (buf_start >= buf_end)
		return 0;

	for (; buf_start < buf_end; buf_start++)
		sum += buf_start[0];

	return 0xffffffff - sum;
}

static int amdgpu_virt_read_pf2vf_data(struct amdgpu_device *adev)
{
	struct amd_sriov_msg_pf2vf_info_header *pf2vf_info = adev->virt.xchg.p_pf2vf;
	struct amdgim_pf2vf_info_v1 *pf2vf_v1;
	struct amd_sriov_msg_pf2vf_info *pf2vf;

	uint32_t checksum;
	uint32_t checkval;

	uint32_t i;
	uint32_t tmp;

	if (!adev->virt.xchg.p_pf2vf)
		return -EINVAL;

	if (pf2vf_info->size > 1024) {
		dev_err(adev->dev, "invalid pf2vf message size: 0x%x\n", pf2vf_info->size);
		return -EINVAL;
	}

	switch (pf2vf_info->version) {
	case 1:
		pf2vf_v1 = (struct amdgim_pf2vf_info_v1 *)pf2vf_info;
		checksum = pf2vf_v1->checksum;
		checkval = amd_sriov_msg_checksum(
			adev->virt.xchg.p_pf2vf, pf2vf_info->size,
			adev->virt.xchg.checksum_key, checksum);
		if (checksum != checkval) {
			dev_err(adev->dev,
				"invalid pf2vf message: header checksum=0x%x calculated checksum=0x%x\n",
				checksum, checkval);
			return -EINVAL;
		}

		adev->virt.gim_feature = pf2vf_v1->feature_flags;
		break;
	case 2:
	case 3:
		/* TODO: missing key, need to add it later */
		pf2vf = (struct amd_sriov_msg_pf2vf_info *)pf2vf_info;
		checksum = pf2vf->checksum;
		checkval = amd_sriov_msg_checksum(
			adev->virt.xchg.p_pf2vf, pf2vf_info->size,
			0, checksum);
		if (checksum != checkval) {
			dev_err(adev->dev,
				"invalid pf2vf message: header checksum=0x%x calculated checksum=0x%x\n",
				checksum, checkval);
			return -EINVAL;
		}

		adev->virt.vf2pf_update_interval_ms =
			pf2vf->vf2pf_update_interval_ms;
		adev->virt.gim_feature = pf2vf->feature_flags.all;
		adev->virt.reg_access = pf2vf->reg_access_flags.all;

		adev->virt.decode_max_dimension_pixels = 0;
		adev->virt.decode_max_frame_pixels = 0;
		adev->virt.encode_max_dimension_pixels = 0;
		adev->virt.encode_max_frame_pixels = 0;
		adev->virt.is_mm_bw_enabled = false;
		for (i = 0; i < AMD_SRIOV_MSG_RESERVE_VCN_INST; i++) {
			tmp = pf2vf->mm_bw_management[i].decode_max_dimension_pixels;
			adev->virt.decode_max_dimension_pixels = max(tmp, adev->virt.decode_max_dimension_pixels);

			tmp = pf2vf->mm_bw_management[i].decode_max_frame_pixels;
			adev->virt.decode_max_frame_pixels = max(tmp, adev->virt.decode_max_frame_pixels);

			tmp = pf2vf->mm_bw_management[i].encode_max_dimension_pixels;
			adev->virt.encode_max_dimension_pixels = max(tmp, adev->virt.encode_max_dimension_pixels);

			tmp = pf2vf->mm_bw_management[i].encode_max_frame_pixels;
			adev->virt.encode_max_frame_pixels = max(tmp, adev->virt.encode_max_frame_pixels);
		}
		if ((adev->virt.decode_max_dimension_pixels > 0) || (adev->virt.encode_max_dimension_pixels > 0))
			adev->virt.is_mm_bw_enabled = true;

		adev->unique_id = pf2vf->uuid;

		adev->unitid = 0;
		if (amdgpu_sriov_is_unitid_support(adev))
			adev->unitid = pf2vf->unitid;

		adev->virt.ras_en_caps.all = pf2vf->pf2vf_ras_caps.ras_en_caps.all;
		adev->virt.ras_telemetry_en_caps.all =
			pf2vf->pf2vf_ras_caps.ras_telemetry_en_caps.all;

		adev->have_atomics_support = pf2vf->pcie_atomic_ops_support_flags ==
			(PCI_EXP_DEVCAP2_ATOMIC_COMP32 | PCI_EXP_DEVCAP2_ATOMIC_COMP64);
		break;
	default:
		dev_err(adev->dev, "invalid pf2vf version: 0x%x\n", pf2vf_info->version);
		return -EINVAL;
	}

	/* correct too large or too little interval value */
	if (adev->virt.vf2pf_update_interval_ms < 200 || adev->virt.vf2pf_update_interval_ms > 10000)
		adev->virt.vf2pf_update_interval_ms = 2000;

	return 0;
}

static void amdgpu_virt_populate_vf2pf_ucode_info(struct amdgpu_device *adev)
{
	struct amd_sriov_msg_vf2pf_info *vf2pf_info;
	vf2pf_info = (struct amd_sriov_msg_vf2pf_info *) adev->virt.xchg.p_vf2pf;

	if (!adev->virt.xchg.p_vf2pf)
		return;

	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_VCE,      adev->vce.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_UVD,      adev->uvd.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_MC,       adev->gmc.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_ME,       adev->gfx.me_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_PFP,      adev->gfx.pfp_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_CE,       adev->gfx.ce_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_RLC,      adev->gfx.rlc_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_RLC_SRLC, adev->gfx.rlc_srlc_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_RLC_SRLG, adev->gfx.rlc_srlg_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_RLC_SRLS, adev->gfx.rlc_srls_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_MEC,      adev->gfx.mec_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_MEC2,     adev->gfx.mec2_fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_SOS,      adev->psp.sos.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_ASD,
			    adev->psp.asd_context.bin_desc.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_TA_RAS,
			    adev->psp.ras_context.context.bin_desc.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_TA_XGMI,
			    adev->psp.xgmi_context.context.bin_desc.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_SMC,      adev->pm.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_SDMA,     adev->sdma.instance[0].fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_SDMA2,    adev->sdma.instance[1].fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_VCN,      adev->vcn.fw_version);
	POPULATE_UCODE_INFO(vf2pf_info, AMD_SRIOV_UCODE_ID_DMCU,     adev->dm.dmcu_fw_version);
}

static int amdgpu_virt_write_vf2pf_data(struct amdgpu_device *adev)
{
	struct amd_sriov_msg_vf2pf_info *vf2pf_info;

	vf2pf_info = (struct amd_sriov_msg_vf2pf_info *) adev->virt.xchg.p_vf2pf;

	if (!adev->virt.xchg.p_vf2pf)
		return -EINVAL;

	memset(vf2pf_info, 0, sizeof(struct amd_sriov_msg_vf2pf_info));

	vf2pf_info->header.size = sizeof(struct amd_sriov_msg_vf2pf_info);
	vf2pf_info->header.version = AMD_SRIOV_MSG_FW_VRAM_VF2PF_VER;

#ifdef MODULE
	if (THIS_MODULE->version != NULL)
		strscpy(vf2pf_info->driver_version, THIS_MODULE->version);
	else
#endif
		strscpy(vf2pf_info->driver_version, "N/A");

	vf2pf_info->pf2vf_version_required = 0; // no requirement, guest understands all
	vf2pf_info->driver_cert = 0;
	vf2pf_info->os_info.all = 0;

	vf2pf_info->fb_usage = ttm_resource_manager_used(&adev->mman.vram_mgr.manager) ?
		 ttm_resource_manager_usage(&adev->mman.vram_mgr.manager) >> 20 : 0;
	vf2pf_info->fb_vis_usage =
		amdgpu_vram_mgr_vis_usage(&adev->mman.vram_mgr) >> 20;
	vf2pf_info->fb_size = adev->gmc.real_vram_size >> 20;
	vf2pf_info->fb_vis_size = adev->gmc.visible_vram_size >> 20;

	amdgpu_virt_populate_vf2pf_ucode_info(adev);

	/* TODO: read dynamic info */
	vf2pf_info->gfx_usage = 0;
	vf2pf_info->compute_usage = 0;
	vf2pf_info->encode_usage = 0;
	vf2pf_info->decode_usage = 0;

	vf2pf_info->dummy_page_addr = (uint64_t)adev->dummy_page_addr;
	if (amdgpu_sriov_is_mes_info_enable(adev)) {
		vf2pf_info->mes_info_addr =
			(uint64_t)(adev->mes.resource_1_gpu_addr[0] + AMDGPU_GPU_PAGE_SIZE);
		vf2pf_info->mes_info_size =
			adev->mes.resource_1[0]->tbo.base.size - AMDGPU_GPU_PAGE_SIZE;
	}
	vf2pf_info->checksum =
		amd_sriov_msg_checksum(
		vf2pf_info, sizeof(*vf2pf_info), 0, 0);

	return 0;
}

void amdgpu_virt_update_vf2pf_work_item(struct work_struct *work)
{
	struct amdgpu_device *adev = container_of(work, struct amdgpu_device, virt.vf2pf_work.work);
	int ret;

	ret = amdgpu_virt_read_pf2vf_data(adev);
	if (ret) {
		adev->virt.vf2pf_update_retry_cnt++;

		if ((amdgpu_virt_rcvd_ras_interrupt(adev) ||
			adev->virt.vf2pf_update_retry_cnt >= AMDGPU_VF2PF_UPDATE_MAX_RETRY_LIMIT) &&
			amdgpu_sriov_runtime(adev)) {

			amdgpu_ras_set_fed(adev, true);
			if (amdgpu_reset_domain_schedule(adev->reset_domain,
							&adev->kfd.reset_work))
				return;
			else
				dev_err(adev->dev, "Failed to queue work! at %s", __func__);
		}

		goto out;
	}

	adev->virt.vf2pf_update_retry_cnt = 0;
	amdgpu_virt_write_vf2pf_data(adev);

out:
	schedule_delayed_work(&(adev->virt.vf2pf_work), adev->virt.vf2pf_update_interval_ms);
}

static void amdgpu_virt_add_bad_pages(struct amdgpu_device *adev)
{
	struct amd_sriov_msg_pf2vf_info *pf2vf_v2 = NULL;
	uint64_t bp_block_offset, retired_page;
	uint32_t bp_block_size, bp_idx, bp_cnt;
	struct eeprom_table_record bp = { 0 };

	if (adev->virt.xchg.p_pf2vf->version != 2)
		return;

	pf2vf_v2 = (struct amd_sriov_msg_pf2vf_info *)adev->virt.xchg.p_pf2vf;
	bp_block_offset = ((uint64_t)pf2vf_v2->bp_block_offset_low & 0xFFFFFFFF) |
		((((uint64_t)pf2vf_v2->bp_block_offset_high) << 32) & 0xFFFFFFFF00000000);
	bp_block_size = pf2vf_v2->bp_block_size;

	if (!bp_block_size)
		return;

	if (!adev->virt.ras_init_done)
		amdgpu_virt_init_ras_err_handler_data(adev);

	if (adev->virt.ras_init_done) {
		bp_cnt = bp_block_size / sizeof(uint64_t);
		for (bp_idx = 0; bp_idx < bp_cnt; bp_idx++) {
			retired_page = *(uint64_t *)(adev->virt.xchg.va +
					bp_block_offset + bp_idx * sizeof(uint64_t));
			bp.retired_page = retired_page;

			if (amdgpu_virt_ras_check_bad_page(adev, retired_page))
				continue;

			if (!amdgpu_virt_ras_add_bps(adev, &bp, 1))
				break;

			amdgpu_virt_ras_reserve_bps(adev);
		}
	}
}

void amdgpu_virt_read_pf2vf_data_early(struct amdgpu_device *adev)
{
	void *pfvf_data;
	uint32_t size;

	switch (adev->virt.xchg.req_init_data_ver) {
	case GPU_CRIT_REGION_V2:
	case GPU_CRIT_REGION_V3:
		/*
		 * This one time pass is expected only one time, before TTM has made
		 * xchg reservations. Use a temporary buffer to get pf2vf data needed for init.
		 */
		size = adev->virt.xchg.tbl[AMD_SRIOV_MSG_DATAEXCHANGE_TABLE_ID].size_kb << 10;
		pfvf_data = kzalloc(size, GFP_KERNEL);
		if (!pfvf_data) {
			dev_err(adev->dev, "Failed to allocate memory for pfvf_data\n");
			return;
		}

		if (amdgpu_virt_get_dynamic_data_info(adev,
						      AMD_SRIOV_MSG_DATAEXCHANGE_TABLE_ID,
						      pfvf_data,
						      &size)) {
			kfree(pfvf_data);
			return;
		}

		adev->virt.xchg.p_pf2vf = (struct amd_sriov_msg_pf2vf_info_header *)pfvf_data;
		amdgpu_virt_read_pf2vf_data(adev);
		adev->virt.xchg.p_pf2vf = NULL;
		kfree(pfvf_data);
		return;
	case GPU_CRIT_REGION_V1:
	default:
		adev->virt.xchg.p_pf2vf =
			(struct amd_sriov_msg_pf2vf_info_header *)
			(adev->bios + (AMD_SRIOV_MSG_PF2VF_OFFSET_KB_V1 << 10));
		amdgpu_virt_read_pf2vf_data(adev);
		return;
	}
}

void amdgpu_virt_xchg_stop_work(struct amdgpu_device *adev)
{
	if (adev->virt.vf2pf_update_interval_ms != 0) {
		dev_info(adev->dev, "clean up the vf2pf work item\n");
		cancel_delayed_work_sync(&adev->virt.vf2pf_work);
		adev->virt.vf2pf_update_interval_ms = 0;
	}
}

static int amdgpu_virt_xchg_set_data_table_va(struct amdgpu_device *adev)
{
	void *fw_va = adev->mman.resv_region[AMDGPU_RESV_FW_VRAM_USAGE].cpu_ptr;
	void *drv_va = adev->mman.resv_region[AMDGPU_RESV_DRV_VRAM_USAGE].cpu_ptr;

	adev->virt.vf2pf_update_interval_ms = 0;
	adev->virt.vf2pf_update_retry_cnt = 0;

	if (fw_va && drv_va) {
		dev_err(adev->dev, "Currently fw_vram and drv_vram should not have values at the same time!");
		return -EINVAL;
	}

	if (fw_va)
		adev->virt.xchg.va = fw_va;
	if (drv_va)
		adev->virt.xchg.va = drv_va;

	if (!adev->virt.xchg.va) {
		dev_err(adev->dev, "Invalid virt exchange address\n");
		return -EINVAL;
	}

	switch (adev->virt.xchg.req_init_data_ver) {
	case GPU_CRIT_REGION_V2:
	case GPU_CRIT_REGION_V3:
		adev->virt.xchg.p_pf2vf =
			(struct amd_sriov_msg_pf2vf_info_header *)
			(adev->virt.xchg.va +
			adev->virt.xchg.tbl[AMD_SRIOV_MSG_DATAEXCHANGE_TABLE_ID].offset);
		adev->virt.xchg.p_vf2pf =
			(struct amd_sriov_msg_vf2pf_info_header *)
			(adev->virt.xchg.va +
			adev->virt.xchg.tbl[AMD_SRIOV_MSG_DATAEXCHANGE_TABLE_ID].offset +
			(AMD_SRIOV_MSG_SIZE_KB << 10));
		adev->virt.xchg.ras_telemetry =
			(adev->virt.xchg.va +
			adev->virt.xchg.tbl[AMD_SRIOV_MSG_RAS_TELEMETRY_TABLE_ID].offset);
		break;
	case GPU_CRIT_REGION_V1:
	default:
		adev->virt.xchg.p_pf2vf =
			(struct amd_sriov_msg_pf2vf_info_header *)
			(adev->virt.xchg.va + (AMD_SRIOV_MSG_PF2VF_OFFSET_KB_V1 << 10));
		adev->virt.xchg.p_vf2pf =
			(struct amd_sriov_msg_vf2pf_info_header *)
			(adev->virt.xchg.va + (AMD_SRIOV_MSG_VF2PF_OFFSET_KB_V1 << 10));
		adev->virt.xchg.ras_telemetry =
			(adev->virt.xchg.va + (AMD_SRIOV_MSG_RAS_TELEMETRY_OFFSET_KB_V1 << 10));
		break;
	}

	return 0;
}

int amdgpu_virt_exchange_data(struct amdgpu_device *adev)
{
	int r;

	r = amdgpu_virt_xchg_set_data_table_va(adev);
	if (r)
		return r;

	r = amdgpu_virt_read_pf2vf_data(adev);
	if (r)
		return r;
	r = amdgpu_virt_write_vf2pf_data(adev);
	if (r)
		return r;

	amdgpu_virt_add_bad_pages(adev);

	return r;
}

int amdgpu_virt_xchg_start_work(struct amdgpu_device *adev)
{
	int r;

	r = amdgpu_virt_exchange_data(adev);
	if (r)
		return r;

	schedule_delayed_work(&(adev->virt.vf2pf_work),
				msecs_to_jiffies(adev->virt.vf2pf_update_interval_ms));

	return r;
}

static int amdgpu_virt_xchg_notify_region_v3(struct amdgpu_device *adev)
{
	uint64_t size;
	int r;

	r = amdgpu_acpi_find_gpu_memory_in_srat(adev, &adev->virt.xchg.pa, &size);
	if (r)
		return r;

	if (adev->virt.xchg.size > size) {
		dev_err(adev->dev, "Host requests invalid CRIT_REGION_V3 size");
		return -EINVAL;
	}

	adev->virt.xchg.offset = 0;

	r = amdgpu_virt_xchg_request_init_region(adev);
	if (r)
		return r;

	return r;
}

int amdgpu_virt_xchg_notify_region(struct amdgpu_device *adev)
{
	switch (adev->virt.xchg.req_init_data_ver) {
	/* Guest must pass the exchange region location. */
	case GPU_CRIT_REGION_V3:
		return amdgpu_virt_xchg_notify_region_v3(adev);
	default:
		return 0;
	}
}

static int amdgpu_virt_xchg_init_tables(struct amdgpu_device *adev)
{
	struct amd_sriov_msg_init_data_header *init_data_hdr = NULL;
	u64 init_hdr_offset = adev->virt.xchg.header.offset;
	u64 init_hdr_size = sizeof(struct amd_sriov_msg_init_data_header);
	int r = 0;
	uint8_t checksum = 0;

	/* Allocate for init_data_hdr */
	init_data_hdr = kzalloc(init_hdr_size, GFP_KERNEL);
	if (!init_data_hdr)
		return -ENOMEM;

	amdgpu_virt_xchg_access(adev, init_hdr_offset, init_data_hdr,
				init_hdr_size, false);

	/* Table validation */
	if (strncmp(init_data_hdr->signature,
				AMDGPU_SRIOV_CRIT_DATA_SIGNATURE,
				AMDGPU_SRIOV_CRIT_DATA_SIG_LEN) != 0) {
		dev_err(adev->dev, "Invalid init data signature: %.4s\n",
			init_data_hdr->signature);
		r = -EINVAL;
		goto out;
	}

	checksum = amdgpu_virt_calc_checksum(
			(uint8_t *)&init_data_hdr->initdata_offset,
			(uint8_t *)init_data_hdr +
			sizeof(struct amd_sriov_msg_init_data_header));
	if (checksum != init_data_hdr->checksum) {
		dev_err(adev->dev, "Found unmatching checksum from calculation 0x%x and init_data 0x%x\n",
				checksum, init_data_hdr->checksum);
		r = -EINVAL;
		goto out;
	}

	memset(adev->virt.xchg.tbl, 0, sizeof(adev->virt.xchg.tbl));

	/* Validation and initialization for each table entry */
	if (IS_SRIOV_CRIT_REGN_ENTRY_VALID(init_data_hdr, AMD_SRIOV_MSG_IPD_TABLE_ID)) {
		if (!init_data_hdr->ip_discovery_size_in_kb ||
				init_data_hdr->ip_discovery_size_in_kb >
					(DISCOVERY_TMR_SIZE_SRIOV >> 10)) {
			dev_err(adev->dev, "Invalid %s size: 0x%x\n",
				amdgpu_virt_table_name[AMD_SRIOV_MSG_IPD_TABLE_ID],
				init_data_hdr->ip_discovery_size_in_kb);
			r = -EINVAL;
			goto out;
		}

		adev->virt.xchg.tbl[AMD_SRIOV_MSG_IPD_TABLE_ID].offset =
			init_data_hdr->ip_discovery_offset;
		adev->virt.xchg.tbl[AMD_SRIOV_MSG_IPD_TABLE_ID].size_kb =
			init_data_hdr->ip_discovery_size_in_kb;
	}

	if (IS_SRIOV_CRIT_REGN_ENTRY_VALID(init_data_hdr, AMD_SRIOV_MSG_VBIOS_IMG_TABLE_ID)) {
		if (!init_data_hdr->vbios_img_size_in_kb) {
			dev_err(adev->dev, "Invalid %s size: 0x%x\n",
				amdgpu_virt_table_name[AMD_SRIOV_MSG_VBIOS_IMG_TABLE_ID],
				init_data_hdr->vbios_img_size_in_kb);
			r = -EINVAL;
			goto out;
		}

		adev->virt.xchg.tbl[AMD_SRIOV_MSG_VBIOS_IMG_TABLE_ID].offset =
			init_data_hdr->vbios_img_offset;
		adev->virt.xchg.tbl[AMD_SRIOV_MSG_VBIOS_IMG_TABLE_ID].size_kb =
			init_data_hdr->vbios_img_size_in_kb;
	}

	if (IS_SRIOV_CRIT_REGN_ENTRY_VALID(init_data_hdr, AMD_SRIOV_MSG_RAS_TELEMETRY_TABLE_ID)) {
		if (!init_data_hdr->ras_tele_info_size_in_kb) {
			dev_err(adev->dev, "Invalid %s size: 0x%x\n",
				amdgpu_virt_table_name[AMD_SRIOV_MSG_RAS_TELEMETRY_TABLE_ID],
				init_data_hdr->ras_tele_info_size_in_kb);
			r = -EINVAL;
			goto out;
		}

		adev->virt.xchg.tbl[AMD_SRIOV_MSG_RAS_TELEMETRY_TABLE_ID].offset =
			init_data_hdr->ras_tele_info_offset;
		adev->virt.xchg.tbl[AMD_SRIOV_MSG_RAS_TELEMETRY_TABLE_ID].size_kb =
			init_data_hdr->ras_tele_info_size_in_kb;
	}

	if (IS_SRIOV_CRIT_REGN_ENTRY_VALID(init_data_hdr, AMD_SRIOV_MSG_DATAEXCHANGE_TABLE_ID)) {
		if (!init_data_hdr->dataexchange_size_in_kb) {
			dev_err(adev->dev, "Invalid %s size: 0x%x\n",
				amdgpu_virt_table_name[AMD_SRIOV_MSG_DATAEXCHANGE_TABLE_ID],
				init_data_hdr->dataexchange_size_in_kb);
			r = -EINVAL;
			goto out;
		}

		adev->virt.xchg.tbl[AMD_SRIOV_MSG_DATAEXCHANGE_TABLE_ID].offset =
			init_data_hdr->dataexchange_offset;
		adev->virt.xchg.tbl[AMD_SRIOV_MSG_DATAEXCHANGE_TABLE_ID].size_kb =
			init_data_hdr->dataexchange_size_in_kb;
	}

	if (IS_SRIOV_CRIT_REGN_ENTRY_VALID(init_data_hdr, AMD_SRIOV_MSG_BAD_PAGE_INFO_TABLE_ID)) {
		if (!init_data_hdr->bad_page_size_in_kb) {
			dev_err(adev->dev, "Invalid %s size: 0x%x\n",
				amdgpu_virt_table_name[AMD_SRIOV_MSG_BAD_PAGE_INFO_TABLE_ID],
				init_data_hdr->bad_page_size_in_kb);
			r = -EINVAL;
			goto out;
		}

		adev->virt.xchg.tbl[AMD_SRIOV_MSG_BAD_PAGE_INFO_TABLE_ID].offset =
			init_data_hdr->bad_page_info_offset;
		adev->virt.xchg.tbl[AMD_SRIOV_MSG_BAD_PAGE_INFO_TABLE_ID].size_kb =
			init_data_hdr->bad_page_size_in_kb;
	}

	adev->virt.xchg.offset = init_data_hdr->initdata_offset;
	adev->virt.xchg.size = init_data_hdr->initdata_size_in_kb << 10;

	/* reserved memory starts from crit region base offset with the size of 5MB */
	amdgpu_ttm_init_vram_resv(adev, AMDGPU_RESV_FW_VRAM_USAGE,
				  adev->virt.xchg.offset,
				  adev->virt.xchg.size, true);

	dev_info(adev->dev,
		 "critical region v%d requested to reserve memory start at 0x%llx with %llu KB.\n",
		 init_data_hdr->version,
		 adev->mman.resv_region[AMDGPU_RESV_FW_VRAM_USAGE].offset,
		 adev->mman.resv_region[AMDGPU_RESV_FW_VRAM_USAGE].size >> 10);

	adev->virt.xchg.dynamic = true;
out:
	kfree(init_data_hdr);
	init_data_hdr = NULL;

	return r;
}

static int amdgpu_virt_xchg_init_crit_region_v2(struct amdgpu_device *adev)
{
	int r;
	u64 vram_size, end;

	vram_size = RREG32(mmRCC_CONFIG_MEMSIZE);
	/* Fall back to RCC_HW_DEBUG when RCC_CONFIG_MEMSIZE reads 0 on a VF. */
	if (!vram_size)
		vram_size = RREG32(mmRCC_HW_DEBUG);
	if (!vram_size || vram_size == U32_MAX)
		return -EINVAL;
	vram_size <<= 20;

	if (check_add_overflow(adev->virt.xchg.header.offset,
			       sizeof(struct amd_sriov_msg_init_data_header), &end)
			       || end > vram_size) {
		dev_err(adev->dev, "init_data_header exceeds VRAM size, exiting\n");
		return -EINVAL;
	}

	r = amdgpu_virt_xchg_init_tables(adev);

	return r;
}

static int amdgpu_virt_xchg_init_crit_region_v3(struct amdgpu_device *adev)
{
	int r;

	adev->virt.xchg.sysmem = true;
	r = amdgpu_virt_xchg_init_tables(adev);

	return r;
}

int amdgpu_virt_xchg_init(struct amdgpu_device *adev)
{
	switch (adev->virt.xchg.req_init_data_ver) {
	/*
	 * Host assigned static exchange region location from mailbox.
	 * Host assigned dynamic table locations.
	 */
	case GPU_CRIT_REGION_V2:
		return amdgpu_virt_xchg_init_crit_region_v2(adev);
	/*
	 * Guest assigned static exchange region location by mailbox.
	 * Host assigned dynamic table locations.
	 */
	case GPU_CRIT_REGION_V3:
		return amdgpu_virt_xchg_init_crit_region_v3(adev);
	/*
	 * Host assigned static exchange region location by mailbox.
	 * Host assigned static table locations.
	 */
	case GPU_CRIT_REGION_V1:
	default:
		/* V1 cannot init early as BIOS has not been parsed yet. */
		return 0;
	}
}

int amdgpu_virt_get_dynamic_data_info(struct amdgpu_device *adev,
	int data_id, uint8_t *binary, u32 *size)
{
	uint64_t data_offset = 0;
	uint32_t data_size = 0;
	enum amd_sriov_msg_table_id_enum data_table_id = data_id;

	if (data_table_id >= AMD_SRIOV_MSG_MAX_TABLE_ID)
		return -EINVAL;

	if (amdgpu_virt_xchg_tbl_info(adev, data_table_id, &data_offset, &data_size))
		return -EINVAL;

	if (!binary || !size || *size < (uint64_t)data_size)
		return -EINVAL;

	amdgpu_virt_xchg_access(adev, data_offset, binary, data_size, false);

	*size = (uint64_t)data_size;

	dev_dbg(adev->dev,
		"Got %s info from exchange table at offset 0x%llx with size of 0x%x bytes.\n",
		amdgpu_virt_table_name[data_id], data_offset, data_size);

	return 0;
}

int amdgpu_virt_get_uniras_ras_caps(struct amdgpu_device *adev,
				    struct amd_sriov_uniras_caps *caps)
{
	struct amd_sriov_msg_pf2vf_info *pf2vf_msg;

	if (!adev || !caps)
		return -EINVAL;

	if (!adev->virt.xchg.p_pf2vf)
		return -EINVAL;

	if (adev->virt.xchg.p_pf2vf->version != AMD_SRIOV_MSG_FW_VRAM_PF2VF_VER)
		return -EINVAL;

	pf2vf_msg = (struct amd_sriov_msg_pf2vf_info *)adev->virt.xchg.p_pf2vf;

	if (pf2vf_msg->header.size > (AMD_SRIOV_MSG_SIZE_KB << 10) ||
	    pf2vf_msg->header.size <
	    offsetof(struct amd_sriov_msg_pf2vf_info, pf2vf_ras_caps) +
	    sizeof(pf2vf_msg->pf2vf_ras_caps))
		return -EINVAL;

	if (!pf2vf_msg->feature_flags.flags.uniras_support)
		return -EOPNOTSUPP;

	*caps = pf2vf_msg->pf2vf_ras_caps.uniras_caps;

	dev_dbg(adev->dev,
		"uniras caps: ras_ext_ecc_type=0x%x ras_int_ecc_attributes=0x%x ras_en_block_mask=0x%llx\n",
		caps->ras_ext_ecc_type, caps->ras_int_ecc_attributes,
		caps->ras_en_block_mask);

	return 0;
}


int amdgpu_virt_xchg_tbl_info(struct amdgpu_device *adev,
			       enum amd_sriov_msg_table_id_enum tbl_id,
			       uint64_t *offset, uint32_t *size)
{
	uint32_t sz;

	if (tbl_id >= AMD_SRIOV_MSG_MAX_TABLE_ID)
		return -EINVAL;

	sz = adev->virt.xchg.tbl[tbl_id].size_kb << 10;

	if (!sz)
		return -EINVAL;

	*offset = adev->virt.xchg.offset + adev->virt.xchg.tbl[tbl_id].offset;
	*size = sz;

	return 0;
}
