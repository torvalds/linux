/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2022 Microsoft Corporation. All rights reserved.
 */

#ifndef _MANA_IB_H_
#define _MANA_IB_H_

#include <rdma/ib_verbs.h>
#include <rdma/ib_mad.h>
#include <rdma/iter.h>
#include <rdma/mana-abi.h>
#include <rdma/uverbs_ioctl.h>
#include <linux/atomic.h>
#include <linux/dmapool.h>
#include <linux/workqueue.h>

#include <net/mana/mana.h>
#include "shadow_queue.h"
#include "counters.h"

#define PAGE_SZ_BM                                                             \
	(SZ_4K | SZ_8K | SZ_16K | SZ_32K | SZ_64K | SZ_128K | SZ_256K |        \
	 SZ_512K | SZ_1M | SZ_2M)

/* MANA doesn't have any limit for MR size */
#define MANA_IB_MAX_MR_SIZE	U64_MAX

/*
 * Send queue ID mask. Queue IDs are 2-bit aligned (see MANA_QID_SUBTYPE_MASK),
 * so bit 0 is always free to tag send queues in the lookup table. This keeps
 * the whole top byte available to index per-port GSI QPs by (port << 24).
 */
#define MANA_SENDQ_MASK	BIT(0)
/* Queue ID encodes type in the lower 2 bits */
#define MANA_QID_SUBTYPE_MASK 0x3

#define MANA_QID_SUBTYPE_SREQ 0x0
#define MANA_QID_SUBTYPE_MMQ 0x2
#define MANA_QID_SUBTYPE_RRESP 0x0
#define MANA_QID_SUBTYPE_RREQ 0x1

/*
 * The hardware limit of number of MRs is greater than maximum number of MRs
 * that can possibly represent in 24 bits
 */
#define MANA_IB_MAX_MR		0xFFFFFFu

#define MANA_MAX_FMR_PAGES	504

/*
 * The CA timeout is approx. 260ms (4us * 2^(DELAY))
 */
#define MANA_CA_ACK_DELAY	16

/*
 * The buffer used for writing AV
 */
#define MANA_AV_BUFFER_SIZE	64

#define MANA_GSI_QPN		(1)

#define MANA_PTE_VALID_MASK	0x1ULL

struct mana_ib_adapter_caps {
	u32 max_sq_id;
	u32 max_rq_id;
	u32 max_cq_id;
	u32 max_qp_count;
	u32 max_cq_count;
	u32 max_mr_count;
	u32 max_pd_count;
	u32 max_inbound_read_limit;
	u32 max_outbound_read_limit;
	u32 mw_count;
	u32 max_srq_count;
	u32 max_qp_wr;
	u32 max_send_sge_count;
	u32 max_recv_sge_count;
	u32 max_inline_data_size;
	u64 feature_flags;
	u64 page_size_cap;
};

struct mana_ib_queue {
	struct ib_umem *umem;
	struct gdma_queue *kmem;
	u64 gdma_region;
	u64 id;
};

struct mana_ib_dev {
	struct ib_device ib_dev;
	struct gdma_dev *gdma_dev;
	mana_handle_t adapter_handle;
	struct gdma_queue *fatal_err_eq;
	struct gdma_queue **eqs;
	struct xarray qp_table_wq;
	struct mana_ib_adapter_caps adapter_caps;
	struct dma_pool *av_pool;
	netdevice_tracker dev_tracker;
	struct notifier_block nb;
};

struct mana_ib_wq {
	struct ib_wq ibwq;
	struct mana_ib_queue queue;
	int wqe;
	u32 wq_buf_size;
	mana_handle_t rx_object;
};

struct mana_ib_pd {
	struct ib_pd ibpd;
	u32 pdn;
	mana_handle_t pd_handle;

	/* Mutex for sharing access to vport_use_count */
	struct mutex vport_mutex;
	int vport_use_count;

	/* Port bound to this PD for raw QP usage. Only valid when
	 * vport_use_count > 0. A PD can only be associated with a
	 * single physical port because per-port EQs and vport
	 * configuration are tied to the PD's refcount.
	 */
	u32 vport_port;

	/* Only one RSS QP is allowed per vport because each RSS QP
	 * overwrites the vport steering config (indirection table /
	 * hash key) and mana_disable_vport_rx() on destroy would
	 * blackhole traffic for any other RSS QP on the same vport.
	 */
	bool has_rss_qp;

	bool tx_shortform_allowed;
	u32 tx_vp_offset;
};

struct mana_ib_av {
	u8 dest_ip[16];
	u8 dest_mac[ETH_ALEN];
	u16 udp_src_port;
	u8 src_ip[16];
	u32 hop_limit	: 8;
	u32 reserved1	: 12;
	u32 dscp	: 6;
	u32 reserved2	: 5;
	u32 is_ipv6	: 1;
	u32 reserved3	: 32;
};

struct mana_ib_ah {
	struct ib_ah ibah;
	struct mana_ib_av *av;
	dma_addr_t dma_handle;
};

struct mana_ib_mw {
	struct ib_mw ibmw;
	mana_handle_t mw_handle;
};

#define MANA_FMR_MST_ALIGNMENT 64

