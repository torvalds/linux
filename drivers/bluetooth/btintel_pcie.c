// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *
 *  Bluetooth support for Intel PCIe devices
 *
 *  Copyright (C) 2024  Intel Corporation
 */

#include <linux/kernel.h>
#include <linux/bitfield.h>
#include <linux/module.h>
#include <linux/firmware.h>
#include <linux/overflow.h>
#include <linux/pci.h>
#include <linux/string.h>
#include <linux/wait.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/acpi.h>
#include <linux/suspend.h>

#include <linux/unaligned.h>
#include <linux/devcoredump.h>
#include <linux/scatterlist.h>

#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>
#include <net/bluetooth/hci_drv.h>

#include "btintel.h"
#include "btintel_pcie.h"

#define VERSION "0.1"

/* Runtime diagnostic logging bits loaded from LOG_MASK in the debug INI. */
#define BTINTEL_PCIE_DUMP_TX		BIT(0)
#define BTINTEL_PCIE_DUMP_RX		BIT(1)
#define BTINTEL_PCIE_LOG_ALIVE_INTR	BIT(2)
#define BTINTEL_PCIE_LOG_SX		BIT(3)
#define BTINTEL_PCIE_LOG_MAC_ACCESS	BIT(4)
#define BTINTEL_PCIE_LOG_TARGET_ACCESS	BIT(5)
#define BTINTEL_PCIE_LOG_MBOX		BIT(6)

#define BTINTEL_PCI_DEVICE(dev, subdev)	\
	.vendor = PCI_VENDOR_ID_INTEL,	\
	.device = (dev),		\
	.subvendor = PCI_ANY_ID,	\
	.subdevice = (subdev),		\
	.driver_data = 0

#define POLL_INTERVAL_US	10

#define BTINTEL_PCIE_DMA_ALIGN_128B	128 /* 128 byte aligned */

/* Intel Bluetooth PCIe device id table */
static const struct pci_device_id btintel_pcie_table[] = {
	/* BlazarI, Wildcat Lake */
	{ BTINTEL_PCI_DEVICE(0x4D76, PCI_ANY_ID) },
	/* BlazarI, Lunar Lake */
	{ BTINTEL_PCI_DEVICE(0xA876, PCI_ANY_ID) },
	/* Scorpious, Panther Lake-H484 */
	{ BTINTEL_PCI_DEVICE(0xE376, PCI_ANY_ID) },
	 /* Scorpious, Panther Lake-H404 */
	{ BTINTEL_PCI_DEVICE(0xE476, PCI_ANY_ID) },
	 /* Scorpious2, Nova Lake-PCD-H */
	{ BTINTEL_PCI_DEVICE(0xD346, PCI_ANY_ID) },
	 /* Scorpious2, Nova Lake-PCD-S */
	{ BTINTEL_PCI_DEVICE(0x6E74, PCI_ANY_ID) },
	 /* Draco */
	{ BTINTEL_PCI_DEVICE(0x2731, PCI_ANY_ID) },
	{ BTINTEL_PCI_DEVICE(0x2732, PCI_ANY_ID) },
	/* Scorpious Peak2 C0, Titan Lake */
	{ BTINTEL_PCI_DEVICE(0x9329, PCI_ANY_ID) },
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, btintel_pcie_table);

struct btintel_pcie_dev_recovery {
	struct list_head list;
	unsigned long flags;
	u8 count;
	time64_t last_error;
	char name[];
};

/* Intel PCIe uses 4 bytes of HCI type instead of 1 byte BT SIG HCI type */
#define BTINTEL_PCIE_HCI_TYPE_LEN	4
#define BTINTEL_PCIE_HCI_CMD_PKT	0x00000001
#define BTINTEL_PCIE_HCI_ACL_PKT	0x00000002
#define BTINTEL_PCIE_HCI_SCO_PKT	0x00000003
#define BTINTEL_PCIE_HCI_EVT_PKT	0x00000004
#define BTINTEL_PCIE_HCI_ISO_PKT	0x00000005

#define BTINTEL_PCIE_MAGIC_NUM	0xA5A5A5A5

#define BTINTEL_PCIE_TRIGGER_REASON_USER_TRIGGER	0x17A2
#define BTINTEL_PCIE_TRIGGER_REASON_D0_EXIT		0x1B94
#define BTINTEL_PCIE_TRIGGER_REASON_FW_SOFT_TRIG	0x1B9E
#define BTINTEL_PCIE_TRIGGER_REASON_FW_ASSERT		0x1E61

/* Wait for the firmware to answer the D3 entry (D3_START) dump doorbell */
#define BTINTEL_PCIE_D3_COREDUMP_TIMEOUT_MS	2000

#define BTINTEL_PCIE_RESET_WINDOW_SECS		5
#define BTINTEL_PCIE_FLR_MAX_RETRY	1
#define BTINTEL_PCIE_RESET_BUSY_RETRIES	25
#define BTINTEL_PCIE_RESET_BUSY_DELAY_MS	20
#define BTINTEL_PCIE_TOP_RESET_INTERVAL_MS	250
#define BTINTEL_PCIE_TOP_RESET_ROLE_SWITCH_MS	5000
#define BTINTEL_PCIE_TOP_RESET_FALLBACK_MS	250

/* Alive interrupt context */
enum {
	BTINTEL_PCIE_ROM,
	BTINTEL_PCIE_FW_DL,
	BTINTEL_PCIE_HCI_RESET,
	BTINTEL_PCIE_INTEL_HCI_RESET1,
	BTINTEL_PCIE_INTEL_HCI_RESET2,
	BTINTEL_PCIE_D0,
	BTINTEL_PCIE_D3
};

enum {
	BTINTEL_PCIE_DSM_SET_RESET_TIMING = 1,
	BTINTEL_PCIE_DSM_GET_RESET_TIMING = 2,
	BTINTEL_PCIE_DSM_BT_PLDR_CONFIG = 3,
	BTINTEL_PCIE_DSM_GET_RESET_TYPE = 4,
	BTINTEL_PCIE_DSM_DYNAMIC_PLDR = 5,
	BTINTEL_PCIE_DSM_GET_RESET_METHOD = 6,
	BTINTEL_PCIE_DSM_SET_PLDR_DELAY = 7,
};

enum btintel_dsm_internal_product_reset_mode {
	BTINTEL_PCIE_DSM_PLDR_MODE_EN_PROD_RESET	= BIT(0),
	BTINTEL_PCIE_DSM_PLDR_MODE_EN_WIFI_FLR		= BIT(1),
	BTINTEL_PCIE_DSM_PLDR_MODE_EN_BT_OFF_ON		= BIT(2),
};

/* Structure for dbgc fragment buffer
 * @buf_addr_lsb: LSB of the buffer's physical address
 * @buf_addr_msb: MSB of the buffer's physical address
 * @buf_size: Total size of the buffer
 */
struct btintel_pcie_dbgc_ctxt_buf {
	u32	buf_addr_lsb;
	u32	buf_addr_msb;
	u32	buf_size;
};

/* Structure for dbgc fragment
 * @magic_num: 0XA5A5A5A5
 * @ver: For Driver-FW compatibility
 * @total_size: Total size of the payload debug info
 * @num_buf: Num of allocated debug bufs
 * @bufs: All buffer's addresses and sizes
 */
struct btintel_pcie_dbgc_ctxt {
	u32	magic_num;
	u32     ver;
	u32     total_size;
	u32     num_buf;
	struct btintel_pcie_dbgc_ctxt_buf bufs[BTINTEL_PCIE_DBGC_BUFFER_COUNT];
};

struct btintel_pcie_mdbgc_ctxt {
	u32     magic_num;
	u32     ver;
	u32     buf1_index;
	u32     buf1_count;
	struct btintel_pcie_dbgc_ctxt_buf buf1[BTINTEL_PCIE_DBGC_BUFFER_COUNT];
	u32     buf2_index;
	u32     buf2_count;
	struct btintel_pcie_dbgc_ctxt_buf buf2[BTINTEL_PCIE_DBGC_BUFFER_COUNT];
	u32     buf3_index;
	u32     buf3_count;
	struct btintel_pcie_dbgc_ctxt_buf buf3[BTINTEL_PCIE_DBGC_BUFFER_COUNT];
};

struct btintel_pcie_trigger_evt {
	u8 type;
	u8 len;
	__le32 addr;
	__le32 size;
} __packed;

struct btintel_pcie_fwtrigger_evt {
	__le32 reserved;
	u8	type; /* Debug Trigger event */
	__le16	len;
	u8	event_type;
	__le16	event_id;
	__le16	reserved2;
} __packed;

static LIST_HEAD(btintel_pcie_recovery_list);
static struct workqueue_struct *btintel_pcie_reset_wq;
static DEFINE_SPINLOCK(btintel_pcie_recovery_lock);

static inline char *btintel_pcie_alivectxt_state2str(u32 alive_intr_ctxt)
{
	switch (alive_intr_ctxt) {
	case BTINTEL_PCIE_ROM:
		return "rom";
	case BTINTEL_PCIE_FW_DL:
		return "fw_dl";
	case BTINTEL_PCIE_D0:
		return "d0";
	case BTINTEL_PCIE_D3:
		return "d3";
	case BTINTEL_PCIE_HCI_RESET:
		return "hci_reset";
	case BTINTEL_PCIE_INTEL_HCI_RESET1:
		return "intel_reset1";
	case BTINTEL_PCIE_INTEL_HCI_RESET2:
		return "intel_reset2";
	default:
		return "unknown";
	}
}

/* Returns hdev name once registered, else the PCI device name so that
 * logs emitted before hci_register_dev() do not show "null".
 */
static const char *btintel_pcie_dev_name(struct btintel_pcie_data *data)
{
	return data->hdev ? data->hdev->name : dev_name(&data->pdev->dev);
}

/* Hex dump with "Bluetooth: <dev>: <tag> " prefix */
static void btintel_pcie_hex_dump(struct btintel_pcie_data *data,
				  const char *tag, const void *buf, size_t len)
{
	char prefix[64];

	snprintf(prefix, sizeof(prefix), "Bluetooth: %s: %s ",
		 btintel_pcie_dev_name(data), tag);
	print_hex_dump(KERN_INFO, prefix, DUMP_PREFIX_OFFSET, 16, 1, buf, len,
		       false);
}

static const char * const btintel_pcie_pkt_type_table[] = {
	[HCI_COMMAND_PKT] = "CMD",
	[HCI_ACLDATA_PKT] = "ACL",
	[HCI_SCODATA_PKT] = "SCO",
	[HCI_EVENT_PKT] = "EVT",
	[HCI_ISODATA_PKT] = "ISO",
};

static const char *btintel_pcie_pkt_type_str(u8 pkt_type)
{
	if (pkt_type < ARRAY_SIZE(btintel_pcie_pkt_type_table) &&
	    btintel_pcie_pkt_type_table[pkt_type])
		return btintel_pcie_pkt_type_table[pkt_type];
	return "UNK";
}

static const char *btintel_pcie_pm_event_str(u32 event)
{
	switch (event) {
	case PM_EVENT_ON:
		return "ON";
	case PM_EVENT_FREEZE:
		return "FREEZE(S4/hibernation prep)";
	case PM_EVENT_SUSPEND:
		return "SUSPEND(S3/S0ix)";
	case PM_EVENT_HIBERNATE:
		return "HIBERNATE(S4)";
	case PM_EVENT_THAW:
		return "THAW";
	case PM_EVENT_RESTORE:
		return "RESTORE";
	case PM_EVENT_RESUME:
		return "RESUME";
	case PM_EVENT_RECOVER:
		return "RECOVER";
	default:
		return "UNKNOWN";
	}
}

/* Returns true when firmware traces are routed to the WiFi DBGC. In that
 * mode the host must not allocate DBGC buffers and must not publish their
 * addresses in the context info.
 */
static inline bool btintel_pcie_dbg_to_wifi(struct btintel_pcie_data *data)
{
	return data->dbg_path_cache != BTINTEL_PCIE_DRAM;
}

/* Helper function to allocate and setup a debug buffer group
 * @data: driver data structure
 * @buf: pointer to data_buf array pointer
 * @p_addr: pointer to physical DMA address
 * @v_addr: pointer to virtual address
 * @frag: pointer to fragment buffer array
 * @buf_index: buffer index (for error messages)
 * @buf_count: number of buffers to allocate
 * @per_buf_size: requested size of one fragment, in bytes
 * @min_buf_size: size of the single fragment to fall back to, in bytes
 * @out_count: receives the number of fragments that were allocated
 * @out_buf_size: receives the fragment size that was allocated
 */
static int btintel_pcie_alloc_dbgc_buf(struct btintel_pcie_data *data,
				       struct data_buf **buf,
				       dma_addr_t *p_addr,
				       void **v_addr,
				       struct btintel_pcie_dbgc_ctxt_buf *frag,
				       u32 buf_index,
				       u32 buf_count,
				       u32 per_buf_size,
				       u32 min_buf_size,
				       u32 *out_count,
				       u32 *out_buf_size)
{
	u32 try_count, try_size;
	struct data_buf *b;
	int i;

	*buf = devm_kcalloc(&data->pdev->dev, buf_count,
			    sizeof(**buf), GFP_KERNEL);
	if (!*buf) {
		BT_ERR("Failed to allocate dbgc buf: %u", buf_index + 1);
		return -ENOMEM;
	}

	try_count = buf_count;
	try_size = per_buf_size;
	*v_addr = dmam_alloc_coherent(&data->pdev->dev,
				      try_count * try_size,
				      p_addr,
				      GFP_KERNEL | __GFP_NOWARN);

	/* All fragments share one DMA allocation. Retry with a single
	 * fragment only if it reduces the total allocation size.
	 */
	if (!*v_addr && min_buf_size && min_buf_size < try_count * try_size) {
		BT_WARN("dbgc buf %u: %u x %u failed, retrying with 1 x %u",
			buf_index + 1, buf_count, per_buf_size, min_buf_size);

		try_count = 1;
		try_size = min_buf_size;
		*v_addr = dmam_alloc_coherent(&data->pdev->dev, try_size,
					      p_addr,
					      GFP_KERNEL | __GFP_NOWARN);
	}

	if (!*v_addr) {
		BT_ERR("Failed to allocate dbgc buf: %u DMA (%u x %u)",
		       buf_index + 1, try_count, try_size);
		return -ENOMEM;
	}

	for (i = 0; i < try_count; i++) {
		b = &(*buf)[i];
		b->data_p_addr = *p_addr + i * try_size;
		b->data = *v_addr + i * try_size;
		frag[i].buf_addr_lsb = lower_32_bits(b->data_p_addr);
		frag[i].buf_addr_msb = upper_32_bits(b->data_p_addr);
		frag[i].buf_size = try_size;
	}

	/* The caller caches these for the firmware and the dump path, which
	 * walks that many fragments of that size; stale request values would
	 * read past the buffer.
	 */
	*out_count = try_count;
	*out_buf_size = try_size;

	BT_INFO("dbgc buf %u allocated: frag_num=%u per_buf_size=%u total_size=%u",
		buf_index + 1, try_count, try_size, try_count * try_size);

	return 0;
}

/* Returns false if YoYo is enabled and @alloc_id is not configured */
static bool btintel_pcie_get_mdbgc_cfg(struct btintel_pcie_data *data,
				       u32 alloc_id, u32 *count, u32 *size,
				       u32 *min_size)
{
	const struct btintel_pcie_buf_alloc *ba;

	ba = btintel_pcie_yoyo_get_buf_alloc(&data->yoyo, alloc_id);
	if (ba) {
		*count = ba->max_num_frags;
		*size = ba->req_buf_size / ba->max_num_frags;
		/* The fallback is one fragment of this size, not a split */
		*min_size = ba->min_buf_size;
		return true;
	}

	if (data->yoyo.enabled)
		return false;

	*count = BTINTEL_PCIE_DBGC_BUFFER_COUNT;
	*size = BTINTEL_PCIE_DBGC_BUFFER_SIZE;
	*min_size = BTINTEL_PCIE_MIN_BUF_SIZE;
	return true;
}

/* This function initializes the memory for MDBGC buffers and formats the
 * DBGC fragment which consists header info and DBGC buffer's LSB, MSB and
 * size as the payload
 */
static int btintel_pcie_setup_mdbgc(struct btintel_pcie_data *data)
{
	struct btintel_pcie_mdbgc_ctxt db_frag;
	u32 frag_size = sizeof(db_frag);
	void *frag_v_addr;
	u32 buf_count, buf_size, min_buf_size;
	int err;

	/* Allocate fragment context structure */
	frag_v_addr = dmam_alloc_coherent(&data->pdev->dev, frag_size,
					  &data->mdbgc.frag_p_addr,
					  GFP_KERNEL | __GFP_NOWARN);
	if (!frag_v_addr) {
		BT_ERR("Failed to allocate mdbgc context");
		return -ENOMEM;
	}

	data->mdbgc.frag_v_addr = frag_v_addr;
	data->mdbgc.frag_size = frag_size;

	/* Initialize fragment header */
	memset(&db_frag, 0, sizeof(db_frag));
	db_frag.magic_num = BTINTEL_PCIE_MAGIC_NUM;
	db_frag.ver = BTINTEL_PCIE_MDBGC_FRAG_VERSION;

	/* Allocate DBGC buffer 1 */
	if (btintel_pcie_get_mdbgc_cfg(data, BTINTEL_PCIE_ALLOC_ID_DBGC1,
				       &buf_count, &buf_size, &min_buf_size)) {
		db_frag.buf1_index = BTINTEL_PCIE_MDBGC_ALLOCATIONID_1;

		err = btintel_pcie_alloc_dbgc_buf(data,
						  &data->mdbgc.buf1,
						  &data->mdbgc.buf1_p_addr,
						  &data->mdbgc.buf1_v_addr,
						  db_frag.buf1,
						  0,
						  buf_count,
						  buf_size,
						  min_buf_size,
						  &data->mdbgc.buf1_count,
						  &data->mdbgc.buf1_size);
		if (err)
			return err;

		db_frag.buf1_count = data->mdbgc.buf1_count;
	}

	/* Allocate DBGC buffer 2 */
	if (btintel_pcie_get_mdbgc_cfg(data, BTINTEL_PCIE_ALLOC_ID_DBGC2,
				       &buf_count, &buf_size, &min_buf_size)) {
		db_frag.buf2_index = BTINTEL_PCIE_MDBGC_ALLOCATIONID_2;

		err = btintel_pcie_alloc_dbgc_buf(data,
						  &data->mdbgc.buf2,
						  &data->mdbgc.buf2_p_addr,
						  &data->mdbgc.buf2_v_addr,
						  db_frag.buf2,
						  1,
						  buf_count,
						  buf_size,
						  min_buf_size,
						  &data->mdbgc.buf2_count,
						  &data->mdbgc.buf2_size);
		if (err)
			return err;

		db_frag.buf2_count = data->mdbgc.buf2_count;
	}

	/* Allocate DBGC buffer 3 */
	if (btintel_pcie_get_mdbgc_cfg(data, BTINTEL_PCIE_ALLOC_ID_DBGC3,
				       &buf_count, &buf_size, &min_buf_size)) {
		db_frag.buf3_index = BTINTEL_PCIE_MDBGC_ALLOCATIONID_3;

		err = btintel_pcie_alloc_dbgc_buf(data,
						  &data->mdbgc.buf3,
						  &data->mdbgc.buf3_p_addr,
						  &data->mdbgc.buf3_v_addr,
						  db_frag.buf3,
						  2,
						  buf_count,
						  buf_size,
						  min_buf_size,
						  &data->mdbgc.buf3_count,
						  &data->mdbgc.buf3_size);
		if (err)
			return err;

		db_frag.buf3_count = data->mdbgc.buf3_count;
	}

	/* Copy fragment to DMA coherent memory */
	memcpy(data->mdbgc.frag_v_addr, &db_frag, sizeof(db_frag));
	BT_INFO("MDBGC: buf1 frag=%u size=%u; buf2 frag=%u size=%u; buf3 frag=%u size=%u",
		db_frag.buf1_count, db_frag.buf1_count * db_frag.buf1[0].buf_size,
		db_frag.buf2_count, db_frag.buf2_count * db_frag.buf2[0].buf_size,
		db_frag.buf3_count, db_frag.buf3_count * db_frag.buf3[0].buf_size);
	return 0;
}

/* This function initializes the memory for DBGC buffers and formats the
 * DBGC fragment which consists header info and DBGC buffer's LSB, MSB and
 * size as the payload
 */
static int btintel_pcie_setup_dbgc(struct btintel_pcie_data *data)
{
	struct btintel_pcie_dbgc_ctxt db_frag;
	u32 frag_size = sizeof(db_frag);
	const struct btintel_pcie_buf_alloc *ba;
	u32 buf_count, buf_size, min_buf_size, alloc_count;
	int err;

	ba = btintel_pcie_yoyo_get_buf_alloc(&data->yoyo,
					     BTINTEL_PCIE_ALLOC_ID_DBGC1);
	buf_count = ba ? ba->max_num_frags : BTINTEL_PCIE_DBGC_BUFFER_COUNT;
	buf_size = ba ? ba->req_buf_size / ba->max_num_frags :
		BTINTEL_PCIE_DBGC_BUFFER_SIZE;
	/* The fallback is one fragment of this size, not a split */
	min_buf_size = ba ? ba->min_buf_size : BTINTEL_PCIE_MIN_BUF_SIZE;

	BT_INFO("dbgc setup: frag_num=%u per_buf_size=%u total_size=%u",
		buf_count, buf_size, buf_count * buf_size);

	/* Allocate fragment context structure */
	data->dbgc.frag_v_addr = dmam_alloc_coherent(&data->pdev->dev,
						     frag_size,
						     &data->dbgc.frag_p_addr,
						     GFP_KERNEL | __GFP_NOWARN);
	if (!data->dbgc.frag_v_addr) {
		BT_ERR("Failed to allocate dbgc context");
		return -ENOMEM;
	}

	data->dbgc.frag_size = sizeof(struct btintel_pcie_dbgc_ctxt);

	/* Initialize fragment header */
	memset(&db_frag, 0, sizeof(db_frag));
	db_frag.magic_num = BTINTEL_PCIE_MAGIC_NUM;
	db_frag.ver = BTINTEL_PCIE_DBGC_FRAG_VERSION;

	/* Allocate DBGC buffers */
	err = btintel_pcie_alloc_dbgc_buf(data,
					  &data->dbgc.bufs,
					  &data->dbgc.buf_p_addr,
					  &data->dbgc.buf_v_addr,
					  db_frag.bufs,
					  0,
					  buf_count,
					  buf_size,
					  min_buf_size,
					  &alloc_count,
					  &data->dbgc.buf_size);
	if (err)
		return err;

	data->dbgc.count = alloc_count;
	db_frag.total_size = sizeof(db_frag.num_buf) +
			     alloc_count * sizeof(db_frag.bufs[0]);
	db_frag.num_buf = alloc_count;

	/* Copy fragment to DMA coherent memory */
	memcpy(data->dbgc.frag_v_addr, &db_frag, sizeof(db_frag));
	return 0;
}

static inline void ipc_print_ia_ring(struct hci_dev *hdev, struct ia *ia,
				     u16 queue_num)
{
	bt_dev_dbg(hdev, "IA: %s: tr-h:%02u  tr-t:%02u  cr-h:%02u  cr-t:%02u",
		   queue_num == BTINTEL_PCIE_TXQ_NUM ? "TXQ" : "RXQ",
		   ia->tr_hia[queue_num], ia->tr_tia[queue_num],
		   ia->cr_hia[queue_num], ia->cr_tia[queue_num]);
}

static inline void ipc_print_urbd1(struct hci_dev *hdev, struct urbd1 *urbd1,
				   u16 index)
{
	bt_dev_dbg(hdev, "RXQ:urbd1(%u) frbd_tag:%u status: 0x%x fixed:0x%x",
		   index, urbd1->frbd_tag, urbd1->status, urbd1->fixed);
}

static struct btintel_pcie_data *btintel_pcie_get_data(struct msix_entry *entry)
{
	u8 queue = entry->entry;
	struct msix_entry *entries = entry - queue;

	return container_of(entries, struct btintel_pcie_data, msix_entries[0]);
}

/* Set the doorbell for TXQ to notify the device that @index (actually index-1)
 * of the TFD is updated and ready to transmit.
 */
static void btintel_pcie_set_tx_db(struct btintel_pcie_data *data, u16 index)
{
	u32 val;

	val = index;
	val |= (BTINTEL_PCIE_TX_DB_VEC << 16);

	btintel_pcie_wr_wrptr(data, val);
}

/* Copy the data to next(@tfd_index) data buffer and update the TFD(transfer
 * descriptor) with the data length and the DMA address of the data buffer.
 */
static void btintel_pcie_prepare_tx(struct txq *txq, u16 tfd_index,
				    struct sk_buff *skb)
{
	struct data_buf *buf;
	struct tfd *tfd;

	tfd = &txq->tfds[tfd_index];
	memset(tfd, 0, sizeof(*tfd));

	buf = &txq->bufs[tfd_index];

	tfd->size = skb->len;
	tfd->addr = buf->data_p_addr;

	/* Copy the outgoing data to DMA buffer */
	memcpy(buf->data, skb->data, tfd->size);
}

static inline void btintel_pcie_dump_debug_registers(struct hci_dev *hdev)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);
	u16 cr_hia, cr_tia;
	u32 reg, mbox_reg;
	struct sk_buff *skb;
	u8 buf[80];

	skb = alloc_skb(1024, GFP_ATOMIC);
	if (!skb)
		return;

	strscpy(buf, "---- Dump of debug registers ---");
	bt_dev_dbg(hdev, "%s", buf);
	skb_put_data(skb, buf, strlen(buf));

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_BOOT_STAGE_REG);
	snprintf(buf, sizeof(buf), "boot stage: 0x%8.8x", reg);
	bt_dev_dbg(hdev, "%s", buf);
	skb_put_data(skb, buf, strlen(buf));
	data->boot_stage_cache = reg;

	if (reg & BTINTEL_PCIE_CSR_BOOT_STAGE_DEVICE_WARNING)
		bt_dev_warn(hdev, "Controller device warning (boot_stage: 0x%8.8x)", reg);

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_IPC_STATUS_REG);
	snprintf(buf, sizeof(buf), "ipc status: 0x%8.8x", reg);
	skb_put_data(skb, buf, strlen(buf));
	bt_dev_dbg(hdev, "%s", buf);

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_IPC_CONTROL_REG);
	snprintf(buf, sizeof(buf), "ipc control: 0x%8.8x", reg);
	skb_put_data(skb, buf, strlen(buf));
	bt_dev_dbg(hdev, "%s", buf);

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_IPC_SLEEP_CTL_REG);
	snprintf(buf, sizeof(buf), "ipc sleep control: 0x%8.8x", reg);
	skb_put_data(skb, buf, strlen(buf));
	bt_dev_dbg(hdev, "%s", buf);

	/*Read the Mail box status and registers*/
	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_MBOX_STATUS_REG);
	snprintf(buf, sizeof(buf), "mbox status: 0x%8.8x", reg);
	skb_put_data(skb, buf, strlen(buf));
	if (reg & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX1) {
		mbox_reg = btintel_pcie_rd_reg32(data,
						 BTINTEL_PCIE_CSR_MBOX_1_REG);
		snprintf(buf, sizeof(buf), "mbox_1: 0x%8.8x", mbox_reg);
		skb_put_data(skb, buf, strlen(buf));
		bt_dev_dbg(hdev, "%s", buf);
	}

	if (reg & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX2) {
		mbox_reg = btintel_pcie_rd_reg32(data,
						 BTINTEL_PCIE_CSR_MBOX_2_REG);
		snprintf(buf, sizeof(buf), "mbox_2: 0x%8.8x", mbox_reg);
		skb_put_data(skb, buf, strlen(buf));
		bt_dev_dbg(hdev, "%s", buf);
	}

	if (reg & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX3) {
		mbox_reg = btintel_pcie_rd_reg32(data,
						 BTINTEL_PCIE_CSR_MBOX_3_REG);
		snprintf(buf, sizeof(buf), "mbox_3: 0x%8.8x", mbox_reg);
		skb_put_data(skb, buf, strlen(buf));
		bt_dev_dbg(hdev, "%s", buf);
	}

	if (reg & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX4) {
		mbox_reg = btintel_pcie_rd_reg32(data,
						 BTINTEL_PCIE_CSR_MBOX_4_REG);
		snprintf(buf, sizeof(buf), "mbox_4: 0x%8.8x", mbox_reg);
		skb_put_data(skb, buf, strlen(buf));
		bt_dev_dbg(hdev, "%s", buf);
	}

	cr_hia = data->ia.cr_hia[BTINTEL_PCIE_RXQ_NUM];
	cr_tia = data->ia.cr_tia[BTINTEL_PCIE_RXQ_NUM];
	snprintf(buf, sizeof(buf), "rxq: cr_tia: %u cr_hia: %u", cr_tia, cr_hia);
	skb_put_data(skb, buf, strlen(buf));
	bt_dev_dbg(hdev, "%s", buf);

	cr_hia = data->ia.cr_hia[BTINTEL_PCIE_TXQ_NUM];
	cr_tia = data->ia.cr_tia[BTINTEL_PCIE_TXQ_NUM];
	snprintf(buf, sizeof(buf), "txq: cr_tia: %u cr_hia: %u", cr_tia, cr_hia);
	skb_put_data(skb, buf, strlen(buf));
	bt_dev_dbg(hdev, "%s", buf);
	strscpy(buf, "--------------------------------");
	bt_dev_dbg(hdev, "%s", buf);

	hci_recv_diag(hdev, skb);
}

static inline bool btintel_pcie_in_d3(struct btintel_pcie_data *data);
static void btintel_pcie_user_dump_req_worker(struct work_struct *work);
static void btintel_pcie_reset_ia(struct btintel_pcie_data *data);
static int btintel_pcie_start_rx(struct btintel_pcie_data *data);
static void btintel_pcie_synchronize_irqs(struct btintel_pcie_data *data);
static struct btintel_pcie_dev_recovery *
btintel_pcie_get_recovery(struct pci_dev *pdev, struct device *dev);
static bool btintel_pcie_queue_reset(struct btintel_pcie_data *data,
				     enum btintel_pcie_reset_type type,
				     bool gated);
static bool btintel_pcie_request_reset(struct btintel_pcie_data *data,
				       enum btintel_pcie_reset_type type);

static int btintel_pcie_send_sync(struct btintel_pcie_data *data,
				  struct sk_buff *skb, u32 pkt_type, u16 opcode)
{
	int ret;
	u16 tfd_index;
	u32 old_ctxt;
	bool wait_on_alive = false;
	bool top_rom = false;
	struct hci_dev *hdev = data->hdev;

	struct txq *txq = &data->txq;

	tfd_index = data->ia.tr_hia[BTINTEL_PCIE_TXQ_NUM];

	if (tfd_index >= txq->count)
		return -ERANGE;

	if (skb->len > BTINTEL_PCIE_BUFFER_SIZE - BTINTEL_PCIE_HCI_TYPE_LEN) {
		bt_dev_err(hdev, "TX skb too large (%u > %u)", skb->len,
			   BTINTEL_PCIE_BUFFER_SIZE - BTINTEL_PCIE_HCI_TYPE_LEN);
		return -EMSGSIZE;
	}

	/* Firmware raises alive interrupt on HCI_OP_RESET or
	 * BTINTEL_HCI_OP_RESET
	 */
	wait_on_alive = (pkt_type == BTINTEL_PCIE_HCI_CMD_PKT &&
		(opcode == BTINTEL_HCI_OP_RESET || opcode == HCI_OP_RESET));

