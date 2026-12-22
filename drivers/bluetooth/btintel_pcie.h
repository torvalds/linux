/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *
 *  Bluetooth support for Intel PCIe devices
 *
 *  Copyright (C) 2024  Intel Corporation
 */

#include "btintel_pcie_debug.h"

/* Control and Status Register(BTINTEL_PCIE_CSR) */
#define BTINTEL_PCIE_CSR_BASE			(0x000)
#define BTINTEL_PCIE_CSR_FUNC_CTRL_REG		(BTINTEL_PCIE_CSR_BASE + 0x024)
#define BTINTEL_PCIE_CSR_HW_REV_REG		(BTINTEL_PCIE_CSR_BASE + 0x028)
#define BTINTEL_PCIE_CSR_FUNC_SCRATCH_CSR	(BTINTEL_PCIE_CSR_BASE + 0x02C)
#define BTINTEL_PCIE_CSR_RF_ID_REG		(BTINTEL_PCIE_CSR_BASE + 0x09C)
#define BTINTEL_PCIE_CSR_BOOT_STAGE_REG		(BTINTEL_PCIE_CSR_BASE + 0x108)
#define BTINTEL_PCIE_CSR_IPC_CONTROL_REG	(BTINTEL_PCIE_CSR_BASE + 0x10C)
#define BTINTEL_PCIE_CSR_IPC_STATUS_REG		(BTINTEL_PCIE_CSR_BASE + 0x110)
#define BTINTEL_PCIE_CSR_IPC_SLEEP_CTL_REG	(BTINTEL_PCIE_CSR_BASE + 0x114)
#define BTINTEL_PCIE_CSR_CI_ADDR_LSB_REG	(BTINTEL_PCIE_CSR_BASE + 0x118)
#define BTINTEL_PCIE_CSR_CI_ADDR_MSB_REG	(BTINTEL_PCIE_CSR_BASE + 0x11C)
#define BTINTEL_PCIE_CSR_IMG_RESPONSE_REG	(BTINTEL_PCIE_CSR_BASE + 0x12C)
#define BTINTEL_PCIE_CSR_IPC_DOORBELL_VEC_REG	(BTINTEL_PCIE_CSR_BASE + 0x130)
#define BTINTEL_PCIE_CSR_MBOX_1_REG		(BTINTEL_PCIE_CSR_BASE + 0x170)
#define BTINTEL_PCIE_CSR_MBOX_2_REG		(BTINTEL_PCIE_CSR_BASE + 0x174)
#define BTINTEL_PCIE_CSR_MBOX_3_REG		(BTINTEL_PCIE_CSR_BASE + 0x178)
#define BTINTEL_PCIE_CSR_MBOX_4_REG		(BTINTEL_PCIE_CSR_BASE + 0x17C)
#define BTINTEL_PCIE_CSR_MBOX_STATUS_REG	(BTINTEL_PCIE_CSR_BASE + 0x180)
#define BTINTEL_PCIE_CSR_RESET_DEBUG_AD	(BTINTEL_PCIE_CSR_BASE + 0x220)
#define BTINTEL_PCIE_PRPH_DEV_ADDR_REG		(BTINTEL_PCIE_CSR_BASE + 0x440)
#define BTINTEL_PCIE_PRPH_DEV_WR_REG		(BTINTEL_PCIE_CSR_BASE + 0x454)
#define BTINTEL_PCIE_PRPH_DEV_RD_REG		(BTINTEL_PCIE_CSR_BASE + 0x458)
#define BTINTEL_PCIE_CSR_HBUS_TARG_WRPTR	(BTINTEL_PCIE_CSR_BASE + 0x460)

/* BTINTEL_PCIE_CSR Function Control Register */
#define BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_ENA		(BIT(0))
#define BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_INIT		(BIT(6))
#define BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_INIT		(BIT(7))
#define BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_ACCESS_STS	(BIT(20))
#define BTINTEL_PCIE_CSR_FUNC_CTRL_HW_RFKILL		(BIT(27))

#define BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_ACCESS_REQ	(BIT(21))

#define BTINTEL_PCIE_CSR_FUNC_CTRL_BUS_MASTER_STS	(BIT(28))
#define BTINTEL_PCIE_CSR_FUNC_CTRL_BUS_MASTER_DISCON	(BIT(29))
#define BTINTEL_PCIE_CSR_FUNC_CTRL_SW_RESET		(BIT(31))

/* BTINTEL PCIE CSR IPC Control Register */
#define BTINTEL_PCIE_CSR_IPC_CONTROL_COLLECT_DUMP_REQ	(BIT(6))
#define BTINTEL_PCIE_CSR_IPC_CONTROL_HW_RFKILL		(BIT(7))

/* BTINTEL PCIE CSR IPC Status Register */
#define BTINTEL_PCIE_CSR_IPC_STATUS_HW_RFKILL		(BIT(7))

/* Value for BTINTEL_PCIE_CSR_BOOT_STAGE register */
#define BTINTEL_PCIE_CSR_BOOT_STAGE_ROM		(BIT(0))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_IML		(BIT(1))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_OPFW		(BIT(2))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_ROM_LOCKDOWN	(BIT(10))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_IML_LOCKDOWN	(BIT(11))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_DEVICE_WARNING	(BIT(12))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_ABORT_HANDLER	(BIT(13))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_DEVICE_HALTED	(BIT(14))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_MAC_ACCESS_ON	(BIT(16))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_ALIVE		(BIT(23))
/* Reflects live D-state. Updated by hardware on every D-state transition. */
#define BTINTEL_PCIE_CSR_BOOT_STAGE_D3_STATE_READY	(BIT(24))
#define BTINTEL_PCIE_CSR_BOOT_STAGE_HW_RFKILL_STATE	(BIT(25))