struct mana_fmr_mst_entry {
	u32 reserved1;
	u32 reserved2		: 8;
	u32 page_size		: 5;
	u32 reserved3		: 3;
	u32 access_right	: 8;
	u32 addr_type		: 2;
	u32 reserved4		: 6;
	u32 reserved5[2];
	u64 start_va;
	u64 length;
	u32 reserved6[8];
}; /* HW DATA */

static inline u32 mana_ib_fmr_header_offset(u32 num_ptes)
{
	/* The header follows the PTEs with the required MST alignment. */
	return ALIGN(sizeof(u64) * num_ptes, MANA_FMR_MST_ALIGNMENT);
}

static inline u32 mana_ib_fmr_buf_sz(u32 num_ptes)
{
	return mana_ib_fmr_header_offset(num_ptes) + sizeof(struct mana_fmr_mst_entry);
}

struct mana_ib_fmr {
	u64 *ptes;
	dma_addr_t dma_handle;
	size_t size;
	u32 max_ptes;
	u32 pte_count;
};

struct mana_ib_mr {
	struct ib_mr ibmr;
	struct ib_umem *umem;
	mana_handle_t mr_handle;
	struct mana_ib_fmr fmr;
};

struct mana_ib_dm {
	struct ib_dm ibdm;
	mana_handle_t dm_handle;
};

struct mana_ib_cq {
	struct ib_cq ibcq;
	struct mana_ib_queue queue;
	/* protects CQ polling */
	spinlock_t cq_lock;
	struct list_head send_err_qp_list;
	struct list_head recv_err_qp_list;
	struct gdma_comp pending_cqe;
	bool has_pending_cqe;
	int cqe;
	u32 comp_vector;
	u32 poll_credit;
	mana_handle_t  cq_handle;
};

enum mana_rc_queue_type {
	MANA_RC_SEND_QUEUE_REQUESTER = 0,
	MANA_RC_SEND_QUEUE_RESPONDER,
	MANA_RC_SEND_QUEUE_MMQ,
	MANA_RC_RECV_QUEUE_REQUESTER,
	MANA_RC_RECV_QUEUE_RESPONDER,
	MANA_RC_QUEUE_TYPE_MAX,
};

struct mana_ib_rc_qp {
	struct mana_ib_queue queues[MANA_RC_QUEUE_TYPE_MAX];
	u32 wqe_size_in_bu;
};

enum mana_uc_queue_type {
	MANA_UC_SEND_QUEUE_REQUESTER = 0,
	MANA_UC_RECV_QUEUE_RESPONDER,
	MANA_UC_SEND_QUEUE_MMQ,
	MANA_UC_QUEUE_TYPE_MAX,
};

struct mana_ib_uc_qp {
	struct mana_ib_queue queues[MANA_UC_QUEUE_TYPE_MAX];
};

enum mana_ud_queue_type {
	MANA_UD_SEND_QUEUE = 0,
	MANA_UD_RECV_QUEUE,
	MANA_UD_QUEUE_TYPE_MAX,
};

struct mana_ib_ud_qp {
	struct mana_ib_queue queues[MANA_UD_QUEUE_TYPE_MAX];
};

struct mana_ib_qp {
	struct ib_qp ibqp;

	mana_handle_t qp_handle;
	union {
		struct mana_ib_queue raw_sq;
		struct mana_ib_rc_qp rc_qp;
		struct mana_ib_uc_qp uc_qp;
		struct mana_ib_ud_qp ud_qp;
	};

	/* The port on the IB device, starting with 1 */
	u32 port;
	u32 sq_psn;
	u32 sq_ssn;
	u32 sq_fsn;
	u16 sq_rsn;
	bool pending_mmq_fence;
	bool sq_sig_all;
	bool is_stopped;
	enum ib_mtu mtu;

	/* Serializes receive WR posting. */
	spinlock_t rq_lock;
	/* Serializes send and memory-management WR posting. */
	spinlock_t sq_lock;
	/* Serializes QP modification and deferred error work. */
	struct mutex modify_lock;
	struct work_struct error_work;
	atomic_t error_pending;

	struct list_head send_err_node;
	struct list_head recv_err_node;
	struct shadow_queue shadow_rq;
	struct shadow_queue shadow_sq;
	struct shadow_queue shadow_mmq;

	refcount_t		refcount;
	struct completion	free;
};

struct mana_ib_ucontext {
	struct ib_ucontext ibucontext;
	u32 doorbell;
};

struct mana_ib_rwq_ind_table {
	struct ib_rwq_ind_table ib_ind_table;
};

enum mana_ib_command_code {
	MANA_IB_GET_ADAPTER_CAP = 0x30001,
	MANA_IB_CREATE_ADAPTER  = 0x30002,
	MANA_IB_DESTROY_ADAPTER = 0x30003,
	MANA_IB_CONFIG_IP_ADDR	= 0x30004,
	MANA_IB_CONFIG_MAC_ADDR	= 0x30005,
	MANA_IB_CREATE_UD_QP	= 0x30006,
	MANA_IB_DESTROY_UD_QP	= 0x30007,
	MANA_IB_CREATE_CQ       = 0x30008,
	MANA_IB_DESTROY_CQ      = 0x30009,
	MANA_IB_CREATE_RC_QP    = 0x3000a,
	MANA_IB_DESTROY_RNIC_QP = 0x3000b,
	MANA_IB_SET_QP_STATE	= 0x3000d,
	MANA_IB_CREATE_UC_QP    = 0x30020,
	MANA_IB_QUERY_VF_COUNTERS = 0x30022,
	MANA_IB_QUERY_DEVICE_COUNTERS = 0x30023,
};