	/* After TOP reset the controller is in ROM; no alive interrupt follows */
	if (wait_on_alive && test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags)) {
		u32 stage = btintel_pcie_rd_reg32(data,
						  BTINTEL_PCIE_CSR_BOOT_STAGE_REG);

		top_rom = (stage & BTINTEL_PCIE_CSR_BOOT_STAGE_ROM) &&
			  !(stage & (BTINTEL_PCIE_CSR_BOOT_STAGE_IML |
				     BTINTEL_PCIE_CSR_BOOT_STAGE_OPFW));
	}

	if (top_rom) {
		/* Set before the doorbell so GP0 never sees a transient context */
		data->alive_intr_ctxt = BTINTEL_PCIE_FW_DL;
	} else if (wait_on_alive) {
		data->gp0_received = false;
		old_ctxt = data->alive_intr_ctxt;
		data->alive_intr_ctxt =
			(opcode == BTINTEL_HCI_OP_RESET ? BTINTEL_PCIE_INTEL_HCI_RESET1 :
				BTINTEL_PCIE_HCI_RESET);
		if (data->log_mask & BTINTEL_PCIE_LOG_ALIVE_INTR) {
			bt_dev_info(data->hdev, "sending cmd: 0x%4.4x alive context changed: %s  ->  %s",
				    opcode, btintel_pcie_alivectxt_state2str(old_ctxt),
				    btintel_pcie_alivectxt_state2str(data->alive_intr_ctxt));
			bt_dev_info(data->hdev, "Driver waits on alive interrupt");
		}
	}

	memcpy(skb_push(skb, BTINTEL_PCIE_HCI_TYPE_LEN), &pkt_type,
	       BTINTEL_PCIE_HCI_TYPE_LEN);

	/* Prepare for TX. It updates the TFD with the length of data and
	 * address of the DMA buffer, and copy the data to the DMA buffer
	 */
	btintel_pcie_prepare_tx(txq, tfd_index, skb);

	tfd_index = (tfd_index + 1) % txq->count;
	data->ia.tr_hia[BTINTEL_PCIE_TXQ_NUM] = tfd_index;

	/* Arm wait event condition */
	data->tx_wait_done = false;

	/* Set the doorbell to notify the device */
	btintel_pcie_set_tx_db(data, tfd_index);

	/* Wait for the complete interrupt - URBD0 */
	ret = wait_event_timeout(data->tx_wait_q, data->tx_wait_done,
				 msecs_to_jiffies(BTINTEL_PCIE_TX_WAIT_TIMEOUT_MS));
	if (!ret) {
		bt_dev_err(data->hdev, "Timeout (%u ms) on tx completion",
			   BTINTEL_PCIE_TX_WAIT_TIMEOUT_MS);
		btintel_pcie_dump_debug_registers(data->hdev);
		return -ETIME;
	}

	if (top_rom) {
		/* No alive interrupt follows in ROM, so do what the GP0 alive
		 * handler does for submit_rx. TX completion is flushed first;
		 * no RX event can be in flight until start_rx() reposts the
		 * buffers.
		 */
		btintel_pcie_synchronize_irqs(data);
		btintel_pcie_reset_ia(data);
		btintel_pcie_start_rx(data);
		return 0;
	}

	if (wait_on_alive) {
		ret = wait_event_timeout(data->gp0_wait_q,
					 data->gp0_received,
					 msecs_to_jiffies(BTINTEL_DEFAULT_INTR_TIMEOUT_MS));
		if (!ret) {
			hdev->stat.err_tx++;
			bt_dev_err(hdev, "Timeout (%u ms)  on alive interrupt, alive context: %s",
				   BTINTEL_DEFAULT_INTR_TIMEOUT_MS,
				   btintel_pcie_alivectxt_state2str(data->alive_intr_ctxt));
			return  -ETIME;
		}
	}
	return 0;
}

/* Set the doorbell for RXQ to notify the device that @index (actually index-1)
 * is available to receive the data
 */
static void btintel_pcie_set_rx_db(struct btintel_pcie_data *data, u16 index)
{
	u32 val;

	val = index;
	val |= (BTINTEL_PCIE_RX_DB_VEC << 16);

	btintel_pcie_wr_wrptr(data, val);
}

/* Update the FRBD (free buffer descriptor) with the @frbd_index and the
 * DMA address of the free buffer.
 */
static void btintel_pcie_prepare_rx(struct rxq *rxq, u16 frbd_index)
{
	struct data_buf *buf;
	struct frbd *frbd;

	/* Get the buffer of the FRBD for DMA */
	buf = &rxq->bufs[frbd_index];

	frbd = &rxq->frbds[frbd_index];
	memset(frbd, 0, sizeof(*frbd));

	/* Update FRBD */
	frbd->tag = frbd_index;
	frbd->addr = buf->data_p_addr;
}

static int btintel_pcie_submit_rx(struct btintel_pcie_data *data)
{
	u16 frbd_index;
	struct rxq *rxq = &data->rxq;

	frbd_index = data->ia.tr_hia[BTINTEL_PCIE_RXQ_NUM];

	if (frbd_index >= rxq->count)
		return -ERANGE;

	/* Prepare for RX submit. It updates the FRBD with the address of DMA
	 * buffer
	 */
	btintel_pcie_prepare_rx(rxq, frbd_index);

	frbd_index = (frbd_index + 1) % rxq->count;
	data->ia.tr_hia[BTINTEL_PCIE_RXQ_NUM] = frbd_index;
	ipc_print_ia_ring(data->hdev, &data->ia, BTINTEL_PCIE_RXQ_NUM);

	/* Set the doorbell to notify the device */
	btintel_pcie_set_rx_db(data, frbd_index);

	return 0;
}

static int btintel_pcie_start_rx(struct btintel_pcie_data *data)
{
	int i, ret;
	struct rxq *rxq = &data->rxq;

	/* Post (BTINTEL_PCIE_RX_DESCS_COUNT - 3) buffers to overcome the
	 * hardware issues leading to race condition at the firmware.
	 */

	for (i = 0; i < rxq->count - 3; i++) {
		ret = btintel_pcie_submit_rx(data);
		if (ret)
			return ret;
	}

	return 0;
}

static void btintel_pcie_reset_ia(struct btintel_pcie_data *data)
{
	memset(data->ia.tr_hia, 0, sizeof(u16) * BTINTEL_PCIE_NUM_QUEUES);
	memset(data->ia.tr_tia, 0, sizeof(u16) * BTINTEL_PCIE_NUM_QUEUES);
	memset(data->ia.cr_hia, 0, sizeof(u16) * BTINTEL_PCIE_NUM_QUEUES);
	memset(data->ia.cr_tia, 0, sizeof(u16) * BTINTEL_PCIE_NUM_QUEUES);
}

static int btintel_pcie_reset_bt(struct btintel_pcie_data *data)
{
	u32 reg;
	int retry = 3;

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);

	reg &= ~(BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_ENA |
			BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_INIT |
			BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_INIT);
	reg |= BTINTEL_PCIE_CSR_FUNC_CTRL_BUS_MASTER_DISCON;

	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG, reg);

	do {
		reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);
		if (reg & BTINTEL_PCIE_CSR_FUNC_CTRL_BUS_MASTER_STS)
			break;
		usleep_range(10000, 12000);

	} while (--retry > 0);
	usleep_range(10000, 12000);

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);

	reg &= ~(BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_ENA |
			BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_INIT |
			BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_INIT);
	reg |= BTINTEL_PCIE_CSR_FUNC_CTRL_SW_RESET;
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG, reg);
	usleep_range(10000, 12000);

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);
	bt_dev_dbg(data->hdev, "csr register after reset: 0x%8.8x", reg);

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_BOOT_STAGE_REG);

	/* If shared hardware reset is success then boot stage register shall be
	 * set to 0
	 */
	return reg == 0 ? 0 : -ENODEV;
}

static int btintel_pcie_get_mac_access(struct btintel_pcie_data *data)
{
	u32 reg, val;
	int retry = 15;
	const u32 req = BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_INIT |
			BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_ACCESS_REQ;

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);

	val = reg | req;
	if (val != reg)
		btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG, val);

	do {
		reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);
		if (reg & BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_ACCESS_STS) {
			if (data->log_mask & BTINTEL_PCIE_LOG_MAC_ACCESS)
				bt_dev_info(data->hdev,
					    "MAC access granted: func_ctrl: 0x%8.8x",
					    reg);
			return 0;
		}
		/* Need delay here for Target Access harwdware to settle down*/
		usleep_range(1000, 1200);

	} while (--retry > 0);

	bt_dev_err(data->hdev, "MAC access timeout: func_ctrl: 0x%8.8x", reg);
	return -ETIME;
}

static void btintel_pcie_release_mac_access(struct btintel_pcie_data *data)
{
	u32 reg;

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);

	if (reg & BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_ACCESS_REQ) {
		reg &= ~BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_ACCESS_REQ;
		btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG, reg);

		if (data->log_mask & BTINTEL_PCIE_LOG_MAC_ACCESS)
			bt_dev_info(data->hdev,
				    "MAC access released: func_ctrl: 0x%8.8x", reg);
	}
}

/* Send the HCI commands configured for @tp. The caller holds hdev->req_lock. */
static void btintel_pcie_yoyo_send_hcmds_locked(struct btintel_pcie_data *data,
						enum btintel_pcie_dbg_timepoint tp)
{
	struct btintel_pcie_yoyo_hcmd *hcmd;
	struct sk_buff *skb;
	u8 plen;
	u16 opcode;

	/* Held across __hci_cmd_sync() so cleanup cannot free entries in use */
	mutex_lock(&data->yoyo.lock);
	if (!data->yoyo.enabled) {
		mutex_unlock(&data->yoyo.lock);
		return;
	}

	list_for_each_entry(hcmd, &data->yoyo.hcmd_list, list) {
		long err;

		if (hcmd->time_point != tp)
			continue;

		/* Stop if device state changed or driver is shutting down */
		if (test_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags) ||
		    test_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS, &data->flags) ||
		    btintel_pcie_in_d3(data) ||
		    hci_dev_test_flag(data->hdev, HCI_UNREGISTER))
			break;

		if (hcmd->cmd_len < 3) {
			bt_dev_warn(data->hdev, "YoYo: hci command too short (%u bytes)",
				    hcmd->cmd_len);
			continue;
		}

		opcode = get_unaligned_le16(hcmd->cmd_data);
		plen = hcmd->cmd_data[2];

		if (plen != hcmd->cmd_len - 3) {
			bt_dev_warn(data->hdev,
				    "YoYo: hci command 0x%04x plen %u does not match tlv payload %u",
				    opcode, plen, hcmd->cmd_len - 3);
			continue;
		}

		bt_dev_dbg(data->hdev, "YoYo: sending hci command, opcode=0x%04x len=%u at tp=%u",
			   opcode, plen, tp);

		skb = __hci_cmd_sync(data->hdev, opcode, plen,
				     hcmd->cmd_data + 3,
				     HCI_CMD_TIMEOUT);
		/* HCI Err 0x11 corresponds to errno -95 (UNSUPPORTED)
		 * HCI Err 0x12 corresponds to errno -22 (INVAL)
		 * HCI Err 0x0C corresponds to errno -16 (EBUSY/CMD DISALLOWED)
		 */
		if (IS_ERR(skb)) {
			err = PTR_ERR(skb);

			/* Command completed with Command Status (0x0F) */
			if (err == -ENODATA)
				continue;

			bt_dev_warn(data->hdev, "YoYo: hci command 0x%04x failed: %ld",
				    opcode, err);
			/* Stop on timeout or device loss instead of stacking more timeouts */
			if (err == -ETIMEDOUT || err == -ETIME ||
			    err == -ENODEV || err == -EHOSTDOWN || err == -EINTR)
				break;
		} else {
			bt_dev_dbg(data->hdev, "YoYo: hci command 0x%04x completed successfully",
				   opcode);
			kfree_skb(skb);
		}
	}

	mutex_unlock(&data->yoyo.lock);
}

/* btintel_pcie_yoyo_send_hcmds - Send all HCI commands configured for a timepoint */
static void btintel_pcie_yoyo_send_hcmds(struct btintel_pcie_data *data,
					 enum btintel_pcie_dbg_timepoint tp,
					 bool req_locked)
{
	struct btintel_pcie_yoyo_hcmd *hcmd;
	struct hci_dev *hdev;
	bool found = false;

	if (!data)
		return;

	hdev = data->hdev;
	if (!hdev)
		return;

	if (req_locked) {
		btintel_pcie_yoyo_send_hcmds_locked(data, tp);
		return;
	}

	/* __hci_cmd_sync() requires req_lock, taken before yoyo.lock to match
	 * the order setup established. Suspend and resume do not hold it, so
	 * take it only when the timepoint has commands to send.
	 */
	mutex_lock(&data->yoyo.lock);
	if (data->yoyo.enabled) {
		list_for_each_entry(hcmd, &data->yoyo.hcmd_list, list) {
			if (hcmd->time_point == tp) {
				found = true;
				break;
			}
		}
	}
	mutex_unlock(&data->yoyo.lock);

	if (!found)
		return;

	hci_req_sync_lock(hdev);

	/* A closed device rejects the commands and a user channel
	 * consumes their completion, so __hci_cmd_sync() would only
	 * fail or time out into a controller reset.
	 */
	if (!test_bit(HCI_UP, &hdev->flags) ||
	    hci_dev_test_flag(hdev, HCI_USER_CHANNEL)) {
		bt_dev_dbg(hdev, "YoYo: hdev down or user channel, tp %u commands skipped",
			   tp);
		hci_req_sync_unlock(hdev);
		return;
	}

	btintel_pcie_yoyo_send_hcmds_locked(data, tp);
	hci_req_sync_unlock(hdev);
}

static void
btintel_pcie_apply_yoyo_config_sets(struct btintel_pcie_data *data,
				    u32 time_point)
{
	struct btintel_pcie_yoyo_config_set *config_set;
	resource_size_t bar0_len;
	int ret;
	u32 i;

	if (!data)
		return;

	/* Get the length of PCI BAR0 */
	bar0_len = pci_resource_len(data->pdev, 0);

	if (!data->yoyo.enabled)
		return;

	list_for_each_entry(config_set, &data->yoyo.config_set_list, list) {
		u32 pair_addr, addr, value;

		if (config_set->time_point != time_point)
			continue;

		switch (config_set->config_set_type) {
		case BTINTEL_PCIE_CFGSET_CSR:
		case BTINTEL_PCIE_CFGSET_PERIPH_MAC:
		case BTINTEL_PCIE_CFGSET_DEVICE_MEM:
			break;
		default:
			BT_WARN("YoYo: unknown/unsupported config_set type %u, skipping",
				config_set->config_set_type);
			continue;
		}

		if (config_set->config_set_type == BTINTEL_PCIE_CFGSET_PERIPH_MAC ||
		    config_set->config_set_type == BTINTEL_PCIE_CFGSET_DEVICE_MEM) {
			mutex_lock(&data->mac_access_lock);
			ret = btintel_pcie_get_mac_access(data);
			if (ret) {
				BT_WARN("YoYo: MAC access failed for config set (%d), skipping",
					ret);
				/* get_mac_access() asserts MAC_ACCESS_REQ before it
				 * polls, and leaves it set on timeout; drop it so the
				 * request bit is not leaked.
				 */
				btintel_pcie_release_mac_access(data);
				mutex_unlock(&data->mac_access_lock);
				continue;
			}
		}

		for (i = 0; i < config_set->num_pairs; i++) {
			pair_addr = get_unaligned_le32(&config_set->pairs[i].address);

			/* Calculate the effective address by adding the address offset */
			if (check_add_overflow(pair_addr, config_set->addr_offset, &addr)) {
				BT_WARN("YoYo: config set address overflow (0x%08x + 0x%08x)",
					pair_addr, config_set->addr_offset);
				continue;
			}

			value = get_unaligned_le32(&config_set->pairs[i].value);

			switch (config_set->config_set_type) {
			/* Direct Address Access (CSR) */
			case BTINTEL_PCIE_CFGSET_CSR:
				/* Validate the effective address for CSR access (Direct Address)
				 * addr not aligned to 4 bytes or exceeds the BAR0 length
				 */
				if ((addr & (sizeof(u32) - 1)) ||
				    bar0_len < sizeof(u32) ||
				    addr > bar0_len - sizeof(u32)) {
					BT_WARN("YoYo: bad CSR address 0x%08x for BAR0 length %llu",
						addr, (unsigned long long)bar0_len);
					continue;
				}

				BT_DBG("YoYo: CSR write [0x%08x] = 0x%08x", addr, value);
				/* addr may be PRPH_DEV_* or HBUS_TARG_WRPTR */
				spin_lock(&data->dev_mem_lock);
				btintel_pcie_wr_reg32(data, addr, value);
				spin_unlock(&data->dev_mem_lock);
				break;
			/* Indirect Address Access (Peripheral MAC and Device Memory) */
			case BTINTEL_PCIE_CFGSET_PERIPH_MAC:
			case BTINTEL_PCIE_CFGSET_DEVICE_MEM:
				/* The config-set TLV comes from an untrusted external file;
				 * reject null or unaligned targets.
				 */
				if (!addr || (addr & (sizeof(u32) - 1))) {
					BT_WARN("YoYo: bad indirect address 0x%08x for type %u",
						addr, config_set->config_set_type);
					continue;
				}

				btintel_pcie_wr_dev_mem(data, addr, value);
				BT_DBG("YoYo: indirect write type %u addr 0x%08x value 0x%08x",
				       config_set->config_set_type, addr, value);
				break;
			default:
				BT_WARN("YoYo: unknown config_set type %u",
					config_set->config_set_type);
				break;
			}
		}

		if (config_set->config_set_type == BTINTEL_PCIE_CFGSET_PERIPH_MAC ||
		    config_set->config_set_type == BTINTEL_PCIE_CFGSET_DEVICE_MEM) {
			btintel_pcie_release_mac_access(data);
			mutex_unlock(&data->mac_access_lock);
		}
	}
}

/*
 * Resolve the trigger configured for @tp and stage its region mask for the
 * dump that follows.
 */
static void btintel_pcie_yoyo_handle_trigger(struct btintel_pcie_data *data,
					     enum btintel_pcie_dbg_timepoint tp)
{
	const struct btintel_pcie_yoyo_trigger *trigger;
	u32 mask[BTINTEL_PCIE_REGION_LIST_SIZE];

	/* These two collect no dump, so a mask staged here would be latched by
	 * an unrelated later dump. Any new non-dumping timepoint belongs here.
	 */
	if (tp == BTINTEL_PCIE_TP_EARLY || tp == BTINTEL_PCIE_TP_AFTER_ALIVE)
		return;

	/* Taken under the lock, which is also where cleanup clears it */
	mutex_lock(&data->yoyo.lock);
	if (!data->yoyo.enabled) {
		mutex_unlock(&data->yoyo.lock);
		return;
	}

	trigger = btintel_pcie_yoyo_find_trigger(&data->yoyo, tp);
	if (trigger) {
		mask[0] = trigger->regions_mask[0];
		mask[1] = trigger->regions_mask[1];
		BT_DBG("YoYo: trigger fired tp=%u regions=0x%08x%08x",
		       tp, mask[1], mask[0]);
	} else if (tp == BTINTEL_PCIE_TP_FW_RSP_OR_NOTIF) {
		/* An unconfigured smart trigger collects the DBGC buffers and
		 * nothing else. Leaving the mask unstaged would instead make
		 * btintel_pcie_yoyo_region_active() read it as "no trigger,
		 * dump all" and evacuate every fixed region on a routine
		 * firmware notification.
		 */
		btintel_pcie_yoyo_get_dram_regions_mask(&data->yoyo, mask);
		BT_DBG("YoYo: no smart trigger configured, dbgc regions=0x%08x%08x",
		       mask[1], mask[0]);
	} else {
		mutex_unlock(&data->yoyo.lock);
		BT_DBG("YoYo: No trigger for TP (%u)", tp);
		return;
	}

	data->yoyo.active_regions_mask[0] = mask[0];
	data->yoyo.active_regions_mask[1] = mask[1];
	data->yoyo.active_regions_valid = true;

	mutex_unlock(&data->yoyo.lock);
}

static void btintel_pcie_yoyo_handle_timepoint(struct btintel_pcie_data *data,
					       enum btintel_pcie_dbg_timepoint tp)
{
	if (!data || !data->yoyo.enabled)
		return;

	if (tp <= BTINTEL_PCIE_TP_INVALID || tp >= BTINTEL_PCIE_TP_MAX_NUM) {
		BT_WARN("YoYo: invalid timepoint %u", tp);
		return;
	}

	BT_DBG("YoYo: timepoint %s (%u) enter", btintel_pcie_yoyo_tp_str(tp), tp);

	/* PRE-DUMP phase: send HCMDs and apply config sets */
	btintel_pcie_yoyo_send_hcmds(data, tp, true);

	btintel_pcie_apply_yoyo_config_sets(data, tp);

	BT_DBG("YoYo: timepoint %s (%u) done", btintel_pcie_yoyo_tp_str(tp), tp);
}

static struct scatterlist *btintel_pcie_alloc_sgtable(ssize_t size)
{
	int nents;
	struct page *page;
	struct scatterlist *sg, *result;

	if (size <= 0)
		return NULL;

	nents = DIV_ROUND_UP(size, PAGE_SIZE);
	result = kcalloc(nents, sizeof(*result), GFP_KERNEL);
	if (!result)
		return NULL;

	sg_init_table(result, nents);
	sg = result;

	while (size > 0) {
		ssize_t bytes = min_t(ssize_t, size, PAGE_SIZE);

		page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!page)
			goto err_free;

		sg_set_page(sg, page, bytes, 0);
		sg = sg_next(sg);
		size -= bytes;
	}
	return result;

err_free:
	for (sg = result; sg; sg = sg_next(sg)) {
		page = sg_page(sg);
		if (page)
			__free_page(page);
	}
	kfree(result);
	return NULL;
}

static struct btintel_pcie_dump_entry *
btintel_pcie_dump_entry_alloc(u32 data_size)
{
	struct btintel_pcie_dump_entry *entry;

	entry = vzalloc(sizeof(*entry) + data_size);
	if (!entry)
		return NULL;

	entry->size = data_size;
	INIT_LIST_HEAD(&entry->list);
	return entry;
}

static void btintel_pcie_dump_list_free(struct list_head *list)
{
	struct btintel_pcie_dump_entry *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, list, list) {
		list_del(&entry->list);
		vfree(entry);
	}
}

static u32 btintel_pcie_dump_list_total_size(struct list_head *list)
{
	struct btintel_pcie_dump_entry *entry;
	u32 total = 0;

	list_for_each_entry(entry, list, list)
		total += entry->size;

	return total;
}

static int btintel_pcie_dump_dram(struct list_head *list,
				  u8 count, u32 buf_size,
				  struct data_buf *bufs,
				  u32 write_ptr, u32 wrap_ctr, u32 cur_frag,
				  u32 region_id, const char *name)
{
	struct btintel_pcie_dump_entry *entry;
	struct btintel_pcie_ini_dump_data *dump_data;
	struct btintel_pcie_ini_monitor_dump *mon_dump;
	struct btintel_pcie_dump_range *range;
	u32 mon_hdr_size, ranges_size, payload_size, total_size;
	int i;

	mon_hdr_size = sizeof(*mon_dump);
	ranges_size = count * (sizeof(*range) + buf_size);
	payload_size = mon_hdr_size + ranges_size;
	total_size = sizeof(*dump_data) + payload_size;

	entry = btintel_pcie_dump_entry_alloc(total_size);
	if (!entry)
		return -ENOMEM;

	dump_data = (void *)entry->data;
	dump_data->type = BTINTEL_PCIE_INI_REGION_DRAM_BUFFER;
	dump_data->sub_type = 0;
	dump_data->sub_type_ver = 0;
	dump_data->reserved = 0;
	dump_data->len = cpu_to_le32(payload_size);

	mon_dump = (void *)dump_data->data;
	mon_dump->header.version = cpu_to_le32(BTINTEL_PCIE_INI_DUMP_VER);
	mon_dump->header.region_id = cpu_to_le32(region_id);
	mon_dump->header.num_of_ranges = cpu_to_le32(count);
	mon_dump->header.name_len = cpu_to_le32(BTINTEL_PCIE_INI_MAX_NAME);
	memset(mon_dump->header.name, 0, BTINTEL_PCIE_INI_MAX_NAME);
	strscpy(mon_dump->header.name, name, BTINTEL_PCIE_INI_MAX_NAME);

	mon_dump->write_ptr = cpu_to_le32(write_ptr);
	mon_dump->cycle_cnt = cpu_to_le32(wrap_ctr);
	mon_dump->cur_frag = cpu_to_le32(cur_frag);

	range = (void *)mon_dump->data;
	for (i = 0; i < count; i++) {
		range->range_data_size = cpu_to_le32(buf_size);
		range->dram_base_addr = cpu_to_le64(bufs[i].data_p_addr);
		memcpy(range->data, bufs[i].data, buf_size);
		range = (void *)range->data + buf_size;
	}

	list_add_tail(&entry->list, list);
	return 0;
}

static int
btintel_pcie_dump_dram_monitor(struct btintel_pcie_data *data,
				       struct list_head *list, u8 count,
				       u32 buf_size,
			       struct data_buf *bufs, u32 status_reg,
			       u32 wrap_reg, u8 allocation_id, u32 region_id,
			       const char *name)
{
	u32 allocation_offset, write_ptr, wrap_ctr, wr_ptr_status;
	u8 cur_frag;

	if (!count)
		return -ENOENT;

	allocation_offset = allocation_id *
			    BTINTEL_PCIE_DBGC_ALLOCATION_OFFSET;
	wr_ptr_status = btintel_pcie_rd_dev_mem(data, status_reg +
						allocation_offset);
	wrap_ctr = btintel_pcie_rd_dev_mem(data, wrap_reg +
					  allocation_offset);

	write_ptr = wr_ptr_status & BTINTEL_PCIE_DBG_OFFSET_BIT_MASK;
	write_ptr >>= 2;
	cur_frag = BTINTEL_PCIE_DBGC_DBG_BUF_IDX(wr_ptr_status);
	if (cur_frag >= count) {
		bt_dev_warn(data->hdev,
			    "Invalid DRAM monitor fragment %u for allocation %u",
			    cur_frag, allocation_id);
		return -EINVAL;
	}

	bt_dev_dbg(data->hdev,
		   "allocation=%u wr_ptr_status=0x%08x write_ptr=0x%06x cur_frag=%u wrap_ctr=0x%08x",
		   allocation_id, wr_ptr_status, write_ptr, cur_frag, wrap_ctr);

	return btintel_pcie_dump_dram(list, count, buf_size, bufs,
				      write_ptr, wrap_ctr, cur_frag, region_id,
				      name);
}

static int btintel_pcie_dump_target_region(struct btintel_pcie_data *data,
					   struct list_head *list,
					   u32 region_id, const char *name,
					   u32 addr_start, u32 size)
{
	struct btintel_pcie_dump_entry *entry;
	struct btintel_pcie_ini_dump_data *dump_data;
	struct btintel_pcie_ini_dump_header *hdr;
	struct btintel_pcie_dump_range *range;
	u32 payload_size, total_size, target_mem_offset, tempdata;
	u8 *dest;
	int i;

	if (!size) {
		bt_dev_warn(data->hdev, "Skipping empty dump region: %s", name);
		return 1;
	}

	if (!addr_start) {
		bt_dev_warn(data->hdev,
			    "Skipping dump region with zero address: %s",
			    name);
		return 1;
	}

	if (addr_start > U32_MAX - size) {
		bt_dev_warn(data->hdev,
			    "Skipping dump region %s: addr_start 0x%08x + size %u would overflow",
			    name, addr_start, size);
		return 1;
	}

	/* Align to 4 bytes - target access reads 32-bit words */
	if (!IS_ALIGNED(addr_start, sizeof(u32))) {
		bt_dev_warn(data->hdev,
			    "Skipping dump region %s: addr_start 0x%08x is not 4-byte aligned",
			    name, addr_start);
		return 1;
	}

	size = round_down(size, sizeof(u32));
	if (!size) {
		bt_dev_warn(data->hdev,
			    "Skipping dump region %s: size is smaller than 4-byte access",
			    name);
		return 1;
	}

	bt_dev_dbg(data->hdev,
		   "Target access: region=%s start=0x%08x size=%u",
		   name, addr_start, size);

	payload_size = sizeof(*hdr) + sizeof(*range) + size;
	total_size = sizeof(*dump_data) + payload_size;
	entry = btintel_pcie_dump_entry_alloc(total_size);
	if (!entry)
		return -ENOMEM;

	dump_data = (void *)entry->data;
	dump_data->type = BTINTEL_PCIE_INI_REGION_DEVICE_MEMORY;
	dump_data->sub_type = 0;
	dump_data->sub_type_ver = 0;
	dump_data->reserved = 0;
	dump_data->len = cpu_to_le32(payload_size);

	hdr = (void *)dump_data->data;
	hdr->version = cpu_to_le32(BTINTEL_PCIE_INI_DUMP_VER);
	hdr->region_id = cpu_to_le32(region_id);
	hdr->num_of_ranges = cpu_to_le32(1);
	hdr->name_len = cpu_to_le32(BTINTEL_PCIE_INI_MAX_NAME);
	memset(hdr->name, 0, BTINTEL_PCIE_INI_MAX_NAME);
	strscpy(hdr->name, name, BTINTEL_PCIE_INI_MAX_NAME);

	range = (void *)(hdr + 1);
	range->range_data_size = cpu_to_le32(size);
	range->internal_base_addr = cpu_to_le32(addr_start);

	dest = (u8 *)range->data;
	target_mem_offset = size / sizeof(u32);
	for (i = 0; i < target_mem_offset; i++) {
		u32 offset = BTINTEL_PCIE_TARGET_ACCESS_FRAG_OFFSET * i;

		tempdata = btintel_pcie_rd_dev_mem(data,
						   addr_start + offset);
		memcpy(dest, &tempdata, sizeof(tempdata));
		dest += sizeof(tempdata);
	}

	list_add_tail(&entry->list, list);
	return 0;
}

static int btintel_pcie_dump_smem_monitor_region(struct btintel_pcie_data *data,
						 struct list_head *list,
						 u32 region_id,
						 const char *name,
						 u32 addr_start, u32 size)
{
	struct btintel_pcie_dump_entry *entry;
	struct btintel_pcie_ini_dump_data *dump_data;
	struct btintel_pcie_ini_monitor_dump *mon;
	struct btintel_pcie_dump_range *range;
	u32 payload_size, total_size, target_mem_offset, tempdata;
	u8 *dest;
	int i;

	if (!size || !addr_start) {
		bt_dev_err(data->hdev, "Skipping smem dump: size = %u addr = %8.8x",
			   size, addr_start);
		return -EINVAL;
	}

	payload_size = sizeof(*mon) + sizeof(*range) + size;
	total_size = sizeof(*dump_data) + payload_size;
	entry = btintel_pcie_dump_entry_alloc(total_size);
	if (!entry)
		return -ENOMEM;

	dump_data = (void *)entry->data;
	dump_data->type = BTINTEL_PCIE_INI_REGION_INTERNAL_BUFFER;
	dump_data->sub_type = 0;
	dump_data->sub_type_ver = 0;
	dump_data->reserved = 0;
	dump_data->len = cpu_to_le32(payload_size);

	mon = (void *)dump_data->data;
	mon->header.version = cpu_to_le32(BTINTEL_PCIE_INI_DUMP_VER);
	mon->header.region_id = cpu_to_le32(region_id);
	mon->header.num_of_ranges = cpu_to_le32(1);
	mon->header.name_len = cpu_to_le32(BTINTEL_PCIE_INI_MAX_NAME);
	memset(mon->header.name, 0, BTINTEL_PCIE_INI_MAX_NAME);
	strscpy(mon->header.name, name, BTINTEL_PCIE_INI_MAX_NAME);

	mon->write_ptr = cpu_to_le32(0);
	mon->cycle_cnt = cpu_to_le32(0);
	mon->cur_frag = cpu_to_le32(0);

	range = (void *)mon->data;
	range->range_data_size = cpu_to_le32(size);
	range->internal_base_addr = cpu_to_le32(addr_start);

	dest = (u8 *)range->data;
	target_mem_offset = size / sizeof(u32);
	for (i = 0; i < target_mem_offset; i++) {
		u32 offset = BTINTEL_PCIE_TARGET_ACCESS_FRAG_OFFSET * i;

		tempdata = btintel_pcie_rd_dev_mem(data,
						   addr_start + offset);
		memcpy(dest, &tempdata, sizeof(tempdata));
		dest += sizeof(tempdata);
	}

	bt_dev_dbg(data->hdev, "dumped smem region %u (%s) size=%u",
		   region_id, name, size);

	list_add_tail(&entry->list, list);
	return 0;
}