#define BTINTEL_PCIE_CSR_DOORBELL_MBOX_READ_CONFIRM	(BIT(4))

/* Registers for MSI-X */
#define BTINTEL_PCIE_CSR_MSIX_BASE		(0x2000)
#define BTINTEL_PCIE_CSR_MSIX_FH_INT_CAUSES	(BTINTEL_PCIE_CSR_MSIX_BASE + 0x0800)
#define BTINTEL_PCIE_CSR_MSIX_FH_INT_MASK	(BTINTEL_PCIE_CSR_MSIX_BASE + 0x0804)
#define BTINTEL_PCIE_CSR_MSIX_HW_INT_CAUSES	(BTINTEL_PCIE_CSR_MSIX_BASE + 0x0808)
#define BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK	(BTINTEL_PCIE_CSR_MSIX_BASE + 0x080C)
#define BTINTEL_PCIE_CSR_MSIX_AUTOMASK_ST	(BTINTEL_PCIE_CSR_MSIX_BASE + 0x0810)
#define BTINTEL_PCIE_CSR_MSIX_AUTOMASK_EN	(BTINTEL_PCIE_CSR_MSIX_BASE + 0x0814)
#define BTINTEL_PCIE_CSR_MSIX_IVAR_BASE		(BTINTEL_PCIE_CSR_MSIX_BASE + 0x0880)
#define BTINTEL_PCIE_CSR_MSIX_IVAR(cause)	(BTINTEL_PCIE_CSR_MSIX_IVAR_BASE + (cause))

/* IOSF Debug Register */
#define BTINTEL_PCIE_DBGC_BASE_ADDR			(0xf3800300)
#define BTINTEL_PCIE_DBGC_CUR_DBGBUFF_STATUS		(BTINTEL_PCIE_DBGC_BASE_ADDR + 0x1C)
#define BTINTEL_PCIE_DBGC_DBGBUFF_WRAP_ARND		(BTINTEL_PCIE_DBGC_BASE_ADDR + 0x2C)

#define BTINTEL_PCIE_DBGC_BASE_ADDR_SCP			(0xf0d5d400)
#define BTINTEL_PCIE_DBGC_CUR_DBGBUFF_STATUS_SCP	(BTINTEL_PCIE_DBGC_BASE_ADDR_SCP + 0x1C)
#define BTINTEL_PCIE_DBGC_DBGBUFF_WRAP_ARND_SCP		(BTINTEL_PCIE_DBGC_BASE_ADDR_SCP + 0x2C)
#define BTINTEL_PCIE_DBGC_ALLOCATION_OFFSET		0x100

/* Upper bound for device-supplied debug-region sizes. */
#define BTINTEL_PCIE_REGION_MAX_SIZE		(1 * 1024 * 1024)
#define BTINTEL_PCIE_DBG_IDX_BIT_MASK		0x0F
#define BTINTEL_PCIE_DBGC_DBG_BUF_IDX(data)	(((data) >> 24) & BTINTEL_PCIE_DBG_IDX_BIT_MASK)
#define BTINTEL_PCIE_DBG_OFFSET_BIT_MASK	0xFFFFFF

#define BTINTEL_PCIE_TARGET_ACCESS_FRAG_OFFSET	4

/* The DRAM buffer count, each buffer size, and
 * fragment buffer size
 */
#define BTINTEL_PCIE_DBGC_BUFFER_COUNT		16
#define BTINTEL_PCIE_DBGC_BUFFER_SIZE		(256 * 1024) /* 256 KB */

#define BTINTEL_PCIE_DBGC_FRAG_VERSION		1
#define BTINTEL_PCIE_DBGC_FRAG_BUFFER_COUNT	BTINTEL_PCIE_DBGC_BUFFER_COUNT

/* Magic number(4), version(4), size of payload length(4) */
#define BTINTEL_PCIE_DBGC_FRAG_HEADER_SIZE	12

/* Num of alloc Dbg buff (4) + (LSB(4), MSB(4), Size(4)) for each buffer */
#define BTINTEL_PCIE_DBGC_FRAG_PAYLOAD_SIZE	196

/* dbg_output_mode values for the context info.
 *   BTINTEL_PCIE_DRAM: firmware writes traces to host DRAM DBGC buffers.
 *   BTINTEL_PCIE_WIFI_DBGC: firmware forwards traces to the WiFi DBGC; the
 *   host does NOT need to allocate DBGC fragment/data buffers and must
 *   publish dbgc_addr/size as 0 in the context info.
 *
 * Encoding of BTINTEL_PCIE_WIFI_DBGC (0x06):
 *   Bit[0] DBGC O/P  : 0 = SRAM (don't care, DBGI selected)
 *   Bit[1] DBGC I/P  : 1 = DBGI
 *   Bits[2:3] DBGI O/P : 01 = WiFi DBGC
 */
#define BTINTEL_PCIE_DRAM	0x01
#define BTINTEL_PCIE_FW_MON_MODE_DRAM	0x02
#define BTINTEL_PCIE_WIFI_DBGC	0x06

#define BTINTEL_PCIE_MDBGC_FRAG_VERSION		2

#define BTINTEL_PCIE_MDBGC_ALLOCATIONID_1		0
#define BTINTEL_PCIE_MDBGC_ALLOCATIONID_2		1
#define BTINTEL_PCIE_MDBGC_ALLOCATIONID_3		2