struct mana_ib_query_adapter_caps_req {
	struct gdma_req_hdr hdr;
}; /*HW Data */

enum mana_ib_adapter_features {
	MANA_IB_FEATURE_CLIENT_ERROR_CQE_SUPPORT = BIT(4),
	MANA_IB_FEATURE_DEV_COUNTERS_SUPPORT = BIT(5),
	MANA_IB_FEATURE_MULTI_PORTS_SUPPORT = BIT(6),
	MANA_IB_FEATURE_MSN_IN_WQE_SUPPORT = BIT(7),
	MANA_IB_FEATURE_FMR_IN_OOB_SUPPORT = BIT(8),
	MANA_IB_FEATURE_EXTENDED_WQE_FORMAT = BIT(9),
	MANA_IB_FEATURE_RC_QP_SQ_POW2_SUPPORT = BIT(14),
	MANA_IB_FEATURE_MULTI_PORT_GSI_SUPPORT = BIT(15),
	MANA_IB_FEATURE_ECE_SUPPORT = BIT(19),
};

struct mana_ib_query_adapter_caps_resp {
	struct gdma_resp_hdr hdr;
	u32 max_sq_id;
	u32 max_rq_id;
	u32 max_cq_id;
	u32 max_qp_count;
	u32 max_cq_count;
	u32 max_mr_count;
	u32 max_pd_count;
	u32 max_inbound_read_limit;
	u32 max_outbound_read_limit;
	u32 mw_count;
	u32 max_srq_count;
	u32 max_requester_sq_size;
	u32 max_responder_sq_size;
	u32 max_requester_rq_size;
	u32 max_responder_rq_size;
	u32 max_send_sge_count;
	u32 max_recv_sge_count;
	u32 max_inline_data_size;
	u64 feature_flags;
}; /* HW Data */

enum mana_ib_adapter_features_request {
	MANA_IB_FEATURE_CLIENT_ERROR_CQE_REQUEST = BIT(1),
}; /*HW Data */

struct mana_rnic_create_adapter_req {
	struct gdma_req_hdr hdr;
	u32 notify_eq_id;
	u32 reserved;
	u64 feature_flags;
}; /*HW Data */

struct mana_rnic_create_adapter_resp {
	struct gdma_resp_hdr hdr;
	mana_handle_t adapter;
}; /* HW Data */

struct mana_rnic_destroy_adapter_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
}; /*HW Data */

struct mana_rnic_destroy_adapter_resp {
	struct gdma_resp_hdr hdr;
}; /* HW Data */

enum mana_ib_addr_op {
	ADDR_OP_ADD = 1,
	ADDR_OP_REMOVE = 2,
};

enum sgid_entry_type {
	SGID_TYPE_IPV4 = 1,
	SGID_TYPE_IPV6 = 2,
};

struct mana_rnic_config_addr_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	enum mana_ib_addr_op op;
	enum sgid_entry_type sgid_type;
	u8 ip_addr[16];
}; /* HW Data */

struct mana_rnic_config_addr_resp {
	struct gdma_resp_hdr hdr;
}; /* HW Data */

struct mana_rnic_config_mac_addr_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	enum mana_ib_addr_op op;
	u8 mac_addr[ETH_ALEN];
	u8 reserved[6];
}; /* HW Data */

struct mana_rnic_config_mac_addr_resp {
	struct gdma_resp_hdr hdr;
}; /* HW Data */

struct mana_rnic_create_cq_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	u64 gdma_region;
	u32 eq_id;
	u32 doorbell_page;
}; /* HW Data */

struct mana_rnic_create_cq_resp {
	struct gdma_resp_hdr hdr;
	mana_handle_t cq_handle;
	u32 cq_id;
	u32 reserved;
}; /* HW Data */

struct mana_rnic_destroy_cq_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	mana_handle_t cq_handle;
}; /* HW Data */

struct mana_rnic_destroy_cq_resp {
	struct gdma_resp_hdr hdr;
}; /* HW Data */

enum mana_rnic_create_rc_flags {
	MANA_RC_FLAG_NO_MMQ = BIT(1),
	MANA_RC_FLAG_FIXED_SIZE_WQE = BIT(3),
	MANA_RC_FLAG_MSN_IN_WQE = BIT(4),
};

struct mana_rnic_create_qp_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	mana_handle_t pd_handle;
	mana_handle_t send_cq_handle;
	mana_handle_t recv_cq_handle;
	u64 dma_region[MANA_RC_QUEUE_TYPE_MAX];
	u64 deprecated[2];
	u64 flags;
	u32 doorbell_page;
	u32 max_send_wr;
	u32 max_recv_wr;
	u32 max_send_sge;
	u32 max_recv_sge;
	u8 wqe_size_in_bu;
	u8 reserved[3];
}; /* HW Data */

struct mana_rnic_create_qp_resp {
	struct gdma_resp_hdr hdr;
	mana_handle_t rc_qp_handle;
	u32 queue_ids[MANA_RC_QUEUE_TYPE_MAX];
	u32 ece_options;
}; /* HW Data*/

struct mana_rnic_destroy_rnic_qp_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	mana_handle_t qp_handle;
}; /* HW Data */

struct mana_rnic_destroy_rnic_qp_resp {
	struct gdma_resp_hdr hdr;
}; /* HW Data */