static int btintel_pcie_dump_info(struct btintel_pcie_data *data,
				  struct list_head *list,
				  u64 regions_mask)
{
	struct btintel_pcie_dump_entry *entry;
	struct btintel_pcie_error_dump_data *tlv;
	struct btintel_pcie_ini_dump_info *dump;
	u32 size = sizeof(*tlv) + sizeof(*dump);
	char build_tag[64];

	entry = btintel_pcie_dump_entry_alloc(size);
	if (!entry)
		return -ENOMEM;

	tlv = (void *)entry->data;
	tlv->type = cpu_to_le32(BTINTEL_PCIE_INI_DUMP_INFO_TYPE);
	tlv->len = cpu_to_le32(sizeof(*dump));

	dump = (void *)tlv->data;
	memset(dump, 0, sizeof(*dump));

	dump->version = cpu_to_le32(BTINTEL_PCIE_INI_DUMP_VER);
	dump->trigger_reason = cpu_to_le32(data->dmp_hdr.trigger_reason);

	if (data->dmp_hdr.trigger_reason ==
	    BTINTEL_PCIE_TRIGGER_REASON_FW_ASSERT)
		dump->time_point =
			cpu_to_le32(BTINTEL_PCIE_TIME_POINT_FW_ASSERT);
	else if (data->dmp_hdr.trigger_reason ==
		 BTINTEL_PCIE_TRIGGER_REASON_FW_SOFT_TRIG)
		dump->time_point =
			cpu_to_le32(BTINTEL_PCIE_TIME_POINT_FW_RSP_OR_NOTIF);
	else if (data->dmp_hdr.trigger_reason ==
		 BTINTEL_PCIE_TRIGGER_REASON_USER_TRIGGER)
		dump->time_point =
			cpu_to_le32(BTINTEL_PCIE_TIME_POINT_USER_TRIGGER);
	else if (data->dmp_hdr.trigger_reason ==
		 BTINTEL_PCIE_TRIGGER_REASON_D0_EXIT)
		dump->time_point =
			cpu_to_le32(BTINTEL_PCIE_TIME_POINT_HOST_D3_START);

	dump->hw_type = cpu_to_le32(INTEL_CNVX_TOP_TYPE(data->dmp_hdr.cnvi_top));
	dump->hw_step = cpu_to_le32(INTEL_CNVX_TOP_STEP(data->dmp_hdr.cnvi_top));
	bt_dev_dbg(data->hdev, "hw_type=0x%x hw_step=0x%x (cnvi_top=0x%x)",
		   le32_to_cpu(dump->hw_type), le32_to_cpu(dump->hw_step),
		   data->dmp_hdr.cnvi_top);

	dump->ver_type = cpu_to_le32(data->dmp_hdr.cnvi_bt);
	dump->ver_subtype = cpu_to_le32(data->dmp_hdr.fw_sha);
	dump->rf_id_type = cpu_to_le32(INTEL_CNVX_TOP_TYPE(data->dmp_hdr.cnvr_top));
	dump->rf_id_dash = cpu_to_le32(INTEL_CNVX_TOP_DASH(data->dmp_hdr.cnvr_top));
	dump->rf_id_step = cpu_to_le32(INTEL_CNVX_TOP_STEP(data->dmp_hdr.cnvr_top));
	dump->rf_id_flavor = cpu_to_le32(INTEL_CNVX_TOP_FLAVOR(data->dmp_hdr.cnvr_top));
	bt_dev_dbg(data->hdev,
		   "rf_id_type=0x%x rf_id_dash=0x%x rf_id_step=0x%x rf_id_flavor=0x%x (cnvr_top=0x%x)",
		   le32_to_cpu(dump->rf_id_type),
		   le32_to_cpu(dump->rf_id_dash),
		   le32_to_cpu(dump->rf_id_step),
		   le32_to_cpu(dump->rf_id_flavor),
		   data->dmp_hdr.cnvr_top);
	dump->lmac_major = cpu_to_le32(0);
	dump->lmac_minor = cpu_to_le32(0);
	dump->umac_major = cpu_to_le32(0);
	dump->umac_minor = cpu_to_le32(0);
	dump->fw_mon_mode = cpu_to_le32(BTINTEL_PCIE_FW_MON_MODE_DRAM);

	dump->regions_mask = cpu_to_le64(regions_mask);

	bt_dev_dbg(data->hdev, "ExpectedRegionIDs regions_mask=0x%016llx",
		   le64_to_cpu(dump->regions_mask));

	snprintf(build_tag, sizeof(build_tag), "%08X", data->dmp_hdr.fw_sha);

	dump->build_tag_len = cpu_to_le32(strlen(build_tag));
	memcpy(dump->build_tag, build_tag, min(strlen(build_tag),
					       sizeof(dump->build_tag)));

	dump->num_of_cfg_names = cpu_to_le32(0);

	bt_dev_dbg(data->hdev,
		   "HwType=0x%08x HwStep=0x%08x RfIdType=0x%08x RfIdDash=0x%08x RfIdStep=0x%08x RfIdFlavor=0x%08x",
		   le32_to_cpu(dump->hw_type), le32_to_cpu(dump->hw_step),
		   le32_to_cpu(dump->rf_id_type),
		   le32_to_cpu(dump->rf_id_dash),
		   le32_to_cpu(dump->rf_id_step),
		   le32_to_cpu(dump->rf_id_flavor));
	bt_dev_dbg(data->hdev, "VerType=0x%08x VerSubType=0x%08x",
		   le32_to_cpu(dump->ver_type), le32_to_cpu(dump->ver_subtype));
	bt_dev_dbg(data->hdev,
		   "LmacMajor=0x%08x LmacMinor=0x%08x UmacMajor=0x%08x UmacMinor=0x%08x",
		   le32_to_cpu(dump->lmac_major), le32_to_cpu(dump->lmac_minor),
		   le32_to_cpu(dump->umac_major),
		   le32_to_cpu(dump->umac_minor));
	bt_dev_dbg(data->hdev, "TriggerReason=0x%04x MonMode=%u BuildTag=%.64s",
		   le32_to_cpu(dump->trigger_reason),
		   le32_to_cpu(dump->fw_mon_mode),
		   dump->build_tag);

	list_add(&entry->list, list);

	return 0;
}

static bool btintel_pcie_is_mdbgc_supported(struct btintel_pcie_data *data)
{
	return data->pdev->device == BTINTEL_PCIE_DEVICE_ID_NVL_S_SCP2 ||
		data->pdev->device == BTINTEL_PCIE_DEVICE_ID_NVL_Hx_SCP2 ||
		data->pdev->device == BTINTEL_PCIE_DEVICE_ID_PTL_FMP2;
}

/* Built-in DRAM monitor regions, dumped only when yoyo is disabled. An
 * enabled configuration declares the DRAM regions it wants, as on Windows.
 */
static const struct btintel_pcie_dram_monitor {
	u32		alloc_id;
	u32		region_id;
	const char	*name;
} dram_monitors[] = {
	{ BTINTEL_PCIE_ALLOC_ID_DBGC1, BTINTEL_PCIE_INI_ID_DRAM_MONITOR1, "monitor" },
	{ BTINTEL_PCIE_ALLOC_ID_DBGC2, BTINTEL_PCIE_INI_ID_DRAM_MONITOR2, "monitor2" },
	{ BTINTEL_PCIE_ALLOC_ID_DBGC3, BTINTEL_PCIE_INI_ID_DRAM_MONITOR3, "monitor3" },
};

/* Resolves @alloc_id to its allocated DBGC buffers. Returns false when the ID
 * is not one this SKU allocates.
 */
static bool btintel_pcie_get_dbgc_buf_set(struct btintel_pcie_data *data,
					  u32 alloc_id,
					  struct btintel_pcie_dbgc_buf_set *set)
{
	if (!btintel_pcie_is_mdbgc_supported(data)) {
		if (alloc_id != BTINTEL_PCIE_ALLOC_ID_DBGC1)
			return false;

		set->bufs = data->dbgc.bufs;
		set->count = data->dbgc.count;
		set->buf_size = data->dbgc.buf_size;
		set->allocation_id = BTINTEL_PCIE_MDBGC_ALLOCATIONID_1;
		return true;
	}

	switch (alloc_id) {
	case BTINTEL_PCIE_ALLOC_ID_DBGC1:
		set->bufs = data->mdbgc.buf1;
		set->count = data->mdbgc.buf1_count;
		set->buf_size = data->mdbgc.buf1_size;
		set->allocation_id = BTINTEL_PCIE_MDBGC_ALLOCATIONID_1;
		return true;
	case BTINTEL_PCIE_ALLOC_ID_DBGC2:
		set->bufs = data->mdbgc.buf2;
		set->count = data->mdbgc.buf2_count;
		set->buf_size = data->mdbgc.buf2_size;
		set->allocation_id = BTINTEL_PCIE_MDBGC_ALLOCATIONID_2;
		return true;
	case BTINTEL_PCIE_ALLOC_ID_DBGC3:
		set->bufs = data->mdbgc.buf3;
		set->count = data->mdbgc.buf3_count;
		set->buf_size = data->mdbgc.buf3_size;
		set->allocation_id = BTINTEL_PCIE_MDBGC_ALLOCATIONID_3;
		return true;
	default:
		return false;
	}
}

static void btintel_pcie_dump_mem_range(struct btintel_pcie_data *data,
					struct list_head *list, u32 region_id,
					const char *name, u32 addr_start,
					u32 region_size, const u32 *dump_regions,
					u64 *regions_mask)
{
	if (!region_size ||
	    !btintel_pcie_yoyo_region_active(dump_regions, region_id) ||
	    btintel_pcie_yoyo_region_configured(&data->yoyo, region_id)) {
		return;
	}

	bt_dev_dbg(data->hdev, "dumping region %u (%s) size=%u",
		   region_id, name, region_size);

	if (!btintel_pcie_dump_target_region(data, list, region_id, name,
					     addr_start, region_size))
		*regions_mask |= BIT_ULL(region_id);
}

static int btintel_pcie_yoyo_dump_region(struct btintel_pcie_data *data,
					 struct list_head *list,
					 struct btintel_pcie_yoyo_region *region,
					 u32 status_reg, u32 wrap_reg)
{
	char name[BTINTEL_PCIE_REGION_NAME_LEN + 1];
	struct btintel_pcie_dbgc_buf_set set;
	u32 addr_offset, addr_start, alloc_id, size;

	memcpy(name, region->name, BTINTEL_PCIE_REGION_NAME_LEN);
	name[BTINTEL_PCIE_REGION_NAME_LEN] = '\0';

	switch (region->type) {
	case BTINTEL_PCIE_REGION_DEVICE_MEM:
		if (!region->num_addrs || !region->addrs) {
			bt_dev_warn(data->hdev,
				    "YoYo: device-memory region %u has no address",
				    region->region_id);
			return -ENOENT;
		}

		size = get_unaligned_le32(&region->conf.dev_addr.size_bytes);
		addr_offset = get_unaligned_le32(&region->conf.dev_addr.addr_offset);

		if (check_add_overflow(region->addrs[0], addr_offset,
				       &addr_start)) {
			bt_dev_warn(data->hdev,
				    "YoYo: region %u address 0x%08x + offset 0x%08x overflows",
				    region->region_id, region->addrs[0],
				    addr_offset);
			return -EINVAL;
		}

		return btintel_pcie_dump_target_region(data, list, region->region_id,
						      name, addr_start, size);
	case BTINTEL_PCIE_REGION_DRAM_BUF:
		alloc_id = get_unaligned_le32(&region->conf.dram_alloc_id);
		if (!btintel_pcie_get_dbgc_buf_set(data, alloc_id, &set)) {
			bt_dev_warn(data->hdev,
				    "YoYo: invalid DRAM allocation ID %u for region %u",
				    alloc_id, region->region_id);
			return -EINVAL;
		}

		return btintel_pcie_dump_dram_monitor(data, list, set.count,
						      set.buf_size, set.bufs,
						      status_reg, wrap_reg,
						      set.allocation_id,
						      region->region_id, name);
	default:
		bt_dev_warn(data->hdev,
			    "YoYo: unsupported region type %u for region %u",
			    region->type, region->region_id);
		return -EOPNOTSUPP;
	}
}

static int btintel_pcie_read_debug_regions(struct btintel_pcie_data *data)
{
	struct btintel_pcie_dump_mem_info *dump_info = &data->dump_info;
	struct hci_dev *hdev = data->hdev;
	struct device *dump_dev = &hdev->dev;
	struct btintel_pcie_dump_entry *entry;
	struct btintel_pcie_dump_file_hdr *file_hdr;
	struct btintel_pcie_yoyo_region *region;
	u32 mask_buf[BTINTEL_PCIE_REGION_LIST_SIZE];
	const u32 *dump_regions = NULL;
	const u32 *fixed_regions;
	struct scatterlist *sg_dump_data;
	u32 status_reg, wrap_reg;
	u32 dumped_dram_allocs = 0;
	u32 alloc_id;
	u64 regions_mask = 0;
	u8 hw_variant;
	u32 file_len;
	int ret;
	u32 i;
	LIST_HEAD(dump_list);

	if (!IS_ENABLED(CONFIG_DEV_COREDUMP))
		return -EOPNOTSUPP;

	/* Latch the staged mask once so every region decision below sees the
	 * same trigger, even if another timepoint fires during this dump. The
	 * staging is consumed here, so a later dump that never staged a mask
	 * falls back to dump-all instead of inheriting this one.
	 */
	mutex_lock(&data->yoyo.lock);
	if (data->yoyo.active_regions_valid) {
		memcpy(mask_buf, data->yoyo.active_regions_mask,
		       sizeof(mask_buf));
		data->yoyo.active_regions_valid = false;
		dump_regions = mask_buf;
	}
	mutex_unlock(&data->yoyo.lock);

	/* On an assert the fixed regions are the primary evidence, so they are
	 * collected regardless of the trigger mask, as on Windows.
	 */
	fixed_regions = dump_regions;
	if (data->dmp_hdr.trigger_reason == BTINTEL_PCIE_TRIGGER_REASON_FW_ASSERT)
		fixed_regions = NULL;

	if (dump_regions)
		bt_dev_dbg(hdev, "YoYo: dump start: trigger mask=0x%08x%08x",
			   dump_regions[1], dump_regions[0]);
	else
		bt_dev_dbg(hdev, "YoYo: dump start: no trigger, dump all");

	hw_variant = INTEL_HW_VARIANT(data->cnvi);

	if (hw_variant == BTINTEL_HWID_BZRI ||
	    hw_variant == BTINTEL_HWID_BZRIW) {
		status_reg = BTINTEL_PCIE_DBGC_CUR_DBGBUFF_STATUS;
		wrap_reg = BTINTEL_PCIE_DBGC_DBGBUFF_WRAP_ARND;
	} else if (hw_variant >= BTINTEL_HWID_SCP) {
		status_reg = BTINTEL_PCIE_DBGC_CUR_DBGBUFF_STATUS_SCP;
		wrap_reg = BTINTEL_PCIE_DBGC_DBGBUFF_WRAP_ARND_SCP;
	} else {
		bt_dev_err(hdev,
			   "Unsupported Intel hardware variant (0x%2.2x)",
			   hw_variant);
		return -EINVAL;
	}

	/* Collect the enabled debug regions into a devcoredump.
	 *   YoYo off                     -> dump all (legacy)
	 *   YoYo on, no trigger for TP   -> dump all
	 *   YoYo on, mask non-zero       -> dump only the masked regions
	 *   YoYo on, mask all-zero       -> dump nothing
	 */
	if (data->yoyo.enabled) {
		list_for_each_entry(region, &data->yoyo.region_list, list) {
			const u32 *mask =
				btintel_pcie_yoyo_is_fixed_region(region->region_id) ?
				fixed_regions : dump_regions;

			if (!btintel_pcie_yoyo_region_active(mask,
							     region->region_id))
				continue;

			alloc_id = 0;
			/* Several regions may name the same allocation; copy
			 * its buffers once.
			 */
			if (region->type == BTINTEL_PCIE_REGION_DRAM_BUF) {
				alloc_id = get_unaligned_le32(&region->conf.dram_alloc_id);

				if (alloc_id < BTINTEL_PCIE_ALLOC_ID_MAX &&
				    dumped_dram_allocs & BIT(alloc_id))
					continue;
			}

			ret = btintel_pcie_yoyo_dump_region(data, &dump_list,
							    region, status_reg,
							    wrap_reg);
			if (!ret) {
				regions_mask |= BIT_ULL(region->region_id);
				if (alloc_id)
					dumped_dram_allocs |= BIT(alloc_id);
			} else if (ret < 0 && ret != -ENOENT && ret != -EOPNOTSUPP) {
				bt_dev_warn(hdev,
					    "YoYo: failed to dump region %u: %d",
					    region->region_id, ret);
			}

			bt_dev_dbg(hdev, "YoYo: region %u type=%u dump ret=%d",
				   region->region_id, region->type, ret);
		}
	} else {
		/* Legacy DRAM monitors. YoYo declares its own via REGION TLVs,
		 * so this runs instead of the loop above, as on Windows.
		 * get_dbgc_buf_set() resolves only the allocations this SKU
		 * has, so single-DBGC skips DBGC2 and DBGC3.
		 */
		for (i = 0; i < ARRAY_SIZE(dram_monitors); i++) {
			const struct btintel_pcie_dram_monitor *mon = &dram_monitors[i];
			struct btintel_pcie_dbgc_buf_set set;

			if (!btintel_pcie_get_dbgc_buf_set(data, mon->alloc_id, &set))
				continue;

			ret = btintel_pcie_dump_dram_monitor(data, &dump_list,
							     set.count,
							     set.buf_size,
							     set.bufs,
							     status_reg, wrap_reg,
							     set.allocation_id,
							     mon->region_id,
							     mon->name);
			if (!ret)
				regions_mask |= BIT_ULL(mon->region_id);
			else if (ret != -ENOENT)
				bt_dev_warn(hdev, "Failed to dump %s: %d",
					    mon->name, ret);

			bt_dev_dbg(hdev, "builtin region %u (%s) dump ret=%d",
				   mon->region_id, mon->name, ret);
		}
	}

	if (dump_info->smem_size &&
	    btintel_pcie_yoyo_region_active(fixed_regions,
					    BTINTEL_PCIE_INI_ID_SMEM) &&
	    !btintel_pcie_yoyo_region_configured(&data->yoyo,
						 BTINTEL_PCIE_INI_ID_SMEM)) {
		if (!btintel_pcie_dump_smem_monitor_region(data, &dump_list,
							   BTINTEL_PCIE_INI_ID_SMEM,
							   "monitor_smem",
							   dump_info->smem_addr_start,
							   dump_info->smem_size))
			regions_mask |= BIT_ULL(BTINTEL_PCIE_INI_ID_SMEM);
	}

	if (dump_info->exception_dump_addr && dump_info->exception_dump_len &&
	    btintel_pcie_yoyo_region_active(fixed_regions,
					    BTINTEL_PCIE_INI_ID_EXCEPTION_EVT) &&
	    !btintel_pcie_yoyo_region_configured(&data->yoyo,
						 BTINTEL_PCIE_INI_ID_EXCEPTION_EVT)) {
		ret = btintel_pcie_dump_target_region(data, &dump_list,
						      BTINTEL_PCIE_INI_ID_EXCEPTION_EVT,
						      "EXCEPTION_EVT_BUFFER",
						      dump_info->exception_dump_addr,
						      dump_info->exception_dump_len);
		if (!ret)
			regions_mask |= BIT_ULL(BTINTEL_PCIE_INI_ID_EXCEPTION_EVT);
	}

	btintel_pcie_dump_mem_range(data, &dump_list,
				    BTINTEL_PCIE_INI_ID_DCCM, "DCCM",
				    dump_info->dccm_addr_start,
				    dump_info->dccm_size,
				    fixed_regions, &regions_mask);

	btintel_pcie_dump_mem_range(data, &dump_list,
				    BTINTEL_PCIE_INI_ID_SDS, "SDS",
				    dump_info->sds_start_addr_start,
				    dump_info->sds_start_size,
				    fixed_regions, &regions_mask);

	btintel_pcie_dump_mem_range(data, &dump_list,
				    BTINTEL_PCIE_INI_ID_SDS_IOSF, "SDS_IOSF",
				    dump_info->sds_iosf_data_addr_start,
				    dump_info->sds_iosf_data_size,
				    fixed_regions, &regions_mask);

	btintel_pcie_dump_mem_range(data, &dump_list,
				    BTINTEL_PCIE_INI_ID_ECL, "ECL_REGION",
				    dump_info->ecl_addr_start,
				    dump_info->ecl_size,
				    fixed_regions, &regions_mask);

	/* A trigger that selected no region has nothing to report */
	if (dump_regions && !regions_mask) {
		bt_dev_dbg(hdev, "YoYo: trigger selected no region, no dump");
		btintel_pcie_dump_list_free(&dump_list);
		return 0;
	}

	ret = btintel_pcie_dump_info(data, &dump_list, regions_mask);
	if (ret) {
		btintel_pcie_dump_list_free(&dump_list);
		return ret;
	}

	file_len = sizeof(*file_hdr) +
		   btintel_pcie_dump_list_total_size(&dump_list);
	entry = btintel_pcie_dump_entry_alloc(sizeof(*file_hdr));
	if (!entry) {
		btintel_pcie_dump_list_free(&dump_list);
		return -ENOMEM;
	}

	file_hdr = (void *)entry->data;
	file_hdr->barker = cpu_to_le32(BTINTEL_PCIE_INI_ERROR_DUMP_BARKER);
	file_hdr->file_len = cpu_to_le32(file_len);
	list_add(&entry->list, &dump_list);

	sg_dump_data = btintel_pcie_alloc_sgtable(file_len);
	if (sg_dump_data) {
		int sg_entries = sg_nents(sg_dump_data);
		u32 offs = 0;

		list_for_each_entry(entry, &dump_list, list) {
			sg_pcopy_from_buffer(sg_dump_data, sg_entries,
					     entry->data, entry->size, offs);
			offs += entry->size;
		}

		/* A D3 entry dump is read only after resume, when the restore
		 * path has re-registered hdev; attach it to the PCI device so
		 * it does not pin the old hci index.
		 */
		if (data->dmp_hdr.yoyo_timepoint == BTINTEL_PCIE_TP_HOST_D3_START)
			dump_dev = &data->pdev->dev;

		bt_dev_dbg(hdev, "triggering dev_coredumpsg()");
		dev_coredumpsg(dump_dev, sg_dump_data, file_len, GFP_KERNEL);
	} else {
		bt_dev_err(hdev, "Failed to allocate scatter-gather table for coredump");
		ret = -ENOMEM;
	}

	btintel_pcie_dump_list_free(&dump_list);
	return ret;
}

static void btintel_pcie_dump_traces(struct hci_dev *hdev)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);
	int ret;

	mutex_lock(&data->mac_access_lock);
	ret = btintel_pcie_get_mac_access(data);
	if (ret) {
		bt_dev_err(hdev, "Failed to get mac access: (%d)", ret);
		btintel_pcie_release_mac_access(data);
		mutex_unlock(&data->mac_access_lock);
		goto discard_regions;
	}

	ret = btintel_pcie_read_debug_regions(data);

	btintel_pcie_release_mac_access(data);
	mutex_unlock(&data->mac_access_lock);

	if (ret)
		bt_dev_err(hdev, "Failed to dump traces: (%d)", ret);

discard_regions:

	mutex_lock(&data->yoyo.lock);
	data->yoyo.active_regions_valid = false;
	mutex_unlock(&data->yoyo.lock);
}

static bool btintel_pcie_is_blazariw(struct pci_dev *pdev)
{
	return pdev->device == 0x4D76;
}

/* This function enables BT function by setting BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_INIT bit in
 * BTINTEL_PCIE_CSR_FUNC_CTRL_REG register and wait for MSI-X with
 * BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP0.
 * Then the host reads firmware version from BTINTEL_CSR_F2D_MBX and the boot stage
 * from BTINTEL_PCIE_CSR_BOOT_STAGE_REG.
 */
static int btintel_pcie_enable_bt(struct btintel_pcie_data *data)
{
	int err;
	u32 reg;

	data->gp0_received = false;

	/* Update the DMA address of CI struct to CSR */
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_CI_ADDR_LSB_REG,
			      data->ci_p_addr & 0xffffffff);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_CI_ADDR_MSB_REG,
			      (u64)data->ci_p_addr >> 32);

	/* On BlazarIW, the D0 entry to MAC init does not complete in
	 * time. Wait 50 ms (worst case as per HW analysis) for the
	 * shared hardware reset flow to complete before proceeding with
	 * MAC init.
	 */
	if (btintel_pcie_is_blazariw(data->pdev))
		msleep(50);

	/* Reset the cached value of boot stage. it is updated by the MSI-X
	 * gp0 interrupt handler.
	 */
	data->boot_stage_cache = 0x0;

	/* Set MAC_INIT bit to start primary bootloader */
	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);
	reg &= ~(BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_INIT |
			BTINTEL_PCIE_CSR_FUNC_CTRL_BUS_MASTER_DISCON |
			BTINTEL_PCIE_CSR_FUNC_CTRL_SW_RESET);
	reg |= (BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_ENA |
			BTINTEL_PCIE_CSR_FUNC_CTRL_MAC_INIT);

	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG, reg);

	/* MAC is ready. Enable BT FUNC */
	if (data->log_mask & BTINTEL_PCIE_LOG_ALIVE_INTR)
		BT_INFO("%s: Mac Init: Wait on Alive Interrupt",
			btintel_pcie_dev_name(data));

	/* EARLY Timepoint Handler */
	btintel_pcie_yoyo_handle_timepoint(data, BTINTEL_PCIE_TP_EARLY);

	btintel_pcie_set_reg_bits(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG,
				  BTINTEL_PCIE_CSR_FUNC_CTRL_FUNC_INIT);

	btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);

	/* wait for interrupt from the device after booting up to primary
	 * bootloader.
	 */
	data->alive_intr_ctxt = BTINTEL_PCIE_ROM;
	err = wait_event_timeout(data->gp0_wait_q, data->gp0_received,
				 msecs_to_jiffies(BTINTEL_DEFAULT_INTR_TIMEOUT_MS));
	if (!err)
		return -ETIME;

	/* Check cached boot stage is BTINTEL_PCIE_CSR_BOOT_STAGE_ROM(BIT(0)) */
	if (~data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_ROM)
		return -ENODEV;

	return 0;
}

static inline bool btintel_pcie_in_op(struct btintel_pcie_data *data)
{
	return data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_OPFW;
}

static inline bool btintel_pcie_in_iml(struct btintel_pcie_data *data)
{
	return data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_IML &&
		!(data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_OPFW);
}

static inline bool btintel_pcie_in_d3(struct btintel_pcie_data *data)
{
	return data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_D3_STATE_READY;
}

static inline bool btintel_pcie_in_d0(struct btintel_pcie_data *data)
{
	return !(data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_D3_STATE_READY);
}

static inline bool btintel_pcie_in_device_halt(struct btintel_pcie_data *data)
{
	return data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_DEVICE_HALTED;
}

static void btintel_pcie_wr_sleep_cntrl(struct btintel_pcie_data *data,
					u32 dxstate)
{
	if (data->log_mask & BTINTEL_PCIE_LOG_SX)
		BT_INFO("%s: writing sleep_ctl_reg: 0x%8.8x",
			btintel_pcie_dev_name(data), dxstate);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_IPC_SLEEP_CTL_REG, dxstate);
}

static int btintel_pcie_read_device_mem(struct btintel_pcie_data *data,
					void *buf, u32 dev_addr, int len)
{
	int err;
	u32 *val = buf;

	/* Get device mac access */
	mutex_lock(&data->mac_access_lock);
	err = btintel_pcie_get_mac_access(data);
	if (err) {
		bt_dev_err(data->hdev, "Failed to get mac access %d", err);
		btintel_pcie_release_mac_access(data);
		mutex_unlock(&data->mac_access_lock);
		return err;
	}

	if (data->log_mask & BTINTEL_PCIE_LOG_TARGET_ACCESS)
		bt_dev_info(data->hdev,
			    "Target access read: dev_addr=0x%08x len=%d",
			    dev_addr, len);

	for (; len > 0; len -= 4, dev_addr += 4, val++)
		*val = btintel_pcie_rd_dev_mem(data, dev_addr);

	btintel_pcie_release_mac_access(data);
	mutex_unlock(&data->mac_access_lock);

	return 0;
}

static inline bool btintel_pcie_in_lockdown(struct btintel_pcie_data *data)
{
	return (data->boot_stage_cache &
		BTINTEL_PCIE_CSR_BOOT_STAGE_ROM_LOCKDOWN) ||
		(data->boot_stage_cache &
		 BTINTEL_PCIE_CSR_BOOT_STAGE_IML_LOCKDOWN);
}

static inline bool btintel_pcie_in_error(struct btintel_pcie_data *data)
{
	if (data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_DEVICE_WARNING)
		bt_dev_warn(data->hdev, "Controller device warning (boot_stage: 0x%8.8x)",
			    data->boot_stage_cache);

	return	data->boot_stage_cache & BTINTEL_PCIE_CSR_BOOT_STAGE_ABORT_HANDLER;
}

static u32 btintel_pcie_region_size(struct hci_dev *hdev, const char *name,
				    u32 start, u32 end)
{
	u64 size;

	if (!start || !end)
		return 0;

	if (end < start) {
		bt_dev_warn(hdev, "%s region invalid: start=0x%08x end=0x%08x",
			    name, start, end);
		return 0;
	}

	size = (u64)end + 0x04 - start;
	if (size % sizeof(u32))
		bt_dev_warn(hdev, "%s region size %llu is not 4-byte aligned",
			    name, size);

	if (size > BTINTEL_PCIE_REGION_MAX_SIZE) {
		bt_dev_warn(hdev, "%s region size %llu exceeds cap %u, ignoring",
			    name, size, BTINTEL_PCIE_REGION_MAX_SIZE);
		return 0;
	}

	return (u32)size;
}

static const char *btintel_pcie_tlv_str(u8 tlv_type)
{
	switch (tlv_type) {
	case BTINTEL_PCIE_TLV_TYPE_EXCEPTION_DUMP_ADDRESS:
		return "EXCEPTION_DUMP_ADDRESS";
	case BTINTEL_PCIE_TLV_TYPE_DCCM_MEM_ADDRESS:
		return "DCCM_MEM_ADDRESS";
	case BTINTEL_PCIE_TLV_TYPE_SDS_MEM_ADDRESS:
		return "SDS_MEM_ADDRESS";
	case BTINTEL_PCIE_TLV_TYPE_ECL_MEM_ADDRESS:
		return "ECL_MEM_ADDRESS";
	case BTINTEL_PCIE_TLV_TYPE_SMEM_ADDRESS:
		return "SMEM_ADDRESS";
	default:
		return "UNKNOWN";
	}
}