#define BTINTEL_PCIE_DEVICE_ID_WCL_BZRI		0x4D76
#define BTINTEL_PCIE_DEVICE_ID_LNL_BZRI		0xA876
#define BTINTEL_PCIE_DEVICE_ID_NVL_S_SCP2	0x6E74
#define BTINTEL_PCIE_DEVICE_ID_NVL_Hx_SCP2	0xD346
#define BTINTEL_PCIE_DEVICE_ID_PTL_FMP2		0xE476
#define BTINTEL_PCIE_DEVICE_ID_DRACO_0		0x2731
#define BTINTEL_PCIE_DEVICE_ID_DRACO_1		0x2732
#define BTINTEL_PCIE_DEVICE_ID_TTL_SCP2		0x9329

/* Extended context information */
#define BTINTEL_PCIE_EXTCTXT_INFO_VER		0xA00A
#define BTINTEL_PCIE_PAGING_TYPE		0x0081
#define BTINTEL_PCIE_PAGING_NUM_PAGES		256
#define BTINTEL_PCIE_PAGING_PAGE_SIZE		(4 * 1024)

#define BTINTEL_PCIE_SUBSYSTEM_ID_PEP	0x0012

#define BTINTEL_PCIE_TOP_RESET_DBG_RESET_REG		0x0AAAFFFF
#define BTINTEL_PCIE_CSR_FUNC_SCRATCH_TOP_SILENT_RESET	BIT(9)
#define BTINTEL_PCIE_SCU_CORE_IDLE_SET			0x0000000F
#define BTINTEL_PCIE_SCU_CORE_IDLE_RESET		0x0000000E

/* Causes for the FH register interrupts */
enum msix_fh_int_causes {
	BTINTEL_PCIE_MSIX_FH_INT_CAUSES_0	= BIT(0),	/* cause 0 */
	BTINTEL_PCIE_MSIX_FH_INT_CAUSES_1	= BIT(1),	/* cause 1 */
};

/* Causes for the HW register interrupts */
enum msix_hw_int_causes {
	BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP0	= BIT(0),	/* cause 32 */
	BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP1	= BIT(1),	/* cause 33 */
	BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP2	= BIT(2),	/* cause 34 */
	BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HWEXP	= BIT(3),	/* cause 35 */
	BTINTEL_PCIE_MSIX_HW_INT_CAUSES_FWTRIG	= BIT(5),	/* cause 37 */
	BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HW_RFKILL	= BIT(7),	/* cause 39 */
};

/* PCIe device states
 * Host-Device interface is active
 * Host-Device interface is inactive(as reflected by IPC_SLEEP_CONTROL_CSR_AD)
 * Host-Device interface is inactive(as reflected by IPC_SLEEP_CONTROL_CSR_AD)
 */
enum {
	BTINTEL_PCIE_STATE_D0 = 0,
	BTINTEL_PCIE_STATE_D3_HOT = 2,
	BTINTEL_PCIE_STATE_D3_COLD = 3,
};

enum {
	BTINTEL_PCIE_CORE_HALTED,
	BTINTEL_PCIE_COREDUMP_INPROGRESS,
	BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS,
	BTINTEL_PCIE_USER_TRIGGERED_DUMP,
	BTINTEL_PCIE_RECOVERY_IN_PROGRESS,
	BTINTEL_PCIE_HWRFKILL_ON,
	BTINTEL_PCIE_HW_RFKILL_STATE_CHECK,
	BTINTEL_PCIE_SETUP_DONE,
	BTINTEL_PCIE_MAIL_BOX_INTR,
	BTINTEL_PCIE_FATAL_ERR_POST_SETUP_PENDING,
	BTINTEL_PCIE_REMOVING,
	BTINTEL_PCIE_TOP_RESET,
	BTINTEL_PCIE_PLDR_RETRY,
	BTINTEL_PCIE_SETUP_FAILED,
	BTINTEL_PCIE_MBOX_TOP_RESET,
	BTINTEL_PCIE_MBOX_TOP_RESET_FAILED,
	BTINTEL_PCIE_TOP_RESET_MBOX1_PENDING,
	BTINTEL_PCIE_REC_TOP_RESET_PENDING,
	BTINTEL_PCIE_REC_WIFI_PLDR_PENDING,
};

enum btintel_pcie_tlv_type {
	BTINTEL_CNVI_BT,
	BTINTEL_WRITE_PTR,
	BTINTEL_WRAP_CTR,
	BTINTEL_TRIGGER_REASON,
	BTINTEL_FW_SHA,
	BTINTEL_CNVR_TOP,
	BTINTEL_CNVI_TOP,
	BTINTEL_DUMP_TIME,
	BTINTEL_FW_BUILD,
	BTINTEL_VENDOR,
	BTINTEL_DRIVER,
	BTINTEL_EVENT_TYPE,
	BTINTEL_EVENT_ID
};

/* causes for the MBOX interrupts */
enum msix_mbox_int_causes {
	BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX1 = BIT(0), /* cause MBOX1 */
	BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX2 = BIT(1), /* cause MBOX2 */
	BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX3 = BIT(2), /* cause MBOX3 */
	BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX4 = BIT(3), /* cause MBOX4 */
};

enum btintel_pcie_reset_type {
	BTINTEL_PCIE_IOSF_PRR_FLR = 0,
	BTINTEL_PCIE_IOSF_PRR_PLDR = 1,
	BTINTEL_PCIE_IOSF_TOP_RESET = 2,
};

enum btintel_pcie_mbox1_msg {
	BTINTEL_PCIE_NO_USE = 0,
	BTINTEL_PCIE_TOP_SILENT_RESET = 1,
	BTINTEL_PCIE_SB_AUDIO_DEVICE_REPORT = 2,
	BTINTEL_PCIE_BUILD_SPECIFIC_RESOURCES_MAPPING = 3,
	BTINTEL_PCIE_CNVI_SCU_REG_MAIN_FSM_STICKY = 0xC08,
	BTINTEL_PCIE_LAST_MESSAGE = 0xFFF,
};