struct mana_rnic_create_uc_qp_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	mana_handle_t pd_handle;
	mana_handle_t send_cq_handle;
	mana_handle_t recv_cq_handle;
	u64 dma_region[MANA_UC_QUEUE_TYPE_MAX];
	u64 flags;
	u32 doorbell_page;
	u32 max_send_wr;
	u32 max_recv_wr;
	u32 max_send_sge;
	u32 max_recv_sge;
	u32 reserved;
}; /* HW Data */

struct mana_rnic_create_uc_qp_resp {
	struct gdma_resp_hdr hdr;
	mana_handle_t qp_handle;
	u32 queue_ids[MANA_UC_QUEUE_TYPE_MAX];
	u32 ece_options;
}; /* HW Data*/

struct mana_rnic_create_udqp_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	mana_handle_t pd_handle;
	mana_handle_t send_cq_handle;
	mana_handle_t recv_cq_handle;
	u64 dma_region[MANA_UD_QUEUE_TYPE_MAX];
	u32 qp_type;
	u32 doorbell_page;
	u32 max_send_wr;
	u32 max_recv_wr;
	u32 max_send_sge;
	u32 max_recv_sge;
	u8 mac[ETH_ALEN];     /* V2: port MAC for multi-port GSI */
	u16 flags;            /* V2: MANA_UD_QP_FLAG_* */
}; /* HW Data */

enum mana_ud_qp_flags {
	MANA_UD_QP_FLAG_CREATE_IN_INIT = BIT(0),
};

struct mana_rnic_create_udqp_resp {
	struct gdma_resp_hdr hdr;
	mana_handle_t qp_handle;
	u32 queue_ids[MANA_UD_QUEUE_TYPE_MAX];
}; /* HW Data*/

struct mana_rnic_destroy_udqp_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	mana_handle_t qp_handle;
}; /* HW Data */

struct mana_rnic_destroy_udqp_resp {
	struct gdma_resp_hdr hdr;
}; /* HW Data */

struct mana_ib_ah_attr {
	u8 src_addr[16];
	u8 dest_addr[16];
	u8 src_mac[ETH_ALEN];
	u8 dest_mac[ETH_ALEN];
	u8 src_addr_type;
	u8 dest_addr_type;
	u8 hop_limit;
	u8 traffic_class;
	u16 src_port;
	u16 dest_port;
	u32 flow_label;
};

struct mana_rnic_set_qp_state_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
	mana_handle_t qp_handle;
	u64 attr_mask;
	u32 qp_state;
	u32 path_mtu;
	u32 rq_psn;
	u32 sq_psn;
	u32 dest_qpn;
	u32 max_dest_rd_atomic;
	u32 retry_cnt;
	u32 rnr_retry;
	u32 min_rnr_timer;
	u32 rate_limit;
	struct mana_ib_ah_attr ah_attr;
	u64 reserved1;
	u32 qkey;
	u32 qp_access_flags;
	u8 local_ack_timeout;
	u8 max_rd_atomic;
	u16 reserved2;
	u32 mana_attr_mask;
	u32 ece_options;
	u32 reserved3;
}; /* HW Data */

struct mana_rnic_set_qp_state_resp {
	struct gdma_resp_hdr hdr;
	u32 ece_options;
	u32 reserved;
}; /* HW Data */

enum WQE_OPCODE_TYPES {
	WQE_TYPE_UD_SEND = 0,
	WQE_TYPE_RC_SEND = 2,
	WQE_TYPE_RC_SEND_IMM = 3,
	WQE_TYPE_RC_SEND_INV = 4,
	WQE_TYPE_WRITE = 5,
	WQE_TYPE_WRITE_IMM = 6,
	WQE_TYPE_READ = 7,
	WQE_TYPE_UD_RECV = 8,
	WQE_TYPE_RC_RECV = 9,
	WQE_TYPE_REG_MR = 10,
	WQE_TYPE_LOCAL_INV = 12,
}; /* HW DATA */

struct rdma_send_oob {
	u32 wqe_type	: 5;
	u32 fence	: 1;
	u32 signaled	: 1;
	u32 solicited	: 1;
	u32 psn		: 24;

	u32 ssn_or_rqpn	: 24;
	u32 reserved1	: 8;
	union {
		struct {
			u32 remote_qkey;
			u32 immediate;
			u32 reserved1;
			u32 reserved2;
		} ud_send;
		union {
			__le32 immediate;
			u32 invalidate_key;
		} rc_send;
		struct {
			u32 address_hi;
			u32 address_low;
			u32 rkey;
			u32 dma_len;
		} rdma;
		struct {
			u32 mkey;
		} mm;
	};
	union {
		__le32 immediate_ext;
		struct {
			u16 rsn;
			u16 reserved;
		} read;
	};
	u32 fsn : 24;
	u32 reserved2   : 8;
}; /* HW DATA */

struct rdma_recv_oob {
	u32 psn_start   : 24;
	u32 reserved1   : 8;
	u32 msn         : 24;
	u32 reserved2   : 8;
}; /* HW DATA */

