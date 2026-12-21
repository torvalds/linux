/* SPDX-License-Identifier: GPL-2.0 */
/*
 * SN1 (Bedrock) hub registers.
 *
 * Copyright (C) 2026 Imre Kaloz <kaloz@kernel.org>
 */
#ifndef _ASM_SN_SN1_BEDROCK_H
#define _ASM_SN_SN1_BEDROCK_H

/*
 * LB_REV_ID, at the base of the LB block and so at Hub's NI_STATUS_REV_ID
 * offset, holds the node id in bits 39:32.
 */
#define BEDR_LRI_NODEID_SHFT	32
#define BEDR_LRI_NODEID_MASK	0xff

/*
 * Bits 47:46 give the system size: 0, 1 or 2 is log2 of the nodes per
 * region, and 2 is N mode.
 */
#define BEDR_LRI_SYSTEM_SIZE(id)	(((id) >> 46) & 0x3)
#define BEDR_LRI_SYSTEM_SIZE_NMODE	2

#define BEDR_NIBASE		0x00680000

/*
 * Network interface port reset: bit 0 sends a link reset, bit 2 resets
 * the local Bedrock.  Bit 0 of the reset enable register lets a reset
 * arriving over the link reset this Bedrock.
 */
#define BEDR_NI_PORT_RESET	(BEDR_NIBASE + 0x000008)
#define BEDR_NI_RESET_ACTION	0x01
#define BEDR_NI_RESET_LOCAL	0x04
#define BEDR_NI_RESET_ENABLE	(BEDR_NIBASE + 0x000010)
#define BEDR_NI_RESET_OK	0x01

#endif /* _ASM_SN_SN1_BEDROCK_H */