enum btintel_pcie_mbox2_msg {
	BTINTEL_PCIE_TOP_RESET_WIFI_REQUEST = 257, /* 0x101 */
	BTINTEL_PCIE_TOP_RESET_WIFI_ACK = 513, /* 0x201 */
	BTINTEL_PCIE_TOP_RESET_WIFI_NACK = 514, /* 0x202 */
	BTINTEL_PCIE_TOP_RESET_WIFI_REQ_ROLE_SWITCH = 515, /* 0x203 */
	BTINTEL_PCIE_TOP_RESET_WIFI_NO_RESPONSE = 771, /* 0x303 */
	BTINTEL_PCIE_TOP_RESET_WIFI_RESPONSE_INVALID = 4095, /* 0xFFF */
};

#define BTINTEL_PCIE_MSIX_NON_AUTO_CLEAR_CAUSE	BIT(7)

/* Minimum and Maximum number of MSI-X Vector
 * Intel Bluetooth PCIe support only 1 vector
 */
#define BTINTEL_PCIE_MSIX_VEC_MAX	1
#define BTINTEL_PCIE_MSIX_VEC_MIN	1

/* Default poll time for MAC access during init */
#define BTINTEL_DEFAULT_MAC_ACCESS_TIMEOUT_US	200000

/* Minimum interval (in seconds) between user and firmware triggered dumps */
#define BTINTEL_PCIE_DBG_DUMP_COLLECT_MIN_INTERVAL_SEC	1

/* Time (in seconds) to wait for FW to answer a DBGC flush doorbell; an
 * unanswered doorbell is treated as missed and the dump is collected directly.
 */
#define BTINTEL_PCIE_USER_DUMP_TIMEOUT_SEC		1

/* Default interrupt timeout in msec */
#define BTINTEL_DEFAULT_INTR_TIMEOUT_MS	3000

#define BTINTEL_PCIE_DX_TRANSITION_MAX_RETRIES	3

/* HW rfkill interrupt timeout */
#define BTINTEL_PCIE_HW_RFKILL_INTERRUPT_TIMEOUT	200

/* HW rfkill check timeout */
#define BTINTEL_PCIE_HW_RFKILL_DELAY			1000

/* The number of descriptors in TX queues */
#define BTINTEL_PCIE_TX_DESCS_COUNT	32

/* The number of descriptors in RX queues */
#define BTINTEL_PCIE_RX_DESCS_COUNT	64

/* Number of Queue for TX and RX
 * It indicates the index of the IA(Index Array)
 */
enum {
	BTINTEL_PCIE_TXQ_NUM = 0,
	BTINTEL_PCIE_RXQ_NUM = 1,
	BTINTEL_PCIE_NUM_QUEUES = 2,
};

/* The size of DMA buffer for TX and RX in bytes */
#define BTINTEL_PCIE_BUFFER_SIZE	4096

#define BTINTEL_PCIE_TX_WAIT_TIMEOUT_MS		500

/* Doorbell vector for TFD */
#define BTINTEL_PCIE_TX_DB_VEC	0

/* Doorbell vector for FRBD */
#define BTINTEL_PCIE_RX_DB_VEC	513

/* RBD buffer size mapping */
#define BTINTEL_PCIE_RBD_SIZE_4K	0x04

#define BTINTEL_PCIE_TLV_TYPE_EXCEPTION_DUMP_ADDRESS  0x04
#define BTINTEL_PCIE_TLV_TYPE_DCCM_MEM_ADDRESS        0x05
#define BTINTEL_PCIE_TLV_TYPE_SDS_MEM_ADDRESS         0x06
#define BTINTEL_PCIE_TLV_TYPE_ECL_MEM_ADDRESS         0x07
#define BTINTEL_PCIE_TLV_TYPE_SMEM_ADDRESS	      0x08

/*
 * Extended context info size, written to ctx_info.ext_size
 * bits[0:15] - extended context info size in bytes
 * bits[16:29] - reserved
 * bit[30] - blocking_mode
 * bit[31] - valid
 */
#define BTINTEL_PCIE_EXT_CI_SIZE_MASK		GENMASK(15, 0)
#define BTINTEL_PCIE_EXT_CI_BLOCKING_MODE	BIT(30)
#define BTINTEL_PCIE_EXT_CI_VALID		BIT(31)