enum mana_ib_error_code {
	VENDOR_ERR_OK					= 0x0,
	VENDOR_ERR_RX_OP_REQ                            = 0x03,
	VENDOR_ERR_RX_PKT_LEN                           = 0x05,
	VENDOR_ERR_RX_ATB_RKEY_MISCONFIG_ERR            = 0x43,
	VENDOR_ERR_RX_ATB_RKEY_ADDR_RIGHT               = 0x83,
	VENDOR_ERR_RX_ATB_RKEY_ADDR_RANGE               = 0xc3,
	VENDOR_ERR_RX_MSG_LEN_OVFL                      = 0x102,
	VENDOR_ERR_RX_MISBEHAVING_CLIENT                = 0x108,
	VENDOR_ERR_RX_MALFORMED_WQE                     = 0x109,
	VENDOR_ERR_RX_CLIENT_ID                         = 0x10a,
	VENDOR_ERR_RX_GFID                              = 0x10b,
	VENDOR_ERR_RX_READRESP_LEN_MISMATCH             = 0x10f,
	VENDOR_ERR_RX_PCIE                              = 0x10c,
	VENDOR_ERR_RX_NO_AVAIL_WQE                      = 0x111,
	VENDOR_ERR_RX_ATB_SGE_MISSCONFIG                = 0x143,
	VENDOR_ERR_RX_ATB_WQE_MISCONFIG                 = 0x145,
	VENDOR_ERR_RX_INVALID_REQ_NAK                   = 0x161,
	VENDOR_ERR_RX_REMOTE_ACCESS_NAK                 = 0x162,
	VENDOR_ERR_RX_REMOTE_OP_ERR_NAK                 = 0x163,
	VENDOR_ERR_RX_RNR_NAK                           = 0x164,
	VENDOR_ERR_RX_ATB_SGE_ADDR_RIGHT                = 0x183,
	VENDOR_ERR_RX_ATB_WQE_ADDR_RIGHT                = 0x185,
	VENDOR_ERR_RX_ATB_SGE_ADDR_RANGE                = 0x1c3,
	VENDOR_ERR_RX_ATB_WQE_ADDR_RANGE                = 0x1c5,
	VENDOR_ERR_TX_RETRY_LIMIT_EXCEEDED              = 0x1c6,
	VENDOR_ERR_RX_NOT_EMPTY_ON_DISABLE              = 0x1c7,
	VENDOR_ERR_TX_GDMA_CORRUPTED_WQE                = 0x201,
	VENDOR_ERR_TX_ATB_WQE_ACCESS_VIOLATION          = 0x202,
	VENDOR_ERR_TX_ATB_WQE_ADDR_RANGE                = 0x203,
	VENDOR_ERR_TX_ATB_WQE_CONFIG_ERR                = 0x204,
	VENDOR_ERR_TX_PCIE_WQE                          = 0x205,
	VENDOR_ERR_TX_ATB_MSG_ACCESS_VIOLATION          = 0x206,
	VENDOR_ERR_TX_ATB_MSG_ADDR_RANGE                = 0x207,
	VENDOR_ERR_TX_ATB_MSG_CONFIG_ERR                = 0x208,
	VENDOR_ERR_TX_PCIE_MSG                          = 0x209,
	VENDOR_ERR_TX_GDMA_INVALID_STATE                = 0x20a,
	VENDOR_ERR_TX_MISBEHAVING_CLIENT                = 0x20b,
	VENDOR_ERR_TX_RDMA_MALFORMED_WQE_SIZE           = 0x210,
	VENDOR_ERR_TX_RDMA_MALFORMED_WQE_FIELD          = 0x211,
	VENDOR_ERR_TX_RDMA_INVALID_STATE                = 0x212,
	VENDOR_ERR_TX_RDMA_INVALID_NPT                  = 0x213,
	VENDOR_ERR_TX_RDMA_INVALID_SGID                 = 0x214,
	VENDOR_ERR_TX_RDMA_WQE_UNSUPPORTED              = 0x215,
	VENDOR_ERR_TX_RDMA_WQE_LEN_ERR                  = 0x216,
	VENDOR_ERR_TX_RDMA_MTU_ERR                      = 0x217,
	VENDOR_ERR_TX_RDMA_VFID_MISMATCH                = 0x218,
	VENDOR_ERR_TX_RDMA_ATB_CMD_MISS                 = 0x220,
	VENDOR_ERR_TX_RDMA_ATB_CMD_IDX_ERROR            = 0x221,
	VENDOR_ERR_TX_RDMA_ATB_CMD_TAG_MISMATCH_ERROR   = 0x222,
	VENDOR_ERR_TX_RDMA_ATB_CMD_PDID_MISMATCH_ERROR  = 0x223,
	VENDOR_ERR_TX_RDMA_ATB_CMD_AR_ERROR             = 0x224,
	VENDOR_ERR_TX_RDMA_ATB_CMD_PT_OVF               = 0x225,
	VENDOR_ERR_TX_RDMA_ATB_CMD_PT_LENGHT_MISMATCH   = 0x226,
	VENDOR_ERR_TX_RDMA_ATB_CMD_ILLEGAL_CMD          = 0x227,
	VENDOR_ERR_HW_MAX                               = 0x3ff,
	/* SW vendor errors */
	VENDOR_ERR_SW_FLUSHED				= 0xfff,
};

