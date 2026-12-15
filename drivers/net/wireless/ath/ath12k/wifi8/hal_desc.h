/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef ATH12K_WIFI8_HAL_DESC_H
#define ATH12K_WIFI8_HAL_DESC_H

#include "../core.h"

#define HAL_CE_SRC_DESC_INFO0_ADDR_HI		GENMASK(7, 0)
#define HAL_CE_SRC_DESC_INFO0_BYTE_SWAP		BIT(9)
#define HAL_CE_SRC_DESC_INFO0_GATHER		BIT(11)

/*
 * hal_ce_srng_src_desc
 *
 * buffer_addr_low
 *		LSB 32 bits of the 40 Bit Pointer to the source buffer
 *
 * info0
 *		addr_hi: MSB 8 bits of the 40 Bit Pointer to the source buffer
 *		byte_swap: Treats source memory organization as big-endian.
 *			   For each dword read (4 bytes), the byte 0 is swapped
 *			   with byte 3 and byte 1 is swapped with byte 2.
 *		gather: Enables gather of multiple copy engine source
 *			descriptors to one destination.
 *
 * length
 *		Length of the buffer in units of octets of the current
 *		descriptor
 *
 * fw_metadata
 *		Meta data used by firmware
 */
struct hal_ce_srng_src_desc {
	__le32 buffer_addr_low;
	__le16 info0; /* %HAL_CE_SRC_DESC_INFO0_ */
	__le16 length;
	__le16 fw_metadata;
	__le16 rsvd0;
	__le32 rsvd1;
} __packed;

#define HAL_CE_DEST_DESC_INFO0_ADDR_HI		GENMASK(7, 0)

/*
 * hal_ce_srng_dest_desc
 *
 * buffer_addr_low
 *		LSB 32 bits of the 40 Bit Pointer to the destination buffer
 *
 * info0
 *		addr_hi: MSB 8 bits of the 40 Bit Pointer to the destination
 *			 buffer
 */
struct hal_ce_srng_dest_desc {
	__le32 buffer_addr_low;
	__le16 info0; /* %HAL_CE_DEST_DESC_INFO0_ */
	__le16 rsvd0;
} __packed;

/*
 * hal_ce_srng_dst_status_desc
 *
 * length
 *		Sum of all the Lengths of the source descriptor in the
 *		gather chain
 *
 * toeplitz_hash0
 *		32 LS bits of 64 bit Toeplitz LFSR hash result
 *
 * toeplitz_hash1
 *		32 MS bits of 64 bit Toeplitz LFSR hash result
 *
 * fw_metadata
 *		Meta data used by firmware
 */
struct hal_ce_srng_dst_status_desc {
	__le16 rsvd0;
	__le16 length;
	__le32 toeplitz_hash0;
	__le32 toeplitz_hash1;
	__le16 fw_metadata;
	__le16 rsvd1;
} __packed;

#endif /* ATH12K_WIFI8_HAL_DESC_H */