/*
 * Struct for Context Information (v2)
 *
 * All members are write-only for host and read-only for device.
 *
 * @version: Version of context information
 * @size: Size of context information
 * @config: Config with which host wants peripheral to execute
 *	Subset of capability register published by device
 * @addr_tr_hia: Address of TR Head Index Array
 * @addr_tr_tia: Address of TR Tail Index Array
 * @addr_cr_hia: Address of CR Head Index Array
 * @addr_cr_tia: Address of CR Tail Index Array
 * @num_tr_ia: Number of entries in TR Index Arrays
 * @num_cr_ia: Number of entries in CR Index Arrays
 * @rbd_siz: RBD Size { 0x4=4K }
 * @addr_tfdq: Address of TFD Queue(tx)
 * @addr_urbdq0: Address of URBD Queue(tx)
 * @num_tfdq: Number of TFD in TFD Queue(tx)
 * @num_urbdq0: Number of URBD in URBD Queue(tx)
 * @tfdq_db_vec: Queue number of TFD
 * @urbdq0_db_vec: Queue number of URBD
 * @addr_frbdq: Address of FRBD Queue(rx)
 * @addr_urbdq1: Address of URBD Queue(rx)
 * @num_frbdq: Number of FRBD in FRBD Queue(rx)
 * @frbdq_db_vec: Queue number of FRBD
 * @num_urbdq1: Number of URBD in URBD Queue(rx)
 * @urbdq_db_vec: Queue number of URBDQ1
 * @tr_msi_vec: Transfer Ring MSI-X Vector
 * @cr_msi_vec: Completion Ring MSI-X Vector
 * @dbgc_addr: DBGC first fragment address
 * @dbgc_size: DBGC buffer size
 * @early_enable: Enarly debug enable
 * @dbg_output_mode: Debug output mode
 *	Bit[4] DBGC O/P { 0=SRAM, 1=DRAM(not relevant for NPK) }
 *	Bit[5] DBGC I/P { 0=BDBG, 1=DBGI }
 *	Bits[6:7] DBGI O/P(relevant if bit[5] = 1)
 *	 0=BT DBGC, 1=WiFi DBGC, 2=NPK }
 * @dbg_preset: Debug preset
 * @ext_addr: Address of context information extension
 * @ext_size: Size of context information extension, with the blocking
 *	mode and valid bits (see BTINTEL_PCIE_EXT_CI_*)
 *
 * Total 38 DWords
 */
struct ctx_info {
	u16	version;
	u16	size;
	u32	config;
	u32	reserved_dw02;
	u32	reserved_dw03;
	u64	addr_tr_hia;
	u64	addr_tr_tia;
	u64	addr_cr_hia;
	u64	addr_cr_tia;
	u16	num_tr_ia;
	u16	num_cr_ia;
	u32	rbd_size:4,
		reserved_dw13:28;
	u64	addr_tfdq;
	u64	addr_urbdq0;
	u16	num_tfdq;
	u16	num_urbdq0;
	u16	tfdq_db_vec;
	u16	urbdq0_db_vec;
	u64	addr_frbdq;
	u64	addr_urbdq1;
	u16	num_frbdq;
	u16	frbdq_db_vec;
	u16	num_urbdq1;
	u16	urbdq_db_vec;
	u16	tr_msi_vec;
	u16	cr_msi_vec;
	u32	reserved_dw27;
	u64	dbgc_addr;
	u32	dbgc_size;
	u32	early_enable:1,
		reserved_dw31:3,
		dbg_output_mode:4,
		dbg_preset:8,
		reserved2_dw31:16;
	u64	ext_addr;
	u32	ext_size;
	u32	test_param;
	u32	reserved_dw36;
	u32	reserved_dw37;
} __packed;

/* Transfer Descriptor for TX
 * @type: Not in use. Set to 0x0
 * @size: Size of data in the buffer
 * @addr: DMA Address of buffer
 */
struct tfd {
	u8	type;
	u16	size;
	u8	reserved;
	u64	addr;
	u32	reserved1;
} __packed;

/* URB Descriptor for TX
 * @tfd_index: Index of TFD in TFDQ + 1
 * @num_txq: Queue index of TFD Queue
 * @cmpl_count: Completion count. Always 0x01
 * @immediate_cmpl: Immediate completion flag: Always 0x01
 */
struct urbd0 {
	u32	tfd_index:16,
		num_txq:8,
		cmpl_count:4,
		reserved:3,
		immediate_cmpl:1;
} __packed;

/* FRB Descriptor for RX
 * @tag: RX buffer tag (index of RX buffer queue)
 * @addr: Address of buffer
 */
struct frbd {
	u32	tag:16,
		reserved:16;
	u32	reserved2;
	u64	addr;
} __packed;

/* URB Descriptor for RX
 * @frbd_tag: Tag from FRBD
 * @status: Status
 */
struct urbd1 {
	u32	frbd_tag:16,
		status:1,
		reserved:14,
		fixed:1;
} __packed;

/* RFH header in RX packet
 * @packet_len: Length of the data in the buffer
 * @rxq: RX Queue number
 * @cmd_id: Command ID. Not in Use
 */
struct rfh_hdr {
	u64	packet_len:16,
		rxq:6,
		reserved:10,
		cmd_id:16,
		reserved1:16;
} __packed;

/* Internal data buffer
 * @data: pointer to the data buffer
 * @p_addr: physical address of data buffer
 */
struct data_buf {
	u8		*data;
	dma_addr_t	data_p_addr;
};

/* Index Array */
struct ia {
	dma_addr_t	tr_hia_p_addr;
	u16		*tr_hia;
	dma_addr_t	tr_tia_p_addr;
	u16		*tr_tia;
	dma_addr_t	cr_hia_p_addr;
	u16		*cr_hia;
	dma_addr_t	cr_tia_p_addr;
	u16		*cr_tia;
};

/* Structure for TX Queue
 * @count: Number of descriptors
 * @tfds: Array of TFD
 * @urbd0s: Array of URBD0
 * @buf: Array of data_buf structure
 */
struct txq {
	u16		count;

	dma_addr_t	tfds_p_addr;
	struct tfd	*tfds;

	dma_addr_t	urbd0s_p_addr;
	struct urbd0	*urbd0s;

	dma_addr_t	buf_p_addr;
	void		*buf_v_addr;
	struct data_buf	*bufs;
};

/* Structure for RX Queue
 * @count: Number of descriptors
 * @frbds: Array of FRBD
 * @urbd1s: Array of URBD1
 * @buf: Array of data_buf structure
 */
struct rxq {
	u16		count;

	dma_addr_t	frbds_p_addr;
	struct frbd	*frbds;

	dma_addr_t	urbd1s_p_addr;
	struct urbd1	*urbd1s;