enum mana_ib_cqe_type {
	CQE_TYPE_UD_SEND = 1,
	CQE_TYPE_UD_SEND_IMM = 2,
	CQE_TYPE_RC_SEND = 3,
	CQE_TYPE_RC_SEND_IMM = 4,
	CQE_TYPE_RC_SEND_INV = 5,
	CQE_TYPE_RC_WRITE_IMM = 6,
	CQE_TYPE_ARMED_CMPL = 7,
	CQE_TYPE_LWR = 8,
	CQE_TYPE_ERROR = 34,
}; /* HW DATA */

struct mana_rdma_cqe {
	union {
		struct {
			u8 cqe_type;
			u8 data[GDMA_COMP_DATA_SIZE - 1];
		};
		struct {
			u32 cqe_type		: 8;
			u32 reserved1		: 24;
			u32 sge_offset		: 5;
			u32 tx_wqe_offset	: 27;
		} ud_send;
		struct {
			u32 cqe_type		: 8;
			u32 reserved1		: 24;
			u32 msg_len;
			u32 src_qpn		: 24;
			u32 reserved2		: 8;
			u32 imm_data;
			u32 rx_wqe_offset;
		} ud_recv;
		struct {
			u32 cqe_type		: 8;
			u32 reserved1		: 24;
			u32 msg_len;
			u32 psn			: 24;
			u32 reserved2		: 8;
			u32 imm_data;
			u32 rx_wqe_offset;
		} rc_recv;
		struct {
			u32 cqe_type		: 8;
			u32 vendor_error	: 10;
			u32 reserved1		: 14;
			u32 msn			: 24;
			u32 syndrome		: 8;
			u32 psn			: 24;
			u32 opcode		: 8;
			u32 rsp_msn		: 24;
			u32 reserved2		: 8;
			u32 rsp_psn		: 24;
			u32 reserved3		: 8;
		} error;
		struct {
			u32 cqe_type		: 8;
			u32 reserved1		: 24;
			u32 msn			: 24;
			u32 syndrome		: 8;
			u32 psn			: 24;
			u32 reserved2		: 8;
		} rc_armed_completion;
		struct {
			u32 cqe_type		: 8;
			u32 reserved1		: 24;
			u32 psn			: 24;
			u32 reserved2		: 8;
			u32 fsn			: 24;
			u32 reserved3		: 8;
		} rc_mm;
	};
}; /* HW DATA */

struct mana_rnic_query_vf_cntrs_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
}; /* HW Data */

struct mana_rnic_query_vf_cntrs_resp {
	struct gdma_resp_hdr hdr;
	u64 requester_timeout;
	u64 requester_oos_nak;
	u64 requester_rnr_nak;
	u64 responder_rnr_nak;
	u64 responder_oos;
	u64 responder_dup_request;
	u64 requester_implicit_nak;
	u64 requester_readresp_psn_mismatch;
	u64 nak_inv_req;
	u64 nak_access_err;
	u64 nak_opp_err;
	u64 nak_inv_read;
	u64 responder_local_len_err;
	u64 requestor_local_prot_err;
	u64 responder_rem_access_err;
	u64 responder_local_qp_err;
	u64 responder_malformed_wqe;
	u64 general_hw_err;
	u64 requester_rnr_nak_retries_exceeded;
	u64 requester_retries_exceeded;
	u64 total_fatal_err;
	u64 received_cnps;
	u64 num_qps_congested;
	u64 rate_inc_events;
	u64 num_qps_recovered;
	u64 current_rate;
	u64 dup_rx_req;
	u64 tx_bytes;
	u64 rx_bytes;
	u64 rx_send_req;
	u64 rx_write_req;
	u64 rx_read_req;
	u64 tx_pkt;
	u64 rx_pkt;
}; /* HW Data */

struct mana_rnic_query_device_cntrs_req {
	struct gdma_req_hdr hdr;
	mana_handle_t adapter;
}; /* HW Data */

struct mana_rnic_query_device_cntrs_resp {
	struct gdma_resp_hdr hdr;
	u32 sent_cnps;
	u32 received_ecns;
	u32 reserved1;
	u32 received_cnp_count;
	u32 qp_congested_events;
	u32 qp_recovered_events;
	u32 rate_inc_events;
	u32 reserved2;
}; /* HW Data */

static inline struct gdma_context *mdev_to_gc(struct mana_ib_dev *mdev)
{
	return mdev->gdma_dev->gdma_context;
}

static inline struct mana_ib_queue *mana_qp_get_sq(struct mana_ib_qp *qp)
{
	switch (qp->ibqp.qp_type) {
	case IB_QPT_RC:
		return &qp->rc_qp.queues[MANA_RC_SEND_QUEUE_REQUESTER];
	case IB_QPT_UC:
		return &qp->uc_qp.queues[MANA_UC_SEND_QUEUE_REQUESTER];
	case IB_QPT_UD:
	case IB_QPT_GSI:
		return &qp->ud_qp.queues[MANA_UD_SEND_QUEUE];
	default:
		return NULL;
	}
}

static inline struct mana_ib_queue *mana_qp_get_rq(struct mana_ib_qp *qp)
{
	switch (qp->ibqp.qp_type) {
	case IB_QPT_RC:
		return &qp->rc_qp.queues[MANA_RC_RECV_QUEUE_RESPONDER];
	case IB_QPT_UC:
		return &qp->uc_qp.queues[MANA_UC_RECV_QUEUE_RESPONDER];
	case IB_QPT_UD:
	case IB_QPT_GSI:
		return &qp->ud_qp.queues[MANA_UD_RECV_QUEUE];
	default:
		return NULL;
	}
}

