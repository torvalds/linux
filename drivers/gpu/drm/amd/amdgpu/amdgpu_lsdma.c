/*
 * Copyright 2022 Advanced Micro Devices, Inc.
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
#include "amdgpu.h"
#include "amdgpu_lsdma.h"

#define AMDGPU_LSDMA_MAX_SIZE	0x2000000ULL

int amdgpu_lsdma_wait_for(struct amdgpu_device *adev,
			  uint32_t reg_index, uint32_t reg_val,
			  uint32_t mask)
{
	uint32_t val;
	int i;

	for (i = 0; i < adev->usec_timeout; i++) {
		val = RREG32(reg_index);
		if ((val & mask) == reg_val)
			return 0;
		udelay(1);
	}

	return -ETIME;
}

int amdgpu_lsdma_copy_mem(struct amdgpu_device *adev,
			  uint64_t src_addr,
			  uint64_t dst_addr,
			  uint64_t mem_size)
{
	int ret = 0;

	if (mem_size == 0)
		return -EINVAL;

	mutex_lock(&adev->lsdma.lock);

	while (mem_size > 0) {
		uint64_t current_copy_size = min(mem_size, AMDGPU_LSDMA_MAX_SIZE);

		ret = adev->lsdma.funcs->copy_mem(adev, src_addr, dst_addr, current_copy_size);
		if (ret)
			goto out_unlock;
		src_addr += current_copy_size;
		dst_addr += current_copy_size;
		mem_size -= current_copy_size;
	}

out_unlock:
	mutex_unlock(&adev->lsdma.lock);
	return ret;
}

int amdgpu_lsdma_fill_mem(struct amdgpu_device *adev,
			  uint64_t dst_addr,
			  uint32_t data,
			  uint64_t mem_size)
{
	int ret = 0;

	if (mem_size == 0)
		return -EINVAL;

	mutex_lock(&adev->lsdma.lock);

	while (mem_size > 0) {
		uint64_t current_fill_size = min(mem_size, AMDGPU_LSDMA_MAX_SIZE);

		ret = adev->lsdma.funcs->fill_mem(adev, dst_addr, data, current_fill_size);
		if (ret)
			goto out_unlock;
		dst_addr += current_fill_size;
		mem_size -= current_fill_size;
	}

out_unlock:
	mutex_unlock(&adev->lsdma.lock);
	return ret;
}

int amdgpu_lsdma_selftest(struct amdgpu_device *adev)
{
	struct amdgpu_ib ib;
	int i, r;
	u64 gpu_addr;
	char *p;
	u32 size = 128;

	memset(&ib, 0, sizeof(ib));
	r = amdgpu_ib_get(adev, NULL, 2 * size, AMDGPU_IB_POOL_DIRECT, &ib);
	if (r)
		return r;

	gpu_addr = ib.gpu_addr;
	p = (char *)ib.ptr;
	memset(p, 0, 2 * size);

	for (i = 0; i < size; i++)
		*(p + i) = i;

	dev_dbg(adev->dev, "copy src 0x%llx dst 0x%llx size %d bytes\n",
		gpu_addr, gpu_addr + size, size);

	r = amdgpu_lsdma_copy_mem(adev, gpu_addr, gpu_addr + size, size);
	if (r)
		goto out;

	p += size;
	for (i = 0; i < size; i++) {
		if (*(p + i) != i) {
			dev_dbg(adev->dev, "data mismatch expecting 0x%x but read 0x%x\n",
				i, *(p + i));
			break;
		}
	}
	if (i != size)
		r = -EIO;

out:
	amdgpu_ib_free(&ib, NULL);

	if (r)
		dev_dbg(adev->dev, "lsdma selftest failed r=%d\n", r);
	else
		dev_dbg(adev->dev, "lsdma selftest passed\n");

	return r;
}

void amdgpu_lsdma_fini_microcode(struct amdgpu_device *adev)
{
	amdgpu_ucode_release(&adev->lsdma.fw);
	adev->lsdma.fw_version = 0;
	adev->lsdma.feature_version = 0;
}

int amdgpu_lsdma_init_microcode(struct amdgpu_device *adev)
{
	const struct lsdma_firmware_header_v1_0 *hdr;
	struct amdgpu_firmware_info *info;
	char ucode_prefix[30];
	int err;

	/* LSDMA before v8 has no firmware */
	if (amdgpu_ip_version(adev, LSDMA_HWIP, 0) < IP_VERSION(8, 0, 0))
		return 0;

	amdgpu_ucode_ip_version_decode(adev, LSDMA_HWIP, ucode_prefix, sizeof(ucode_prefix));
	err = amdgpu_ucode_request(adev, &adev->lsdma.fw, AMDGPU_UCODE_REQUIRED,
				   "amdgpu/%s.bin", ucode_prefix);
	if (err)
		goto out;

	hdr = (const struct lsdma_firmware_header_v1_0 *)adev->lsdma.fw->data;
	switch (le16_to_cpu(hdr->header.header_version_major)) {
	case 1:
		break;
	default:
		err = -EINVAL;
		goto out;
	}

	adev->lsdma.fw_version = le32_to_cpu(hdr->header.ucode_version);
	adev->lsdma.feature_version = le32_to_cpu(hdr->ucode_feature_version);

	if (adev->firmware.load_type == AMDGPU_FW_LOAD_PSP) {
		info = &adev->firmware.ucode[AMDGPU_UCODE_ID_LSDMA];
		info->ucode_id = AMDGPU_UCODE_ID_LSDMA;
		info->fw = adev->lsdma.fw;
		adev->firmware.fw_size +=
			ALIGN(le32_to_cpu(hdr->ucode_size_bytes), PAGE_SIZE);
	}

out:
	if (err)
		amdgpu_lsdma_fini_microcode(adev);
	return err;
}