	dma_addr_t	buf_p_addr;
	void		*buf_v_addr;
	struct data_buf	*bufs;
};

/* Structure for DRAM Buffer
 * @count: Number of descriptors
 * @buf: Array of data_buf structure
 */
struct btintel_pcie_dbgc {
	u16		count;
	u32		buf_size;

	void		*frag_v_addr;
	dma_addr_t	frag_p_addr;
	u16		frag_size;

	dma_addr_t	buf_p_addr;
	void		*buf_v_addr;
	struct data_buf *bufs;
};

struct btintel_pcie_mdbgc {
	u32		buf1_count;
	u32		buf1_size;
	u32		buf2_count;
	u32		buf2_size;
	u32		buf3_count;
	u32		buf3_size;

	void		*frag_v_addr;
	dma_addr_t	frag_p_addr;
	u32		frag_size;

	dma_addr_t	buf1_p_addr;
	void		*buf1_v_addr;
	dma_addr_t	buf2_p_addr;
	void		*buf2_v_addr;
	dma_addr_t	buf3_p_addr;
	void		*buf3_v_addr;
	struct data_buf *buf1;
	struct data_buf *buf2;
	struct data_buf *buf3;
};

/* DBGC buffer set resolved from a YoYo allocation ID */
struct btintel_pcie_dbgc_buf_set {
	struct data_buf	*bufs;
	u8		count;
	u32		buf_size;
	u8		allocation_id;
};

struct btintel_pcie_dump_mem_info {
	u32	exception_dump_addr;
	u32	exception_dump_len;
	u32	dccm_addr_start;
	u32	dccm_size;
	u32	sds_fixed_rom_addr_start;
	u32	sds_fixed_rom_size;
	u32	sds_start_addr_start;
	u32	sds_start_size;
	u32	sds_iosf_data_addr_start;
	u32	sds_iosf_data_size;
	u32	ecl_addr_start;
	u32	ecl_size;
	u32	smem_addr_start;
	u32	smem_size;
};

struct btintel_pcie_mbox {
	u32 mbox_flags;
	u32 mbox_status;
	u32 mbox1;
	u32 mbox2;
	u32 mbox3;
	u32 mbox4;
};

struct btintel_pcie_dump_header {
	const char	*driver_name;
	u32		cnvi_top;
	u32		cnvr_top;
	u16		fw_timestamp;
	u8		fw_build_type;
	u32		fw_build_num;
	u32		fw_sha;
	u32		cnvi_bt;
	u32		write_ptr;
	u32		wrap_ctr;
	u16		trigger_reason;
	u32		yoyo_timepoint;
	int		state;
};

/* Per-fragment range descriptor for dump regions.
 * Binary-compatible with iwl_fw_ini_error_dump_range.
 */
struct btintel_pcie_dump_range {
	__le32	range_data_size;
	union {
		__le32	internal_base_addr;
		__le64	dram_base_addr;
		__le32	page_num;
	};
	__le32	data[];
} __packed;

/*
 * INI region types for ini_dump_data.type field.
 * The unified decoder dispatches parsing logic based on these values.
 */
#define BTINTEL_PCIE_INI_REGION_INTERNAL_BUFFER	2
#define BTINTEL_PCIE_INI_REGION_DRAM_BUFFER	3
#define BTINTEL_PCIE_INI_REGION_DEVICE_MEMORY	9

/*
 * INI (Intel INI debug infrastructure) style dump data TLV - wraps each dump
 * region. INI is the iwlwifi firmware debug format used by the unified decoder.
 * Compatible with iwl_fw_ini_error_dump_data.
 */
struct btintel_pcie_ini_dump_data {
	u8	type;
	u8	sub_type;
	u8	sub_type_ver;
	u8	reserved;
	__le32	len;
	u8	data[];
} __packed;

/*
 * INI-style region dump header.
 * Compatible with iwl_fw_ini_error_dump_header.
 */
#define BTINTEL_PCIE_INI_MAX_NAME	32
#define BTINTEL_PCIE_INI_DUMP_VER	1

struct btintel_pcie_ini_dump_header {
	__le32	version;
	__le32	region_id;
	__le32	num_of_ranges;
	__le32	name_len;
	u8	name[BTINTEL_PCIE_INI_MAX_NAME];
};

/*
 * INI-style monitor dump - region header + monitor state.
 * Compatible with iwl_fw_ini_monitor_dump.
 */
struct btintel_pcie_ini_monitor_dump {
	struct btintel_pcie_ini_dump_header header;
	__le32	write_ptr;
	__le32	cycle_cnt;
	__le32	cur_frag;
	u8	data[];
} __packed;

/* Linked list entry for modular dump collection */
struct btintel_pcie_dump_entry {
	struct list_head	list;
	u32			size;
	u8			data[];
};

/* File-level header for coredump output.
 * Compatible with iwl_fw_ini_dump_file_hdr.
 * Uses IWL_FW_INI_ERROR_DUMP_BARKER (0x14789633) for decoder compatibility.
 */
#define BTINTEL_PCIE_INI_ERROR_DUMP_BARKER	0x14789633

struct btintel_pcie_dump_file_hdr {
	__le32	barker;
	__le32	file_len;
} __packed;

/*
 * Legacy-style dump data wrapper for dump info TLV.
 * Compatible with iwl_fw_error_dump_data.
 * Used only for the dump info entry (type=BTINTEL_PCIE_INI_DUMP_INFO_TYPE).
 */
struct btintel_pcie_error_dump_data {
	__le32	type;
	__le32	len;
	u8	data[];
} __packed;

/* Use bit 31 as dump info type, matching IWL_INI_DUMP_INFO_TYPE */
#define BTINTEL_PCIE_INI_DUMP_INFO_TYPE	BIT(31)