static int btintel_parse_mbox_tlv(struct btintel_pcie_data *data)
{
	/* Custom TLV structure for mailbox parsing
	 * len is __le16 as per agreement with FW
	 */
	struct mbox_tlv {
		u8 type;
		__le16 len;
		u8 val[];
	} __packed;

	u8 *buffer, *ptr;
	u32 buffer_len, remaining;
	int err;
	u32 tbl_addr, tbl_size;
	struct mbox_tlv *tlv;
	struct btintel_data *cnvi_data = hci_get_priv(data->hdev);
	u8 hw_variant = INTEL_HW_VARIANT(cnvi_data->cnvi_bt);

	memset(&data->dump_info, 0, sizeof(data->dump_info));

	/* Snapshot to avoid TOCTOU with the GP1 IRQ handler */
	tbl_size = READ_ONCE(data->debug_table_size);
	tbl_addr = READ_ONCE(data->debug_table_addr);

	if (!tbl_size || !tbl_addr)
		return -EINVAL;

	/* Ensure size is 4-byte aligned; btintel_pcie_read_device_mem()
	 * reads device memory in 4-byte units.
	 */
	tbl_size = ALIGN_DOWN(tbl_size, 4);

	if (!tbl_size)
		return -EINVAL;

	if (tbl_size > SZ_1M) {
		bt_dev_err(data->hdev, "Debug table size too large: %u",
			   tbl_size);
		return -EINVAL;
	}

	buffer_len = tbl_size;

	buffer = vmalloc(buffer_len);
	if (!buffer)
		return -ENOMEM;

	err = btintel_pcie_read_device_mem(data, buffer, tbl_addr,
					   buffer_len);
	if (err)
		goto exit_on_error;

	if (data->log_mask & BTINTEL_PCIE_LOG_MBOX)
		btintel_pcie_hex_dump(data, "mbox_tlv:", buffer, buffer_len);

	ptr = buffer;
	remaining = buffer_len;

	/* Parse TLV structures: 1 byte type + 2 bytes length +
	 * variable value
	 */
	while (remaining >= sizeof(struct mbox_tlv)) {
		u16 tlv_len;
		u32 tlv_total;

		tlv = (struct mbox_tlv *)ptr;
		tlv_len = le16_to_cpu(tlv->len);
		tlv_total = sizeof(tlv->type) + sizeof(tlv->len) + tlv_len;

		if (tlv_total > remaining) {
			bt_dev_err(data->hdev, "TLV parse error: not enough data for TLV value (type=%u, len=%u)",
				   tlv->type, tlv_len);
			break;
		}

		switch (tlv->type) {
		case BTINTEL_PCIE_TLV_TYPE_EXCEPTION_DUMP_ADDRESS:
			if (tlv_len < 8) {
				bt_dev_err(data->hdev,
					   "TLV %s too short: len=%u (need 8)",
					   btintel_pcie_tlv_str(tlv->type),
					   tlv_len);
				break;
			}
			data->dump_info.exception_dump_addr =
				get_unaligned_le32(&tlv->val[0]);
			data->dump_info.exception_dump_len =
				get_unaligned_le32(&tlv->val[4]);
			if (data->dump_info.exception_dump_len >
			    BTINTEL_PCIE_REGION_MAX_SIZE) {
				bt_dev_warn(data->hdev,
					    "EXCEPTION_EVT_BUFFER size %u exceeds cap %u, ignoring",
					    data->dump_info.exception_dump_len,
					    BTINTEL_PCIE_REGION_MAX_SIZE);
				data->dump_info.exception_dump_addr = 0;
				data->dump_info.exception_dump_len = 0;
			}
			break;
		case BTINTEL_PCIE_TLV_TYPE_DCCM_MEM_ADDRESS:
			if (tlv_len < 8) {
				bt_dev_err(data->hdev,
					   "TLV %s too short: len=%u (need 8)",
					   btintel_pcie_tlv_str(tlv->type),
					   tlv_len);
				break;
			}
			data->dump_info.dccm_addr_start =
				get_unaligned_le32(&tlv->val[0]);
			data->dump_info.dccm_size =
				btintel_pcie_region_size(data->hdev, "DCCM",
							 data->dump_info.dccm_addr_start,
							 get_unaligned_le32(&tlv->val[4]));
			if (!data->dump_info.dccm_size)
				data->dump_info.dccm_addr_start = 0;
			break;
		case BTINTEL_PCIE_TLV_TYPE_SDS_MEM_ADDRESS: {
			struct btintel_pcie_dump_mem_info *di = &data->dump_info;

			/* hw_variant comes from cnvi_bt which is set during
			 * setup. If mailbox fires before setup completes,
			 * hw_variant is 0. Skip SDS parsing in that case.
			 */
			if (!hw_variant) {
				bt_dev_dbg(data->hdev, "SDS TLV: skipped, hw_variant not yet known");
				break;
			}
			if (tlv_len == 16 && hw_variant > BTINTEL_HWID_BZRI) {
				di->sds_start_addr_start =
					get_unaligned_le32(&tlv->val[0]);
				di->sds_start_size =
					btintel_pcie_region_size(data->hdev, "SDS",
								 di->sds_start_addr_start,
								 get_unaligned_le32(&tlv->val[4]));
				di->sds_iosf_data_addr_start =
					get_unaligned_le32(&tlv->val[8]);
				di->sds_iosf_data_size =
					btintel_pcie_region_size(data->hdev, "SDS_IOSF",
								 di->sds_iosf_data_addr_start,
								 get_unaligned_le32(&tlv->val[12]));
			} else if (tlv_len == 24 &&
				   (hw_variant == BTINTEL_HWID_BZRI ||
				    hw_variant == BTINTEL_HWID_BZRIW)) {
				di->sds_fixed_rom_addr_start =
					get_unaligned_le32(&tlv->val[0]);
				di->sds_fixed_rom_size =
					btintel_pcie_region_size(data->hdev, "SDS_FIXED_ROM",
								 di->sds_fixed_rom_addr_start,
								 get_unaligned_le32(&tlv->val[4]));
				di->sds_start_addr_start =
					get_unaligned_le32(&tlv->val[8]);
				di->sds_start_size =
					btintel_pcie_region_size(data->hdev, "SDS",
								 di->sds_start_addr_start,
								 get_unaligned_le32(&tlv->val[12]));
				di->sds_iosf_data_addr_start =
					get_unaligned_le32(&tlv->val[16]);
				di->sds_iosf_data_size =
					btintel_pcie_region_size(data->hdev, "SDS_IOSF",
								 di->sds_iosf_data_addr_start,
								 get_unaligned_le32(&tlv->val[20]));
			} else {
				bt_dev_err(data->hdev,
					   "SDS TLV: hw=0x%2.2x len=%u",
					   hw_variant, tlv_len);
			}
			if (!di->sds_start_size)
				di->sds_start_addr_start = 0;
			if (!di->sds_iosf_data_size)
				di->sds_iosf_data_addr_start = 0;
			if (!di->sds_fixed_rom_size)
				di->sds_fixed_rom_addr_start = 0;
			break;
		}
		case BTINTEL_PCIE_TLV_TYPE_ECL_MEM_ADDRESS:
			if (tlv_len < 8) {
				bt_dev_err(data->hdev,
					   "TLV %s too short: len=%u (need 8)",
					   btintel_pcie_tlv_str(tlv->type),
					   tlv_len);
				break;
			}
			data->dump_info.ecl_addr_start =
				get_unaligned_le32(&tlv->val[0]);
			data->dump_info.ecl_size =
				btintel_pcie_region_size(data->hdev, "ECL",
							 data->dump_info.ecl_addr_start,
							 get_unaligned_le32(&tlv->val[4]));
			if (!data->dump_info.ecl_size)
				data->dump_info.ecl_addr_start = 0;
			break;
		case BTINTEL_PCIE_TLV_TYPE_SMEM_ADDRESS:
			if (tlv_len < 8) {
				bt_dev_err(data->hdev,
					   "TLV %s too short: len=%u (need 8)",
					   btintel_pcie_tlv_str(tlv->type),
					   tlv_len);
				break;
			}
			data->dump_info.smem_addr_start =
				get_unaligned_le32(&tlv->val[0]);
			data->dump_info.smem_size =
				btintel_pcie_region_size(data->hdev, "SMEM",
							 data->dump_info.smem_addr_start,
							 get_unaligned_le32(&tlv->val[4]));
			if (!data->dump_info.smem_size)
				data->dump_info.smem_addr_start = 0;
			break;
		default:
			bt_dev_dbg(data->hdev, "Unknown TLV type: %u length: %u",
				   tlv->type, tlv_len);
			break;
		}

		/* Move to next TLV */
		ptr += tlv_total;
		remaining -= tlv_total;
	}

	if (data->log_mask & BTINTEL_PCIE_LOG_MBOX) {
		bt_dev_info(data->hdev,
			    "exception_dump: addr:0x%08x len:0x%08x",
			    data->dump_info.exception_dump_addr,
			    data->dump_info.exception_dump_len);
		bt_dev_info(data->hdev,
			    "dccm: start:0x%8.8x size:%u",
			    data->dump_info.dccm_addr_start,
			    data->dump_info.dccm_size);
		bt_dev_info(data->hdev,
			    "sds_fixed_rom: start:0x%8.8x size:%u",
			    data->dump_info.sds_fixed_rom_addr_start,
			    data->dump_info.sds_fixed_rom_size);
		bt_dev_info(data->hdev,
			    "sds: start:0x%8.8x size:%u",
			    data->dump_info.sds_start_addr_start,
			    data->dump_info.sds_start_size);
		bt_dev_info(data->hdev,
			    "sds_iosf: start:0x%8.8x size:%u",
			    data->dump_info.sds_iosf_data_addr_start,
			    data->dump_info.sds_iosf_data_size);
		bt_dev_info(data->hdev,
			    "ecl: start:0x%8.8x size:%u",
			    data->dump_info.ecl_addr_start,
			    data->dump_info.ecl_size);
		bt_dev_info(data->hdev,
			    "smem: start:0x%8.8x size:%u",
			    data->dump_info.smem_addr_start,
			    data->dump_info.smem_size);
	}

	vfree(buffer);
	return 0;

exit_on_error:
	vfree(buffer);
	return err;
}

static void btintel_pcie_msix_gp1_handler(struct btintel_pcie_data *data)
{
	ktime_t calltime, delta, rettime;
	unsigned long long duration;
	bool top_reset_mbox = false;
	bool target_access = false;
	bool mbox2_status;
	u32 addr = 0, size = 0;

	calltime = ktime_get();

	/* Read the Mail box status and registers */
	data->mbox.mbox_status = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_MBOX_STATUS_REG);
	mbox2_status = data->mbox.mbox_status & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX2;
	if (data->mbox.mbox_status & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX1) {
		data->mbox.mbox1 = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_MBOX_1_REG);
		if (data->mbox.mbox1 ==
		    BTINTEL_PCIE_BUILD_SPECIFIC_RESOURCES_MAPPING) {
			if (data->log_mask & BTINTEL_PCIE_LOG_MBOX)
				bt_dev_info(data->hdev,
					    "mailbox for target access");
			clear_bit(BTINTEL_PCIE_TOP_RESET_MBOX1_PENDING,
				  &data->flags);
			target_access = true;
		} else if (data->mbox.mbox1 == BTINTEL_PCIE_TOP_SILENT_RESET) {
			if (mbox2_status)
				top_reset_mbox = true;
			else
				set_bit(BTINTEL_PCIE_TOP_RESET_MBOX1_PENDING,
					&data->flags);
		} else {
			clear_bit(BTINTEL_PCIE_TOP_RESET_MBOX1_PENDING,
				  &data->flags);
		}
	}

	if (mbox2_status) {
		data->mbox.mbox2 = btintel_pcie_rd_reg32(data,
							 BTINTEL_PCIE_CSR_MBOX_2_REG);
		if (target_access)
			addr = data->mbox.mbox2;
		if (test_and_clear_bit(BTINTEL_PCIE_TOP_RESET_MBOX1_PENDING,
				       &data->flags))
			top_reset_mbox = true;
	}

	if (data->mbox.mbox_status & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX3) {
		data->mbox.mbox3 = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_MBOX_3_REG);
		if (target_access)
			size = data->mbox.mbox3;
	}

	if (data->mbox.mbox_status & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX4)
		data->mbox.mbox4 = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_MBOX_4_REG);

	if (data->log_mask & BTINTEL_PCIE_LOG_MBOX)
		bt_dev_info(data->hdev,
			    "GP1: sts:0x%08x mb1:0x%08x mb2:0x%08x mb3:0x%08x mb4:0x%08x",
			    data->mbox.mbox_status, data->mbox.mbox1,
			    data->mbox.mbox2, data->mbox.mbox3,
			    data->mbox.mbox4);

	if (target_access &&
	    !test_and_set_bit(BTINTEL_PCIE_MAIL_BOX_INTR,
				   &data->flags)) {
		WRITE_ONCE(data->debug_table_addr, addr);
		WRITE_ONCE(data->debug_table_size, size);
		if (!queue_work(data->dump_workqueue,
				&data->mbox_work))
			clear_bit(BTINTEL_PCIE_MAIL_BOX_INTR,
				  &data->flags);
	}

	/* Handle SCU state change inline, just log it */
	if ((data->mbox.mbox_status & BTINTEL_PCIE_CSR_MBOX_STATUS_MBOX1) &&
	    data->mbox.mbox1 == BTINTEL_PCIE_CNVI_SCU_REG_MAIN_FSM_STICKY &&
	    mbox2_status) {
		if (data->mbox.mbox2 == BTINTEL_PCIE_SCU_CORE_IDLE_SET)
			bt_dev_dbg(data->hdev, "TOP reset SCU CORE IDLE set");
		if (data->mbox.mbox2 == BTINTEL_PCIE_SCU_CORE_IDLE_RESET)
			bt_dev_dbg(data->hdev, "TOP reset SCU CORE IDLE reset");
	}

	/* Handle TOP silent reset mbox notification inline */
	if (top_reset_mbox) {
		u32 expires = BTINTEL_PCIE_TOP_RESET_INTERVAL_MS;
		struct hci_dev *hdev = READ_ONCE(data->hdev);
		struct btintel_pcie_dev_recovery *rec;
		u32 reg;

		rec = btintel_pcie_get_recovery(data->pdev,
						hdev ? &hdev->dev : NULL);
		if (!rec) {
			bt_dev_err(hdev,
				   "TOP reset: failed to get recovery data");
			goto skip_top_reset;
		}

		switch (data->mbox.mbox2) {
		case BTINTEL_PCIE_TOP_RESET_WIFI_REQUEST:
			bt_dev_info(hdev,
				    "TOP reset request from WiFi, triggering PLDR");
			/* A WiFi request is part of its own TOP reset flow and
			 * must be answered, so it is not rate limited here.
			 */
			set_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING,
				&rec->flags);
			/* Order against the TOP_RESET and SETUP_DONE tests */
			smp_mb__after_atomic();
			if (!test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags)) {
				bt_dev_info(hdev,
					    "BT is follower, triggering PLDR");
				if (btintel_pcie_request_reset(data,
							       BTINTEL_PCIE_IOSF_PRR_PLDR))
					set_bit(BTINTEL_PCIE_CORE_HALTED,
						&data->flags);
				goto skip_top_reset;
			}
			set_bit(BTINTEL_PCIE_MBOX_TOP_RESET_FAILED,
				&rec->flags);
			break;
		case BTINTEL_PCIE_TOP_RESET_WIFI_ACK:
			bt_dev_info(hdev, "TOP reset ack from WiFi");
			break;
		case BTINTEL_PCIE_TOP_RESET_WIFI_NACK:
			bt_dev_info(hdev, "TOP reset NACK from WiFi");
			set_bit(BTINTEL_PCIE_MBOX_TOP_RESET_FAILED, &rec->flags);
			break;
		case BTINTEL_PCIE_TOP_RESET_WIFI_REQ_ROLE_SWITCH:
			bt_dev_info(hdev,
				    "TOP reset WIFI_REQ_ROLE_SWITCH");
			expires = BTINTEL_PCIE_TOP_RESET_ROLE_SWITCH_MS;
			reg = btintel_pcie_rd_reg32(data,
						    BTINTEL_PCIE_CSR_RESET_DEBUG_AD);
			if (reg == BTINTEL_PCIE_TOP_RESET_DBG_RESET_REG)
				bt_dev_dbg(hdev,
					   "TOP reset initiated by WiFi");
			break;
		case BTINTEL_PCIE_TOP_RESET_WIFI_NO_RESPONSE:
			bt_dev_err(hdev, "TOP reset WIFI_NO_RESPONSE");
			set_bit(BTINTEL_PCIE_MBOX_TOP_RESET_FAILED, &rec->flags);
			break;
		case BTINTEL_PCIE_TOP_RESET_WIFI_RESPONSE_INVALID:
			bt_dev_err(hdev,
				   "TOP reset WIFI_RESPONSE_INVALID");
			set_bit(BTINTEL_PCIE_MBOX_TOP_RESET_FAILED, &rec->flags);
			break;
		default:
			bt_dev_err(hdev,
				   "TOP reset with undefined MBOX2 0x%8.8x",
				   data->mbox.mbox2);
			set_bit(BTINTEL_PCIE_MBOX_TOP_RESET_FAILED, &rec->flags);
			break;
		}

		/* A later event must not shorten an earlier role switch timeout */
		expires = max(expires, READ_ONCE(data->top_reset_expires));
		WRITE_ONCE(data->top_reset_expires, expires);
		smp_mb__before_atomic(); /* Publish expires before the flag */
		set_bit(BTINTEL_PCIE_MBOX_TOP_RESET, &rec->flags);
		bt_dev_info(hdev,
			    "TOP reset timer expires in %u ms", expires);
		wake_up(&data->gp0_wait_q);
	}

skip_top_reset:
	/* Mailbox is read, ack to FW */
	btintel_pcie_set_reg_bits(data,
				  BTINTEL_PCIE_CSR_IPC_DOORBELL_VEC_REG,
				  BTINTEL_PCIE_CSR_DOORBELL_MBOX_READ_CONFIRM);

	rettime = ktime_get();
	delta = ktime_sub(rettime, calltime);
	duration = ktime_to_us(delta);
	bt_dev_dbg(data->hdev, "Mailbox acked in %llu usecs", duration);
}

/* This function handles the MSI-X interrupt for gp0 cause (bit 0 in
 * BTINTEL_PCIE_CSR_MSIX_HW_INT_CAUSES) which is sent for boot stage and image response.
 */
static void btintel_pcie_msix_gp0_handler(struct btintel_pcie_data *data)
{
	struct hci_dev *hdev = READ_ONCE(data->hdev);
	bool submit_rx, signal_waitq;
	u32 reg, old_ctxt;

	/* This interrupt is for three different causes and it is not easy to
	 * know what causes the interrupt. So, it compares each register value
	 * with cached value and update it before it wake up the queue.
	 */
	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_BOOT_STAGE_REG);
	if (data->log_mask & BTINTEL_PCIE_LOG_ALIVE_INTR)
		BT_INFO("%s: Alive context: %s old_boot_stage: 0x%8.8x new_boot_stage: 0x%8.8x",
			btintel_pcie_dev_name(data),
			btintel_pcie_alivectxt_state2str(data->alive_intr_ctxt),
			data->boot_stage_cache, reg);
	if (reg != data->boot_stage_cache)
		data->boot_stage_cache = reg;

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_IMG_RESPONSE_REG);
	if (reg != data->img_resp_cache)
		data->img_resp_cache = reg;

	if (btintel_pcie_in_error(data)) {
		if (hdev) {
			bt_dev_err(hdev, "Controller in error state (boot_stage: 0x%8.8x)",
				   data->boot_stage_cache);
			btintel_pcie_dump_debug_registers(hdev);
		} else {
			dev_err(&data->pdev->dev,
				"Controller in error state (boot_stage: 0x%8.8x)\n",
				data->boot_stage_cache);
		}
		return;
	}

	if (btintel_pcie_in_lockdown(data)) {
		if (hdev) {
			bt_dev_err(hdev, "Controller in lockdown state");
			btintel_pcie_dump_debug_registers(hdev);
		} else {
			dev_err(&data->pdev->dev, "Controller in lockdown state\n");
		}
		return;
	}

	data->gp0_received = true;

	old_ctxt = data->alive_intr_ctxt;
	submit_rx = false;
	signal_waitq = false;

	/* Serialize the alive_intr_ctxt claim against set_dxstate()'s
	 * register-based fallback, which can run concurrently.
	 */
	spin_lock(&data->irq_lock);
	switch (data->alive_intr_ctxt) {
	case BTINTEL_PCIE_ROM:
		data->alive_intr_ctxt = BTINTEL_PCIE_FW_DL;
		signal_waitq = true;
		break;
	case BTINTEL_PCIE_FW_DL:
		/* Wake the TOP reset boot-stage wait */
		if (test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags))
			signal_waitq = true;
		break;
	case BTINTEL_PCIE_INTEL_HCI_RESET1:
		if (btintel_pcie_in_op(data)) {
			submit_rx = true;
			signal_waitq = true;
			break;
		}

		if (btintel_pcie_in_iml(data)) {
			submit_rx = true;
			signal_waitq = true;
			data->alive_intr_ctxt = BTINTEL_PCIE_FW_DL;
			break;
		}
		break;
	case BTINTEL_PCIE_INTEL_HCI_RESET2:
		if (btintel_test_and_clear_flag(data->hdev, INTEL_WAIT_FOR_D0)) {
			btintel_wake_up_flag(data->hdev, INTEL_WAIT_FOR_D0);
			data->alive_intr_ctxt = BTINTEL_PCIE_D0;
		}
		break;
	case BTINTEL_PCIE_D0:
		if (btintel_pcie_in_d3(data)) {
			data->alive_intr_ctxt = BTINTEL_PCIE_D3;
			signal_waitq = true;
			break;
		}
		break;
	case BTINTEL_PCIE_D3:
		if (btintel_pcie_in_d0(data)) {
			data->alive_intr_ctxt = BTINTEL_PCIE_D0;
			submit_rx = true;
			signal_waitq = true;
			break;
		}
		break;
	case BTINTEL_PCIE_HCI_RESET:
		data->alive_intr_ctxt = BTINTEL_PCIE_D0;
		submit_rx = true;
		signal_waitq = true;
		break;
	default:
		bt_dev_err(data->hdev, "Unknown state: 0x%2.2x",
			   data->alive_intr_ctxt);
		break;
	}
	spin_unlock(&data->irq_lock);

	if (submit_rx) {
		btintel_pcie_reset_ia(data);
		btintel_pcie_start_rx(data);
	}

	if (signal_waitq) {
		bt_dev_dbg(data->hdev, "wake up gp0 wait_q");
		wake_up(&data->gp0_wait_q);
	}

	if (old_ctxt != data->alive_intr_ctxt &&
	    (data->log_mask & BTINTEL_PCIE_LOG_ALIVE_INTR))
		BT_INFO("%s: alive context changed: %s  ->  %s",
			btintel_pcie_dev_name(data),
			btintel_pcie_alivectxt_state2str(old_ctxt),
			btintel_pcie_alivectxt_state2str(data->alive_intr_ctxt));
}

/* This function handles the MSX-X interrupt for rx queue 0 which is for TX
 */
static void btintel_pcie_msix_tx_handle(struct btintel_pcie_data *data)
{
	u16 cr_tia, cr_hia;
	struct txq *txq;
	struct urbd0 *urbd0;

	cr_tia = READ_ONCE(data->ia.cr_tia[BTINTEL_PCIE_TXQ_NUM]);
	cr_hia = READ_ONCE(data->ia.cr_hia[BTINTEL_PCIE_TXQ_NUM]);

	if (cr_tia == cr_hia)
		return;

	txq = &data->txq;

	if (cr_hia >= txq->count || cr_tia >= txq->count) {
		bt_dev_err(data->hdev, "TXQ: invalid cr_hia %u cr_tia %u",
			   cr_hia, cr_tia);
		return;
	}

	while (cr_tia != cr_hia) {
		data->tx_wait_done = true;
		wake_up(&data->tx_wait_q);

		urbd0 = &txq->urbd0s[cr_tia];

		if (urbd0->tfd_index >= txq->count)
			return;

		cr_tia = (cr_tia + 1) % txq->count;
		data->ia.cr_tia[BTINTEL_PCIE_TXQ_NUM] = cr_tia;
		ipc_print_ia_ring(data->hdev, &data->ia, BTINTEL_PCIE_TXQ_NUM);
	}
}

static int btintel_pcie_recv_event(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct hci_event_hdr *hdr = (void *)skb->data;
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);

	if (skb->len > HCI_EVENT_HDR_SIZE && hdr->evt == 0xff &&
	    hdr->plen > 0) {
		const void *ptr = skb->data + HCI_EVENT_HDR_SIZE + 1;
		unsigned int len = skb->len - HCI_EVENT_HDR_SIZE - 1;

		if (btintel_test_flag(hdev, INTEL_BOOTLOADER)) {
			switch (skb->data[2]) {
			case 0x02:
				/* When switching to the operational firmware
				 * the device sends a vendor specific event
				 * indicating that the bootup completed.
				 */
				btintel_bootup(hdev, ptr, len);

				/* If bootup event is from operational image,
				 * driver needs to write sleep control register to
				 * move into D0 state
				 */
				if (btintel_pcie_in_op(data)) {
					btintel_pcie_wr_sleep_cntrl(data, BTINTEL_PCIE_STATE_D0);
					data->alive_intr_ctxt = BTINTEL_PCIE_INTEL_HCI_RESET2;
					kfree_skb(skb);
					return 0;
				}

				if (btintel_pcie_in_iml(data)) {
					/* In case of IML, there is no concept
					 * of D0 transition. Just mimic as if
					 * IML moved to D0 by clearing INTEL_WAIT_FOR_D0
					 * bit and waking up the task waiting on
					 * INTEL_WAIT_FOR_D0. This is required
					 * as intel_boot() is common function for
					 * both IML and OP image loading.
					 */
					if (btintel_test_and_clear_flag(data->hdev,
									INTEL_WAIT_FOR_D0))
						btintel_wake_up_flag(data->hdev,
								     INTEL_WAIT_FOR_D0);
				}
				kfree_skb(skb);
				return 0;
			case 0x06:
				/* When the firmware loading completes the
				 * device sends out a vendor specific event
				 * indicating the result of the firmware
				 * loading.
				 */
				btintel_secure_send_result(hdev, ptr, len);
				kfree_skb(skb);
				return 0;
			}
		}

		/* This is a debug event that comes from IML and OP image when it
		 * starts execution. There is no need pass this event to stack.
		 */
		if (skb->data[2] == 0x97) {
			hci_recv_diag(hdev, skb);
			return 0;
		}
	}

	return hci_recv_frame(hdev, skb);
}
/* Process the received rx data
 * It check the frame header to identify the data type and create skb
 * and calling HCI API
 */
static int btintel_pcie_recv_frame(struct btintel_pcie_data *data,
				       struct sk_buff *skb)
{
	int ret;
	u8 pkt_type;
	u32 plen;
	u32 pcie_pkt_type;
	void *pdata;
	struct hci_dev *hdev = READ_ONCE(data->hdev);

	/* RX can start before hdev is published (see btintel_pcie_setup()).
	 * No command can be pending yet, so drop the frame.
	 */
	if (!hdev) {
		kfree_skb(skb);
		return -ENODEV;
	}

	spin_lock(&data->hci_rx_lock);

	/* The first 4 bytes indicates the Intel PCIe specific packet type */
	pdata = skb_pull_data(skb, BTINTEL_PCIE_HCI_TYPE_LEN);
	if (!pdata) {
		bt_dev_err(hdev, "Corrupted packet received");
		ret = -EILSEQ;
		goto exit_error;
	}

	pcie_pkt_type = get_unaligned_le32(pdata);

	switch (pcie_pkt_type) {
	case BTINTEL_PCIE_HCI_ACL_PKT:
		if (skb->len >= HCI_ACL_HDR_SIZE) {
			plen = HCI_ACL_HDR_SIZE + __le16_to_cpu(hci_acl_hdr(skb)->dlen);
			pkt_type = HCI_ACLDATA_PKT;
		} else {
			bt_dev_err(hdev, "ACL packet is too short");
			ret = -EILSEQ;
			goto exit_error;
		}
		break;

	case BTINTEL_PCIE_HCI_SCO_PKT:
		if (skb->len >= HCI_SCO_HDR_SIZE) {
			plen = HCI_SCO_HDR_SIZE + hci_sco_hdr(skb)->dlen;
			pkt_type = HCI_SCODATA_PKT;
		} else {
			bt_dev_err(hdev, "SCO packet is too short");
			ret = -EILSEQ;
			goto exit_error;
		}
		break;

	case BTINTEL_PCIE_HCI_EVT_PKT:
		if (skb->len >= HCI_EVENT_HDR_SIZE) {
			plen = HCI_EVENT_HDR_SIZE + hci_event_hdr(skb)->plen;
			pkt_type = HCI_EVENT_PKT;
		} else {
			bt_dev_err(hdev, "Event packet is too short");
			ret = -EILSEQ;
			goto exit_error;
		}
		break;

	case BTINTEL_PCIE_HCI_ISO_PKT:
		if (skb->len >= HCI_ISO_HDR_SIZE) {
			plen = HCI_ISO_HDR_SIZE + __le16_to_cpu(hci_iso_hdr(skb)->dlen);
			pkt_type = HCI_ISODATA_PKT;
		} else {
			bt_dev_err(hdev, "ISO packet is too short");
			ret = -EILSEQ;
			goto exit_error;
		}
		break;

	default:
		bt_dev_err(hdev, "Invalid packet type received: 0x%4.4x",
			   pcie_pkt_type);
		ret = -EINVAL;
		goto exit_error;
	}

	if (skb->len < plen) {
		bt_dev_err(hdev, "Received corrupted packet. type: 0x%2.2x",
			   pkt_type);
		ret = -EILSEQ;
		goto exit_error;
	}

	bt_dev_dbg(hdev, "pkt_type: 0x%2.2x len: %u", pkt_type, plen);

	hci_skb_pkt_type(skb) = pkt_type;
	hdev->stat.byte_rx += plen;
	skb_trim(skb, plen);

	if (data->log_mask & BTINTEL_PCIE_DUMP_RX) {
		if (pkt_type == HCI_EVENT_PKT)
			bt_dev_info(hdev, "RX %s evt=0x%02x len=%u",
				    btintel_pcie_pkt_type_str(pkt_type),
				    ((struct hci_event_hdr *)skb->data)->evt,
				    plen);
		else if (pkt_type == HCI_ACLDATA_PKT)
			bt_dev_info(hdev, "RX %s handle=0x%04x len=%u",
				    btintel_pcie_pkt_type_str(pkt_type),
				    le16_to_cpu(hci_acl_hdr(skb)->handle) & 0x0fff,
				    plen);
		else
			bt_dev_info(hdev, "RX %s len=%u",
				    btintel_pcie_pkt_type_str(pkt_type), plen);
		btintel_pcie_hex_dump(data, "[RX]", skb->data, skb->len);
	}

	if (pcie_pkt_type == BTINTEL_PCIE_HCI_EVT_PKT)
		ret = btintel_pcie_recv_event(hdev, skb);
	else
		ret = hci_recv_frame(hdev, skb);
	skb = NULL; /* skb is freed in the callee  */

exit_error:
	kfree_skb(skb);

	if (ret)
		hdev->stat.err_rx++;

	spin_unlock(&data->hci_rx_lock);

	return ret;
}

static void btintel_pcie_read_hwexp(struct btintel_pcie_data *data)
{
	int err, offset, pending;
	u32 len;
	struct sk_buff *skb;
	u8 *buf, prefix[64];
	u32 addr, val;
	u16 pkt_len;

	struct tlv {
		u8	type;
		__le16	len;
		u8	val[];
	} __packed;

	struct tlv *tlv;

	switch (data->dmp_hdr.cnvi_top & 0xfff) {
	case BTINTEL_CNVI_BLAZARI:
	case BTINTEL_CNVI_BLAZARIW:
		/* only from step B0 onwards */
		if (INTEL_CNVX_TOP_STEP(data->dmp_hdr.cnvi_top) != 0x01)
			return;
		break;
	case BTINTEL_CNVI_SCP:
	case BTINTEL_CNVI_SCP2:
	case BTINTEL_CNVI_SCP2_C0:
	case BTINTEL_CNVI_SCP2F:
	case BTINTEL_CNVI_DRACO:
		break;
	default:
		bt_dev_err(data->hdev, "Unsupported cnvi 0x%8.8x", data->dmp_hdr.cnvi_top);
		return;
	}

	len = data->dump_info.exception_dump_len;
	addr = data->dump_info.exception_dump_addr;

	if (!addr || len < sizeof(__le32) || len > SZ_4K) {
		bt_dev_err(data->hdev, "Invalid exception address: 0x%8.8x or length: %u",
			   addr, len);
		return;
	}

	/* Ensure size is 4-byte aligned; btintel_pcie_read_device_mem()
	 * reads device memory in 4-byte units.
	 */
	len = ALIGN_DOWN(len, 4);

	buf = kzalloc(len, GFP_KERNEL);
	if (!buf)
		goto exit_on_error;

	err = btintel_pcie_read_device_mem(data, buf, addr, len);
	if (err)
		goto exit_on_error;

	val = get_unaligned_le32(buf);
	if (val != BTINTEL_PCIE_MAGIC_NUM) {
		bt_dev_err(data->hdev, "Invalid exception dump signature: 0x%8.8x",
			   val);
		goto exit_on_error;
	}

	snprintf(prefix, sizeof(prefix), "Bluetooth: %s: ", bt_dev_name(data->hdev));

	offset = 4;
	do {
		pending = len - offset;
		if (pending < sizeof(*tlv))
			break;
		tlv = (struct tlv *)(buf + offset);

		/* If type == 0, then there are no more TLVs to be parsed */
		if (!tlv->type) {
			bt_dev_dbg(data->hdev, "Invalid TLV type 0");
			break;
		}
		pkt_len = le16_to_cpu(tlv->len);
		offset += sizeof(*tlv);
		pending = len - offset;
		if (pkt_len > pending)
			break;

		offset += pkt_len;

		 /* Only TLVs of type == 1 are HCI events, no need to process other
		  * TLVs
		  */
		if (tlv->type != 1)
			continue;

		bt_dev_dbg(data->hdev, "TLV packet length: %u", pkt_len);
		if (pkt_len > HCI_MAX_EVENT_SIZE)
			break;
		skb = bt_skb_alloc(pkt_len, GFP_KERNEL);
		if (!skb)
			goto exit_on_error;
		hci_skb_pkt_type(skb) = HCI_EVENT_PKT;
		skb_put_data(skb, tlv->val, pkt_len);

		/* copy Intel specific pcie packet type */
		val = BTINTEL_PCIE_HCI_EVT_PKT;
		memcpy(skb_push(skb, BTINTEL_PCIE_HCI_TYPE_LEN), &val,
		       BTINTEL_PCIE_HCI_TYPE_LEN);

		print_hex_dump(KERN_DEBUG, prefix, DUMP_PREFIX_OFFSET, 16, 1,
			       tlv->val, pkt_len, false);

		btintel_pcie_recv_frame(data, skb);
	} while (offset < len);

exit_on_error:
	kfree(buf);
}

static int btintel_pcie_dump_fwtrigger_event(struct btintel_pcie_data *data)
{
	struct btintel_pcie_fwtrigger_evt *evt;
	struct sk_buff *skb;
	unsigned int len;
	int err;
	u8 *buf;

	if (!data->debug_evt_size || !data->debug_evt_addr)
		return -EINVAL;

	len = data->debug_evt_size;

	len = ALIGN_DOWN(len, 4);

	if (len < sizeof(*evt) || len > HCI_MAX_EVENT_SIZE) {
		bt_dev_err(data->hdev, "Invalid FW trigger data size (%u bytes)", len);
		return -EINVAL;
	}

	buf = kzalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	err = btintel_pcie_read_device_mem(data, buf, data->debug_evt_addr,
					   len);
	if (err)
		goto exit_on_error;

	evt = (void *)buf;
	bt_dev_dbg(data->hdev, "event type: 0x%2.2x event id: 0x%4.4x len: %u",
		   evt->event_type, le16_to_cpu(evt->event_id), len);

	skb = bt_skb_alloc(len, GFP_KERNEL);
	if (!skb) {
		err = -ENOMEM;
		goto exit_on_error;
	}
	skb_put_data(skb, buf, len);

	hci_recv_diag(data->hdev, skb);
	err = 0;

exit_on_error:
	kfree(buf);
	return err;
}