static inline struct mana_ib_qp *mana_get_qp_ref(struct mana_ib_dev *mdev,
						 u32 qid, bool is_sq)
{
	struct mana_ib_qp *qp;
	unsigned long flag;

	/* Remove subtype bits */
	qid &= ~MANA_QID_SUBTYPE_MASK;
	if (is_sq)
		qid |= MANA_SENDQ_MASK;

	xa_lock_irqsave(&mdev->qp_table_wq, flag);
	qp = xa_load(&mdev->qp_table_wq, qid);
	if (qp)
		refcount_inc(&qp->refcount);
	xa_unlock_irqrestore(&mdev->qp_table_wq, flag);
	return qp;
}

static inline void mana_put_qp_ref(struct mana_ib_qp *qp)
{
	if (refcount_dec_and_test(&qp->refcount))
		complete(&qp->free);
}

static inline bool mana_ib_is_rnic(struct mana_ib_dev *mdev)
{
	return mdev->gdma_dev->dev_id.type == GDMA_DEVICE_MANA_IB;
}

static inline bool mana_ib_ece_supported(struct mana_ib_dev *mdev)
{
	return mdev->adapter_caps.feature_flags & MANA_IB_FEATURE_ECE_SUPPORT;
}

static inline struct net_device *mana_ib_get_netdev(struct ib_device *ibdev, u32 port)
{
	struct mana_ib_dev *mdev = container_of(ibdev, struct mana_ib_dev, ib_dev);
	struct gdma_context *gc = mdev_to_gc(mdev);
	struct mana_context *mc = gc->mana.driver_data;

	if (port < 1 || port > mc->num_ports)
		return NULL;
	return mc->ports[port - 1];
}

static inline void copy_in_reverse(u8 *dst, const u8 *src, u32 size)
{
	u32 i;

	for (i = 0; i < size; i++)
		dst[size - 1 - i] = src[i];
}

int mana_ib_install_cq_cb(struct mana_ib_dev *mdev, struct mana_ib_cq *cq);
void mana_ib_remove_cq_cb(struct mana_ib_dev *mdev, struct mana_ib_cq *cq);

int mana_ib_create_zero_offset_dma_region(struct mana_ib_dev *dev, struct ib_umem *umem,
					  mana_handle_t *gdma_region);

int mana_ib_create_dma_region(struct mana_ib_dev *dev, struct ib_umem *umem,
			      mana_handle_t *gdma_region, u64 virt);

int mana_ib_gd_destroy_dma_region(struct mana_ib_dev *dev,
				  mana_handle_t gdma_region);

int mana_ib_create_kernel_queue(struct mana_ib_dev *mdev, u32 size, enum gdma_queue_type type,
				struct mana_ib_queue *queue);
int mana_ib_create_queue(struct mana_ib_dev *mdev, u64 addr, u32 size,
			 struct mana_ib_queue *queue, bool is_cq);
void mana_ib_destroy_queue(struct mana_ib_dev *mdev, struct mana_ib_queue *queue);

struct ib_wq *mana_ib_create_wq(struct ib_pd *pd,
				struct ib_wq_init_attr *init_attr,
				struct ib_udata *udata);

int mana_ib_modify_wq(struct ib_wq *wq, struct ib_wq_attr *wq_attr,
		      u32 wq_attr_mask, struct ib_udata *udata);

int mana_ib_destroy_wq(struct ib_wq *ibwq, struct ib_udata *udata);

int mana_ib_create_rwq_ind_table(struct ib_rwq_ind_table *ib_rwq_ind_table,
				 struct ib_rwq_ind_table_init_attr *init_attr,
				 struct ib_udata *udata);

int mana_ib_destroy_rwq_ind_table(struct ib_rwq_ind_table *ib_rwq_ind_tbl);

enum gdma_mr_access_flags
mana_ib_verbs_to_gdma_access_flags(int access_flags);

struct ib_mr *mana_ib_get_dma_mr(struct ib_pd *ibpd, int access_flags);

struct ib_mr *mana_ib_alloc_mr(struct ib_pd *ibpd, enum ib_mr_type mr_type,
			       u32 max_num_sg);
int mana_ib_map_mr_sg(struct ib_mr *ibmr, struct scatterlist *sg, int sg_nents,
		      unsigned int *sg_offset);

struct ib_mr *mana_ib_reg_user_mr(struct ib_pd *pd, u64 start, u64 length,
				  u64 iova, int access_flags,
				  struct ib_dmah *dmah,
				  struct ib_udata *udata);

int mana_ib_dereg_mr(struct ib_mr *ibmr, struct ib_udata *udata);

int mana_ib_create_qp(struct ib_qp *qp, struct ib_qp_init_attr *qp_init_attr,
		      struct ib_udata *udata);

int mana_ib_modify_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
		      int attr_mask, struct ib_udata *udata);

int mana_ib_destroy_qp(struct ib_qp *ibqp, struct ib_udata *udata);

int mana_ib_cfg_vport(struct mana_ib_dev *dev, u32 port_id,
		      struct mana_ib_pd *pd, u32 doorbell_id);
void mana_ib_uncfg_vport(struct mana_ib_dev *dev, struct mana_ib_pd *pd,
			 u32 port);

int mana_ib_create_cq(struct ib_cq *ibcq, const struct ib_cq_init_attr *attr,
		      struct uverbs_attr_bundle *attrs);