/* Time point values matching iwl_fw_ini_time_point for fwdump parser */
#define BTINTEL_PCIE_TIME_POINT_FW_ASSERT	4
#define BTINTEL_PCIE_TIME_POINT_FW_RSP_OR_NOTIF	8
#define BTINTEL_PCIE_TIME_POINT_USER_TRIGGER	9
#define BTINTEL_PCIE_TIME_POINT_HOST_D3_START	16

/*
 * Dump info struct - single TLV containing all metadata.
 * Compatible with iwl_fw_ini_dump_info.
 * Packs all device/firmware info that the decoder needs.
 */
struct btintel_pcie_ini_dump_info {
	__le32	version;
	__le32	time_point;
	__le32	trigger_reason;
	__le32	external_cfg_state;
	__le32	ver_type;
	__le32	ver_subtype;
	__le32	hw_step;
	__le32	hw_type;
	__le32	rf_id_flavor;
	__le32	rf_id_dash;
	__le32	rf_id_step;
	__le32	rf_id_type;
	__le32	lmac_major;
	__le32	lmac_minor;
	__le32	umac_major;
	__le32	umac_minor;
	__le32	fw_mon_mode;
	__le64	regions_mask;
	__le32	build_tag_len;
	u8	build_tag[64];
	__le32	num_of_cfg_names;
	/* no cfg_names for BT - keep zero-length */
} __packed;

/* TLV describing the paged DRAM table
 * @type: The TLV id
 * @len_dw: The TLV payload length in dwords
 * @high: The MSB of the paged DRAM table address
 * @low: The LSB of the paged DRAM table address
 * @size: The size of the paged DRAM table in bytes
 */
struct btintel_pcie_paging_tlv {
	__le16	type;
	__le16	len_dw;
	__le32	high;
	__le32	low;
	__le32	size;
} __packed;

/* Extended context info, pointed to by ctx_info.ext_addr
 * @version: The extended context info version
 * @size_dw: The size of all the TLVs that follow in dwords
 * @paging: The paging TLV
 */
struct btintel_pcie_ext_ctxt {
	__le16	version;
	__le16	size_dw;
	struct btintel_pcie_paging_tlv paging;
} __packed;

/* Paged DRAM table
 * @num_of_pages: Total number of pages allocated in host DRAM
 * @bytes_per_page: Size of each page in bytes
 * @pages: DMA address of each page
 */
struct btintel_pcie_page_table {
	__le32 num_of_pages;
	__le32 bytes_per_page;
	struct {
		__le32 addr_high;
		__le32 addr_low;
	} pages[BTINTEL_PCIE_PAGING_NUM_PAGES];
} __packed;

/* struct btintel_pcie_data
 * @pdev: pci device
 * @hdev: hdev device
 * @flags: driver state
 * @irq_lock: spinlock for MSI-X
 * @hci_rx_lock: spinlock for HCI RX flow
 * @ipc_lock: protects IPC control writes and the rfkill wait state
 * @reset_gate_lock: orders reset requests against the setup() entry
 * @base_addr: pci base address (from BAR)
 * @msix_entries: array of MSI-X entries
 * @msix_enabled: true if MSI-X is enabled;
 * @alloc_vecs: number of interrupt vectors allocated
 * @def_irq: default irq for all causes
 * @fh_init_mask: initial unmasked rxq causes
 * @hw_init_mask: initial unmaksed hw causes
 * @boot_stage_cache: cached value of boot stage register
 * @img_resp_cache: cached value of image response register
 * @dbg_path_cache: cached debug output routing mode (BT DRAM or WiFi DBGC)
 * @log_mask: runtime diagnostic logging mask loaded from LOG_MASK in the
 *	debug INI file (alive interrupt and Sx logging are enabled by default)
 * @fatal_err: fatal-error injection testmode state
 * @cnvi: CNVi register value
 * @cnvr: CNVr register value
 * @gp0_received: condition for gp0 interrupt
 * @gp0_wait_q: wait_q for gp0 interrupt
 * @tx_wait_done: condition for tx interrupt
 * @tx_wait_q: wait_q for tx interrupt
 * @rfkill_wait_done: condition for HW rfkill GP2 interrupt
 * @rfkill_wait_state: requested HW rfkill transition (set or clear)
 *	being waited on, used to validate the GP2 acknowledgment
 * @rfkill_wait_q: wait_q for HW rfkill GP2 interrupt
 * @rfkill_doorbell_lock: serializes HW rfkill doorbell transitions
 * @workqueue: workqueue for RX work
 * @rx_skb_q: SKB queue for RX packet
 * @rx_work: RX work struct to process the RX packet in @rx_skb_q
 * @dump_workqueue: dedicated ordered workqueue serializing the coredump,
 *	hardware exception, and firmware-trigger dump workers
 * @coredump_work: work struct for DRAM trace coredump collection
 * @hwexp_work: work struct for hardware exception event read
 * @fwtrigger_work: work struct for firmware-triggered diagnostic event read
 * @dma_pool: DMA pool for descriptors, index array and ci
 * @dma_p_addr: DMA address for pool
 * @dma_v_addr: address of pool
 * @ci_p_addr: DMA address for CI struct
 * @ci: CI struct
 * @ia: Index Array struct
 * @txq: TX Queue struct
 * @rxq: RX Queue struct
 * @alive_intr_ctxt: Alive interrupt context
 * @user_dump_tp: Timepoint the pending doorbell request is dumped under
 * @user_dump_wait_q: Woken when the pending doorbell request is consumed
 */
struct btintel_pcie_data {
	struct pci_dev	*pdev;
	struct hci_dev	*hdev;