/* Queue a coredump dump_traces() pass.
 *
 * Returns true if a new coredump was queued, false if one was already
 * in-flight (the BTINTEL_PCIE_COREDUMP_INPROGRESS bit serves as the
 * single-writer guard for the @coredump_work item) or the workqueue is
 * disabled (reset / remove in progress).
 *
 * Always queue this AFTER any companion event-reader work (hwexp /
 * fwtrigger) so that, on the ordered @dump_workqueue, the event reader
 * runs first and the trigger metadata is populated before dump_traces
 * consumes it.
 */
static bool btintel_pcie_queue_coredump(struct btintel_pcie_data *data,
					u16 trigger_reason, u32 yoyo_tp)
{
	if (test_and_set_bit(BTINTEL_PCIE_COREDUMP_INPROGRESS, &data->flags))
		return false;

	data->dmp_hdr.trigger_reason = trigger_reason;
	data->dmp_hdr.yoyo_timepoint = yoyo_tp;

	if (queue_work(data->dump_workqueue, &data->coredump_work))
		return true;

	/* Workqueue is disabled (reset/remove drained it). Release the
	 * guard so a later trigger, after re-probe, can succeed.
	 */
	clear_bit(BTINTEL_PCIE_COREDUMP_INPROGRESS, &data->flags);
	return false;
}

static bool btintel_pcie_dump_rate_limited(struct btintel_pcie_data *data)
{
	u64 last = atomic64_read(&data->last_dump_jiffies64);

	return last && time_before64(get_jiffies_64(), last +
			secs_to_jiffies(BTINTEL_PCIE_DBG_DUMP_COLLECT_MIN_INTERVAL_SEC));
}

/* Consume the user-trigger flag and disarm the doorbell timeout. Returns
 * true when the interrupt answers a pending user-triggered doorbell.
 */
static bool btintel_pcie_consume_user_dump(struct btintel_pcie_data *data)
{
	if (!test_and_clear_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags))
		return false;

	cancel_delayed_work(&data->user_dump_work);
	wake_up(&data->user_dump_wait_q);
	return true;
}

/* Queue the dump a consumed doorbell request asked for. D3 entry borrows the
 * user-trigger doorbell, so its dump carries the D3 reason and timepoint.
 */
static bool btintel_pcie_queue_user_dump(struct btintel_pcie_data *data)
{
	u32 tp = READ_ONCE(data->user_dump_tp);
	u16 reason = BTINTEL_PCIE_TRIGGER_REASON_USER_TRIGGER;

	if (tp == BTINTEL_PCIE_TP_HOST_D3_START)
		reason = BTINTEL_PCIE_TRIGGER_REASON_D0_EXIT;

	return btintel_pcie_queue_coredump(data, reason, tp);
}

static void btintel_pcie_msix_fw_trigger_handler(struct btintel_pcie_data *data)
{
	bt_dev_dbg(data->hdev, "Received firmware smart trigger cause");

	/* While a doorbell reply is pending, a real firmware trigger cannot be
	 * told apart and is taken as the reply.
	 */
	if (test_bit(BTINTEL_PCIE_COREDUMP_INPROGRESS, &data->flags) &&
	    btintel_pcie_consume_user_dump(data)) {
		bt_dev_warn(data->hdev,
			    "user-triggered dump dropped: dump already in progress");
		return;
	}

	/* Per-work guard: deduplicate concurrent FW-trigger interrupts.
	 * Cleared at the tail of btintel_pcie_fwtrigger_worker() on the
	 * FW-initiated path, or inline on the user-triggered path.
	 */
	if (test_and_set_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS,
			     &data->flags)) {
		if (btintel_pcie_consume_user_dump(data))
			bt_dev_warn(data->hdev,
				    "user-triggered dump dropped: dump already in progress");
		return;
	}

	if (btintel_pcie_dump_rate_limited(data)) {
		if (btintel_pcie_consume_user_dump(data)) {
			bt_dev_warn(data->hdev,
				    "user-triggered dump rate-limited (< 1 sec since last dump)");
			clear_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS,
				  &data->flags);
			return;
		}

		/* Only the dump is limited; still report the FW event */
		bt_dev_warn(data->hdev,
			    "fwTriggerDump dump skipped: rate-limited (< 1 sec since last dump)");
		if (!queue_work(data->dump_workqueue, &data->fwtrigger_work))
			clear_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS,
				  &data->flags);
		return;
	}

	/* A doorbell-initiated flush has no firmware event to read, so skip
	 * fwtrigger_work and release the guard here.
	 */
	if (btintel_pcie_consume_user_dump(data)) {
		if (!btintel_pcie_queue_user_dump(data))
			bt_dev_warn(data->hdev,
				    "user-triggered dump dropped: coredump not queued");
		clear_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS, &data->flags);
		return;
	}

	if (!queue_work(data->dump_workqueue, &data->fwtrigger_work)) {
		clear_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS, &data->flags);
		return;
	}

	btintel_pcie_queue_coredump(data, BTINTEL_PCIE_TRIGGER_REASON_FW_SOFT_TRIG,
				    BTINTEL_PCIE_TP_FW_RSP_OR_NOTIF);
}

static void btintel_pcie_msix_hw_exp_handler(struct btintel_pcie_data *data)
{
	bt_dev_err(data->hdev, "Received hw exception interrupt");

	/* A halted core cannot answer a pending doorbell */
	btintel_pcie_consume_user_dump(data);

	/* CORE_HALTED is the single-writer guard for this handler. It is
	 * set once on first HW exception and cleared only by re-probe
	 * (data is reallocated), so it also serializes hwexp_work
	 * scheduling without needing a separate bit.
	 */
	if (test_and_set_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags))
		return;

	/* Queue companion coredump first so it is appended after hwexp_work
	 * on the ordered @dump_workqueue (preserves the original
	 * coredump-then-hwexp ordering).
	 */
	btintel_pcie_queue_coredump(data, BTINTEL_PCIE_TRIGGER_REASON_FW_ASSERT,
				    BTINTEL_PCIE_TP_FW_ASSERT);

	queue_work(data->dump_workqueue, &data->hwexp_work);
}

static void btintel_pcie_coredump_worker(struct work_struct *work)
{
	struct btintel_pcie_data *data = container_of(work,
					struct btintel_pcie_data, coredump_work);

	/* hdev is NULL until it is registered and published by
	 * btintel_pcie_setup() or btintel_pcie_setup_hdev(), and is cleared on
	 * teardown after disable_work_sync() drains us; bail in that case.
	 */
	if (!READ_ONCE(data->hdev))
		goto out;

	/* When firmware routes debug traces to the WiFi DBGC, no host
	 * DBGC buffers were allocated, so there is nothing to dump here.
	 */
	if (btintel_pcie_dbg_to_wifi(data)) {
		bt_dev_info(data->hdev,
			    "Skipping coredump: debug traces routed to WiFi DBGC");
		goto out;
	}

	/* Stage the region mask of the trigger configured for this dump's
	 * timepoint. Dump timepoints carry no HCI commands or config sets.
	 */
	btintel_pcie_yoyo_handle_trigger(data, data->dmp_hdr.yoyo_timepoint);

	btintel_pcie_dump_traces(data->hdev);
	/* 0 means no dump yet, so never store it */
	atomic64_set(&data->last_dump_jiffies64, get_jiffies_64() ?: 1);
out:
	/* Release guard last so a new trigger can run only after this
	 * pass has fully completed (including dev_coredumpv()).
	 */
	clear_bit(BTINTEL_PCIE_COREDUMP_INPROGRESS, &data->flags);
}

static void btintel_pcie_hwexp_worker(struct work_struct *work)
{
	struct btintel_pcie_data *data = container_of(work,
					struct btintel_pcie_data, hwexp_work);

	if (!data->hdev)
		return;

	/* Unlike usb products, controller will not send hardware exception
	 * event on exception. Instead controller writes the hardware event
	 * to device memory along with optional debug events, raises MSIX
	 * and halts. Driver shall read the exception event from device
	 * memory and passes it to the stack for further processing.
	 *
	 * Re-entry is gated by BTINTEL_PCIE_CORE_HALTED in the IRQ
	 * handler, which is only cleared by re-probe; no per-work bit
	 * is needed here.
	 */
	btintel_pcie_read_hwexp(data);
}

static void btintel_pcie_fwtrigger_worker(struct work_struct *work)
{
	struct btintel_pcie_data *data = container_of(work,
					struct btintel_pcie_data, fwtrigger_work);
	int err;

	if (!data->hdev)
		goto out;

	err = btintel_pcie_dump_fwtrigger_event(data);
	if (err)
		bt_dev_warn(data->hdev, "failed to log fwtrigger event");
out:
	/* Release guard last; matches set in fw_trigger handler. */
	clear_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS, &data->flags);
}

/* FW did not answer the DBGC flush doorbell in time; collect directly.
 *
 * A doorbell reply and a firmware trigger raise the same interrupt, so only
 * USER_TRIGGERED_DUMP tells them apart. The worker claims the flag
 * atomically, so it and the interrupt handler never both own one request. A
 * late reply that arrives after the claim is handled as a firmware trigger;
 * the COREDUMP_INPROGRESS guard still ensures a single dump, and the worst
 * case is an extra diagnostic frame or a misleading warning.
 */
static void btintel_pcie_user_dump_worker(struct work_struct *work)
{
	struct btintel_pcie_data *data = container_of(to_delayed_work(work),
					struct btintel_pcie_data, user_dump_work);

	if (!data->hdev ||
	    !test_and_clear_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags))
		return;

	wake_up(&data->user_dump_wait_q);

	if (btintel_pcie_dump_rate_limited(data) ||
	    !btintel_pcie_queue_user_dump(data)) {
		bt_dev_warn(data->hdev,
			    "DBGC flush doorbell timed out, dump dropped: busy or rate-limited");
		return;
	}

	bt_dev_warn(data->hdev,
		    "DBGC flush doorbell timed out, collecting dump directly");
}

static void btintel_pcie_mbox_worker(struct work_struct *work)
{
	struct btintel_pcie_data *data = container_of(work,
					struct btintel_pcie_data, mbox_work);

	if (!data->hdev)
		goto out;

	btintel_parse_mbox_tlv(data);
out:
	/* Release guard last; matches set in gp1 handler. */
	clear_bit(BTINTEL_PCIE_MAIL_BOX_INTR, &data->flags);
}

static void btintel_pcie_rx_work(struct work_struct *work)
{
	struct btintel_pcie_data *data = container_of(work,
					struct btintel_pcie_data, rx_work);
	struct sk_buff *skb;

	/* Process the sk_buf in queue and send to the HCI layer */
	while ((skb = skb_dequeue(&data->rx_skb_q))) {
		btintel_pcie_recv_frame(data, skb);
	}
}

/* create sk_buff with data and save it to queue and start RX work */
static int btintel_pcie_submit_rx_work(struct btintel_pcie_data *data, u8 status,
				       void *buf)
{
	int ret, len;
	struct rfh_hdr *rfh_hdr;
	struct sk_buff *skb;

	rfh_hdr = buf;

	len = rfh_hdr->packet_len;
	if (len == 0 || len > BTINTEL_PCIE_BUFFER_SIZE - sizeof(*rfh_hdr)) {
		bt_dev_err(data->hdev, "Invalid packet_len %d (max %zu)", len,
			   BTINTEL_PCIE_BUFFER_SIZE - sizeof(*rfh_hdr));
		ret = -EINVAL;
		goto resubmit;
	}

	/* Remove RFH header */
	buf += sizeof(*rfh_hdr);

	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb)
		goto resubmit;

	skb_put_data(skb, buf, len);
	skb_queue_tail(&data->rx_skb_q, skb);
	queue_work(data->workqueue, &data->rx_work);

resubmit:
	ret = btintel_pcie_submit_rx(data);

	return ret;
}

/* Handles the MSI-X interrupt for rx queue 1 which is for RX */
static void btintel_pcie_msix_rx_handle(struct btintel_pcie_data *data)
{
	u16 cr_hia, cr_tia;
	struct rxq *rxq;
	struct urbd1 *urbd1;
	struct data_buf *buf;
	int ret;
	struct hci_dev *hdev = data->hdev;

	cr_hia = READ_ONCE(data->ia.cr_hia[BTINTEL_PCIE_RXQ_NUM]);
	cr_tia = READ_ONCE(data->ia.cr_tia[BTINTEL_PCIE_RXQ_NUM]);

	bt_dev_dbg(hdev, "RXQ: cr_hia: %u  cr_tia: %u", cr_hia, cr_tia);

	/* Check CR_TIA and CR_HIA for change */
	if (cr_tia == cr_hia)
		return;

	rxq = &data->rxq;

	if (cr_hia >= rxq->count || cr_tia >= rxq->count) {
		bt_dev_err(hdev, "RXQ: invalid cr_hia %u cr_tia %u",
			   cr_hia, cr_tia);
		return;
	}

	/* The firmware sends multiple CD in a single MSI-X and it needs to
	 * process all received CDs in this interrupt.
	 */
	while (cr_tia != cr_hia) {
		urbd1 = &rxq->urbd1s[cr_tia];
		ipc_print_urbd1(data->hdev, urbd1, cr_tia);

		if (urbd1->frbd_tag >= rxq->count) {
			bt_dev_err(hdev, "RXQ: invalid frbd_tag %u",
				   urbd1->frbd_tag);
			return;
		}

		buf = &rxq->bufs[urbd1->frbd_tag];
		if (!buf) {
			bt_dev_err(hdev, "RXQ: failed to get the DMA buffer for %d",
				   urbd1->frbd_tag);
			return;
		}

		ret = btintel_pcie_submit_rx_work(data, urbd1->status,
						  buf->data);
		if (ret) {
			bt_dev_err(hdev, "RXQ: failed to submit rx request");
			return;
		}

		cr_tia = (cr_tia + 1) % rxq->count;
		data->ia.cr_tia[BTINTEL_PCIE_RXQ_NUM] = cr_tia;
		ipc_print_ia_ring(data->hdev, &data->ia, BTINTEL_PCIE_RXQ_NUM);
	}
}

static inline bool btintel_pcie_is_rxq_empty(struct btintel_pcie_data *data)
{
	return data->ia.cr_hia[BTINTEL_PCIE_RXQ_NUM] == data->ia.cr_tia[BTINTEL_PCIE_RXQ_NUM];
}

static inline bool btintel_pcie_is_txackq_empty(struct btintel_pcie_data *data)
{
	return data->ia.cr_tia[BTINTEL_PCIE_TXQ_NUM] == data->ia.cr_hia[BTINTEL_PCIE_TXQ_NUM];
}

static bool btintel_pcie_hw_rfkill_doorbell(struct btintel_pcie_data *data,
					    bool state)
{
	unsigned long flags;
	u32 reg;
	int err;

	/* Set under ipc_lock so a late GP2 for a previous doorbell cannot
	 * complete this one.
	 */
	spin_lock_irqsave(&data->ipc_lock, flags);
	WRITE_ONCE(data->rfkill_wait_state, state);
	WRITE_ONCE(data->rfkill_wait_done, false);
	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_IPC_CONTROL_REG);
	if (state)
		reg |= BTINTEL_PCIE_CSR_IPC_CONTROL_HW_RFKILL;
	else
		reg &= ~BTINTEL_PCIE_CSR_IPC_CONTROL_HW_RFKILL;
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_IPC_CONTROL_REG, reg);
	spin_unlock_irqrestore(&data->ipc_lock, flags);

	err = wait_event_timeout(data->rfkill_wait_q,
				 READ_ONCE(data->rfkill_wait_done),
				 msecs_to_jiffies(BTINTEL_PCIE_HW_RFKILL_INTERRUPT_TIMEOUT));
	if (!err) {
		bt_dev_err(data->hdev, "Timeout (%u ms) on alive interrupt for RFKILL",
			   BTINTEL_PCIE_HW_RFKILL_INTERRUPT_TIMEOUT);
		return false;
	}

	return true;
}

static void btintel_pcie_hw_rfkill_delay_work(struct work_struct *wk)
{
	struct btintel_pcie_data *data =
		container_of(wk, struct btintel_pcie_data, hw_rfkill_work.work);
	u32 func_ctrl, ipc_ctrl;
	bool set_rfkill, first_check, released;

	if (!data->hdev)
		return;

	/* Firmware is not ready for the rfkill handshake before setup
	 * completes; setup schedules its own state check afterwards.
	 */
	if (!test_bit(BTINTEL_PCIE_SETUP_DONE, &data->flags) ||
	    test_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags))
		return;

	/* Intentional: with the fatal error test mode enabled, the post-setup
	 * injection consumes this rfkill pass, so the initial rfkill check is
	 * deferred to the next pass. This avoids a second, back-to-back
	 * injection while the recovery caused by the first one is running.
	 */
	if (btintel_pcie_fatal_err_post_setup_pending(data))
		return;

	/* Do not report an initial clear when rfkill was never asserted.
	 * After resume, however, a previously asserted rfkill must be
	 * cleared and reported to the HCI stack.
	 */
	first_check = test_and_clear_bit(BTINTEL_PCIE_HW_RFKILL_STATE_CHECK,
					 &data->flags);

	func_ctrl = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_FUNC_CTRL_REG);
	ipc_ctrl = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_IPC_CONTROL_REG);

	set_rfkill = !(func_ctrl & BTINTEL_PCIE_CSR_FUNC_CTRL_HW_RFKILL) &&
		     !(ipc_ctrl & BTINTEL_PCIE_CSR_IPC_CONTROL_HW_RFKILL);
	if (set_rfkill) {
		bt_dev_dbg(data->hdev, "hw rfkill on");
		/* Fatal error test mode: inject on every rfkill assertion seen
		 * here, not only on a transition. A work run queued behind the
		 * post-setup injection may inject once more.
		 */
		if (btintel_pcie_fatal_err_handle_rfkill(data, true))
			return;
		set_bit(BTINTEL_PCIE_HWRFKILL_ON, &data->flags);
		hci_rfkill_set_hw_state(data->hdev, true);
	} else {
		bt_dev_dbg(data->hdev, "hw rfkill off");
		if (btintel_pcie_fatal_err_handle_rfkill(data, false))
			return;
		/* Nothing changed at the initial post-setup check, so there
		 * is no transition to report.
		 */
		if (first_check &&
		    !test_bit(BTINTEL_PCIE_HWRFKILL_ON, &data->flags))
			return;

		/* Switch still asserted; IPC_CONTROL only holds the ack that
		 * shutdown sent, so this is not a release.
		 */
		if (!(func_ctrl & BTINTEL_PCIE_CSR_FUNC_CTRL_HW_RFKILL))
			return;

		mutex_lock(&data->rfkill_doorbell_lock);
		released = btintel_pcie_hw_rfkill_doorbell(data, false);
		if (released)
			clear_bit(BTINTEL_PCIE_HWRFKILL_ON, &data->flags);
		mutex_unlock(&data->rfkill_doorbell_lock);

		if (released)
			hci_rfkill_set_hw_state(data->hdev, false);
	}
}

static void btintel_delayed_hw_rfkill(struct btintel_pcie_data *data,
				      bool delay)
{
	mod_delayed_work(system_wq, &data->hw_rfkill_work,
			 delay ? msecs_to_jiffies(BTINTEL_PCIE_HW_RFKILL_DELAY) : 0);
}

static void btintel_pcie_msix_gp2_handler(struct btintel_pcie_data *data)
{
	unsigned long flags;
	u32 reg, boot_stage_reg;
	bool state, done;

	spin_lock_irqsave(&data->ipc_lock, flags);
	boot_stage_reg = btintel_pcie_rd_reg32(data,
					       BTINTEL_PCIE_CSR_BOOT_STAGE_REG);
	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_IPC_STATUS_REG);
	state = READ_ONCE(data->rfkill_wait_state);

	if (state &&
	    (reg & BTINTEL_PCIE_CSR_IPC_STATUS_HW_RFKILL) &&
	    (boot_stage_reg & BTINTEL_PCIE_CSR_BOOT_STAGE_HW_RFKILL_STATE)) {
		bt_dev_dbg(data->hdev,
			   "firmware done handling HW RF-KILL SET state update");
		WRITE_ONCE(data->rfkill_wait_done, true);
	}

	if (!state &&
	    !(reg & BTINTEL_PCIE_CSR_IPC_STATUS_HW_RFKILL) &&
	    !(boot_stage_reg & BTINTEL_PCIE_CSR_BOOT_STAGE_HW_RFKILL_STATE)) {
		bt_dev_dbg(data->hdev,
			   "firmware done handling HW RF-KILL CLEAR state update");
		WRITE_ONCE(data->rfkill_wait_done, true);
	}

	done = READ_ONCE(data->rfkill_wait_done);
	spin_unlock_irqrestore(&data->ipc_lock, flags);

	if (done)
		wake_up(&data->rfkill_wait_q);
}

static irqreturn_t btintel_pcie_irq_msix_handler(int irq, void *dev_id)
{
	struct msix_entry *entry = dev_id;
	struct btintel_pcie_data *data = btintel_pcie_get_data(entry);
	u32 intr_fh, intr_hw, hw_mask;

	spin_lock(&data->irq_lock);
	intr_fh = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_MSIX_FH_INT_CAUSES);
	intr_hw = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_CAUSES);
	hw_mask = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK);

	/* Clear causes registers to avoid being handling the same cause */
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_FH_INT_CAUSES, intr_fh);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_CAUSES, intr_hw);
	spin_unlock(&data->irq_lock);

	if (unlikely(!(intr_fh | intr_hw))) {
		/* Ignore interrupt, inta == 0 */
		bt_warn_ratelimited("Bluetooth: btintel_pcie: Received spurious interrupt\n");
		btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_AUTOMASK_ST,
				      BIT(entry->entry));
		return IRQ_NONE;
	}

	/* This interrupt is raised when there is an hardware exception */
	if (intr_hw & BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HWEXP)
		btintel_pcie_msix_hw_exp_handler(data);

	if (intr_hw & BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP1)
		btintel_pcie_msix_gp1_handler(data);

	if (intr_hw & BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP2)
		btintel_pcie_msix_gp2_handler(data);

	/* For TX */
	if (intr_fh & BTINTEL_PCIE_MSIX_FH_INT_CAUSES_0) {
		btintel_pcie_msix_tx_handle(data);
		if (!btintel_pcie_is_rxq_empty(data))
			btintel_pcie_msix_rx_handle(data);
	}

	/* For RX */
	if (intr_fh & BTINTEL_PCIE_MSIX_FH_INT_CAUSES_1) {
		btintel_pcie_msix_rx_handle(data);
		if (!btintel_pcie_is_txackq_empty(data))
			btintel_pcie_msix_tx_handle(data);
	}

	/* A masked cause still latches; ignore it once masked (suspend). */
	if ((intr_hw & BTINTEL_PCIE_MSIX_HW_INT_CAUSES_FWTRIG) &&
	    !(hw_mask & BTINTEL_PCIE_MSIX_HW_INT_CAUSES_FWTRIG))
		btintel_pcie_msix_fw_trigger_handler(data);

	/* A masked cause still latches; ignore it once masked. */
	if ((intr_hw & BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HW_RFKILL) &&
	    !(hw_mask & BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HW_RFKILL))
		btintel_delayed_hw_rfkill(data, false);

	/* This interrupt is triggered by the firmware after updating
	 * boot_stage register and image_response register
	 */
	if (intr_hw & BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP0)
		btintel_pcie_msix_gp0_handler(data);

	/*
	 * Before sending the interrupt the HW disables it to prevent a nested
	 * interrupt. This is done by writing 1 to the corresponding bit in
	 * the mask register. After handling the interrupt, it should be
	 * re-enabled by clearing this bit. This register is defined as write 1
	 * clear (W1C) register, meaning that it's cleared by writing 1
	 * to the bit.
	 */
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_AUTOMASK_ST,
			      BIT(entry->entry));

	return IRQ_HANDLED;
}

/* This function requests the irq for MSI-X and registers the handlers per irq.
 * Currently, it requests only 1 irq for all interrupt causes.
 */
static int btintel_pcie_setup_irq(struct btintel_pcie_data *data)
{
	int err;
	int num_irqs, i, j;

	for (i = 0; i < BTINTEL_PCIE_MSIX_VEC_MAX; i++)
		data->msix_entries[i].entry = i;

	num_irqs = pci_alloc_irq_vectors(data->pdev, BTINTEL_PCIE_MSIX_VEC_MIN,
					 BTINTEL_PCIE_MSIX_VEC_MAX, PCI_IRQ_MSIX);
	if (num_irqs < 0)
		return num_irqs;

	data->alloc_vecs = num_irqs;
	data->msix_enabled = 1;
	data->def_irq = 0;

	/* setup irq handler */
	for (i = 0; i < data->alloc_vecs; i++) {
		struct msix_entry *msix_entry;

		msix_entry = &data->msix_entries[i];
		msix_entry->vector = pci_irq_vector(data->pdev, i);

		err = devm_request_threaded_irq(&data->pdev->dev,
						msix_entry->vector,
						NULL,
						btintel_pcie_irq_msix_handler,
						IRQF_ONESHOT | IRQF_SHARED,
						KBUILD_MODNAME,
						msix_entry);
		if (err) {
			for (j = 0; j < i; j++)
				devm_free_irq(&data->pdev->dev,
					      data->msix_entries[j].vector,
					      &data->msix_entries[j]);
			pci_free_irq_vectors(data->pdev);
			data->alloc_vecs = 0;
			return err;
		}
	}
	return 0;
}

struct btintel_pcie_causes_list {
	u32 cause;
	u32 mask_reg;
	u8 cause_num;
};

static struct btintel_pcie_causes_list causes_list[] = {
	{ BTINTEL_PCIE_MSIX_FH_INT_CAUSES_0,	BTINTEL_PCIE_CSR_MSIX_FH_INT_MASK,	0x00 },
	{ BTINTEL_PCIE_MSIX_FH_INT_CAUSES_1,	BTINTEL_PCIE_CSR_MSIX_FH_INT_MASK,	0x01 },
	{ BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP0,	BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,	0x20 },
	{ BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP1,
	  BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK, 0x21 },
	{ BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP2,	BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,	0x22 },
	{ BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HWEXP, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,	0x23 },
	{ BTINTEL_PCIE_MSIX_HW_INT_CAUSES_FWTRIG, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,	0x25 },
	{ BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HW_RFKILL, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,	0x27 },
};

/* This function configures the interrupt masks for both HW_INT_CAUSES and
 * FH_INT_CAUSES which are meaningful to us.
 *
 * After resetting BT function via PCIE FLR or FUNC_CTRL reset, the driver
 * need to call this function again to configure since the masks
 * are reset to 0xFFFFFFFF after reset.
 */
static void btintel_pcie_config_msix(struct btintel_pcie_data *data)
{
	u32 fh = 0, hw = 0;
	int i;
	int val = data->def_irq | BTINTEL_PCIE_MSIX_NON_AUTO_CLEAR_CAUSE;

	/* Derive the masks from the supported causes. A failed reset can
	 * leave BAR reads returning all ones. Program IVARs before unmasking.
	 */
	for (i = 0; i < ARRAY_SIZE(causes_list); i++) {
		const struct btintel_pcie_causes_list *cause = &causes_list[i];
		u32 reg = BTINTEL_PCIE_CSR_MSIX_IVAR(cause->cause_num);

		btintel_pcie_wr_reg8(data, reg, val);
		if (cause->mask_reg == BTINTEL_PCIE_CSR_MSIX_FH_INT_MASK)
			fh |= cause->cause;
		else
			hw |= cause->cause;
	}

	data->fh_init_mask = fh;
	data->hw_init_mask = hw;
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_FH_INT_MASK, ~fh);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK, ~hw);
}

static int btintel_pcie_config_pcie(struct pci_dev *pdev,
				    struct btintel_pcie_data *data)
{
	int err;

	err = pcim_enable_device(pdev);
	if (err)
		return err;

	pci_set_master(pdev);

	err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (err) {
		err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
		if (err)
			return err;
	}

	data->base_addr = pcim_iomap_region(pdev, 0, KBUILD_MODNAME);
	if (IS_ERR(data->base_addr))
		return PTR_ERR(data->base_addr);

	/* Do shared hardware reset to ensure a clean start before
	 * configuring interrupts.
	 */
	err = btintel_pcie_reset_bt(data);
	if (err)
		return err;

	err = btintel_pcie_setup_irq(data);
	if (err)
		return err;

	/* Configure MSI-X with causes list */
	btintel_pcie_config_msix(data);

	return 0;
}

/* Paging is supported on all controllers except BlazarI */
static bool btintel_pcie_is_paging_supported(struct btintel_pcie_data *data)
{
	switch (data->pdev->device) {
	case BTINTEL_PCIE_DEVICE_ID_WCL_BZRI:
	case BTINTEL_PCIE_DEVICE_ID_LNL_BZRI:
		return false;
	case BTINTEL_PCIE_DEVICE_ID_PTL_FMP2:
	case BTINTEL_PCIE_DEVICE_ID_NVL_S_SCP2:
	case BTINTEL_PCIE_DEVICE_ID_NVL_Hx_SCP2:
	case BTINTEL_PCIE_DEVICE_ID_DRACO_0:
	case BTINTEL_PCIE_DEVICE_ID_DRACO_1:
	case BTINTEL_PCIE_DEVICE_ID_TTL_SCP2:
	default:
		return true;
	}
}

/* Set up the extended context info with the paging TLV and the DRAM pages
 * the controller can use for paging. All memory is device managed and is
 * released when the driver is unbound.
 */
static int btintel_pcie_alloc_ext_ctxt_info(struct btintel_pcie_data *data)
{
	struct device *dev = &data->pdev->dev;
	struct btintel_pcie_page_table *page_table;
	struct btintel_pcie_paging_tlv *paging;
	struct btintel_pcie_ext_ctxt *ext_ci;
	u32 ext_ci_size;
	size_t info_size, total_size;
	dma_addr_t p_addr, page_p_addr;
	void *v_addr;
	int i;

	info_size = ALIGN(sizeof(*ext_ci), BTINTEL_PCIE_DMA_ALIGN_128B);
	total_size = info_size + ALIGN(sizeof(*page_table),
				       BTINTEL_PCIE_DMA_ALIGN_128B);

	v_addr = dmam_alloc_coherent(dev, total_size, &p_addr,
				     GFP_KERNEL | __GFP_NOWARN);
	if (!v_addr)
		return -ENOMEM;

	ext_ci = v_addr;
	page_table = v_addr + info_size;

	ext_ci->version = cpu_to_le16(BTINTEL_PCIE_EXTCTXT_INFO_VER);
	ext_ci->size_dw = cpu_to_le16(sizeof(*paging) / sizeof(u32));

	paging = &ext_ci->paging;
	paging->type = cpu_to_le16(BTINTEL_PCIE_PAGING_TYPE);
	paging->len_dw = cpu_to_le16((sizeof(*paging) -
				      offsetof(struct btintel_pcie_paging_tlv,
					       high)) / sizeof(u32));
	paging->high = cpu_to_le32(upper_32_bits(p_addr + info_size));
	paging->low = cpu_to_le32(lower_32_bits(p_addr + info_size));
	paging->size = cpu_to_le32(sizeof(*page_table));

	page_table->num_of_pages = cpu_to_le32(BTINTEL_PCIE_PAGING_NUM_PAGES);
	page_table->bytes_per_page = cpu_to_le32(BTINTEL_PCIE_PAGING_PAGE_SIZE);

	for (i = 0; i < BTINTEL_PCIE_PAGING_NUM_PAGES; i++) {
		if (!dmam_alloc_coherent(dev, BTINTEL_PCIE_PAGING_PAGE_SIZE,
					 &page_p_addr,
					 GFP_KERNEL | __GFP_NOWARN))
			return -ENOMEM;

		page_table->pages[i].addr_high =
			cpu_to_le32(upper_32_bits(page_p_addr));
		page_table->pages[i].addr_low =
			cpu_to_le32(lower_32_bits(page_p_addr));
	}

	ext_ci_size = FIELD_PREP(BTINTEL_PCIE_EXT_CI_SIZE_MASK,
				 sizeof(*ext_ci)) |
		      BTINTEL_PCIE_EXT_CI_BLOCKING_MODE |
		      BTINTEL_PCIE_EXT_CI_VALID;

	data->ci->ext_addr = p_addr;
	data->ci->ext_size = ext_ci_size;

	return 0;
}