int mana_ib_destroy_cq(struct ib_cq *ibcq, struct ib_udata *udata);

int mana_ib_alloc_pd(struct ib_pd *ibpd, struct ib_udata *udata);
int mana_ib_dealloc_pd(struct ib_pd *ibpd, struct ib_udata *udata);

int mana_ib_alloc_ucontext(struct ib_ucontext *ibcontext,
			   struct ib_udata *udata);
void mana_ib_dealloc_ucontext(struct ib_ucontext *ibcontext);

int mana_ib_mmap(struct ib_ucontext *ibcontext, struct vm_area_struct *vma);

int mana_ib_get_port_immutable(struct ib_device *ibdev, u32 port_num,
			       struct ib_port_immutable *immutable);
int mana_ib_query_device(struct ib_device *ibdev, struct ib_device_attr *props,
			 struct ib_udata *uhw);
int mana_ib_query_port(struct ib_device *ibdev, u32 port,
		       struct ib_port_attr *props);
int mana_ib_query_gid(struct ib_device *ibdev, u32 port, int index,
		      union ib_gid *gid);

void mana_ib_disassociate_ucontext(struct ib_ucontext *ibcontext);

int mana_ib_gd_query_adapter_caps(struct mana_ib_dev *mdev);
int mana_eth_query_adapter_caps(struct mana_ib_dev *mdev);

int mana_ib_create_eqs(struct mana_ib_dev *mdev);

void mana_ib_destroy_eqs(struct mana_ib_dev *mdev);

int mana_ib_gd_create_rnic_adapter(struct mana_ib_dev *mdev);

int mana_ib_gd_destroy_rnic_adapter(struct mana_ib_dev *mdev);

int mana_ib_query_pkey(struct ib_device *ibdev, u32 port, u16 index, u16 *pkey);

enum rdma_link_layer mana_ib_get_link_layer(struct ib_device *device, u32 port_num);

int mana_ib_gd_add_gid(const struct ib_gid_attr *attr, void **context);

int mana_ib_gd_del_gid(const struct ib_gid_attr *attr, void **context);

int mana_ib_gd_config_mac(struct mana_ib_dev *mdev, enum mana_ib_addr_op op, u8 *mac);

int mana_ib_gd_create_cq(struct mana_ib_dev *mdev, struct mana_ib_cq *cq, u32 doorbell);

int mana_ib_gd_destroy_cq(struct mana_ib_dev *mdev, struct mana_ib_cq *cq);

int mana_ib_gd_create_rc_qp(struct mana_ib_dev *mdev, struct mana_ib_qp *qp,
			    struct ib_qp_init_attr *attr, u32 doorbell, u64 flags,
			    u32 *ece_options);
int mana_ib_gd_destroy_rnic_qp(struct mana_ib_dev *mdev, struct mana_ib_qp *qp);
int mana_ib_gd_create_uc_qp(struct mana_ib_dev *mdev, struct mana_ib_qp *qp,
			    struct ib_qp_init_attr *attr, u32 doorbell, u64 flags,
			    u32 *ece_options);
int mana_ib_gd_create_ud_qp(struct mana_ib_dev *mdev, struct mana_ib_qp *qp,
			    struct ib_qp_init_attr *attr, u32 doorbell, u32 type);
int mana_ib_gd_destroy_ud_qp(struct mana_ib_dev *mdev, struct mana_ib_qp *qp);

int mana_ib_create_ah(struct ib_ah *ibah, struct rdma_ah_init_attr *init_attr,
		      struct ib_udata *udata);
int mana_ib_destroy_ah(struct ib_ah *ah, u32 flags);

int mana_ib_post_recv(struct ib_qp *ibqp, const struct ib_recv_wr *wr,
		      const struct ib_recv_wr **bad_wr);
int mana_ib_post_send(struct ib_qp *ibqp, const struct ib_send_wr *wr,
		      const struct ib_send_wr **bad_wr);

void mana_drain_gsi_sqs(struct mana_ib_dev *mdev);
int mana_ib_poll_cq(struct ib_cq *ibcq, int num_entries, struct ib_wc *wc);
int mana_ib_arm_cq(struct ib_cq *ibcq, enum ib_cq_notify_flags flags);
void mana_ib_cq_clean(struct mana_ib_cq *cq, struct mana_ib_qp *qp);

int mana_ib_alloc_mw(struct ib_mw *mw, struct ib_udata *udata);
int mana_ib_dealloc_mw(struct ib_mw *mw);

struct ib_mr *mana_ib_reg_user_mr_dmabuf(struct ib_pd *ibpd, u64 start, u64 length,
					 u64 iova, int fd, int mr_access_flags,
					 struct ib_dmah *dmah,
					 struct uverbs_attr_bundle *attrs);

struct ib_dm *mana_ib_alloc_dm(struct ib_device *dev, struct ib_ucontext *context,
			       struct ib_dm_alloc_attr *attr, struct uverbs_attr_bundle *attrs);
int mana_ib_dealloc_dm(struct ib_dm *dm, struct uverbs_attr_bundle *attrs);
struct ib_mr *mana_ib_reg_dm_mr(struct ib_pd *pd, struct ib_dm *dm, struct ib_dm_mr_attr *attr,
				struct uverbs_attr_bundle *attrs);

#endif