	unsigned long	flags;
	/* lock used in MSI-X interrupt */
	spinlock_t	irq_lock;
	/* lock to serialize rx events */
	spinlock_t	hci_rx_lock;
	/* lock to serialize IPC control register updates */
	spinlock_t	ipc_lock;
	/* lock to serialize HBUS_TARG_WRPTR writes against the PRPH_DEV_ADDR/
	 * PRPH_DEV_RD target access register pair. Never sleep while held.
	 */
	spinlock_t	dev_mem_lock;
	/* lock to serialize the MAC_ACCESS_REQ get/release sequence together
	 * with the target accesses done under it. Held across sleeping calls.
	 */
	struct mutex	mac_access_lock;
	/* lock to order reset requests against the setup() entry */
	spinlock_t	reset_gate_lock;

	void __iomem	*base_addr;

	struct msix_entry	msix_entries[BTINTEL_PCIE_MSIX_VEC_MAX];
	bool	msix_enabled;
	u32	alloc_vecs;
	u32	def_irq;

	u32	fh_init_mask;
	u32	hw_init_mask;

	u32	boot_stage_cache;
	u32	img_resp_cache;
	u32	dbg_path_cache;
	u32	log_mask;
	bool	enable_yoyo;
	struct btintel_pcie_fatal_err_cfg fatal_err;
	struct btintel_pcie_yoyo_ctx yoyo;

	u32	cnvi;
	u32	cnvr;

	bool	gp0_received;
	wait_queue_head_t	gp0_wait_q;

	bool	tx_wait_done;
	wait_queue_head_t	tx_wait_q;

	bool	rfkill_wait_done;
	bool	rfkill_wait_state;
	wait_queue_head_t	rfkill_wait_q;
	/* serializes HW rfkill doorbell transitions */
	struct mutex	rfkill_doorbell_lock;

	struct workqueue_struct	*workqueue;
	struct sk_buff_head	rx_skb_q;
	struct work_struct	rx_work;
	struct delayed_work	hw_rfkill_work;
	struct work_struct      reset_work;

	struct workqueue_struct	*dump_workqueue;
	struct work_struct	coredump_work;
	struct work_struct	hwexp_work;
	struct work_struct	fwtrigger_work;
	struct work_struct	mbox_work;
	struct delayed_work	user_dump_work;
	struct work_struct	user_dump_req_work;
	u32			user_dump_tp;
	wait_queue_head_t	user_dump_wait_q;

	struct dma_pool	*dma_pool;
	dma_addr_t	dma_p_addr;
	void		*dma_v_addr;

	dma_addr_t	ci_p_addr;
	struct ctx_info	*ci;
	struct ia	ia;
	struct txq	txq;
	struct rxq	rxq;
	u32	alive_intr_ctxt;
	enum btintel_pcie_reset_type	reset_type;
	struct btintel_pcie_dbgc	dbgc;
	struct btintel_pcie_mdbgc	mdbgc;
	struct btintel_pcie_dump_header dmp_hdr;
	u32	debug_evt_addr;
	u32	debug_evt_size;
	dma_addr_t	debug_table_addr;
	u32	debug_table_size;
	struct btintel_pcie_dump_mem_info	dump_info;
	struct btintel_pcie_mbox	mbox;
	atomic64_t	last_dump_jiffies64;

	bool		pcie_alloc_init;
	u32			top_reset_expires;
};

static inline u32 btintel_pcie_rd_reg32(struct btintel_pcie_data *data,
					u32 offset)
{
	return ioread32(data->base_addr + offset);
}

static inline void btintel_pcie_wr_reg8(struct btintel_pcie_data *data,
					u32 offset, u8 val)
{
	iowrite8(val, data->base_addr + offset);
}

static inline void btintel_pcie_wr_reg32(struct btintel_pcie_data *data,
					 u32 offset, u32 val)
{
	iowrite32(val, data->base_addr + offset);
}

static inline void btintel_pcie_set_reg_bits(struct btintel_pcie_data *data,
					     u32 offset, u32 bits)
{
	u32 r;

	r = ioread32(data->base_addr + offset);
	r |= bits;
	iowrite32(r, data->base_addr + offset);
}

static inline void btintel_pcie_clr_reg_bits(struct btintel_pcie_data *data,
					     u32 offset, u32 bits)
{
	u32 r;

	r = ioread32(data->base_addr + offset);
	r &= ~bits;
	iowrite32(r, data->base_addr + offset);
}

/* Caller must hold MAC access. The address/data register pair is accessed
 * under dev_mem_lock so that it neither overlaps a HBUS_TARG_WRPTR write nor
 * interleaves with another reader.
 */
static inline u32 btintel_pcie_rd_dev_mem(struct btintel_pcie_data *data,
					  u32 addr)
{
	u32 val;

	spin_lock(&data->dev_mem_lock);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_PRPH_DEV_ADDR_REG, addr);
	val = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_PRPH_DEV_RD_REG);
	spin_unlock(&data->dev_mem_lock);

	return val;
}

static inline void btintel_pcie_wr_dev_mem(struct btintel_pcie_data *data,
					  u32 addr, u32 val)
{
	spin_lock(&data->dev_mem_lock);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_PRPH_DEV_ADDR_REG, addr);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_PRPH_DEV_WR_REG, val);
	spin_unlock(&data->dev_mem_lock);
}

static inline void btintel_pcie_wr_wrptr(struct btintel_pcie_data *data,
					 u32 val)
{
	spin_lock(&data->dev_mem_lock);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_HBUS_TARG_WRPTR, val);
	spin_unlock(&data->dev_mem_lock);
}