static void btintel_pcie_init_ci(struct btintel_pcie_data *data,
				 struct ctx_info *ci)
{
	ci->version = 0x1;
	ci->size = sizeof(*ci);
	ci->config = 0x0000;
	ci->addr_cr_hia = data->ia.cr_hia_p_addr;
	ci->addr_tr_tia = data->ia.tr_tia_p_addr;
	ci->addr_cr_tia = data->ia.cr_tia_p_addr;
	ci->addr_tr_hia = data->ia.tr_hia_p_addr;
	ci->num_cr_ia = BTINTEL_PCIE_NUM_QUEUES;
	ci->num_tr_ia = BTINTEL_PCIE_NUM_QUEUES;
	ci->addr_urbdq0 = data->txq.urbd0s_p_addr;
	ci->addr_tfdq = data->txq.tfds_p_addr;
	ci->num_tfdq = data->txq.count;
	ci->num_urbdq0 = data->txq.count;
	ci->tfdq_db_vec = BTINTEL_PCIE_TXQ_NUM;
	ci->urbdq0_db_vec = BTINTEL_PCIE_TXQ_NUM;
	ci->rbd_size = BTINTEL_PCIE_RBD_SIZE_4K;
	ci->addr_frbdq = data->rxq.frbds_p_addr;
	ci->num_frbdq = data->rxq.count;
	ci->frbdq_db_vec = BTINTEL_PCIE_RXQ_NUM;
	ci->addr_urbdq1 = data->rxq.urbd1s_p_addr;
	ci->num_urbdq1 = data->rxq.count;
	ci->urbdq_db_vec = BTINTEL_PCIE_RXQ_NUM;

	ci->dbg_output_mode = btintel_pcie_dbg_to_wifi(data) ?
			      BTINTEL_PCIE_WIFI_DBGC : BTINTEL_PCIE_DRAM;
	if (btintel_pcie_dbg_to_wifi(data)) {
		/* Firmware forwards debug traces to the WiFi DBGC, so no
		 * host DBGC buffer is needed; leave dbgc_addr/size as 0.
		 */
		ci->dbgc_addr = 0;
		ci->dbgc_size = 0;
	} else if (btintel_pcie_is_mdbgc_supported(data)) {
		ci->dbgc_addr = data->mdbgc.frag_p_addr;
		ci->dbgc_size = data->mdbgc.frag_size;
	} else {
		ci->dbgc_addr = data->dbgc.frag_p_addr;
		ci->dbgc_size = data->dbgc.frag_size;
	}

	ci->dbg_preset = 0x00;
}

static void btintel_pcie_free_txq_bufs(struct btintel_pcie_data *data,
				       struct txq *txq)
{
	/* Free data buffers first */
	dma_free_coherent(&data->pdev->dev, txq->count * BTINTEL_PCIE_BUFFER_SIZE,
			  txq->buf_v_addr, txq->buf_p_addr);
	kfree(txq->bufs);
}

static int btintel_pcie_setup_txq_bufs(struct btintel_pcie_data *data,
				       struct txq *txq)
{
	int i;
	struct data_buf *buf;

	/* Allocate the same number of buffers as the descriptor */
	txq->bufs = kmalloc_objs(*buf, txq->count);
	if (!txq->bufs)
		return -ENOMEM;

	/* Allocate full chunk of data buffer for DMA first and do indexing and
	 * initialization next, so it can be freed easily
	 */
	txq->buf_v_addr = dma_alloc_coherent(&data->pdev->dev,
					     txq->count * BTINTEL_PCIE_BUFFER_SIZE,
					     &txq->buf_p_addr,
					     GFP_KERNEL | __GFP_NOWARN);
	if (!txq->buf_v_addr) {
		kfree(txq->bufs);
		return -ENOMEM;
	}

	/* Setup the allocated DMA buffer to bufs. Each data_buf should
	 * have virtual address and physical address
	 */
	for (i = 0; i < txq->count; i++) {
		buf = &txq->bufs[i];
		buf->data_p_addr = txq->buf_p_addr + (i * BTINTEL_PCIE_BUFFER_SIZE);
		buf->data = txq->buf_v_addr + (i * BTINTEL_PCIE_BUFFER_SIZE);
	}

	return 0;
}

static void btintel_pcie_free_rxq_bufs(struct btintel_pcie_data *data,
				       struct rxq *rxq)
{
	/* Free data buffers first */
	dma_free_coherent(&data->pdev->dev, rxq->count * BTINTEL_PCIE_BUFFER_SIZE,
			  rxq->buf_v_addr, rxq->buf_p_addr);
	kfree(rxq->bufs);
}

static int btintel_pcie_setup_rxq_bufs(struct btintel_pcie_data *data,
				       struct rxq *rxq)
{
	int i;
	struct data_buf *buf;

	/* Allocate the same number of buffers as the descriptor */
	rxq->bufs = kmalloc_objs(*buf, rxq->count);
	if (!rxq->bufs)
		return -ENOMEM;

	/* Allocate full chunk of data buffer for DMA first and do indexing and
	 * initialization next, so it can be freed easily
	 */
	rxq->buf_v_addr = dma_alloc_coherent(&data->pdev->dev,
					     rxq->count * BTINTEL_PCIE_BUFFER_SIZE,
					     &rxq->buf_p_addr,
					     GFP_KERNEL | __GFP_NOWARN);
	if (!rxq->buf_v_addr) {
		kfree(rxq->bufs);
		return -ENOMEM;
	}

	/* Setup the allocated DMA buffer to bufs. Each data_buf should
	 * have virtual address and physical address
	 */
	for (i = 0; i < rxq->count; i++) {
		buf = &rxq->bufs[i];
		buf->data_p_addr = rxq->buf_p_addr + (i * BTINTEL_PCIE_BUFFER_SIZE);
		buf->data = rxq->buf_v_addr + (i * BTINTEL_PCIE_BUFFER_SIZE);
	}

	return 0;
}

static void btintel_pcie_free(struct btintel_pcie_data *data)
{
	btintel_pcie_free_rxq_bufs(data, &data->rxq);
	btintel_pcie_free_txq_bufs(data, &data->txq);

	dma_pool_free(data->dma_pool, data->dma_v_addr, data->dma_p_addr);
	dma_pool_destroy(data->dma_pool);
}

/* Allocate tx and rx queues, any related data structures and buffers.
 */
static int btintel_pcie_alloc(struct btintel_pcie_data *data)
{
	int err = 0;
	size_t total;
	dma_addr_t p_addr;
	void *v_addr;
	size_t tfd_size, frbd_size, ctx_size, ci_size, urbd0_size, urbd1_size;

	/* Allocate the chunk of DMA memory for descriptors, index array, and
	 * context information, instead of allocating individually.
	 * The DMA memory for data buffer is allocated while setting up the
	 * each queue.
	 *
	 * Total size is sum of the following and each of the individual sizes
	 * are aligned to 128 bytes before adding up.
	 *
	 *  + size of TFD * Number of descriptors in queue
	 *  + size of URBD0 * Number of descriptors in queue
	 *  + size of FRBD * Number of descriptors in queue
	 *  + size of URBD1 * Number of descriptors in queue
	 *  + size of index * Number of queues(2) * type of index array(4)
	 *  + size of context information
	 */
	tfd_size = ALIGN(sizeof(struct tfd) * BTINTEL_PCIE_TX_DESCS_COUNT,
			 BTINTEL_PCIE_DMA_ALIGN_128B);
	urbd0_size = ALIGN(sizeof(struct urbd0) * BTINTEL_PCIE_TX_DESCS_COUNT,
			   BTINTEL_PCIE_DMA_ALIGN_128B);

	frbd_size = ALIGN(sizeof(struct frbd) * BTINTEL_PCIE_RX_DESCS_COUNT,
			  BTINTEL_PCIE_DMA_ALIGN_128B);
	urbd1_size = ALIGN(sizeof(struct urbd1) * BTINTEL_PCIE_RX_DESCS_COUNT,
			   BTINTEL_PCIE_DMA_ALIGN_128B);

	ci_size = ALIGN(sizeof(u16) * BTINTEL_PCIE_NUM_QUEUES,
			BTINTEL_PCIE_DMA_ALIGN_128B);

	ctx_size = ALIGN(sizeof(struct ctx_info), BTINTEL_PCIE_DMA_ALIGN_128B);

	total = tfd_size + urbd0_size + frbd_size + urbd1_size + ctx_size + ci_size * 4;

	data->dma_pool = dma_pool_create(KBUILD_MODNAME, &data->pdev->dev,
					 total, BTINTEL_PCIE_DMA_ALIGN_128B, 0);
	if (!data->dma_pool) {
		err = -ENOMEM;
		goto exit_error;
	}

	v_addr = dma_pool_zalloc(data->dma_pool, GFP_KERNEL | __GFP_NOWARN,
				 &p_addr);
	if (!v_addr) {
		dma_pool_destroy(data->dma_pool);
		err = -ENOMEM;
		goto exit_error;
	}

	data->dma_p_addr = p_addr;
	data->dma_v_addr = v_addr;

	/* Setup descriptor count */
	data->txq.count = BTINTEL_PCIE_TX_DESCS_COUNT;
	data->rxq.count = BTINTEL_PCIE_RX_DESCS_COUNT;

	/* Setup tfds */
	data->txq.tfds_p_addr = p_addr;
	data->txq.tfds = v_addr;

	p_addr += tfd_size;
	v_addr += tfd_size;

	/* Setup urbd0 */
	data->txq.urbd0s_p_addr = p_addr;
	data->txq.urbd0s = v_addr;

	p_addr += urbd0_size;
	v_addr += urbd0_size;

	/* Setup FRBD*/
	data->rxq.frbds_p_addr = p_addr;
	data->rxq.frbds = v_addr;

	p_addr += frbd_size;
	v_addr += frbd_size;

	/* Setup urbd1 */
	data->rxq.urbd1s_p_addr = p_addr;
	data->rxq.urbd1s = v_addr;

	p_addr += urbd1_size;
	v_addr += urbd1_size;

	/* Setup data buffers for txq */
	err = btintel_pcie_setup_txq_bufs(data, &data->txq);
	if (err)
		goto exit_error_pool;

	/* Setup data buffers for rxq */
	err = btintel_pcie_setup_rxq_bufs(data, &data->rxq);
	if (err)
		goto exit_error_txq;

	/* TR Head Index Array */
	data->ia.tr_hia_p_addr = p_addr;
	data->ia.tr_hia = v_addr;
	p_addr += ci_size;
	v_addr += ci_size;

	/* TR Tail Index Array */
	data->ia.tr_tia_p_addr = p_addr;
	data->ia.tr_tia = v_addr;
	p_addr += ci_size;
	v_addr += ci_size;

	/* CR Head index Array */
	data->ia.cr_hia_p_addr = p_addr;
	data->ia.cr_hia = v_addr;
	p_addr += ci_size;
	v_addr += ci_size;

	/* CR Tail Index Array */
	data->ia.cr_tia_p_addr = p_addr;
	data->ia.cr_tia = v_addr;
	p_addr += ci_size;
	v_addr += ci_size;

	/* Setup data buffers for dbgc */
	if (btintel_pcie_dbg_to_wifi(data)) {
		/* Firmware routes traces to the WiFi DBGC; skip host DBGC
		 * buffer allocation entirely.
		 */
		err = 0;
	} else if (btintel_pcie_is_mdbgc_supported(data)) {
		err = btintel_pcie_setup_mdbgc(data);
	} else {
		err = btintel_pcie_setup_dbgc(data);
	}
	if (err)
		goto exit_error_rxq;

	/* Setup Context Information */
	data->ci = v_addr;
	data->ci_p_addr = p_addr;

	if (btintel_pcie_is_paging_supported(data)) {
		err = btintel_pcie_alloc_ext_ctxt_info(data);
		if (err)
			goto exit_error_rxq;
	}

	/* Initialize the CI */
	btintel_pcie_init_ci(data, data->ci);

	data->pcie_alloc_init = true;

	return 0;

exit_error_rxq:
	/* RX setup succeeded, so release its buffers before the shared unwind. */
	btintel_pcie_free_rxq_bufs(data, &data->rxq);
exit_error_txq:
	btintel_pcie_free_txq_bufs(data, &data->txq);
exit_error_pool:
	dma_pool_free(data->dma_pool, data->dma_v_addr, data->dma_p_addr);
	dma_pool_destroy(data->dma_pool);
exit_error:
	return err;
}

static int btintel_pcie_open(struct hci_dev *hdev)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);

	bt_dev_dbg(hdev, "");

	/* Fatal error test mode: send the post-setup injection that was
	 * deferred because HCI was down.
	 */
	if (test_bit(BTINTEL_PCIE_FATAL_ERR_POST_SETUP_PENDING, &data->flags))
		btintel_delayed_hw_rfkill(data, true);

	return 0;
}

static int btintel_pcie_close(struct hci_dev *hdev)
{
	bt_dev_dbg(hdev, "");

	return 0;
}

static int btintel_pcie_inject_cmd_complete(struct hci_dev *hdev, __u16 opcode)
{
	struct sk_buff *skb;
	struct hci_event_hdr *hdr;
	struct hci_ev_cmd_complete *evt;

	skb = bt_skb_alloc(sizeof(*hdr) + sizeof(*evt) + 1, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	hdr = (struct hci_event_hdr *)skb_put(skb, sizeof(*hdr));
	hdr->evt = HCI_EV_CMD_COMPLETE;
	hdr->plen = sizeof(*evt) + 1;

	evt = (struct hci_ev_cmd_complete *)skb_put(skb, sizeof(*evt));
	evt->ncmd = 0x01;
	evt->opcode = cpu_to_le16(opcode);

	*(u8 *)skb_put(skb, 1) = 0x00;

	hci_skb_pkt_type(skb) = HCI_EVENT_PKT;

	return hci_recv_frame(hdev, skb);
}

static int btintel_pcie_send_frame(struct hci_dev *hdev,
				       struct sk_buff *skb)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);
	struct hci_command_hdr *cmd;
	__u16 opcode = ~0;
	int ret;
	u32 type;

	if (test_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags))
		return -ENODEV;

	if (test_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS, &data->flags))
		return -ENODEV;

	/* Account for the 4-byte PCIe type header prepended before the
	 * DMA copy.  Written as a subtraction to avoid wrap-around on
	 * attacker-controlled skb->len.
	 */
	if (skb->len > BTINTEL_PCIE_BUFFER_SIZE - BTINTEL_PCIE_HCI_TYPE_LEN) {
		bt_dev_err(hdev, "Packet too large: %u > %u", skb->len,
			   BTINTEL_PCIE_BUFFER_SIZE - BTINTEL_PCIE_HCI_TYPE_LEN);
		return -EMSGSIZE;
	}

	/* Due to the fw limitation, the type header of the packet should be
	 * 4 bytes unlike 1 byte for UART. In UART, the firmware can read
	 * the first byte to get the packet type and redirect the rest of data
	 * packet to the right handler.
	 *
	 * But for PCIe, THF(Transfer Flow Handler) fetches the 4 bytes of data
	 * from DMA memory and by the time it reads the first 4 bytes, it has
	 * already consumed some part of packet. Thus the packet type indicator
	 * for iBT PCIe is 4 bytes.
	 *
	 * Luckily, when HCI core creates the skb, it allocates 8 bytes of
	 * head room for profile and driver use, and before sending the data
	 * to the device, append the iBT PCIe packet type in the front.
	 */
	switch (hci_skb_pkt_type(skb)) {
	case HCI_COMMAND_PKT:
		type = BTINTEL_PCIE_HCI_CMD_PKT;
		cmd = (void *)skb->data;
		opcode = le16_to_cpu(cmd->opcode);
		if (btintel_test_flag(hdev, INTEL_BOOTLOADER)) {
			struct hci_command_hdr *cmd = (void *)skb->data;
			__u16 opcode = le16_to_cpu(cmd->opcode);

			/* When the BTINTEL_HCI_OP_RESET command is issued to
			 * boot into the operational firmware, it will actually
			 * not send a command complete event. To keep the flow
			 * control working inject that event here.
			 */
			if (opcode == BTINTEL_HCI_OP_RESET)
				btintel_pcie_inject_cmd_complete(hdev, opcode);
		}

		hdev->stat.cmd_tx++;
		break;
	case HCI_ACLDATA_PKT:
		type = BTINTEL_PCIE_HCI_ACL_PKT;
		hdev->stat.acl_tx++;
		break;
	case HCI_SCODATA_PKT:
		type = BTINTEL_PCIE_HCI_SCO_PKT;
		hdev->stat.sco_tx++;
		break;
	case HCI_ISODATA_PKT:
		type = BTINTEL_PCIE_HCI_ISO_PKT;
		break;
	default:
		bt_dev_err(hdev, "Unknown HCI packet type");
		return -EILSEQ;
	}

	if (data->log_mask & BTINTEL_PCIE_DUMP_TX) {
		if (hci_skb_pkt_type(skb) == HCI_COMMAND_PKT)
			bt_dev_info(hdev, "TX %s opcode=0x%04x len=%u",
				    btintel_pcie_pkt_type_str(hci_skb_pkt_type(skb)),
				    opcode, skb->len);
		else if (hci_skb_pkt_type(skb) == HCI_ACLDATA_PKT &&
			 skb->len >= HCI_ACL_HDR_SIZE)
			bt_dev_info(hdev, "TX %s handle=0x%04x len=%u",
				    btintel_pcie_pkt_type_str(hci_skb_pkt_type(skb)),
				    le16_to_cpu(hci_acl_hdr(skb)->handle) & 0x0fff,
				    skb->len);
		else
			bt_dev_info(hdev, "TX %s len=%u",
				    btintel_pcie_pkt_type_str(hci_skb_pkt_type(skb)),
				    skb->len);
		btintel_pcie_hex_dump(data, "[TX]", skb->data, skb->len);
	}

	ret = btintel_pcie_send_sync(data, skb, type, opcode);
	if (ret) {
		hdev->stat.err_tx++;
		bt_dev_err(hdev, "Failed to send frame (%d)", ret);
		goto exit_error;
	}

	hdev->stat.byte_tx += skb->len;
	kfree_skb(skb);

exit_error:
	return ret;
}

static void btintel_pcie_release_hdev(struct btintel_pcie_data *data)
{
	struct hci_dev *hdev = data->hdev;

	if (!hdev)
		return;

	hci_unregister_dev(hdev);
	hci_free_dev(hdev);
	data->hdev = NULL;
}

static void btintel_pcie_disable_interrupts(struct btintel_pcie_data *data)
{
	spin_lock(&data->irq_lock);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_FH_INT_MASK, U32_MAX);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK, U32_MAX);
	spin_unlock(&data->irq_lock);
}

/* irq_lock is never taken in hardirq context: the MSI-X handler is a
 * threaded IRQ with no primary handler, so plain spin_lock() is enough.
 */
static void btintel_pcie_mask_hw_rfkill(struct btintel_pcie_data *data)
{
	spin_lock(&data->irq_lock);
	btintel_pcie_set_reg_bits(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,
				  BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HW_RFKILL);
	spin_unlock(&data->irq_lock);
}

static void btintel_pcie_unmask_hw_rfkill(struct btintel_pcie_data *data)
{
	spin_lock(&data->irq_lock);
	btintel_pcie_clr_reg_bits(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,
				  BTINTEL_PCIE_MSIX_HW_INT_CAUSES_HW_RFKILL);
	spin_unlock(&data->irq_lock);
}

static void btintel_pcie_mask_fwtrig(struct btintel_pcie_data *data)
{
	spin_lock(&data->irq_lock);
	btintel_pcie_set_reg_bits(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,
				  BTINTEL_PCIE_MSIX_HW_INT_CAUSES_FWTRIG);
	spin_unlock(&data->irq_lock);
}

static void btintel_pcie_unmask_fwtrig(struct btintel_pcie_data *data)
{
	spin_lock(&data->irq_lock);
	/* Drop a reply latched while masked so it is not taken as a
	 * firmware trigger.
	 */
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_CAUSES,
			      BTINTEL_PCIE_MSIX_HW_INT_CAUSES_FWTRIG);
	btintel_pcie_clr_reg_bits(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK,
				  BTINTEL_PCIE_MSIX_HW_INT_CAUSES_FWTRIG);
	spin_unlock(&data->irq_lock);
}

static void btintel_pcie_enable_interrupts(struct btintel_pcie_data *data)
{
	spin_lock(&data->irq_lock);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_FH_INT_MASK, ~data->fh_init_mask);
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_MSIX_HW_INT_MASK, ~data->hw_init_mask);
	spin_unlock(&data->irq_lock);
}

static void btintel_pcie_synchronize_irqs(struct btintel_pcie_data *data)
{
	for (int i = 0; i < data->alloc_vecs; i++)
		synchronize_irq(data->msix_entries[i].vector);
}

static void btintel_pcie_probe_cleanup(struct btintel_pcie_data *data)
{
	struct pci_dev *pdev = data->pdev;

	btintel_pcie_disable_interrupts(data);
	btintel_pcie_synchronize_irqs(data);

	disable_work_sync(&data->user_dump_req_work);
	disable_work_sync(&data->coredump_work);
	disable_work_sync(&data->hwexp_work);
	disable_work_sync(&data->fwtrigger_work);
	disable_work_sync(&data->mbox_work);
	disable_delayed_work_sync(&data->user_dump_work);
	disable_delayed_work_sync(&data->hw_rfkill_work);

	flush_work(&data->rx_work);

	btintel_pcie_reset_bt(data);
	for (int i = 0; i < data->alloc_vecs; i++) {
		struct msix_entry *msix_entry;

		msix_entry = &data->msix_entries[i];
		devm_free_irq(&pdev->dev, msix_entry->vector, msix_entry);
	}

	pci_free_irq_vectors(pdev);
}

static int btintel_pcie_get_debug_info_addr(struct hci_dev *hdev)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);
	struct btintel_pcie_trigger_evt *evt;
	u8 param[1] = {0x10};
	struct sk_buff *skb;
	int err = 0;

	skb = __hci_cmd_sync(hdev, BTINTEL_HCI_OP_DEBUG, 1, param,
			     HCI_CMD_TIMEOUT);
	if (IS_ERR(skb)) {
		bt_dev_err(hdev, "Reading Intel read debug info address command failed (%ld)",
			   PTR_ERR(skb));
		/* Not all Intel products supports this command */
		if (PTR_ERR(skb) == -EOPNOTSUPP)
			return 0;
		return PTR_ERR(skb);
	}

	if (skb->len < (1 + sizeof(*evt))) {
		bt_dev_err(hdev, "Debug info response too short (%u bytes)", skb->len);
		err = -EIO;
		goto exit_error;
	}

	/* Check the status */
	if (skb->data[0]) {
		bt_dev_err(hdev, "Reading Intel read debug info command failed (0x%2.2x)",
			   skb->data[0]);
		err = -EIO;
		goto exit_error;
	}

	/* Consume Command Complete Status field */
	skb_pull(skb, 1);

	evt = (void *)skb->data;

	data->debug_evt_addr = le32_to_cpu(evt->addr);
	data->debug_evt_size = le32_to_cpu(evt->size);

	bt_dev_dbg(hdev, "config type: %u config len: %u debug event addr: 0x%8.8x size: 0x%8.8x",
		   evt->type, evt->len, data->debug_evt_addr,
		   data->debug_evt_size);
exit_error:
	kfree_skb(skb);
	return err;
}

static int btintel_pcie_setup_internal(struct hci_dev *hdev,
				       bool *fips_crc_failed)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);
	const u8 param[1] = { 0xFF };
	struct intel_version_tlv ver_tlv;
	struct sk_buff *skb;
	int err;

	*fips_crc_failed = false;

	BT_DBG("%s", hdev->name);

	skb = __hci_cmd_sync(hdev, 0xfc05, 1, param, HCI_CMD_TIMEOUT);
	if (IS_ERR(skb)) {
		bt_dev_err(hdev, "Reading Intel version command failed (%ld)",
			   PTR_ERR(skb));
		return PTR_ERR(skb);
	}

	/* Check the status */
	if (skb->data[0]) {
		bt_dev_err(hdev, "Intel Read Version command failed (%02x)",
			   skb->data[0]);
		err = -EIO;
		goto exit_error;
	}

	/* Apply the common HCI quirks for Intel device */
	hci_set_quirk(hdev, HCI_QUIRK_STRICT_DUPLICATE_FILTER);
	hci_set_quirk(hdev, HCI_QUIRK_SIMULTANEOUS_DISCOVERY);
	hci_set_quirk(hdev, HCI_QUIRK_NON_PERSISTENT_DIAG);

	/* Set up the quality report callback for Intel devices */
	hdev->set_quality_report = btintel_set_quality_report;

	memset(&ver_tlv, 0, sizeof(ver_tlv));
	/* For TLV type device, parse the tlv data */
	err = btintel_parse_version_tlv(hdev, &ver_tlv, skb);
	if (err) {
		bt_dev_err(hdev, "Failed to parse TLV version information");
		goto exit_error;
	}

	data->dmp_hdr.cnvi_bt = ver_tlv.cnvi_bt;
	switch (INTEL_HW_PLATFORM(ver_tlv.cnvi_bt)) {
	case 0x37:
		break;
	default:
		bt_dev_err(hdev, "Unsupported Intel hardware platform (0x%2x)",
			   INTEL_HW_PLATFORM(ver_tlv.cnvi_bt));
		err = -EINVAL;
		goto exit_error;
	}

	/* Check for supported iBT hardware variants of this firmware
	 * loading method.
	 *
	 * This check has been put in place to ensure correct forward
	 * compatibility options when newer hardware variants come
	 * along.
	 */
	switch (INTEL_HW_VARIANT(ver_tlv.cnvi_bt)) {
	case 0x1e:	/* BzrI */
	case 0x1f:	/* ScP  */
	case 0x20:	/* ScP2 */
	case 0x21:	/* ScP2 F */
	case 0x22:	/* BzrIW */
	case 0x23:	/* DrC */
		/* Display version information of TLV type */
		btintel_version_info_tlv(hdev, &ver_tlv);

		err = btintel_check_fips_status(hdev, &ver_tlv);
		if (err) {
			*fips_crc_failed = (err == -ENOEXEC);
			goto exit_error;
		}

		/* Apply the device specific HCI quirks for TLV based devices
		 *
		 * All TLV based devices support WBS
		 */
		hci_set_quirk(hdev, HCI_QUIRK_WIDEBAND_SPEECH_SUPPORTED);

		/* Setup MSFT Extension support */
		btintel_set_msft_opcode(hdev,
					INTEL_HW_VARIANT(ver_tlv.cnvi_bt));

		err = btintel_bootloader_setup_tlv(hdev, &ver_tlv);
		if (err)
			goto exit_error;
		break;
	default:
		bt_dev_err(hdev, "Unsupported Intel hw variant (%u)",
			   INTEL_HW_VARIANT(ver_tlv.cnvi_bt));
		err = -EINVAL;
		goto exit_error;
	}

	/* ver_tlv holds the operational firmware version after setup. A
	 * locked platform with the unlocker loaded can run the test mode.
	 */
	btintel_pcie_fatal_err_check_api_lock(data, ver_tlv.api_lock &&
					      !btintel_test_flag(hdev, INTEL_UNLOCKER_LOADED));

	data->dmp_hdr.cnvi_top = ver_tlv.cnvi_top;
	data->dmp_hdr.cnvr_top = ver_tlv.cnvr_top;
	data->dmp_hdr.fw_timestamp = ver_tlv.timestamp;
	data->dmp_hdr.fw_build_type = ver_tlv.build_type;
	data->dmp_hdr.fw_build_num = ver_tlv.build_num;

	if (ver_tlv.img_type == 0x02 || ver_tlv.img_type == 0x03)
		data->dmp_hdr.fw_sha = ver_tlv.git_sha1;

	err = btintel_pcie_get_debug_info_addr(hdev);
	if (err)
		goto exit_error;

	btintel_print_fseq_info(hdev);
exit_error:
	kfree_skb(skb);

	return err;
}

static bool btintel_pcie_top_reset_done(struct btintel_pcie_data *data,
					struct btintel_pcie_dev_recovery *rec)
{
	return !btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_BOOT_STAGE_REG) ||
	       test_bit(BTINTEL_PCIE_MBOX_TOP_RESET_FAILED, &rec->flags);
}

static int btintel_pcie_do_top_reset(struct btintel_pcie_data *data,
				     struct hci_dev *hdev)
{
	struct btintel_data *intel_data = hci_get_priv(hdev);
	enum btintel_pcie_reset_type reset_type;
	struct btintel_pcie_dev_recovery *rec;
	u32 expires, latest;
	long ret;
	bool failed;
	u32 reg;
	int err;

	rec = btintel_pcie_get_recovery(data->pdev, &hdev->dev);
	if (!rec)
		return -ENOMEM;

	/* Set scratch register to indicate TOP silent reset to FW */
	btintel_pcie_set_reg_bits(data, BTINTEL_PCIE_CSR_FUNC_SCRATCH_CSR,
				  BTINTEL_PCIE_CSR_FUNC_SCRATCH_TOP_SILENT_RESET);

	/* Clear mbox flag before sending reset to avoid race with ISR */
	clear_bit(BTINTEL_PCIE_MBOX_TOP_RESET, &rec->flags);
	clear_bit(BTINTEL_PCIE_MBOX_TOP_RESET_FAILED, &rec->flags);

	if (test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING, &rec->flags)) {
		bt_dev_info(hdev, "TOP reset: WiFi PLDR pending; doing PLDR");
		reset_type = BTINTEL_PCIE_IOSF_PRR_PLDR;
		goto done;
	}

	if (!intel_data->boot_addr) {
		bt_dev_err(hdev, "TOP reset: no boot address; doing PLDR");
		reset_type = BTINTEL_PCIE_IOSF_PRR_PLDR;
		goto done;
	}

	err = btintel_send_intel_reset(hdev, intel_data->boot_addr);
	if (err) {
		bt_dev_err(hdev, "Intel Soft Reset failed (%d)", err);
		reset_type = BTINTEL_PCIE_IOSF_PRR_PLDR;
		goto done;
	}

	/* First wait: wait for initial mbox event from FW */
	ret = wait_event_timeout(data->gp0_wait_q,
				 test_bit(BTINTEL_PCIE_MBOX_TOP_RESET, &rec->flags),
				 msecs_to_jiffies(BTINTEL_PCIE_TOP_RESET_FALLBACK_MS));

	if (!ret) {
		bt_dev_warn(hdev,
			    "TOP reset: no mbox received within %u ms; doing PLDR",
			    BTINTEL_PCIE_TOP_RESET_FALLBACK_MS);
		reset_type = BTINTEL_PCIE_IOSF_PRR_PLDR;
		goto done;
	}

	/* Second wait: mbox received, wait for boot_stage == 0 using the
	 * timeout determined by the GP1 handler based on mbox2.
	 */
	smp_rmb(); /* Pairs with smp_mb__before_atomic() in the GP1 handler */
	expires = READ_ONCE(data->top_reset_expires);
	ret = wait_event_timeout(data->gp0_wait_q,
				 btintel_pcie_top_reset_done(data, rec),
				 msecs_to_jiffies(expires));
	latest = READ_ONCE(data->top_reset_expires);
	if (!ret && latest > expires)
		ret = wait_event_timeout(data->gp0_wait_q,
					 btintel_pcie_top_reset_done(data, rec),
					 msecs_to_jiffies(latest - expires));

	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_BOOT_STAGE_REG);
	bt_dev_info(hdev, "After side band reset boot-stage: 0x%8.8x", reg);

	failed = test_and_clear_bit(BTINTEL_PCIE_MBOX_TOP_RESET_FAILED,
				    &rec->flags) ||
		 test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING, &rec->flags);
	if ((!ret && reg != 0) || failed) {
		bt_dev_warn(hdev,
			    "TOP reset failed (boot_stage:0x%08x), triggering PLDR",
			    reg);
		reset_type = BTINTEL_PCIE_IOSF_PRR_PLDR;
	} else {
		reset_type = BTINTEL_PCIE_IOSF_PRR_FLR;
	}

done:
	clear_bit(BTINTEL_PCIE_MBOX_TOP_RESET, &rec->flags);
	btintel_clear_flag(hdev, INTEL_TOP_RESET);
	btintel_pcie_clr_reg_bits(data, BTINTEL_PCIE_CSR_FUNC_SCRATCH_CSR,
				  BTINTEL_PCIE_CSR_FUNC_SCRATCH_TOP_SILENT_RESET);

	if (test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING, &rec->flags))
		reset_type = BTINTEL_PCIE_IOSF_PRR_PLDR;

	if (!btintel_pcie_queue_reset(data, reset_type, false)) {
		/* No reprobe will follow; let a PLDR request through. Open the
		 * gate before dropping TOP_RESET so that a GP1 request cannot
		 * see both clear.
		 */
		set_bit(BTINTEL_PCIE_PLDR_RETRY, &data->flags);
		smp_mb__after_atomic(); /* Pairs with GP1 handler */
		clear_bit(BTINTEL_PCIE_TOP_RESET, &data->flags);
		return -EIO;
	}

	/* Fail the open; reset_work reprobes the device */
	return -ECANCELED;
}

static int btintel_pcie_setup(struct hci_dev *hdev)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);
	struct btintel_pcie_dev_recovery *rec;
	int err, fw_dl_retry = 0;
	bool pldr_retry, fips_crc_failed, reset_queued, wifi_pldr;
	unsigned long flags;

	/* Either a reset is queued, or the gates are closed before any async
	 * requester can queue one; queue_reset() tests them under the same
	 * lock. setup() runs again on this instance after an open failed
	 * without a reprobe, so close SETUP_DONE as well. A queued reset
	 * reprobes the device and consumes the TOP reset intent kept in
	 * rec->flags, so leave it for the reprobed instance and keep the
	 * gates as they are.
	 */
	spin_lock_irqsave(&data->reset_gate_lock, flags);
	reset_queued = test_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS, &data->flags);
	if (!reset_queued) {
		clear_bit(BTINTEL_PCIE_SETUP_DONE, &data->flags);
		clear_bit(BTINTEL_PCIE_SETUP_FAILED, &data->flags);
		pldr_retry = test_and_clear_bit(BTINTEL_PCIE_PLDR_RETRY,
						&data->flags);
	}
	spin_unlock_irqrestore(&data->reset_gate_lock, flags);
	if (reset_queued)
		return -ECANCELED;

	/* Restore TOP reset intent saved across device_reprobe() */
	rec = btintel_pcie_get_recovery(data->pdev, &hdev->dev);
	if (rec && test_and_clear_bit(BTINTEL_PCIE_REC_TOP_RESET_PENDING,
				      &rec->flags)) {
		set_bit(BTINTEL_PCIE_TOP_RESET, &data->flags);
		btintel_set_flag(hdev, INTEL_TOP_RESET);
	}

	/* hci_register_dev() only queues setup(), so it can run before
	 * setup_hdev() returns. hdev is registered by now; publish it so RX
	 * and the dump workers can use it.
	 */
	WRITE_ONCE(data->hdev, hdev);

	btintel_pcie_fatal_err_load(data);

	while ((err = btintel_pcie_setup_internal(hdev, &fips_crc_failed)) &&
	       fw_dl_retry++ < 1) {
		if (err == -ENODEV || fips_crc_failed || pldr_retry ||
		    test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags) ||
		    (rec && test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING,
				     &rec->flags)))
			break;

		bt_dev_err(hdev, "Firmware download retry count: %d",
			   fw_dl_retry);
		btintel_pcie_dump_debug_registers(hdev);
		btintel_pcie_disable_interrupts(data);
		btintel_pcie_synchronize_irqs(data);
		err = btintel_pcie_reset_bt(data);
		if (err) {
			bt_dev_err(hdev, "Failed to do shr reset: %d", err);
			break;
		}
		usleep_range(10000, 12000);
		btintel_pcie_reset_ia(data);
		btintel_pcie_enable_interrupts(data);
		btintel_pcie_config_msix(data);
		err = btintel_pcie_enable_bt(data);
		if (err) {
			bt_dev_err(hdev, "Failed to enable hardware: %d", err);
			break;
		}
		btintel_pcie_start_rx(data);
	}

	if (err == -ECANCELED && test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags))
		return btintel_pcie_do_top_reset(data, hdev);

	if (err) {
		/* Open the PLDR gate before testing the WiFi request so that
		 * either this path or the GP1 handler queues the PLDR. Use
		 * SETUP_FAILED rather than PLDR_RETRY, which the next setup()
		 * would take as a failed PLDR and skip its firmware retry.
		 */
		set_bit(BTINTEL_PCIE_SETUP_FAILED, &data->flags);
		smp_mb__after_atomic(); /* Pairs with GP1 handler */
		/* The first lookup can fail; look again after the gate opens */
		if (!rec)
			rec = btintel_pcie_get_recovery(data->pdev, &hdev->dev);
		if (pldr_retry ||
		    test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags) ||
		    (rec && test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING,
				     &rec->flags))) {
			bt_dev_err(hdev,
				   "TOP silent reset setup failed (%d), doing PLDR",
				   err);
			if (btintel_pcie_queue_reset(data,
						     BTINTEL_PCIE_IOSF_PRR_PLDR,
						     false)) {
				if (rec &&
				    test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING,
					     &rec->flags))
					set_bit(BTINTEL_PCIE_CORE_HALTED,
						&data->flags);
				return -ECANCELED;
			}

			/* No reprobe will follow; a later reset must be PLDR */
			set_bit(BTINTEL_PCIE_PLDR_RETRY, &data->flags);
			clear_bit(BTINTEL_PCIE_TOP_RESET, &data->flags);
			btintel_clear_flag(hdev, INTEL_TOP_RESET);
		}
	}

	if (!err) {
		/* Fatal error test mode: arm the post-setup injection before
		 * SETUP_DONE so the rfkill work cannot inject a fault ahead of
		 * it.
		 */
		if (btintel_pcie_fatal_err_testmode_active(data))
			set_bit(BTINTEL_PCIE_FATAL_ERR_POST_SETUP_PENDING, &data->flags);
		clear_bit(BTINTEL_PCIE_TOP_RESET, &data->flags);
		btintel_clear_flag(hdev, INTEL_TOP_RESET);
		smp_mb__after_atomic(); /* Pairs with GP1 handler */
		/* Publish SETUP_DONE under the gate lock, and only if no WiFi
		 * request is pending. The GP1 handler sets the request before
		 * queue_reset() tests SETUP_DONE under this lock, so exactly
		 * one of them queues the PLDR, and SETUP_DONE is never seen
		 * set by a reset that this setup() then undoes. Look the
		 * record up under the lock as well, so one the GP1 handler
		 * created after a failed lookup here is found.
		 */
		spin_lock_irqsave(&data->reset_gate_lock, flags);
		if (!rec)
			rec = btintel_pcie_get_recovery(data->pdev, &hdev->dev);
		wifi_pldr = rec && test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING,
					    &rec->flags);
		if (!wifi_pldr)
			set_bit(BTINTEL_PCIE_SETUP_DONE, &data->flags);
		spin_unlock_irqrestore(&data->reset_gate_lock, flags);
		if (wifi_pldr) {
			if (btintel_pcie_queue_reset(data,
						     BTINTEL_PCIE_IOSF_PRR_PLDR,
						     false) ||
			    test_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS,
				     &data->flags))
				set_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags);
			return -ECANCELED;
		}

		set_bit(BTINTEL_PCIE_HW_RFKILL_STATE_CHECK, &data->flags);
		btintel_pcie_unmask_hw_rfkill(data);
		btintel_delayed_hw_rfkill(data, true);

		/* Once per setup, before the HCI init reset, as on Windows */
		btintel_pcie_yoyo_handle_timepoint(data,
						   BTINTEL_PCIE_TP_AFTER_ALIVE);

		/* A power-off resume reaches the device through FLR and setup,
		 * so D3_END commands are sent here as well as on resume.
		 */
		btintel_pcie_yoyo_send_hcmds(data, BTINTEL_PCIE_TP_HOST_D3_END,
					     true);
	}
	return err;
}

static struct btintel_pcie_dev_recovery *
btintel_pcie_get_recovery(struct pci_dev *pdev, struct device *dev)
{
	struct hci_dev *hdev = dev ? to_hci_dev(dev) : NULL;
	struct btintel_pcie_dev_recovery *tmp, *data = NULL;
	const char *name = pci_name(pdev);
	const size_t name_len = strlen(name) + 1;
	unsigned long flags;

	/* Also called from the GP1 irq thread */
	spin_lock_irqsave(&btintel_pcie_recovery_lock, flags);
	list_for_each_entry(tmp, &btintel_pcie_recovery_list, list) {
		if (strcmp(tmp->name, name))
			continue;
		data = tmp;
		break;
	}
	spin_unlock_irqrestore(&btintel_pcie_recovery_lock, flags);

	if (data) {
		bt_dev_dbg(hdev, "Found restart data for BDF: %s", data->name);
		return data;
	}

	data = kzalloc_flex(*data, name, name_len, GFP_ATOMIC);
	if (!data)
		return NULL;

	strscpy(data->name, name, name_len);
	spin_lock_irqsave(&btintel_pcie_recovery_lock, flags);
	/* Recheck: another caller may have added this BDF meanwhile */
	list_for_each_entry(tmp, &btintel_pcie_recovery_list, list) {
		if (strcmp(tmp->name, name))
			continue;
		spin_unlock_irqrestore(&btintel_pcie_recovery_lock, flags);
		kfree(data);
		return tmp;
	}
	list_add_tail(&data->list, &btintel_pcie_recovery_list);
	spin_unlock_irqrestore(&btintel_pcie_recovery_lock, flags);

	return data;
}

static void btintel_pcie_free_restart_list(void)
{
	struct btintel_pcie_dev_recovery *tmp;

	while ((tmp = list_first_entry_or_null(&btintel_pcie_recovery_list,
					       typeof(*tmp), list))) {
		list_del(&tmp->list);
		kfree(tmp);
	}
}

static void btintel_pcie_inc_recovery_count(struct pci_dev *pdev,
					    struct device *dev, time64_t now)
{
	struct btintel_pcie_dev_recovery *data;

	data = btintel_pcie_get_recovery(pdev, dev);
	if (!data)
		return;

	/* An attempt after the window expired opens a new window, so that
	 * hw_error() can see it as the previous attempt.
	 */
	if (data->count == 0 ||
	    now - data->last_error >= BTINTEL_PCIE_RESET_WINDOW_SECS) {
		data->last_error = now;
		data->count = 1;
	} else if (data->count <= BTINTEL_PCIE_FLR_MAX_RETRY) {
		data->count++;
	}
}

/* A failed probe leaves the device unbound without necessarily making
 * device_reprobe() fail, so check the binding as well. device_is_bound()
 * needs the device lock, which device_reprobe() has already released.
 */
static int btintel_pcie_check_binding(struct pci_dev *pdev, const char *name,
				      int err)
{
	bool bound;

	/* device_attach() returns 1 on success. */
	if (err > 0)
		return 0;
	/* Probing is deferred during system sleep transitions; the PM core
	 * probes the device once they complete.
	 */
	if (err == -EPROBE_DEFER) {
		BT_DBG("%s reprobe deferred for BDF:%s", name, pci_name(pdev));
		return 0;
	}
	if (!err) {
		device_lock(&pdev->dev);
		bound = device_is_bound(&pdev->dev);
		device_unlock(&pdev->dev);
		if (!bound)
			err = -ENODEV;
	}

	if (err)
		BT_ERR("%s reprobe failed for BDF:%s (%d)", name,
		       pci_name(pdev), err);

	return err;
}

static int btintel_pcie_reprobe(struct pci_dev *pdev, const char *name)
{
	return btintel_pcie_check_binding(pdev, name,
					  device_reprobe(&pdev->dev));
}

#ifdef CONFIG_ACPI
struct btintel_pcie_wifi_unbind {
	struct notifier_block nb;
	struct device *dev;
	struct task_struct *task;
	bool detached;
};

/* device_release_driver() has no return value. Only restore a binding
 * that this task removed, not one removed concurrently through sysfs.
 */
static int btintel_pcie_wifi_notify(struct notifier_block *nb,
				    unsigned long action, void *dev)
{
	struct btintel_pcie_wifi_unbind *unbind =
		container_of(nb, struct btintel_pcie_wifi_unbind, nb);

	if (dev == unbind->dev && action == BUS_NOTIFY_UNBOUND_DRIVER)
		unbind->detached = current == unbind->task;

	return NOTIFY_DONE;
}

/* Retry only the BT lock, sharing one wait budget across WiFi unbind. */
static bool btintel_pcie_lock_for_pldr(struct btintel_pcie_data *data,
				       int *retries)
{
	while (!test_bit(BTINTEL_PCIE_REMOVING, &data->flags)) {
		if (pci_dev_trylock(data->pdev))
			return true;
		if (!*retries)
			break;
		(*retries)--;
		msleep(BTINTEL_PCIE_RESET_BUSY_DELAY_MS);
	}

	return false;
}

static int btintel_pcie_acpi_reset_method(struct btintel_pcie_data *data,
					  struct pci_dev *wifi)
{
	int retries = BTINTEL_PCIE_RESET_BUSY_RETRIES;
	bool detached = false;
	union acpi_object *obj, argv4;
	acpi_handle handle;
	int ret;
	struct pldr_mode {
		__le16	cmd_type;
		__le16	cmd_payload;
	} __packed;

	/* set 1 for _PRR mode
	 * Product Reset (PLDR Abort flow)
	 */
	static const struct pldr_mode mode = {
		.cmd_type = cpu_to_le16(1),
		.cmd_payload = cpu_to_le16(BTINTEL_PCIE_DSM_PLDR_MODE_EN_PROD_RESET |
			       BTINTEL_PCIE_DSM_PLDR_MODE_EN_WIFI_FLR),
	};
	struct hci_dev *hdev = data->hdev;

	handle = ACPI_HANDLE(GET_HCIDEV_DEV(data->hdev));
	if (!handle) {
		bt_dev_err(data->hdev, "No support for bluetooth device in ACPI firmware");
		return -EACCES;
	}

	if (!acpi_has_method(handle, "_PRR")) {
		bt_dev_err(data->hdev, "No support for _PRR ACPI method, cold boot");
		return -ENODEV;
	}

	/* Check before WiFi is unbound for a PLDR that cannot run */
	if (!acpi_check_dsm(handle, &btintel_guid_dsm, 0,
			    BIT(BTINTEL_PCIE_DSM_DYNAMIC_PLDR))) {
		bt_dev_err(data->hdev, "No support for dynamic PLDR in ACPI");
		return -EOPNOTSUPP;
	}

	/* Unbind may hold the device lock while waiting for reset_work. */
	if (!btintel_pcie_lock_for_pldr(data, &retries))
		return -EAGAIN;

	if (wifi) {
		struct btintel_pcie_wifi_unbind unbind = {
			.nb.notifier_call = btintel_pcie_wifi_notify,
			.dev = &wifi->dev,
			.task = current,
		};

		pci_dev_unlock(data->pdev);
		ret = bus_register_notifier(&pci_bus_type, &unbind.nb);
		if (ret)
			return ret;
		device_release_driver(&wifi->dev);
		bus_unregister_notifier(&pci_bus_type, &unbind.nb);
		detached = unbind.detached;

		/* The PCI rescan lock does not exclude sysfs bind. Keep WiFi
		 * unbound through _PRR, or abort if another driver got there.
		 */
		device_lock(&wifi->dev);
		if (device_is_bound(&wifi->dev)) {
			device_unlock(&wifi->dev);
			return -EBUSY;
		}
		if (!btintel_pcie_lock_for_pldr(data, &retries)) {
			ret = -EBUSY;
			goto out_wifi;
		}
	}

	argv4.buffer.type = ACPI_TYPE_BUFFER;
	argv4.buffer.length = sizeof(mode);
	argv4.buffer.pointer = (void *)&mode;

	obj = acpi_evaluate_dsm(handle, &btintel_guid_dsm, 0,
				BTINTEL_PCIE_DSM_DYNAMIC_PLDR, &argv4);
	if (!obj) {
		bt_dev_err(data->hdev, "Failed to call dsm to set reset method");
		ret = -EIO;
		goto out_unlock;
	}
	ACPI_FREE(obj);

	pci_save_state(data->pdev);
	ret = btintel_acpi_reset_method(hdev);
	if (ret)
		bt_dev_err(data->hdev, "ACPI _PRR reset failed (%d), PLDR incomplete",
			   ret);
	pci_restore_state(data->pdev);
out_unlock:
	pci_dev_unlock(data->pdev);
out_wifi:
	if (wifi)
		device_unlock(&wifi->dev);
	/* Do not detach a new driver that raced the restore. */
	if (detached)
		btintel_pcie_check_binding(wifi, "WiFi",
					   device_attach(&wifi->dev));
	return ret;
}
#else
static int btintel_pcie_acpi_reset_method(struct btintel_pcie_data *data,
					  struct pci_dev *wifi)
{
	bt_dev_err(data->hdev, "No support for ACPI, cold boot");
	return -EOPNOTSUPP;
}
#endif

static int btintel_pcie_perform_pldr(struct btintel_pcie_data *data)
{
	struct pci_dev *pdev = data->pdev;
	struct pci_dev *wifi = NULL;
	struct pci_bus *bus;
	int ret;
	/* on integrated we have to look up by ID (same bus) */
	static const struct pci_device_id wifi_device_ids[] = {
	#define WIFI_DEV(_id) { PCI_DEVICE(PCI_VENDOR_ID_INTEL, _id) }
		WIFI_DEV(0xA840), /* LNL */
		WIFI_DEV(0xE440), /* PTL-P */
		WIFI_DEV(0xE340), /* PTL-H */
		WIFI_DEV(0xD340), /* NVL-H */
		WIFI_DEV(0x6E70), /* NVL-S */
		WIFI_DEV(0x4D40), /* WCL */
		{}
	};
	struct pci_dev *tmp = NULL;

	bus = pdev->bus;
	if (!bus)
		return -ENODEV;

	list_for_each_entry(tmp, &bus->devices, bus_list) {
		if (pci_match_id(wifi_device_ids, tmp)) {
			wifi = pci_dev_get(tmp);
			break;
		}
	}

	/* Wi-Fi is fully unbound before the reset and fully reprobed after
	 * the normal PCI probe path handles all state setup from scratch.
	 * BT needs pci_save_state()/pci_restore_state() because the BT driver
	 * is still partially attached when the _PRR runs (it hasn't been unbound yet).
	 * The PCI device needs to remain minimally functional so that
	 * device_reprobe(&pdev->dev) can work afterward
	 */
	ret = btintel_pcie_acpi_reset_method(data, wifi);

	if (wifi)
		pci_dev_put(wifi);

	if (!ret) {
		struct btintel_pcie_dev_recovery *rec;

		/* This PLDR also reset WiFi; do not replay its request */
		rec = btintel_pcie_get_recovery(pdev, &data->hdev->dev);
		if (rec)
			clear_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING,
				  &rec->flags);

		btintel_pcie_reprobe(pdev, "BT");
	}

	return ret;
}

/*
 * Issue a Function Level Reset and hand teardown/re-init off to the PCI
 * core via device_reprobe(), mirroring the PLDR path's contract.
 *
 * Caller must hold pci_lock_rescan_remove() and must have already
 * disabled interrupts and drained both rx_work and coredump_work.
 */
static int btintel_pcie_perform_flr(struct btintel_pcie_data *data)
{
	struct pci_dev *pdev = data->pdev;
	int err, reprobe_err;

	/* pci_try_reset_function() avoids the device_lock ABBA against
	 * btintel_pcie_remove(): .remove() runs with device_lock held and
	 * then waits for this work via disable_work_sync(); the blocking
	 * pci_reset_function() would deadlock by trying to re-acquire
	 * device_lock here.
	 */
	err = pci_try_reset_function(pdev);
	if (err) {
		/* Busy is retried by the caller */
		if (err != -EAGAIN)
			BT_ERR("Failed resetting the pcie device (%d)", err);
		return err;
	}

	/* device_reprobe() always detaches the driver first (running
	 * .remove(), which frees 'data'). 'data' is already gone, so
	 * just log it.
	 */
	reprobe_err = btintel_pcie_reprobe(pdev, "BT");
	if (reprobe_err) {
		struct btintel_pcie_dev_recovery *rec;

		/* No setup() will consume the TOP reset intent */
		rec = btintel_pcie_get_recovery(pdev, NULL);
		if (rec)
			clear_bit(BTINTEL_PCIE_REC_TOP_RESET_PENDING,
				  &rec->flags);
	}

	return 0;
}

/* FLR may have reset the controller before timing out. Neither the
 * cached boot stage nor SETUP_DONE tells us whether firmware survived.
 */
static bool btintel_pcie_opfw_ready(struct btintel_pcie_data *data)
{
	u32 stage;

	stage = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_BOOT_STAGE_REG);
	return stage != U32_MAX && (stage & BTINTEL_PCIE_CSR_BOOT_STAGE_OPFW) &&
	       !(stage & (BTINTEL_PCIE_CSR_BOOT_STAGE_D3_STATE_READY |
			  BTINTEL_PCIE_CSR_BOOT_STAGE_ABORT_HANDLER |
			  BTINTEL_PCIE_CSR_BOOT_STAGE_DEVICE_HALTED));
}

static int btintel_pcie_retry_flr(struct btintel_pcie_data *data)
{
	int err, i = 0;

	while ((err = btintel_pcie_perform_flr(data)) == -EAGAIN &&
	       !test_bit(BTINTEL_PCIE_REMOVING, &data->flags) &&
	       i++ < BTINTEL_PCIE_RESET_BUSY_RETRIES)
		msleep(BTINTEL_PCIE_RESET_BUSY_DELAY_MS);

	return err;
}

/* A failed reset leaves the original binding responsible for recovery.
 * No reprobe will follow it; undo the reset state.
 */
static void btintel_pcie_reset_complete(struct btintel_pcie_data *data)
{
	struct btintel_pcie_dev_recovery *rec;
	bool top_reset;

	rec = btintel_pcie_get_recovery(data->pdev, &data->hdev->dev);
	top_reset = test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags);

	/* SETUP_DONE is not set during a TOP reset reprobe; allow a PLDR retry
	 * so that later reset requests are not rejected.
	 */
	if (data->reset_type == BTINTEL_PCIE_IOSF_PRR_PLDR || top_reset)
		set_bit(BTINTEL_PCIE_PLDR_RETRY, &data->flags);
	if (rec)
		clear_bit(BTINTEL_PCIE_REC_TOP_RESET_PENDING, &rec->flags);
	clear_bit(BTINTEL_PCIE_TOP_RESET, &data->flags);
	btintel_clear_flag(data->hdev, INTEL_TOP_RESET);
	clear_bit(BTINTEL_PCIE_COREDUMP_INPROGRESS, &data->flags);
	clear_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS, &data->flags);
	clear_bit(BTINTEL_PCIE_MAIL_BOX_INTR, &data->flags);
	enable_work(&data->user_dump_req_work);
	enable_work(&data->coredump_work);
	enable_work(&data->hwexp_work);
	enable_work(&data->fwtrigger_work);
	enable_work(&data->mbox_work);
	enable_delayed_work(&data->user_dump_work);
	enable_delayed_work(&data->hw_rfkill_work);

	if (!btintel_pcie_opfw_ready(data))
		set_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags);

	guard(spinlock)(&data->irq_lock);
	if (!test_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags)) {
		/* Ignore the reply to a dump cancelled by reset_work. */
		btintel_pcie_wr_reg32(data,
				      BTINTEL_PCIE_CSR_MSIX_HW_INT_CAUSES,
				      BTINTEL_PCIE_MSIX_HW_INT_CAUSES_FWTRIG);
		btintel_pcie_config_msix(data);
		set_bit(BTINTEL_PCIE_HW_RFKILL_STATE_CHECK, &data->flags);
		btintel_delayed_hw_rfkill(data, true);
	}
	clear_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS, &data->flags);
	smp_mb__after_atomic(); /* Pairs with GP1 handler */

	if (data->reset_type != BTINTEL_PCIE_IOSF_PRR_PLDR &&
	    rec && test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING, &rec->flags) &&
	    btintel_pcie_request_reset(data, BTINTEL_PCIE_IOSF_PRR_PLDR))
		set_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags);
}

static void btintel_pcie_reset_work(struct work_struct *wk)
{
	struct btintel_pcie_data *data =
		container_of(wk, struct btintel_pcie_data, reset_work);
	struct btintel_pcie_dev_recovery *rec;
	struct pci_dev *pdev = data->pdev;
	int err;

	pci_lock_rescan_remove();

	if (!pdev->bus)
		goto out;

	if (!data)
		goto out;

	disable_work_sync(&data->user_dump_req_work);

	btintel_pcie_mask_hw_rfkill(data);
	btintel_pcie_synchronize_irqs(data);
	disable_delayed_work_sync(&data->hw_rfkill_work);
	btintel_pcie_disable_interrupts(data);
	btintel_pcie_synchronize_irqs(data);

	flush_work(&data->rx_work);
	/* Drain any in-flight dump/rfkill workers and block new ones across
	 * reset. Safe from self-deadlock: they all run on a separate wq.
	 */
	disable_work_sync(&data->coredump_work);
	disable_work_sync(&data->hwexp_work);
	disable_work_sync(&data->fwtrigger_work);
	disable_work_sync(&data->mbox_work);
	disable_delayed_work_sync(&data->user_dump_work);
	clear_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags);
	bt_dev_dbg(data->hdev, "Release bluetooth interface");

	rec = btintel_pcie_get_recovery(pdev,
					data->hdev ? &data->hdev->dev : NULL);
	if (rec && test_bit(BTINTEL_PCIE_REC_WIFI_PLDR_PENDING, &rec->flags)) {
		clear_bit(BTINTEL_PCIE_REC_TOP_RESET_PENDING, &rec->flags);
		data->reset_type = BTINTEL_PCIE_IOSF_PRR_PLDR;
	}

	/* Both reset paths follow the same contract: on success they
	 * destroy 'data' via device_reprobe() (a fresh probe re-INIT_WORKs
	 * the dump workers with disable count 0), so enable_work() must
	 * NOT be called on the success path. Either reset can fail
	 * with 'data' still alive, in which case we balance the
	 * disable_work_sync() calls above so a later successful reset is
	 * not permanently blocked.
	 *
	 * pci_lock_rescan_remove() (held above) serializes against PCI
	 * device addition/removal (hotplug), so no device can be added to
	 * or removed from the bus list while this code runs.
	 */
	if (data->reset_type == BTINTEL_PCIE_IOSF_PRR_PLDR) {
		if (btintel_pcie_perform_pldr(data))
			btintel_pcie_reset_complete(data);
		goto out;
	}

	err = btintel_pcie_retry_flr(data);
	if (err) {
		if (err != -EAGAIN &&
		    test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags)) {
			bt_dev_warn(data->hdev,
				    "FLR failure after TOP silent reset, falling back to PLDR");
			data->reset_type = BTINTEL_PCIE_IOSF_PRR_PLDR;
			if (rec)
				clear_bit(BTINTEL_PCIE_REC_TOP_RESET_PENDING,
					  &rec->flags);
			if (!btintel_pcie_perform_pldr(data))
				goto out;
		}

		btintel_pcie_reset_complete(data);
	}

out:
	pci_dev_put(pdev);
	pci_unlock_rescan_remove();
}

/* Before setup completes, only a PLDR is accepted: as a retry of a failed
 * PLDR, or after a failed setup.
 */
static bool btintel_pcie_retry_gate_open(struct btintel_pcie_data *data,
					 enum btintel_pcie_reset_type type)
{
	return type == BTINTEL_PCIE_IOSF_PRR_PLDR &&
	       (test_bit(BTINTEL_PCIE_PLDR_RETRY, &data->flags) ||
		test_bit(BTINTEL_PCIE_SETUP_FAILED, &data->flags));
}

/* Schedule a device reset of the requested type.
 *
 * BTINTEL_PCIE_RECOVERY_IN_PROGRESS serializes all reset requesters
 * (sysfs reset attribute, hci_cmd_timeout(), hw_error, resume error
 * path, etc.) so that:
 *
 *   - dev_data->reset_type is written by exactly one caller (the
 *     thread that wins test_and_set_bit), eliminating the race where
 *     a second hw_error could clobber an already-scheduled reset's
 *     type;
 *   - the write happens AFTER the bit is set, so reset_work observes
 *     it through schedule_work()'s memory ordering;
 *   - losers return without touching reset_type or scheduling the
 *     work, so concurrent triggers are silently coalesced into the
 *     in-flight one (whose recovery will reinitialize the device
 *     regardless of the dropped trigger's variant).
 *
 * A requester admitted before setup completed passes 'gated', so that the
 * retry gate is tested again under the lock before it takes the bit.
 * setup() closes the gate under the same lock: either the requester owns
 * the bit first and setup() returns, or setup() runs first and the
 * requester backs out. Exactly one of them proceeds, so reset_work never
 * runs alongside setup().
 *
 * Successful resets tear down and re-probe 'data'. On failure,
 * reset_complete() releases the bit after restoring the recovery state.
 */
static bool btintel_pcie_queue_reset(struct btintel_pcie_data *data,
				     enum btintel_pcie_reset_type type,
				     bool gated)
{
	struct btintel_pcie_dev_recovery *rec = NULL;
	unsigned long flags;

	spin_lock_irqsave(&data->reset_gate_lock, flags);
	/* Test the gate first so the bit is never set just to be cleared */
	if (gated && !test_bit(BTINTEL_PCIE_SETUP_DONE, &data->flags) &&
	    !btintel_pcie_retry_gate_open(data, type)) {
		spin_unlock_irqrestore(&data->reset_gate_lock, flags);
		return false;
	}

	if (test_and_set_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS, &data->flags)) {
		spin_unlock_irqrestore(&data->reset_gate_lock, flags);
		return false;
	}
	spin_unlock_irqrestore(&data->reset_gate_lock, flags);

	if (type == BTINTEL_PCIE_IOSF_TOP_RESET) {
		rec = btintel_pcie_get_recovery(data->pdev, &data->hdev->dev);
		if (!rec) {
			clear_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS,
				  &data->flags);
			return false;
		}

		set_bit(BTINTEL_PCIE_TOP_RESET, &data->flags);
		set_bit(BTINTEL_PCIE_REC_TOP_RESET_PENDING, &rec->flags);
	}

	data->reset_type = type;

	pci_dev_get(data->pdev);
	if (!queue_work(btintel_pcie_reset_wq, &data->reset_work)) {
		pci_dev_put(data->pdev);
		if (type == BTINTEL_PCIE_IOSF_TOP_RESET) {
			clear_bit(BTINTEL_PCIE_TOP_RESET, &data->flags);
			clear_bit(BTINTEL_PCIE_REC_TOP_RESET_PENDING,
				  &rec->flags);
		}
		clear_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS, &data->flags);
		return false;
	}

	return true;
}

static bool btintel_pcie_request_reset(struct btintel_pcie_data *data,
				       enum btintel_pcie_reset_type type)
{
	/* Any failure during or after a TOP silent reset falls back to PLDR */
	if (test_bit(BTINTEL_PCIE_TOP_RESET, &data->flags) ||
	    test_bit(BTINTEL_PCIE_PLDR_RETRY, &data->flags))
		type = BTINTEL_PCIE_IOSF_PRR_PLDR;

	/* Allow resets after setup completes, retries of a failed PLDR, or a
	 * PLDR after a failed setup. setup() changes SETUP_DONE under the
	 * gate lock, so queue_reset() decides under that lock.
	 */
	return btintel_pcie_queue_reset(data, type, true);
}

static void btintel_pcie_hci_reset(struct hci_dev *hdev)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);

	btintel_pcie_request_reset(data, BTINTEL_PCIE_IOSF_PRR_FLR);
}

static ssize_t vendor_reset_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	unsigned int val;
	struct pci_dev *pdev = to_pci_dev(dev);
	struct btintel_pcie_data *data = pci_get_drvdata(pdev);

	if (!data || !data->hdev)
		return -ENODEV;

	if (kstrtouint(buf, 10, &val) || val != 0) {
		bt_dev_warn(data->hdev, "PLDR rejected: invalid input");
		return -EINVAL;
	}

	bt_dev_info(data->hdev, "PLDR triggered via sysfs");
	btintel_pcie_request_reset(data, BTINTEL_PCIE_IOSF_PRR_PLDR);

	return count;
}

static ssize_t vendor_reset_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0 - PLDR\n");
}

static DEVICE_ATTR_RW(vendor_reset);

static struct attribute *btintel_pcie_attrs[] = {
	&dev_attr_vendor_reset.attr,
	NULL,
};

ATTRIBUTE_GROUPS(btintel_pcie);

static const char *btintel_pcie_resettype_to_str(u8 reset_type)
{
	switch (reset_type) {
	case BTINTEL_PCIE_IOSF_PRR_FLR:
		return "FLR";
	case BTINTEL_PCIE_IOSF_PRR_PLDR:
		return "PLDR";
	case BTINTEL_PCIE_IOSF_TOP_RESET:
		return "TOP_RESET";
	default:
		return "UNKNOWN";
	}
}

static bool btintel_pcie_top_reset_supported(struct btintel_pcie_data *data)
{
	struct btintel_data *cnvi_data = hci_get_priv(data->hdev);
	u8 hw_variant = INTEL_HW_VARIANT(cnvi_data->cnvi_bt);

	/* cnvi_bt stays 0 until the firmware download preparation has run;
	 * an unknown variant is treated as unsupported and uses PLDR.
	 */
	if (hw_variant >= BTINTEL_HWID_SCP2 &&
	    hw_variant != BTINTEL_HWID_BZRIW &&
	    data->pdev->subsystem_device == BTINTEL_PCIE_SUBSYSTEM_ID_PEP) {
		bt_dev_info(data->hdev, "HW variant 0x%02x supports top-reset",
			    hw_variant);
		return true;
	}

	bt_dev_dbg(data->hdev,
		   "HW variant 0x%02x does not support top-reset", hw_variant);
	return false;
}

static void btintel_pcie_hw_error(struct hci_dev *hdev, u8 code)
{
	struct btintel_pcie_data *dev_data = hci_get_drvdata(hdev);
	struct btintel_pcie_dev_recovery *rec;
	struct pci_dev *pdev = dev_data->pdev;
	enum btintel_pcie_reset_type type;
	time64_t now, retry_window;
	bool top_reset;
	int max_retry = BTINTEL_PCIE_FLR_MAX_RETRY;

	if (test_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS, &dev_data->flags))
		return;

	btintel_pcie_dump_debug_registers(hdev);

	rec = btintel_pcie_get_recovery(pdev, &hdev->dev);
	if (!rec)
		return;

	top_reset = code == 0x13 && btintel_pcie_top_reset_supported(dev_data);
	/* Share the timestamp with inc_recovery_count() so both agree on the
	 * window.
	 */
	now = ktime_get_boottime_seconds();
	retry_window = now - rec->last_error;

	if (code != 0x13) {
		type = BTINTEL_PCIE_IOSF_PRR_FLR;
	} else if (top_reset && !(retry_window < BTINTEL_PCIE_RESET_WINDOW_SECS &&
				  rec->count)) {
		type = BTINTEL_PCIE_IOSF_TOP_RESET;
	} else {
		type = BTINTEL_PCIE_IOSF_PRR_PLDR;
		/* A repeated error right after a TOP reset gets one PLDR */
		if (top_reset)
			max_retry++;
	}

	bt_dev_err(hdev, "Encountered exception err:0x%x triggering: %s", code,
		   btintel_pcie_resettype_to_str(type));

	if (retry_window < BTINTEL_PCIE_RESET_WINDOW_SECS &&
	    rec->count >= max_retry) {
		bt_dev_err(hdev, "Exhausted maximum: %d recovery attempts: %d",
			   max_retry, rec->count);
		bt_dev_dbg(hdev, "Boot time: %lld seconds",
			   ktime_get_boottime_seconds());
		bt_dev_dbg(hdev, "last error at: %lld seconds",
			   rec->last_error);
		return;
	}

	if (btintel_pcie_request_reset(dev_data, type))
		btintel_pcie_inc_recovery_count(pdev, &hdev->dev, now);
}

static bool btintel_pcie_wakeup(struct hci_dev *hdev)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);

	return device_may_wakeup(&data->pdev->dev);
}

static const struct {
	u16 opcode;
	const char *desc;
} btintel_pcie_hci_drv_supported_commands[] = {
	/* Common commands */
	{ HCI_DRV_OP_READ_INFO, "Read Info" },
};

static int btintel_pcie_hci_drv_read_info(struct hci_dev *hdev, void *data,
					  u16 data_len)
{
	struct hci_drv_rp_read_info *rp;
	size_t rp_size;
	int err, i;
	u16 opcode, num_supported_commands =
		ARRAY_SIZE(btintel_pcie_hci_drv_supported_commands);

	rp_size = struct_size(rp, supported_commands, num_supported_commands);

	rp = kmalloc(rp_size, GFP_KERNEL);
	if (!rp)
		return -ENOMEM;

	strscpy_pad(rp->driver_name, KBUILD_MODNAME);

	rp->num_supported_commands = cpu_to_le16(num_supported_commands);
	for (i = 0; i < num_supported_commands; i++) {
		opcode = btintel_pcie_hci_drv_supported_commands[i].opcode;
		bt_dev_dbg(hdev,
			    "Supported HCI Drv command (0x%02x|0x%04x): %s",
			    hci_opcode_ogf(opcode),
			    hci_opcode_ocf(opcode),
			    btintel_pcie_hci_drv_supported_commands[i].desc);
		rp->supported_commands[i] = cpu_to_le16(opcode);
	}

	err = hci_drv_cmd_complete(hdev, HCI_DRV_OP_READ_INFO,
				   HCI_DRV_STATUS_SUCCESS,
				   rp, rp_size);

	kfree(rp);
	return err;
}

static const struct hci_drv_handler btintel_pcie_hci_drv_common_handlers[] = {
	{ btintel_pcie_hci_drv_read_info,       HCI_DRV_READ_INFO_SIZE },
};

static const struct hci_drv_handler btintel_pcie_hci_drv_specific_handlers[] = {};

static struct hci_drv btintel_pcie_hci_drv = {
	.common_handler_count   = ARRAY_SIZE(btintel_pcie_hci_drv_common_handlers),
	.common_handlers        = btintel_pcie_hci_drv_common_handlers,
	.specific_handler_count = ARRAY_SIZE(btintel_pcie_hci_drv_specific_handlers),
	.specific_handlers      = btintel_pcie_hci_drv_specific_handlers,
};

static int btintel_pcie_shutdown(struct hci_dev *hdev)
{
	struct btintel_pcie_data *data = hci_get_drvdata(hdev);

	/* Keep HW rfkill monitoring while HCI is down. On an active
	 * assertion, ack it right before the mandatory HCI reset.
	 *
	 * The cached flag is enough: firmware accepts HCI reset in any
	 * HW rfkill state, also in the middle of the doorbell flow. An
	 * assertion the worker has not seen yet is then handled like one
	 * while HCI is down; the worker still reports the block and
	 * handles the release.
	 *
	 * Not called from remove: hci_unregister_dev() sets HCI_UNREGISTER
	 * first, and hci_dev_close_sync() then skips hdev->shutdown().
	 */
	mutex_lock(&data->rfkill_doorbell_lock);
	if (test_bit(BTINTEL_PCIE_HWRFKILL_ON, &data->flags))
		btintel_pcie_hw_rfkill_doorbell(data, true);
	mutex_unlock(&data->rfkill_doorbell_lock);

	return btintel_shutdown_combined(hdev);
}

static int btintel_pcie_setup_hdev(struct btintel_pcie_data *data)
{
	int err;
	struct hci_dev *hdev;

	hdev = hci_alloc_dev_priv(sizeof(struct btintel_data));
	if (!hdev)
		return -ENOMEM;

	hdev->bus = HCI_PCI;
	hci_set_drvdata(hdev, data);

	SET_HCIDEV_DEV(hdev, &data->pdev->dev);

	hdev->manufacturer = 2;
	hdev->open = btintel_pcie_open;
	hdev->close = btintel_pcie_close;
	hdev->send = btintel_pcie_send_frame;
	hdev->setup = btintel_pcie_setup;
	hdev->shutdown = btintel_pcie_shutdown;
	hdev->hw_error = btintel_pcie_hw_error;
	hdev->set_diag = btintel_set_diag;
	hdev->set_bdaddr = btintel_set_bdaddr;
	hdev->reset = btintel_pcie_hci_reset;
	hdev->wakeup = btintel_pcie_wakeup;
	hdev->hci_drv = &btintel_pcie_hci_drv;

	err = hci_register_dev(hdev);
	if (err < 0) {
		BT_ERR("Failed to register to hdev (%d)", err);
		hci_free_dev(hdev);
		return err;
	}

	/* Idempotent: setup() may already have published hdev. */
	WRITE_ONCE(data->hdev, hdev);
	data->dmp_hdr.driver_name = KBUILD_MODNAME;
	return 0;
}

static int btintel_pcie_probe(struct pci_dev *pdev,
			      const struct pci_device_id *ent)
{
	int err;
	bool pcie_configured = false;
	struct btintel_pcie_data *data;

	if (!pdev)
		return -ENODEV;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->pdev = pdev;

	spin_lock_init(&data->irq_lock);
	spin_lock_init(&data->hci_rx_lock);
	spin_lock_init(&data->ipc_lock);
	spin_lock_init(&data->dev_mem_lock);
	mutex_init(&data->mac_access_lock);
	spin_lock_init(&data->reset_gate_lock);
	mutex_init(&data->rfkill_doorbell_lock);

	init_waitqueue_head(&data->gp0_wait_q);
	data->gp0_received = false;

	init_waitqueue_head(&data->tx_wait_q);
	data->tx_wait_done = false;

	init_waitqueue_head(&data->rfkill_wait_q);
	data->rfkill_wait_done = false;

	init_waitqueue_head(&data->user_dump_wait_q);

	data->workqueue = alloc_ordered_workqueue(KBUILD_MODNAME, WQ_HIGHPRI);
	if (!data->workqueue)
		return -ENOMEM;

	data->dump_workqueue = alloc_ordered_workqueue(KBUILD_MODNAME "_cd", 0);
	if (!data->dump_workqueue) {
		destroy_workqueue(data->workqueue);
		return -ENOMEM;
	}

	skb_queue_head_init(&data->rx_skb_q);
	INIT_WORK(&data->rx_work, btintel_pcie_rx_work);
	INIT_DELAYED_WORK(&data->hw_rfkill_work,
			  btintel_pcie_hw_rfkill_delay_work);
	INIT_WORK(&data->reset_work, btintel_pcie_reset_work);
	INIT_WORK(&data->coredump_work, btintel_pcie_coredump_worker);
	INIT_WORK(&data->hwexp_work, btintel_pcie_hwexp_worker);
	INIT_WORK(&data->fwtrigger_work, btintel_pcie_fwtrigger_worker);
	INIT_WORK(&data->mbox_work, btintel_pcie_mbox_worker);
	INIT_DELAYED_WORK(&data->user_dump_work, btintel_pcie_user_dump_worker);
	INIT_WORK(&data->user_dump_req_work, btintel_pcie_user_dump_req_worker);

	data->boot_stage_cache = 0x00;
	data->img_resp_cache = 0x00;
	data->dbg_path_cache = BTINTEL_PCIE_WIFI_DBGC;
	data->log_mask = BTINTEL_PCIE_LOG_ALIVE_INTR | BTINTEL_PCIE_LOG_SX;
	btintel_pcie_fatal_err_init(data);
	data->pcie_alloc_init = false;
	data->enable_yoyo = false;
	btintel_pcie_yoyo_init(&data->yoyo);
	/* FLR can be invoked by echoing to debugfs path, so explicitly
	 * initialized
	 */
	data->reset_type = BTINTEL_PCIE_IOSF_PRR_FLR;

	btintel_pcie_load_dbg_path_from_ini(data);

	err = btintel_pcie_config_pcie(pdev, data);
	if (err)
		goto exit_error;

	pcie_configured = true;

	pci_set_drvdata(pdev, data);
	if (data->enable_yoyo) {
		err = btintel_pcie_yoyo_load_and_parse(&data->yoyo, &pdev->dev);
		if (err) {
			BT_WARN("YoYo (BDF - %s): yoyo is not configured (%d)",
				pci_name(pdev), err);
			btintel_pcie_yoyo_cleanup(&data->yoyo);
		}
	}

	err = btintel_pcie_alloc(data);
	if (err)
		goto exit_error;

	err = btintel_pcie_enable_bt(data);
	if (err)
		goto exit_error;

	/* CNV information (CNVi and CNVr) is in CSR */
	data->cnvi = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_HW_REV_REG);

	data->cnvr = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_RF_ID_REG);

	err = btintel_pcie_start_rx(data);
	if (err)
		goto exit_error;

	err = btintel_pcie_setup_hdev(data);
	if (err)
		goto exit_error;

	data->yoyo.hdev = data->hdev;
	bt_dev_dbg(data->hdev, "cnvi: 0x%8.8x cnvr: 0x%8.8x", data->cnvi,
		   data->cnvr);
	return 0;

exit_error:
	btintel_pcie_yoyo_cleanup(&data->yoyo);

	if (pcie_configured)
		btintel_pcie_probe_cleanup(data);

	if (data->pcie_alloc_init)
		btintel_pcie_free(data);

	destroy_workqueue(data->dump_workqueue);
	destroy_workqueue(data->workqueue);

	pci_clear_master(pdev);

	pci_set_drvdata(pdev, NULL);

	return err;
}

static void btintel_pcie_remove(struct pci_dev *pdev)
{
	struct btintel_pcie_dev_recovery *rec;
	struct btintel_pcie_data *data;

	data = pci_get_drvdata(pdev);
	if (!data) {
		BT_WARN("PCI driver data is NULL, aborting remove");
		return;
	}

	/* Permanently block all dump triggers and drain the workers before
	 * tearing down. Must run before disable_work_sync(&reset_work) so
	 * the disable counters stay >= 1 even after reset_work()'s
	 * balanced enable_work() (counter 2 -> 1, never reaching 0).
	 */
	disable_work_sync(&data->user_dump_req_work);
	disable_work_sync(&data->coredump_work);
	disable_work_sync(&data->hwexp_work);
	disable_work_sync(&data->fwtrigger_work);
	disable_work_sync(&data->mbox_work);
	disable_delayed_work_sync(&data->user_dump_work);

	/* Cancel pending reset work. Skip only when remove() is called from
	 * within the reset work itself (PLDR device_reprobe path) to avoid
	 * deadlock. current_work() returns the work_struct of the caller if
	 * we are in a workqueue context.
	 *
	 * If a queued reset_work is cancelled before it runs, release the
	 * pci_dev reference that it owned. The TOP reset intent is dropped
	 * either way, as no setup() will run to consume it.
	 */
	if (current_work() != &data->reset_work) {
		/* Tell a running reset_work to stop retrying the device lock
		 * that remove() holds.
		 */
		set_bit(BTINTEL_PCIE_REMOVING, &data->flags);
		if (disable_work_sync(&data->reset_work))
			pci_dev_put(pdev);

		rec = btintel_pcie_get_recovery(pdev,
						data->hdev ? &data->hdev->dev : NULL);
		if (rec)
			clear_bit(BTINTEL_PCIE_REC_TOP_RESET_PENDING,
				  &rec->flags);
	}

	btintel_pcie_mask_hw_rfkill(data);
	btintel_pcie_synchronize_irqs(data);
	disable_delayed_work_sync(&data->hw_rfkill_work);

	btintel_pcie_disable_interrupts(data);

	btintel_pcie_synchronize_irqs(data);

	flush_work(&data->rx_work);

	btintel_pcie_reset_bt(data);
	for (int i = 0; i < data->alloc_vecs; i++) {
		struct msix_entry *msix_entry;

		msix_entry = &data->msix_entries[i];
		devm_free_irq(&pdev->dev, msix_entry->vector, msix_entry);
	}

	pci_free_irq_vectors(pdev);

	btintel_pcie_release_hdev(data);

	/* Cleanup YoYo debug framework */
	btintel_pcie_yoyo_cleanup(&data->yoyo);

	destroy_workqueue(data->dump_workqueue);
	destroy_workqueue(data->workqueue);

	pci_clear_master(pdev);

	btintel_pcie_free(data);

	pci_set_drvdata(pdev, NULL);
}

static u32 btintel_pcie_ipc_ctrl_toggle(struct btintel_pcie_data *data, u32 bits)
{
	unsigned long flags;
	u32 reg;

	spin_lock_irqsave(&data->ipc_lock, flags);
	reg = btintel_pcie_rd_reg32(data, BTINTEL_PCIE_CSR_IPC_CONTROL_REG);
	reg ^= bits;
	btintel_pcie_wr_reg32(data, BTINTEL_PCIE_CSR_IPC_CONTROL_REG, reg);
	spin_unlock_irqrestore(&data->ipc_lock, flags);
	return reg;
}

/* FW treats any transition of COLLECT_DUMP_REQ as a request, so the bit is
 * toggled rather than set and never needs to be cleared by the host.
 */
static void btintel_pcie_trigger_fw_dump_collect(struct btintel_pcie_data *data)
{
	u32 reg;

	reg = btintel_pcie_ipc_ctrl_toggle(data,
					   BTINTEL_PCIE_CSR_IPC_CONTROL_COLLECT_DUMP_REQ);
	bt_dev_info(data->hdev,
		    "IPC doorbell sent to FW for DBGC flush (IPC_CTRL=0x%08x)", reg);
}

static bool btintel_pcie_fw_operational(struct btintel_pcie_data *data)
{
	return test_bit(BTINTEL_PCIE_SETUP_DONE, &data->flags) &&
	       !test_bit(BTINTEL_PCIE_RECOVERY_IN_PROGRESS, &data->flags);
}

/* Drained by reset_work() before the device is quiesced */
static void btintel_pcie_user_dump_req_worker(struct work_struct *work)
{
	struct btintel_pcie_data *data = container_of(work,
					struct btintel_pcie_data, user_dump_req_work);

	if (!data->hdev)
		return;

	if (!btintel_pcie_fw_operational(data)) {
		bt_dev_warn(data->hdev,
			    "coredump rejected: firmware not operational");
		return;
	}

	if (test_bit(BTINTEL_PCIE_COREDUMP_INPROGRESS, &data->flags) ||
	    test_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS, &data->flags)) {
		bt_dev_warn(data->hdev,
			    "coredump rejected: collection already in progress");
		return;
	}

	if (btintel_pcie_dump_rate_limited(data)) {
		bt_dev_warn(data->hdev,
			    "coredump rejected: rate-limited (< 1 sec since last dump)");
		return;
	}

	/* No host DBGC buffer exists to flush into when traces go to WiFi */
	if (btintel_pcie_dbg_to_wifi(data)) {
		bt_dev_info(data->hdev,
			    "coredump skipped: debug traces routed to WiFi DBGC");
		return;
	}

	/* Only a halted core cannot answer the doorbell; collect directly
	 * here.
	 */
	if (test_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags)) {
		btintel_pcie_queue_coredump(data,
					    BTINTEL_PCIE_TRIGGER_REASON_USER_TRIGGER,
					    BTINTEL_PCIE_TP_USER_TRIGGER);
		return;
	}

	if (test_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags)) {
		bt_dev_warn(data->hdev,
			    "coredump rejected: user-triggered dump already pending");
		return;
	}

	/* Set the flag before arming the timeout so the timeout worker never
	 * runs with the flag clear and leaves it set without a timer.
	 *
	 * The flag/arm/doorbell sequence is not atomic against the interrupt
	 * handler. A firmware trigger while the request is pending may take
	 * the user-dump reason. This is rare and does not affect the dump
	 * contents.
	 */
	WRITE_ONCE(data->user_dump_tp, BTINTEL_PCIE_TP_USER_TRIGGER);
	/* Order the label before the flag the interrupt handler consumes */
	smp_mb__before_atomic();
	set_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags);
	if (!queue_delayed_work(data->dump_workqueue, &data->user_dump_work,
				secs_to_jiffies(BTINTEL_PCIE_USER_DUMP_TIMEOUT_SEC))) {
		clear_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags);
		bt_dev_warn(data->hdev,
			    "coredump rejected: dump workqueue is disabled");
		return;
	}

	btintel_pcie_trigger_fw_dump_collect(data);
}

#ifdef CONFIG_DEV_COREDUMP
static void btintel_pcie_coredump(struct device *dev)
{
	struct  pci_dev *pdev = to_pci_dev(dev);
	struct btintel_pcie_data *data = pci_get_drvdata(pdev);

	if (!data)
		return;

	if (!btintel_pcie_fw_operational(data)) {
		bt_dev_warn(data->hdev,
			    "coredump rejected: firmware not operational");
		return;
	}

	if (!queue_work(data->dump_workqueue, &data->user_dump_req_work))
		bt_dev_warn(data->hdev,
			    "coredump rejected: request pending or workqueue disabled");
}
#endif

static int btintel_pcie_set_dxstate(struct btintel_pcie_data *data, u32 dxstate)
{
	int retry = 0, err;
	long status;
	u32 dx_intr_timeout_ms = 200;

	do {
		data->gp0_received = false;

		btintel_pcie_wr_sleep_cntrl(data, dxstate);

		status = wait_event_timeout(data->gp0_wait_q, data->gp0_received,
			msecs_to_jiffies(dx_intr_timeout_ms));

		if (!status) {
			bt_dev_warn(data->hdev,
				    "Timeout (%u ms) on alive interrupt for D%d entry, retry count %d",
				    dx_intr_timeout_ms, dxstate, retry);

			/* MSIX_HW_INT_CAUSES is W1C. Write only GP0 so other
			 * pending causes are not acknowledged here.
			 */
			btintel_pcie_wr_reg32(data,
					      BTINTEL_PCIE_CSR_MSIX_HW_INT_CAUSES,
					      BTINTEL_PCIE_MSIX_HW_INT_CAUSES_GP0);
		}

		/* gp0_received is set at the top of the handler, before the switch on
		 * alive_intr_ctxt. Error and lockdown are filtered out above it, but a
		 * matched case can still complete without doing anything - D3 breaks
		 * unchanged while the controller has not reached D0 - and a hardware
		 * bug may drop the interrupt outright. Either way the flag says a gp0
		 * was handled, not that the transition completed, and only the register
		 * knows. Refresh the cache here and retry only if the state check still
		 * fails.
		 */
		data->boot_stage_cache = btintel_pcie_rd_reg32(data,
							       BTINTEL_PCIE_CSR_BOOT_STAGE_REG);
		if (dxstate == BTINTEL_PCIE_STATE_D0) {
			if (btintel_pcie_in_d0(data)) {
				bool armed;

				/* Claim the transition under irq_lock so a
				 * concurrent gp0 handler run cannot also arm RX.
				 */
				spin_lock(&data->irq_lock);
				armed = data->alive_intr_ctxt == BTINTEL_PCIE_D0;
				if (!armed)
					data->alive_intr_ctxt = BTINTEL_PCIE_D0;
				spin_unlock(&data->irq_lock);

				if (armed)
					return 0;

				/* Do what the handler's D3 -> D0 branch
				 * would have done, unless it already has.
				 */
				btintel_pcie_reset_ia(data);
				err = btintel_pcie_start_rx(data);
				if (err)
					return err;

				return 0;
			}
		} else {
			if (btintel_pcie_in_d3(data)) {
				/* Do what the handler's D0 -> D3 branch
				 * would have done, unless it already has.
				 */
				spin_lock(&data->irq_lock);
				if (data->alive_intr_ctxt != BTINTEL_PCIE_D3)
					data->alive_intr_ctxt = BTINTEL_PCIE_D3;
				spin_unlock(&data->irq_lock);

				return 0;
			}
		}

	} while (++retry < BTINTEL_PCIE_DX_TRANSITION_MAX_RETRIES);

	return -EBUSY;
}

/* Run the D3_START actions while the controller is still in D0: send its HCI
 * commands, then flush the DBGC through the user-trigger doorbell if a D3_START
 * trigger is configured. The suspend path that follows drains the dump.
 */
static void btintel_pcie_yoyo_at_d3_entry(struct btintel_pcie_data *data)
{
	bool have_trigger;

	if (!data->yoyo.enabled || !btintel_pcie_fw_operational(data) ||
	    test_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags))
		return;

	bt_dev_dbg(data->hdev, "YoYo: handle D3 entry timepoint");

	/* A queued sysfs request or the timeout of an earlier one would
	 * compete for the doorbell and the label; suspend drops both anyway.
	 */
	cancel_work_sync(&data->user_dump_req_work);
	cancel_delayed_work_sync(&data->user_dump_work);

	btintel_pcie_yoyo_send_hcmds(data, BTINTEL_PCIE_TP_HOST_D3_START, false);

	mutex_lock(&data->yoyo.lock);
	have_trigger = !!btintel_pcie_yoyo_find_trigger(&data->yoyo,
							BTINTEL_PCIE_TP_HOST_D3_START);
	mutex_unlock(&data->yoyo.lock);

	if (!have_trigger || btintel_pcie_dbg_to_wifi(data))
		return;

	/* An HCMD timeout above may have halted the core or started recovery */
	if (!btintel_pcie_fw_operational(data) ||
	    test_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags))
		return;

	if (btintel_pcie_dump_rate_limited(data)) {
		bt_dev_warn(data->hdev, "YoYo: D3 entry dump skipped, rate-limited");
		return;
	}

	if (test_bit(BTINTEL_PCIE_COREDUMP_INPROGRESS, &data->flags) ||
	    test_bit(BTINTEL_PCIE_FWTRIGGER_DUMP_INPROGRESS, &data->flags) ||
	    test_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags)) {
		bt_dev_warn(data->hdev,
			    "YoYo: D3 entry dump skipped, collection already in progress");
		return;
	}

	WRITE_ONCE(data->user_dump_tp, BTINTEL_PCIE_TP_HOST_D3_START);
	/* Order the label before the flag the interrupt handler consumes */
	smp_mb__before_atomic();
	set_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags);

	btintel_pcie_trigger_fw_dump_collect(data);

	/* No timeout worker is armed; suspend drops an unanswered request */
	if (!wait_event_timeout(data->user_dump_wait_q,
				!test_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP,
					  &data->flags),
				msecs_to_jiffies(BTINTEL_PCIE_D3_COREDUMP_TIMEOUT_MS)))
		bt_dev_warn(data->hdev,
			    "YoYo: D3 entry dump not acknowledged within %d ms",
			    BTINTEL_PCIE_D3_COREDUMP_TIMEOUT_MS);
}

static int btintel_pcie_suspend_late(struct device *dev, pm_message_t mesg)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct btintel_pcie_data *data;
	ktime_t start;
	u32 dxstate;
	int err;

	data = pci_get_drvdata(pdev);

	/* S0ix (s2idle) uses D3_HOT; S3, freeze and hibernate use D3_COLD. */
	if (mesg.event == PM_EVENT_SUSPEND &&
	    pm_suspend_target_state == PM_SUSPEND_TO_IDLE)
		dxstate = BTINTEL_PCIE_STATE_D3_HOT;
	else
		dxstate = BTINTEL_PCIE_STATE_D3_COLD;

	/* The D3_START dump is answered through the firmware trigger
	 * interrupt, so it runs before that is masked. S0ix enters D3 on every
	 * runtime idle, so only a real power-off collects it.
	 */
	if (dxstate == BTINTEL_PCIE_STATE_D3_COLD)
		btintel_pcie_yoyo_at_d3_entry(data);

	btintel_pcie_mask_hw_rfkill(data);
	btintel_pcie_mask_fwtrig(data);
	btintel_pcie_synchronize_irqs(data);
	cancel_delayed_work_sync(&data->hw_rfkill_work);

	/* No new firmware trigger can arrive now. Drop a pending doorbell
	 * request, then let an in-flight timeout worker and any queued dump
	 * finish before the device enters D3.
	 */
	cancel_work_sync(&data->user_dump_req_work);
	clear_bit(BTINTEL_PCIE_USER_TRIGGERED_DUMP, &data->flags);
	cancel_delayed_work_sync(&data->user_dump_work);
	flush_work(&data->fwtrigger_work);
	flush_work(&data->coredump_work);

	if (data->log_mask & BTINTEL_PCIE_LOG_SX)
		bt_dev_info(data->hdev,
			    "Sx suspend: event=%s(0x%x) dxstate=%u",
			    btintel_pcie_pm_event_str(mesg.event),
			    mesg.event, dxstate);

	start = ktime_get();

	/* Refer: 6.4.11.7 -> Platform power management */
	err = btintel_pcie_set_dxstate(data, dxstate);

	if (err) {
		btintel_pcie_unmask_fwtrig(data);
		btintel_pcie_unmask_hw_rfkill(data);
		set_bit(BTINTEL_PCIE_HW_RFKILL_STATE_CHECK, &data->flags);
		btintel_delayed_hw_rfkill(data, true);
		bt_dev_err(data->hdev, "Failed to set dxstate:%u (%d)",
			   dxstate, err);
		return err;
	}

	bt_dev_dbg(data->hdev,
		   "device entered into d3 state from d0 in %lld us",
		   ktime_to_us(ktime_get() - start));

	if (data->log_mask & BTINTEL_PCIE_LOG_SX)
		bt_dev_info(data->hdev,
			    "Sx suspend complete: d3 entry took %lld us",
			    ktime_to_us(ktime_get() - start));

	return err;
}

static int btintel_pcie_suspend(struct device *dev)
{
	return btintel_pcie_suspend_late(dev, PMSG_SUSPEND);
}

static int btintel_pcie_hibernate(struct device *dev)
{
	return btintel_pcie_suspend_late(dev, PMSG_HIBERNATE);
}

static int btintel_pcie_freeze(struct device *dev)
{
	return btintel_pcie_suspend_late(dev, PMSG_FREEZE);
}

static int btintel_pcie_resume_event(struct device *dev, pm_message_t mesg)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct btintel_pcie_data *data;
	ktime_t start;
	int err;

	data = pci_get_drvdata(pdev);

	if (data->log_mask & BTINTEL_PCIE_LOG_SX)
		bt_dev_info(data->hdev, "Sx resume: event=%s(0x%x)",
			    btintel_pcie_pm_event_str(mesg.event),
			    mesg.event);

	start = ktime_get();

	/* S3 and S4 may cut power, erasing the firmware. Force FLR to recover
	 * instead of a normal D0 transition.
	 */
	if (mesg.event == PM_EVENT_RESTORE ||
	    (mesg.event == PM_EVENT_RESUME &&
	     pm_suspend_target_state == PM_SUSPEND_MEM)) {
		set_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags);
		btintel_pcie_request_reset(data, BTINTEL_PCIE_IOSF_PRR_FLR);
		return 0;
	}

	/* Refer: 6.4.11.7 -> Platform power management */
	err = btintel_pcie_set_dxstate(data, BTINTEL_PCIE_STATE_D0);

	/* Restore the firmware trigger interrupt even if D0 entry failed, so
	 * a later recovery does not leave it masked.
	 */
	btintel_pcie_unmask_fwtrig(data);

	if (err) {
		bt_dev_err(data->hdev, "Failed to set D0 state (%d)", err);
	} else {
		btintel_pcie_unmask_hw_rfkill(data);
		set_bit(BTINTEL_PCIE_HW_RFKILL_STATE_CHECK, &data->flags);
		btintel_delayed_hw_rfkill(data, true);
		bt_dev_dbg(data->hdev,
			   "device entered into d0 state from d3 in %lld us",
			   ktime_to_us(ktime_get() - start));
		/* Freeze resumes here without re-running setup(), which is
		 * where the other D0-entry paths send this timepoint. S0ix never
		 * sent D3_START, so it gets no D3_END either. The event is part
		 * of the test because pm_suspend_target_state is stale on thaw.
		 */
		if (test_bit(BTINTEL_PCIE_SETUP_DONE, &data->flags) &&
		    !(mesg.event == PM_EVENT_RESUME &&
		      pm_suspend_target_state == PM_SUSPEND_TO_IDLE))
			btintel_pcie_yoyo_send_hcmds(data,
						     BTINTEL_PCIE_TP_HOST_D3_END,
						     false);
		return err;
	}

	/* Trigger function level reset if the controller is in error
	 * state during resume() to bring back the controller to
	 * operational mode
	 */

	data->boot_stage_cache = btintel_pcie_rd_reg32(data,
			BTINTEL_PCIE_CSR_BOOT_STAGE_REG);
	if (btintel_pcie_in_error(data) ||
			btintel_pcie_in_device_halt(data)) {
		bt_dev_err(data->hdev, "Controller in error state for D0 entry");
		btintel_pcie_queue_coredump(data,
					    BTINTEL_PCIE_TRIGGER_REASON_FW_ASSERT,
					    BTINTEL_PCIE_TP_FW_ASSERT);
		set_bit(BTINTEL_PCIE_CORE_HALTED, &data->flags);
		btintel_pcie_request_reset(data, BTINTEL_PCIE_IOSF_PRR_FLR);
	}
	return err;
}

static int btintel_pcie_resume(struct device *dev)
{
	return btintel_pcie_resume_event(dev, PMSG_RESUME);
}

static int btintel_pcie_restore(struct device *dev)
{
	return btintel_pcie_resume_event(dev, PMSG_RESTORE);
}

static int btintel_pcie_thaw(struct device *dev)
{
	return btintel_pcie_resume_event(dev, PMSG_THAW);
}

static const struct dev_pm_ops btintel_pcie_pm_ops = {
	.suspend = btintel_pcie_suspend,
	.resume = btintel_pcie_resume,
	.freeze = btintel_pcie_freeze,
	.thaw = btintel_pcie_thaw,
	.poweroff = btintel_pcie_hibernate,
	.restore = btintel_pcie_restore,
};

static struct pci_driver btintel_pcie_driver = {
	.name = KBUILD_MODNAME,
	.id_table = btintel_pcie_table,
	.probe = btintel_pcie_probe,
	.remove = btintel_pcie_remove,
	.driver.pm = pm_sleep_ptr(&btintel_pcie_pm_ops),
	.dev_groups = btintel_pcie_groups,
#ifdef CONFIG_DEV_COREDUMP
	.driver.coredump = btintel_pcie_coredump
#endif
};

static int __init btintel_pcie_init(void)
{
	int err;

	btintel_pcie_reset_wq = alloc_workqueue(KBUILD_MODNAME "_reset",
					       WQ_UNBOUND, 0);
	if (!btintel_pcie_reset_wq)
		return -ENOMEM;

	err = pci_register_driver(&btintel_pcie_driver);
	if (err)
		destroy_workqueue(btintel_pcie_reset_wq);
	return err;
}

static void __exit btintel_pcie_exit(void)
{
	pci_unregister_driver(&btintel_pcie_driver);
	/* A worker that detached its own device during reprobe may still
	 * be using the recovery list after driver unregistration.
	 */
	destroy_workqueue(btintel_pcie_reset_wq);
	btintel_pcie_free_restart_list();
}

module_init(btintel_pcie_init);
module_exit(btintel_pcie_exit);

MODULE_AUTHOR("Tedd Ho-Jeong An <tedd.an@intel.com>");
MODULE_DESCRIPTION("Intel Bluetooth PCIe transport driver ver " VERSION);
MODULE_VERSION(VERSION);
MODULE_LICENSE("GPL");
