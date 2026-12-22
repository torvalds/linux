/*
 * Copyright (c) 2016, Mellanox Technologies. All rights reserved.
 *
 * This software is available to you under a choice of one of two
 * licenses.  You may choose to be licensed under the terms of the GNU
 * General Public License (GPL) Version 2, available from the file
 * COPYING in the main directory of this source tree, or the
 * OpenIB.org BSD license below:
 *
 *     Redistribution and use in source and binary forms, with or
 *     without modification, are permitted provided that the following
 *     conditions are met:
 *
 *      - Redistributions of source code must retain the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer.
 *
 *      - Redistributions in binary form must reproduce the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer in the documentation and/or other materials
 *        provided with the distribution.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <linux/netdevice.h>
#include <net/bonding.h>
#include <linux/mlx5/driver.h>
#include <linux/mlx5/eswitch.h>
#include <linux/mlx5/vport.h>
#include <linux/mlx5/lag.h>
#include "lib/mlx5.h"
#include "lib/devcom.h"
#include "mlx5_core.h"
#include "sf/dev/dev.h"
#include "eswitch.h"
#include "esw/acl/ofld.h"
#include "lag.h"
#include "mp.h"
#include "mpesw.h"


/* General purpose, use for short periods of time.
 * Beware of lock dependencies (preferably, no locks should be acquired
 * under it).
 */
static DEFINE_SPINLOCK(lag_lock);

static int get_port_sel_mode(enum mlx5_lag_mode mode, unsigned long flags)
{
	if (test_bit(MLX5_LAG_MODE_FLAG_HASH_BASED, &flags))
		return MLX5_LAG_PORT_SELECT_MODE_PORT_SELECT_FT;

	if (mode == MLX5_LAG_MODE_MPESW)
		return MLX5_LAG_PORT_SELECT_MODE_PORT_SELECT_MPESW;

	return MLX5_LAG_PORT_SELECT_MODE_QUEUE_AFFINITY;
}

static int lag_active_port_bits(struct mlx5_lag *ldev,
				struct lag_tracker *tracker)
{
	u8 active_port = 0;
	u8 *enabled_ports;
	int num_enabled;
	int idx;

	enabled_ports = kcalloc(ldev->ports, sizeof(*enabled_ports),
				GFP_KERNEL);
	if (!enabled_ports)
		return -ENOMEM;

	mlx5_infer_tx_enabled(tracker, ldev, enabled_ports,
			      &num_enabled);
	for (idx = 0; idx < num_enabled; idx++)
		active_port |= BIT_MASK(enabled_ports[idx]);

	kfree(enabled_ports);
	return active_port;
}

static int mlx5_cmd_create_lag(struct mlx5_core_dev *dev, struct mlx5_lag *ldev,
			       struct lag_tracker *tracker, int mode,
			       unsigned long flags)
{
	bool fdb_sel_mode = test_bit(MLX5_LAG_MODE_FLAG_FDB_SEL_MODE_NATIVE,
				     &flags);
	int port_sel_mode = get_port_sel_mode(mode, flags);
	u32 in[MLX5_ST_SZ_DW(create_lag_in)] = {};
	u8 *ports = ldev->v2p_map;
	void *lag_ctx;

	lag_ctx = MLX5_ADDR_OF(create_lag_in, in, ctx);
	MLX5_SET(create_lag_in, in, opcode, MLX5_CMD_OP_CREATE_LAG);
	MLX5_SET(lagc, lag_ctx, fdb_selection_mode, fdb_sel_mode);
	switch (port_sel_mode) {
	case MLX5_LAG_PORT_SELECT_MODE_QUEUE_AFFINITY: {
		int idx0, idx1;

		idx0 = mlx5_lag_get_dev_index_by_seq(ldev, 0);
		idx1 = mlx5_lag_get_dev_index_by_seq(ldev, 1);

		if (idx0 < 0 || idx1 < 0)
			return -EINVAL;

		MLX5_SET(lagc, lag_ctx, tx_remap_affinity_1, ports[idx0]);
		MLX5_SET(lagc, lag_ctx, tx_remap_affinity_2, ports[idx1]);
		break;
	}
	case MLX5_LAG_PORT_SELECT_MODE_PORT_SELECT_FT: {
		u8 active_port;
		int ret;

		if (!MLX5_CAP_PORT_SELECTION(dev, port_select_flow_table_bypass))
			break;

		ret = lag_active_port_bits(ldev, tracker);
		if (ret < 0)
			return ret;

		active_port = ret;
		MLX5_SET(lagc, lag_ctx, active_port, active_port);
		break;
	}
	default:
		break;
	}
	MLX5_SET(lagc, lag_ctx, port_select_mode, port_sel_mode);

	return mlx5_cmd_exec_in(dev, create_lag, in);
}

static int mlx5_cmd_modify_lag(struct mlx5_core_dev *dev, struct mlx5_lag *ldev,
			       u8 *ports)
{
	u32 in[MLX5_ST_SZ_DW(modify_lag_in)] = {};
	void *lag_ctx = MLX5_ADDR_OF(modify_lag_in, in, ctx);
	int idx0, idx1;

	idx0 = mlx5_lag_get_dev_index_by_seq(ldev, 0);
	idx1 = mlx5_lag_get_dev_index_by_seq(ldev, 1);
	if (idx0 < 0 || idx1 < 0)
		return -EINVAL;

	MLX5_SET(modify_lag_in, in, opcode, MLX5_CMD_OP_MODIFY_LAG);
	MLX5_SET(modify_lag_in, in, field_select, 0x1);

	MLX5_SET(lagc, lag_ctx, tx_remap_affinity_1, ports[idx0]);
	MLX5_SET(lagc, lag_ctx, tx_remap_affinity_2, ports[idx1]);

	return mlx5_cmd_exec_in(dev, modify_lag, in);
}

static u32 mlx5_lag_dev_group_id(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev = mlx5_lag_dev(dev);
	struct lag_fn *fn;
	int i;

	if (!ldev)
		return 0;

	mlx5_lag_for_each(i, 0, ldev, MLX5_LAG_FILTER_ALL) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->dev == dev)
			return fn->sd_fdb_active ? fn->group_id : 0;
	}
	return 0;
}

bool mlx5_lag_is_sw_managed(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev = mlx5_lag_dev(dev);

	return mlx5_lag_is_sd(dev) || (ldev && ldev->virt_lag);
}

int mlx5_cmd_create_vport_lag(struct mlx5_core_dev *dev)
{
	u32 in[MLX5_ST_SZ_DW(create_vport_lag_in)] = {};
	struct mlx5_lag *ldev = mlx5_lag_dev(dev);
	int ret;

	if (mlx5_lag_is_sw_managed(dev)) {
		if (!ldev)
			return -ENODEV;

		mutex_lock(&ldev->lock);
		ret = mlx5_lag_create_vport_lag(mlx5_lag_dev(dev),
						mlx5_lag_dev_group_id(dev));
		mutex_unlock(&ldev->lock);
		return ret;
	}

	MLX5_SET(create_vport_lag_in, in, opcode, MLX5_CMD_OP_CREATE_VPORT_LAG);

	return mlx5_cmd_exec_in(dev, create_vport_lag, in);
}
EXPORT_SYMBOL(mlx5_cmd_create_vport_lag);

int mlx5_cmd_destroy_vport_lag(struct mlx5_core_dev *dev)
{
	u32 in[MLX5_ST_SZ_DW(destroy_vport_lag_in)] = {};
	struct mlx5_lag *ldev = mlx5_lag_dev(dev);

	if (mlx5_lag_is_sw_managed(dev)) {
		if (!ldev)
			return 0;

		mutex_lock(&ldev->lock);
		mlx5_lag_destroy_vport_lag(mlx5_lag_dev(dev),
					   mlx5_lag_dev_group_id(dev));
		mutex_unlock(&ldev->lock);
		return 0;
	}

	MLX5_SET(destroy_vport_lag_in, in, opcode, MLX5_CMD_OP_DESTROY_VPORT_LAG);

	return mlx5_cmd_exec_in(dev, destroy_vport_lag, in);
}
EXPORT_SYMBOL(mlx5_cmd_destroy_vport_lag);

static void mlx5_infer_tx_disabled(struct lag_tracker *tracker, struct mlx5_lag *ldev,
				   u8 *ports, int *num_disabled)
{
	int i;

	*num_disabled = 0;
	mlx5_ldev_for_each(i, 0, ldev)
		if (!tracker->netdev_state[i].tx_enabled ||
		    !tracker->netdev_state[i].link_up)
			ports[(*num_disabled)++] = i;
}

void mlx5_infer_tx_enabled(struct lag_tracker *tracker, struct mlx5_lag *ldev,
			   u8 *ports, int *num_enabled)
{
	int i;

	*num_enabled = 0;
	mlx5_ldev_for_each(i, 0, ldev)
		if (tracker->netdev_state[i].tx_enabled &&
		    tracker->netdev_state[i].link_up)
			ports[(*num_enabled)++] = i;

	if (*num_enabled == 0)
		mlx5_infer_tx_disabled(tracker, ldev, ports, num_enabled);
}

static void mlx5_lag_print_mapping(struct mlx5_core_dev *dev,
				   struct mlx5_lag *ldev,
				   struct lag_tracker *tracker,
				   unsigned long flags)
{
	u8 *enabled_ports = NULL;
	int written = 0;
	int num_enabled;
	char *buf;
	int idx;
	int err;
	int i;
	int j;

	buf = kcalloc(ldev->ports * 10 + 1, sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return;

	if (test_bit(MLX5_LAG_MODE_FLAG_HASH_BASED, &flags)) {
		enabled_ports = kcalloc(ldev->ports, sizeof(*enabled_ports),
					GFP_KERNEL);
		if (!enabled_ports)
			goto free_buf;

		mlx5_infer_tx_enabled(tracker, ldev, enabled_ports,
				      &num_enabled);
		for (i = 0; i < num_enabled; i++) {
			err = scnprintf(buf + written, 4, "%d, ", enabled_ports[i] + 1);
			if (err != 3)
				goto free_enabled;
			written += err;
		}
		buf[written - 2] = 0;
		mlx5_core_info(dev, "lag map active ports: %s\n", buf);
	} else {
		mlx5_ldev_for_each(i, 0, ldev) {
			for (j  = 0; j < ldev->buckets; j++) {
				idx = i * ldev->buckets + j;
				err = scnprintf(buf + written, 10,
						" port %d:%d", i + 1, ldev->v2p_map[idx]);
				if (err != 9)
					goto free_enabled;
				written += err;
			}
		}
		mlx5_core_info(dev, "lag map:%s\n", buf);
	}

free_enabled:
	kfree(enabled_ports);
free_buf:
	kfree(buf);
}

static int mlx5_lag_netdev_event(struct notifier_block *this,
				 unsigned long event, void *ptr);
static void mlx5_do_bond_work(struct work_struct *work);

static void mlx5_ldev_free(struct kref *ref)
{
	struct mlx5_lag *ldev = container_of(ref, struct mlx5_lag, ref);
	struct lag_fn *fn;
	struct net *net;
	int i;

	if (ldev->nb.notifier_call) {
		net = read_pnet(&ldev->net);
		unregister_netdevice_notifier_net(net, &ldev->nb);
	}

	mlx5_lag_for_each(i, 0, ldev, MLX5_LAG_FILTER_ALL) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->port_change_nb.nb.notifier_call) {
			struct mlx5_nb *nb = &fn->port_change_nb;

			mlx5_eq_notifier_unregister(fn->dev, nb);
		}
		xa_erase(&ldev->fns, i);
		kfree(fn);
	}
	xa_destroy(&ldev->fns);

	mlx5_lag_mp_cleanup(ldev);
	cancel_delayed_work_sync(&ldev->bond_work);
	cancel_work_sync(&ldev->speed_update_work);
	destroy_workqueue(ldev->wq);
	mutex_destroy(&ldev->lock);
	kfree(ldev->v2p_map);
	kfree(ldev);
}

static void mlx5_ldev_put(struct mlx5_lag *ldev)
{
	kref_put(&ldev->ref, mlx5_ldev_free);
}

static void mlx5_ldev_get(struct mlx5_lag *ldev)
{
	kref_get(&ldev->ref);
}

static struct mlx5_lag *mlx5_lag_dev_alloc(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;
	int err;

	ldev = kzalloc_obj(*ldev);
	if (!ldev)
		return NULL;

	ldev->ports = MLX5_CAP_GEN(dev, num_lag_ports);
	ldev->buckets = 1;
	ldev->virt_lag = mlx5_virt_lag_is_supported(dev);
	ldev->v2p_map = kcalloc(ldev->ports * MLX5_LAG_MAX_HASH_BUCKETS,
				sizeof(*ldev->v2p_map), GFP_KERNEL);
	if (!ldev->v2p_map)
		goto err_v2p_map;

	ldev->wq = create_singlethread_workqueue("mlx5_lag");
	if (!ldev->wq)
		goto err_wq;

	kref_init(&ldev->ref);
	mutex_init(&ldev->lock);
	xa_init_flags(&ldev->fns, XA_FLAGS_ALLOC);
	INIT_DELAYED_WORK(&ldev->bond_work, mlx5_do_bond_work);
	INIT_WORK(&ldev->speed_update_work, mlx5_mpesw_speed_update_work);

	if (!mlx5_sd_is_supported(dev) && !ldev->virt_lag) {
		ldev->nb.notifier_call = mlx5_lag_netdev_event;
		write_pnet(&ldev->net, mlx5_core_net(dev));
		if (register_netdevice_notifier_net(read_pnet(&ldev->net),
						    &ldev->nb)) {
			ldev->nb.notifier_call = NULL;
			mlx5_core_err(dev, "Failed to register LAG netdev notifier\n");
		}
	}
	ldev->mode = MLX5_LAG_MODE_NONE;

	if (!ldev->virt_lag) {
		err = mlx5_lag_mp_init(ldev);
		if (err)
			mlx5_core_err(dev,
				      "Failed to init multipath lag err=%d\n",
				      err);
	}

	ldev->max_fns = ldev->ports;
	return ldev;

err_wq:
	kfree(ldev->v2p_map);
err_v2p_map:
	kfree(ldev);
	return NULL;
}

int mlx5_lag_dev_get_netdev_idx(struct mlx5_lag *ldev,
				struct net_device *ndev)
{
	struct lag_fn *fn;
	int i;

	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->netdev == ndev)
			return i;
	}

	return -ENOENT;
}

static int mlx5_lag_get_master_idx(struct mlx5_lag *ldev)
{
	unsigned long idx = 0;
	void *entry;

	if (!ldev)
		return -ENOENT;

	entry = xa_find(&ldev->fns, &idx, U8_MAX, MLX5_LAG_XA_MARK_MASTER);
	if (!entry)
		return -ENOENT;

	return (int)idx;
}

int mlx5_lag_get_dev_index_by_seq(struct mlx5_lag *ldev, int seq)
{
	int master_idx, i, num = 0;

	if (!ldev)
		return -ENOENT;

	master_idx = mlx5_lag_get_master_idx(ldev);

	/* If seq 0 is requested and there's a primary PF, return it */
	if (master_idx >= 0) {
		if (seq == 0)
			return master_idx;
		num++;
	}

	mlx5_ldev_for_each(i, 0, ldev) {
		/* Skip the primary PF in the loop */
		if (i == master_idx)
			continue;

		if (num == seq)
			return i;
		num++;
	}
	return -ENOENT;
}

/* Return the appropriate iterator filter for a device in LAG:
 * - SD shared FDB active: iterate only the device's SD group
 * - SD group exists but shared FDB not active: iterate all devices
 * - Virt LAG: iterate all devices, since its members are not marked as
 *   ports, as they do not represent a physical port
 * - Otherwise: iterate ports only
 */
static u32 mlx5_lag_get_filter(struct mlx5_lag *ldev, struct mlx5_core_dev *dev)
{
	struct lag_fn *fn = mlx5_lag_fn_by_dev(ldev, dev);

	if (fn && fn->sd_fdb_active)
		return fn->group_id;
	if (fn && (fn->group_id || ldev->virt_lag))
		return MLX5_LAG_FILTER_ALL;
	return MLX5_LAG_FILTER_PORTS;
}

/* Reverse of mlx5_lag_get_dev_index_by_seq: given a device, return its
 * sequence number in the LAG. Master is always 0, others numbered
 * sequentially starting from 1.
 */
int mlx5_lag_get_dev_seq(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev = mlx5_lag_dev(dev);
	int master_idx, i, num = 1;
	struct lag_fn *fn;
	u32 filter;

	if (!ldev)
		return -ENOENT;

	filter = mlx5_lag_get_filter(ldev, dev);
	master_idx = mlx5_lag_get_dev_index_by_seq_filter(ldev, 0, filter);
	if (master_idx < 0)
		return -ENOENT;

	fn = mlx5_lag_fn(ldev, master_idx);
	if (fn && fn->dev == dev)
		return 0;

	mlx5_lag_for_each(i, 0, ldev, filter) {
		if (i == master_idx)
			continue;
		fn = mlx5_lag_fn(ldev, i);
		if (fn->dev == dev)
			return num;
		num++;
	}
	return -ENOENT;
}
EXPORT_SYMBOL(mlx5_lag_get_dev_seq);

int mlx5_lag_get_member_idx(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev = mlx5_lag_dev(dev);
	struct lag_fn *fn;
	int idx;

	if (!ldev)
		return -ENOENT;

	xa_lock(&ldev->fns);
	fn = mlx5_lag_fn_by_dev(ldev, dev);
	idx = fn ? fn->idx : -ENOENT;
	xa_unlock(&ldev->fns);

	return idx;
}

/* seq 0 = master, then all remaining devices */
static int mlx5_lag_get_dev_index_by_seq_all(struct mlx5_lag *ldev, int seq)
{
	int master_idx, i, num = 0;

	master_idx = mlx5_lag_get_master_idx(ldev);

	if (master_idx >= 0) {
		if (seq == 0)
			return master_idx;
		num++;
	}

	mlx5_lag_for_each(i, 0, ldev, MLX5_LAG_FILTER_ALL) {
		if (i == master_idx)
			continue;
		if (num == seq)
			return i;
		num++;
	}
	return -ENOENT;
}

/* From group POV, port-marked entry is the lag master */
static int mlx5_lag_get_dev_index_by_seq_group(struct mlx5_lag *ldev, int seq,
					       u32 group_id)
{
	int i, num = 0;

	mlx5_lag_for_each(i, 0, ldev, group_id) {
		if (xa_get_mark(&ldev->fns, i, MLX5_LAG_XA_MARK_PORT)) {
			if (seq == 0)
				return i;
			num++;
			break;
		}
	}

	mlx5_lag_for_each(i, 0, ldev, group_id) {
		if (xa_get_mark(&ldev->fns, i, MLX5_LAG_XA_MARK_PORT))
			continue;
		if (num == seq)
			return i;
		num++;
	}
	return -ENOENT;
}

int mlx5_lag_get_dev_index_by_seq_filter(struct mlx5_lag *ldev, int seq,
					 u32 filter)
{
	if (!ldev)
		return -ENOENT;

	if (!filter || filter == MLX5_LAG_FILTER_PORTS)
		return mlx5_lag_get_dev_index_by_seq(ldev, seq);

	if (filter == MLX5_LAG_FILTER_ALL)
		return mlx5_lag_get_dev_index_by_seq_all(ldev, seq);

	return mlx5_lag_get_dev_index_by_seq_group(ldev, seq, filter);
}

/* Devcom events for LAG master marking */
#define LAG_DEVCOM_PAIR		(0)
#define LAG_DEVCOM_UNPAIR	(1)

static void mlx5_lag_mark_master(struct mlx5_lag *ldev)
{
	int lowest_dev_idx = INT_MAX;
	struct lag_fn *fn;
	int master_xa_idx = -1;
	int dev_idx;
	int i;

	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		dev_idx = mlx5_get_dev_index(fn->dev);
		if (dev_idx < lowest_dev_idx) {
			lowest_dev_idx = dev_idx;
			master_xa_idx = i;
		}
	}

	if (master_xa_idx >= 0)
		xa_set_mark(&ldev->fns, master_xa_idx, MLX5_LAG_XA_MARK_MASTER);
}

static u64 mlx5_lag_member_tiebreak(struct mlx5_core_dev *dev)
{
	struct pci_dev *pdev = dev->pdev;

	if (mlx5_core_is_sf(dev))
		return mlx5_sf_coredev_sfnum(dev);

	return ((u64)pci_domain_nr(pdev->bus) << 16) | pci_dev_id(pdev);
}

void mlx5_virt_lag_mark_master(struct mlx5_lag *ldev)
{
	u64 lowest_tiebreak = U64_MAX;
	int lowest_dev_idx = INT_MAX;
	int master_xa_idx = -1;
	struct lag_fn *fn;
	u64 tiebreak;
	int dev_idx;
	int i;

	mlx5_lag_for_each(i, 0, ldev, MLX5_LAG_FILTER_ALL) {
		fn = mlx5_lag_fn(ldev, i);
		dev_idx = mlx5_get_dev_index(fn->dev);
		tiebreak = mlx5_lag_member_tiebreak(fn->dev);
		if (dev_idx < lowest_dev_idx ||
		    (dev_idx == lowest_dev_idx && tiebreak < lowest_tiebreak)) {
			lowest_dev_idx = dev_idx;
			lowest_tiebreak = tiebreak;
			master_xa_idx = i;
		}
	}

	if (master_xa_idx >= 0)
		xa_set_mark(&ldev->fns, master_xa_idx, MLX5_LAG_XA_MARK_MASTER);
}

void mlx5_lag_clear_master(struct mlx5_lag *ldev)
{
	unsigned long idx = 0;
	void *entry;

	entry = xa_find(&ldev->fns, &idx, U8_MAX, MLX5_LAG_XA_MARK_MASTER);
	if (!entry)
		return;

	xa_clear_mark(&ldev->fns, idx, MLX5_LAG_XA_MARK_MASTER);
}

/* Devcom event handler to manage LAG master marking */
static int mlx5_lag_devcom_event(int event, void *my_data, void *event_data)
{
	struct mlx5_core_dev *dev = my_data;
	struct mlx5_lag *ldev;
	int idx;

	ldev = mlx5_lag_dev(dev);
	if (!ldev || ldev->virt_lag)
		return 0;

	mutex_lock(&ldev->lock);
	switch (event) {
	case LAG_DEVCOM_PAIR:
		/* No need to mark more than once */
		idx = mlx5_lag_get_master_idx(ldev);
		if (idx >= 0)
			break;
		/* Check if all LAG ports are now registered */
		if (mlx5_lag_num_devs(ldev) == ldev->ports)
			mlx5_lag_mark_master(ldev);
		break;

	case LAG_DEVCOM_UNPAIR:
		/* Clear master mark when a device is removed */
		mlx5_lag_clear_master(ldev);
		break;
	}
	mutex_unlock(&ldev->lock);
	return 0;
}

int mlx5_lag_num_devs(struct mlx5_lag *ldev)
{
	int i, num = 0;

	if (!ldev)
		return 0;

	mlx5_ldev_for_each(i, 0, ldev) {
		(void)i;
		num++;
	}
	return num;
}

int mlx5_lag_num_netdevs(struct mlx5_lag *ldev)
{
	struct lag_fn *fn;
	int i, num = 0;

	if (!ldev)
		return 0;

	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->netdev)
			num++;
	}
	return num;
}

static bool __mlx5_lag_is_roce(struct mlx5_lag *ldev)
{
	return ldev->mode == MLX5_LAG_MODE_ROCE;
}

static bool __mlx5_lag_is_sriov(struct mlx5_lag *ldev)
{
	return ldev->mode == MLX5_LAG_MODE_SRIOV;
}

static bool __mlx5_lag_is_sd_active(struct mlx5_lag *ldev,
				    struct mlx5_core_dev *dev)
{
	struct lag_fn *fn = mlx5_lag_fn_by_dev(ldev, dev);

	return fn && fn->sd_fdb_active;
}

/* Create a mapping between steering slots and active ports.
 * As we have ldev->buckets slots per port first assume the native
 * mapping should be used.
 * If there are ports that are disabled fill the relevant slots
 * with mapping that points to active ports.
 */
static int mlx5_infer_tx_affinity_mapping(struct lag_tracker *tracker,
					  struct mlx5_lag *ldev,
					  u8 buckets,
					  u8 *ports)
{
	int disabled_ports_num = 0;
	int enabled_ports_num = 0;
	int *disabled;
	int *enabled;
	int err = 0;
	int idx;
	u32 rand;
	int i;
	int j;

	enabled = kzalloc_objs(*enabled, ldev->ports);
	disabled = kzalloc_objs(*disabled, ldev->ports);
	if (!enabled || !disabled) {
		err = -ENOMEM;
		goto out;
	}

	mlx5_ldev_for_each(i, 0, ldev) {
		if (tracker->netdev_state[i].tx_enabled &&
		    tracker->netdev_state[i].link_up)
			enabled[enabled_ports_num++] = i;
		else
			disabled[disabled_ports_num++] = i;
	}

	/* Use native mapping by default where each port's buckets
	 * point the native port: 1 1 1 .. 1 2 2 2 ... 2 3 3 3 ... 3 etc
	 * ports[] values are 1-indexed device indices for FW.
	 */
	mlx5_ldev_for_each(i, 0, ldev) {
		for (j = 0; j < buckets; j++) {
			idx = i * buckets + j;
			ports[idx] = mlx5_lag_xa_to_dev_idx(ldev, i) + 1;
		}
	}

	/* If all ports are disabled/enabled keep native mapping */
	if (enabled_ports_num == ldev->ports ||
	    disabled_ports_num == ldev->ports)
		goto out;

	/* Go over the disabled ports and for each assign a random active port */
	for (i = 0; i < disabled_ports_num; i++) {
		for (j = 0; j < buckets; j++) {
			int rand_xa_idx;

			get_random_bytes(&rand, 4);
			rand_xa_idx = enabled[rand % enabled_ports_num];
			ports[disabled[i] * buckets + j] =
				mlx5_lag_xa_to_dev_idx(ldev, rand_xa_idx) + 1;
		}
	}

out:
	kfree(enabled);
	kfree(disabled);
	return err;
}

static bool mlx5_lag_has_drop_rule(struct mlx5_lag *ldev)
{
	struct lag_fn *fn;
	int i;

	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->has_drop)
			return true;
	}
	return false;
}

static void mlx5_lag_drop_rule_cleanup(struct mlx5_lag *ldev)
{
	struct mlx5_eswitch *esw;
	struct lag_fn *fn;
	int i;

	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (!fn->has_drop)
			continue;

		esw = fn->dev->priv.eswitch;
		mlx5_esw_acl_ingress_vport_drop_rule_destroy(esw,
							     MLX5_VPORT_UPLINK);
		fn->has_drop = false;
	}
}

static void mlx5_lag_drop_rule_setup(struct mlx5_lag *ldev,
				     struct lag_tracker *tracker)
{
	struct mlx5_core_dev *dev;
	struct lag_fn *fn;
	int err;
	int i;

	/* First delete the current drop rule so there won't be any dropped
	 * packets
	 */
	mlx5_lag_drop_rule_cleanup(ldev);

	if (!ldev->tracker.has_inactive)
		return;

	mlx5_ldev_for_each(i, 0, ldev) {
		if (tracker->netdev_state[i].tx_enabled &&
		    tracker->netdev_state[i].link_up)
			continue;
		fn = mlx5_lag_fn(ldev, i);
		dev = fn->dev;
		err = mlx5_esw_acl_ingress_vport_drop_rule_create(dev->priv.eswitch,
								  MLX5_VPORT_UPLINK);
		if (!err)
			fn->has_drop = true;
		else
			mlx5_core_err(dev,
				      "Failed to create lag drop rule, error: %d",
				      err);
	}
}

static int mlx5_cmd_modify_active_port(struct mlx5_core_dev *dev, u8 ports)
{
	u32 in[MLX5_ST_SZ_DW(modify_lag_in)] = {};
	void *lag_ctx;

	lag_ctx = MLX5_ADDR_OF(modify_lag_in, in, ctx);

	MLX5_SET(modify_lag_in, in, opcode, MLX5_CMD_OP_MODIFY_LAG);
	MLX5_SET(modify_lag_in, in, field_select, 0x2);

	MLX5_SET(lagc, lag_ctx, active_port, ports);

	return mlx5_cmd_exec_in(dev, modify_lag, in);
}

static int _mlx5_modify_lag(struct mlx5_lag *ldev,
			    struct lag_tracker *tracker, u8 *ports)
{
	int idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
	struct mlx5_core_dev *dev0;
	u8 active_ports;
	int ret;

	if (idx < 0)
		return -EINVAL;

	dev0 = mlx5_lag_fn(ldev, idx)->dev;
	if (test_bit(MLX5_LAG_MODE_FLAG_HASH_BASED, &ldev->mode_flags)) {
		ret = mlx5_lag_port_sel_modify(ldev, ports);
		if (ret ||
		    !MLX5_CAP_PORT_SELECTION(dev0, port_select_flow_table_bypass))
			return ret;

		ret = lag_active_port_bits(ldev, tracker);
		if (ret < 0)
			return ret;
		active_ports = ret;

		return mlx5_cmd_modify_active_port(dev0, active_ports);
	}
	return mlx5_cmd_modify_lag(dev0, ldev, ports);
}

static struct net_device *mlx5_lag_active_backup_get_netdev(struct mlx5_core_dev *dev)
{
	struct net_device *ndev = NULL;
	struct lag_fn *fn;
	struct mlx5_lag *ldev;
	unsigned long flags;
	int i, last_idx;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);

	if (!ldev)
		goto unlock;

	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (ldev->tracker.netdev_state[i].tx_enabled)
			ndev = fn->netdev;
	}
	if (!ndev) {
		last_idx = mlx5_lag_get_dev_index_by_seq(ldev, ldev->ports - 1);
		if (last_idx < 0)
			goto unlock;
		fn = mlx5_lag_fn(ldev, last_idx);
		ndev = fn->netdev;
	}

	dev_hold(ndev);

unlock:
	spin_unlock_irqrestore(&lag_lock, flags);

	return ndev;
}

void mlx5_modify_lag(struct mlx5_lag *ldev,
		     struct lag_tracker *tracker)
{
	int first_idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
	struct mlx5_core_dev *dev0;
	u8 *ports;
	int idx;
	int err;
	int i;
	int j;

	if (first_idx < 0)
		return;

	dev0 = mlx5_lag_fn(ldev, first_idx)->dev;

	ports = kcalloc(ldev->ports * MLX5_LAG_MAX_HASH_BUCKETS,
			sizeof(*ports), GFP_KERNEL);
	if (!ports)
		return;

	err = mlx5_infer_tx_affinity_mapping(tracker, ldev, ldev->buckets,
					     ports);
	if (err) {
		mlx5_core_err(dev0,
			      "mlx5_infer_tx_affinity_mapping failed, err = %d\n",
			      err);
		goto out;
	}

	mlx5_ldev_for_each(i, 0, ldev) {
		for (j = 0; j < ldev->buckets; j++) {
			idx = i * ldev->buckets + j;
			if (ports[idx] == ldev->v2p_map[idx])
				continue;
			err = _mlx5_modify_lag(ldev, tracker, ports);
			if (err) {
				mlx5_core_err(dev0,
					      "Failed to modify LAG (%d)\n",
					      err);
				goto out;
			}
			memcpy(ldev->v2p_map, ports,
			       ldev->ports * MLX5_LAG_MAX_HASH_BUCKETS);

			mlx5_lag_print_mapping(dev0, ldev, tracker,
					       ldev->mode_flags);
			break;
		}
	}

	if (tracker->tx_type == NETDEV_LAG_TX_TYPE_ACTIVEBACKUP) {
		struct net_device *ndev = mlx5_lag_active_backup_get_netdev(dev0);

		if(!(ldev->mode == MLX5_LAG_MODE_ROCE))
			mlx5_lag_drop_rule_setup(ldev, tracker);
		/** Only sriov and roce lag should have tracker->tx_type set so
		 *  no need to check the mode
		 */
		blocking_notifier_call_chain(&dev0->priv.lag_nh,
					     MLX5_DRIVER_EVENT_ACTIVE_BACKUP_LAG_CHANGE_LOWERSTATE,
					     ndev);
		dev_put(ndev);
	}
out:
	kfree(ports);
}

static int mlx5_lag_set_port_sel_mode(struct mlx5_lag *ldev,
				      enum mlx5_lag_mode mode,
				      unsigned long *flags)
{
	int first_idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
	struct mlx5_core_dev *dev0;

	if (first_idx < 0)
		return -EINVAL;

	if (mode == MLX5_LAG_MODE_MPESW ||
	    mode == MLX5_LAG_MODE_MULTIPATH)
		return 0;

	dev0 = mlx5_lag_fn(ldev, first_idx)->dev;

	if (!MLX5_CAP_PORT_SELECTION(dev0, port_select_flow_table)) {
		if (ldev->ports > 2)
			return -EINVAL;
		return 0;
	}

	if (ldev->ports > 2)
		ldev->buckets = MLX5_LAG_MAX_HASH_BUCKETS;

	set_bit(MLX5_LAG_MODE_FLAG_HASH_BASED, flags);

	return 0;
}

static int mlx5_lag_set_flags(struct mlx5_lag *ldev, enum mlx5_lag_mode mode,
			      struct lag_tracker *tracker, bool shared_fdb,
			      unsigned long *flags)
{
	*flags = 0;
	if (shared_fdb) {
		set_bit(MLX5_LAG_MODE_FLAG_SHARED_FDB, flags);
		set_bit(MLX5_LAG_MODE_FLAG_FDB_SEL_MODE_NATIVE, flags);
	}

	if (mode == MLX5_LAG_MODE_MPESW)
		set_bit(MLX5_LAG_MODE_FLAG_FDB_SEL_MODE_NATIVE, flags);

	return mlx5_lag_set_port_sel_mode(ldev, mode, flags);
}

char *mlx5_get_str_port_sel_mode(enum mlx5_lag_mode mode, unsigned long flags)
{
	int port_sel_mode = get_port_sel_mode(mode, flags);

	switch (port_sel_mode) {
	case MLX5_LAG_PORT_SELECT_MODE_QUEUE_AFFINITY: return "queue_affinity";
	case MLX5_LAG_PORT_SELECT_MODE_PORT_SELECT_FT: return "hash";
	case MLX5_LAG_PORT_SELECT_MODE_PORT_SELECT_MPESW: return "mpesw";
	default: return "invalid";
	}
}

static int mlx5_create_lag(struct mlx5_lag *ldev,
			   struct lag_tracker *tracker,
			   enum mlx5_lag_mode mode,
			   unsigned long flags)
{
	int first_idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
	bool shared_fdb = test_bit(MLX5_LAG_MODE_FLAG_SHARED_FDB, &flags);
	u32 in[MLX5_ST_SZ_DW(destroy_lag_in)] = {};
	struct mlx5_core_dev *dev0;
	int err;

	if (first_idx < 0)
		return -EINVAL;

	dev0 = mlx5_lag_fn(ldev, first_idx)->dev;
	if (tracker)
		mlx5_lag_print_mapping(dev0, ldev, tracker, flags);
	mlx5_core_info(dev0, "shared_fdb:%d mode:%s\n",
		       shared_fdb, mlx5_get_str_port_sel_mode(mode, flags));

	err = mlx5_cmd_create_lag(dev0, ldev, tracker, mode, flags);
	if (err) {
		mlx5_core_err(dev0,
			      "Failed to create LAG (%d)\n",
			      err);
		return err;
	}

	if (shared_fdb) {
		err = mlx5_lag_create_single_fdb(ldev);
		if (err)
			mlx5_core_err(dev0, "Can't enable single FDB mode\n");
		else
			mlx5_core_info(dev0, "Operation mode is single FDB\n");
	}

	if (err) {
		MLX5_SET(destroy_lag_in, in, opcode, MLX5_CMD_OP_DESTROY_LAG);
		if (mlx5_cmd_exec_in(dev0, destroy_lag, in))
			mlx5_core_err(dev0,
				      "Failed to deactivate RoCE LAG; driver restart required\n");
	}
	BLOCKING_INIT_NOTIFIER_HEAD(&dev0->priv.lag_nh);

	return err;
}

int mlx5_activate_lag(struct mlx5_lag *ldev,
		      struct lag_tracker *tracker,
		      enum mlx5_lag_mode mode,
		      bool shared_fdb)
{
	bool roce_lag = mode == MLX5_LAG_MODE_ROCE;
	struct mlx5_core_dev *dev0;
	unsigned long flags = 0;
	int master_idx;
	int err;

	master_idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
	if (master_idx < 0)
		return -EINVAL;

	dev0 = mlx5_lag_fn(ldev, master_idx)->dev;
	err = mlx5_lag_set_flags(ldev, mode, tracker, shared_fdb, &flags);
	if (err)
		return err;

	if (mode != MLX5_LAG_MODE_MPESW) {
		err = mlx5_infer_tx_affinity_mapping(tracker, ldev,
						     ldev->buckets,
						     ldev->v2p_map);
		if (err) {
			mlx5_core_err(dev0,
				      "mlx5_infer_tx_affinity_mapping failed, err = %d\n",
				      err);
			return err;
		}

		if (test_bit(MLX5_LAG_MODE_FLAG_HASH_BASED, &flags)) {
			err = mlx5_lag_port_sel_create(ldev, tracker->hash_type,
						       ldev->v2p_map);
			if (err) {
				mlx5_core_err(dev0,
					      "Failed to create LAG port selection(%d)\n",
					      err);
				return err;
			}
		}
	}

	err = mlx5_create_lag(ldev, tracker, mode, flags);
	if (err) {
		if (test_bit(MLX5_LAG_MODE_FLAG_HASH_BASED, &flags))
			mlx5_lag_port_sel_destroy(ldev);
		if (roce_lag)
			mlx5_core_err(dev0,
				      "Failed to activate RoCE LAG\n");
		else
			mlx5_core_err(dev0,
				      "Failed to activate VF LAG\n"
				      "Make sure all VFs are unbound prior to VF LAG activation or deactivation\n");
		return err;
	}

	if (tracker && tracker->tx_type == NETDEV_LAG_TX_TYPE_ACTIVEBACKUP &&
	    !roce_lag)
		mlx5_lag_drop_rule_setup(ldev, tracker);

	ldev->mode = mode;
	ldev->mode_flags = flags;
	return 0;
}

int mlx5_deactivate_lag(struct mlx5_lag *ldev)
{
	int master_idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
	u32 in[MLX5_ST_SZ_DW(destroy_lag_in)] = {};
	bool roce_lag = __mlx5_lag_is_roce(ldev);
	unsigned long flags = ldev->mode_flags;
	struct mlx5_core_dev *dev0;
	int err;

	if (master_idx < 0)
		return -EINVAL;

	dev0 = mlx5_lag_fn(ldev, master_idx)->dev;
	ldev->mode = MLX5_LAG_MODE_NONE;
	ldev->mode_flags = 0;
	mlx5_lag_mp_reset(ldev);

	if (test_bit(MLX5_LAG_MODE_FLAG_SHARED_FDB, &flags)) {
		mlx5_lag_destroy_single_fdb(ldev);
		clear_bit(MLX5_LAG_MODE_FLAG_SHARED_FDB, &flags);
	}

	MLX5_SET(destroy_lag_in, in, opcode, MLX5_CMD_OP_DESTROY_LAG);
	err = mlx5_cmd_exec_in(dev0, destroy_lag, in);
	if (err) {
		if (roce_lag) {
			mlx5_core_err(dev0,
				      "Failed to deactivate RoCE LAG; driver restart required\n");
		} else {
			mlx5_core_err(dev0,
				      "Failed to deactivate VF LAG; driver restart required\n"
				      "Make sure all VFs are unbound prior to VF LAG activation or deactivation\n");
		}
	}

	if (test_bit(MLX5_LAG_MODE_FLAG_HASH_BASED, &flags)) {
		mlx5_lag_port_sel_destroy(ldev);
		ldev->buckets = 1;
	}
	if (mlx5_lag_has_drop_rule(ldev))
		mlx5_lag_drop_rule_cleanup(ldev);

	return err;
}

bool mlx5_lag_check_prereq(struct mlx5_lag *ldev)
{
	int master_idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
#ifdef CONFIG_MLX5_ESWITCH
	struct mlx5_core_dev *dev;
	u8 mode;
#endif
	struct lag_fn *fn;
	bool roce_support;
	int i;

	if (master_idx < 0 || mlx5_lag_num_devs(ldev) != ldev->ports)
		return false;

#ifdef CONFIG_MLX5_ESWITCH
	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		dev = fn->dev;
		if (mlx5_eswitch_num_vfs(dev->priv.eswitch) && !is_mdev_switchdev_mode(dev))
			return false;
	}

	fn = mlx5_lag_fn(ldev, master_idx);
	dev = fn->dev;
	mode = mlx5_eswitch_mode(dev);
	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (mlx5_eswitch_mode(fn->dev) != mode)
			return false;
	}

#else
	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (mlx5_sriov_is_enabled(fn->dev))
			return false;
	}
#endif
	fn = mlx5_lag_fn(ldev, master_idx);
	roce_support = mlx5_get_roce_state(fn->dev);
	mlx5_ldev_for_each(i, 0, ldev) {
		if (i == master_idx)
			continue;
		fn = mlx5_lag_fn(ldev, i);
		if (mlx5_get_roce_state(fn->dev) != roce_support)
			return false;
	}

	return true;
}

static void mlx5_lag_assert_locked_transition(struct mlx5_lag *ldev, u32 filter)
{
	struct mlx5_devcom_comp_dev *devcom = NULL;
	struct lag_fn *fn;
	int i;

	lockdep_assert_held(&ldev->lock);

	i = mlx5_get_next_lag_func(ldev, 0, filter);
	if (i < ldev->max_fns) {
		fn = mlx5_lag_fn(ldev, i);
		if (filter == MLX5_LAG_FILTER_PORTS ||
		    filter == MLX5_LAG_FILTER_ALL)
			devcom = fn->dev->priv.hca_devcom_comp;
		else
			devcom = mlx5_sd_get_devcom(fn->dev);
	}
	mlx5_devcom_comp_assert_locked(devcom);
}

static void mlx5_lag_drop_lock_for_reps(struct mlx5_lag *ldev, u32 filter)
{
	mlx5_lag_assert_locked_transition(ldev, filter);

	/* Keep PF membership stable while ldev->lock is dropped. Device add
	 * and remove paths observe mode_changes_in_progress and retry.
	 */
	ldev->mode_changes_in_progress++;
	mutex_unlock(&ldev->lock);
}

static void mlx5_lag_retake_lock_after_reps(struct mlx5_lag *ldev)
{
	mutex_lock(&ldev->lock);
	ldev->mode_changes_in_progress--;
}

void mlx5_lag_rescan_dev_locked(struct mlx5_lag *ldev,
				struct mlx5_core_dev *dev,
				bool enable)
{
	if (dev->priv.flags & MLX5_PRIV_FLAGS_DISABLE_ALL_ADEV)
		return;

	if (enable)
		dev->priv.flags &= ~MLX5_PRIV_FLAGS_DISABLE_IB_ADEV;
	else
		dev->priv.flags |= MLX5_PRIV_FLAGS_DISABLE_IB_ADEV;

	/* Auxiliary bus probe/remove can register or unregister representor
	 * callbacks and take reps_lock. Drop ldev->lock so the only ordering
	 * remains reps_lock -> ldev->lock from representor callbacks.
	 */
	mlx5_lag_drop_lock_for_reps(ldev, mlx5_lag_get_filter(ldev, dev));
	mlx5_rescan_drivers_locked(dev);
	mlx5_lag_retake_lock_after_reps(ldev);
}

static void mlx5_lag_rescan_devices_locked_filter(struct mlx5_lag *ldev,
						  bool enable, u32 filter)
{
	struct lag_fn *fn;
	int i;

	mlx5_lag_assert_locked_transition(ldev, filter);

	mlx5_lag_for_each(i, 0, ldev, filter) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->dev->priv.flags & MLX5_PRIV_FLAGS_DISABLE_ALL_ADEV)
			continue;

		if (enable)
			fn->dev->priv.flags &= ~MLX5_PRIV_FLAGS_DISABLE_IB_ADEV;
		else
			fn->dev->priv.flags |= MLX5_PRIV_FLAGS_DISABLE_IB_ADEV;
	}

	mlx5_lag_drop_lock_for_reps(ldev, filter);
	mlx5_lag_for_each(i, 0, ldev, filter) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->dev->priv.flags & MLX5_PRIV_FLAGS_DISABLE_ALL_ADEV)
			continue;

		mlx5_rescan_drivers_locked(fn->dev);
	}
	mlx5_lag_retake_lock_after_reps(ldev);
}

void mlx5_lag_add_devices_filter(struct mlx5_lag *ldev, u32 filter)
{
	mlx5_lag_rescan_devices_locked_filter(ldev, true, filter);
}

void mlx5_lag_add_devices(struct mlx5_lag *ldev)
{
	mlx5_lag_add_devices_filter(ldev, MLX5_LAG_FILTER_PORTS);
}

void mlx5_lag_remove_devices_filter(struct mlx5_lag *ldev, u32 filter)
{
	mlx5_lag_rescan_devices_locked_filter(ldev, false, filter);
}

void mlx5_lag_remove_devices(struct mlx5_lag *ldev)
{
	mlx5_lag_remove_devices_filter(ldev, MLX5_LAG_FILTER_PORTS);
}

static int mlx5_lag_reload_ib_reps_idx(struct mlx5_lag *ldev, int idx,
				       u32 flags)
{
	struct lag_fn *fn = mlx5_lag_fn(ldev, idx);
	struct mlx5_eswitch *esw;
	int ret;

	if (fn->dev->priv.flags & flags)
		return 0;

	esw = fn->dev->priv.eswitch;
	mlx5_esw_reps_block(esw);
	ret = mlx5_eswitch_reload_ib_reps(esw);
	mlx5_esw_reps_unblock(esw);

	return ret;
}

static int mlx5_lag_reload_ib_reps_unlocked(struct mlx5_lag *ldev, u32 flags,
					    u32 filter, bool cont_on_fail)
{
	int master_idx = mlx5_lag_get_dev_index_by_seq_filter(ldev, MLX5_LAG_P1,
							     filter);
	int ret;
	int i;

	if (master_idx < 0)
		return -EINVAL;

	ret = mlx5_lag_reload_ib_reps_idx(ldev, master_idx, flags);
	if (ret && !cont_on_fail)
		return ret;

	mlx5_lag_for_each(i, 0, ldev, filter) {
		if (i == master_idx)
			continue;
		ret = mlx5_lag_reload_ib_reps_idx(ldev, i, flags);
		if (ret && !cont_on_fail)
			return ret;
	}

	return 0;
}

static int mlx5_lag_reload_ib_reps(struct mlx5_lag *ldev, u32 flags,
				   u32 filter, bool cont_on_fail)
{
	int ret;

	/* The HCA devcom component lock serializes LAG mode transitions while
	 * ldev->lock is dropped here. Dropping ldev->lock is required because
	 * the reload takes the per-E-Switch reps_lock, and representor
	 * load/unload callbacks can re-enter LAG netdev add/remove and take
	 * ldev->lock. Keep the ordering reps_lock -> ldev->lock.
	 */
	mlx5_lag_drop_lock_for_reps(ldev, filter);
	ret = mlx5_lag_reload_ib_reps_unlocked(ldev, flags, filter,
					       cont_on_fail);
	mlx5_lag_retake_lock_after_reps(ldev);

	return ret;
}

int mlx5_lag_reload_ib_reps_from_locked(struct mlx5_lag *ldev, u32 flags,
					u32 filter, bool cont_on_fail)
{
	return mlx5_lag_reload_ib_reps(ldev, flags, filter, cont_on_fail);
}

static void mlx5_lag_unload_reps_unlocked(struct mlx5_lag *ldev, u32 filter)
{
	struct lag_fn *fn;
	int i;

	mlx5_lag_for_each(i, 0, ldev, filter) {
		struct mlx5_eswitch *esw;

		fn = mlx5_lag_fn(ldev, i);
		esw = fn->dev->priv.eswitch;
		mlx5_esw_reps_block(esw);
		mlx5_eswitch_unload_reps(esw);
		mlx5_esw_reps_unblock(esw);
	}
}

void mlx5_lag_unload_reps_from_locked(struct mlx5_lag *ldev, u32 filter)
{
	/* Same lock dance as mlx5_lag_reload_ib_reps: drop ldev->lock around
	 * the per-eswitch reps_lock to keep the reps_lock -> ldev->lock order.
	 */
	mlx5_lag_drop_lock_for_reps(ldev, filter);
	mlx5_lag_unload_reps_unlocked(ldev, filter);
	mlx5_lag_retake_lock_after_reps(ldev);
}

void mlx5_disable_lag(struct mlx5_lag *ldev)
{
	bool shared_fdb = test_bit(MLX5_LAG_MODE_FLAG_SHARED_FDB, &ldev->mode_flags);
	int idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
	struct mlx5_core_dev *dev0;
	bool roce_lag;
	int err;
	int i;

	if (idx < 0)
		return;

	if (shared_fdb) {
		mlx5_lag_shared_fdb_destroy(ldev, 0);
		return;
	}

	dev0 = mlx5_lag_fn(ldev, idx)->dev;
	roce_lag = __mlx5_lag_is_roce(ldev);

	if (roce_lag) {
		mlx5_lag_rescan_dev_locked(ldev, dev0, false);
		mlx5_ldev_for_each(i, 0, ldev) {
			if (i == idx)
				continue;
			mlx5_nic_vport_disable_roce(mlx5_lag_fn(ldev, i)->dev);
		}
	}

	err = mlx5_deactivate_lag(ldev);
	if (err)
		return;

	if (roce_lag)
		mlx5_lag_add_devices(ldev);
}

static bool mlx5_lag_is_roce_lag(struct mlx5_lag *ldev)
{
	bool roce_lag = true;
	struct lag_fn *fn;
	int i;

	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		roce_lag = roce_lag && !mlx5_sriov_is_enabled(fn->dev);
	}

#ifdef CONFIG_MLX5_ESWITCH
	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		roce_lag = roce_lag && is_mdev_legacy_mode(fn->dev);
	}
#endif

	return roce_lag;
}

static bool mlx5_lag_should_modify_lag(struct mlx5_lag *ldev, bool do_bond)
{
	return do_bond && __mlx5_lag_is_active(ldev) &&
	       ldev->mode != MLX5_LAG_MODE_MPESW;
}

static bool mlx5_lag_should_disable_lag(struct mlx5_lag *ldev, bool do_bond)
{
	return !do_bond && __mlx5_lag_is_active(ldev) &&
	       ldev->mode != MLX5_LAG_MODE_MPESW;
}

#ifdef CONFIG_MLX5_ESWITCH
static int mlx5_lag_get_devices_oper_speed(struct mlx5_lag *ldev,
					   u32 *sum_speed)
{
	int pf_idx;

	*sum_speed = 0;
	mlx5_ldev_for_each(pf_idx, 0, ldev) {
		u8 opmod = MLX5_VPORT_STATE_OP_MOD_VNIC_VPORT;
		struct mlx5_core_dev *pf_mdev;
		struct lag_fn *fn;
		u32 speed;
		u8 state;
		int ret;

		fn = mlx5_lag_fn(ldev, pf_idx);
		if (!fn)
			continue;
		pf_mdev = fn->dev;
		if (!pf_mdev)
			continue;
		ret = mlx5_query_vport_max_tx_speed(pf_mdev, opmod, 0, 0,
						    &speed, &state);
		if (ret) {
			mlx5_core_dbg(pf_mdev, "State query failed (err=%d)\n",
				      ret);
			return ret;
		}
		if (state != VPORT_STATE_UP)
			continue;

		ret = mlx5_port_oper_linkspeed(pf_mdev, &speed);
		if (ret) {
			mlx5_core_dbg(pf_mdev,
				      "Failed to get oper speed (err=%d)\n",
				      ret);
			return ret;
		}

		*sum_speed += speed;
	}

	return 0;
}

static int mlx5_lag_get_devices_max_speed(struct mlx5_lag *ldev, u32 *max_speed)
{
	bool take_max;
	int pf_idx;

	take_max = ldev->tracker.tx_type == NETDEV_LAG_TX_TYPE_ACTIVEBACKUP;
	if (ldev->mode == MLX5_LAG_MODE_MPESW)
		take_max = false;

	*max_speed = 0;
	mlx5_ldev_for_each(pf_idx, 0, ldev) {
		struct mlx5_core_dev *pf_mdev;
		struct lag_fn *fn;
		u32 speed;
		int ret;

		fn = mlx5_lag_fn(ldev, pf_idx);
		if (!fn)
			continue;
		pf_mdev = fn->dev;
		if (!pf_mdev)
			continue;

		ret = mlx5_port_max_linkspeed(pf_mdev, &speed);
		if (ret) {
			mlx5_core_dbg(pf_mdev,
				      "Failed to get max speed (err=%d)\n",
				      ret);
			return ret;
		}

		*max_speed = take_max ?
			max(*max_speed, speed) : *max_speed + speed;
	}

	return 0;
}

static void mlx5_lag_modify_device_vports_speed(struct mlx5_core_dev *mdev,
						u32 speed)
{
	u16 op_mod = MLX5_VPORT_STATE_OP_MOD_ESW_VPORT;
	struct mlx5_eswitch *esw = mdev->priv.eswitch;
	struct mlx5_vport *vport;
	unsigned long i;
	int ret;

	if (!esw)
		return;

	if (!MLX5_CAP_ESW(mdev, esw_vport_state_max_tx_speed))
		return;

	mutex_lock(&esw->state_lock);
	mlx5_esw_for_each_vport(esw, i, vport) {
		if (!vport)
			continue;

		if (vport->vport == MLX5_VPORT_UPLINK)
			continue;

		vport->agg_max_tx_speed = speed;

		if (!vport->enabled)
			continue;

		ret = mlx5_modify_vport_max_tx_speed(mdev, op_mod,
						     vport->vport, true, speed);
		if (ret)
			mlx5_core_dbg(mdev,
				      "Failed to set vport %d speed %d, err=%d\n",
				      vport->vport, speed, ret);
	}
	mutex_unlock(&esw->state_lock);
}

void mlx5_lag_set_vports_agg_speed(struct mlx5_lag *ldev)
{
	struct mlx5_core_dev *mdev;
	struct lag_fn *fn;
	u32 speed;
	int pf_idx;

	if (ldev->mode == MLX5_LAG_MODE_MPESW) {
		if (mlx5_lag_get_devices_oper_speed(ldev, &speed))
			return;
	} else {
		speed = ldev->tracker.bond_speed_mbps;
		if (speed == SPEED_UNKNOWN)
			return;
	}

	/* If speed is not set, fall back to the max achievable speed */
	if (!speed && mlx5_lag_get_devices_max_speed(ldev, &speed))
		return;

	speed = speed / MLX5_MAX_TX_SPEED_UNIT;

	mlx5_ldev_for_each(pf_idx, 0, ldev) {
		fn = mlx5_lag_fn(ldev, pf_idx);
		if (!fn)
			continue;
		mdev = fn->dev;
		if (!mdev)
			continue;

		mlx5_lag_modify_device_vports_speed(mdev, speed);
	}
}

void mlx5_lag_reset_vports_speed(struct mlx5_lag *ldev)
{
	struct mlx5_core_dev *mdev;
	struct lag_fn *fn;
	u32 speed;
	int pf_idx;
	int ret;

	mlx5_ldev_for_each(pf_idx, 0, ldev) {
		fn = mlx5_lag_fn(ldev, pf_idx);
		if (!fn)
			continue;
		mdev = fn->dev;
		if (!mdev)
			continue;

		ret = mlx5_port_oper_linkspeed(mdev, &speed);
		if (ret) {
			mlx5_core_dbg(mdev,
				      "Failed to reset vports speed for device %s. Oper speed is not available (err=%d)\n",
				      dev_name(mdev->device), ret);
			continue;
		}

		speed = speed / MLX5_MAX_TX_SPEED_UNIT;
		mlx5_lag_modify_device_vports_speed(mdev, speed);
	}
}
#endif

static void mlx5_do_bond(struct mlx5_lag *ldev)
{
	int idx = mlx5_lag_get_dev_index_by_seq(ldev, MLX5_LAG_P1);
	struct lag_tracker tracker = { };
	struct mlx5_core_dev *dev0;
	struct net_device *ndev;
	bool do_bond, roce_lag;
	int err;
	int i;

	if (idx < 0)
		return;

	dev0 = mlx5_lag_fn(ldev, idx)->dev;
	if (!mlx5_lag_is_ready(ldev)) {
		do_bond = false;
	} else {
		/* VF LAG is in multipath mode, ignore bond change requests */
		if (mlx5_lag_is_multipath(dev0))
			return;

		tracker = ldev->tracker;

		do_bond = tracker.is_bonded && mlx5_lag_check_prereq(ldev);
	}

	if (do_bond && !__mlx5_lag_is_active(ldev)) {
		bool shared_fdb = mlx5_lag_shared_fdb_supported(ldev);

		roce_lag = mlx5_lag_is_roce_lag(ldev);

		if (shared_fdb) {
			err = mlx5_lag_shared_fdb_create(ldev, &tracker,
							 MLX5_LAG_MODE_SRIOV,
							 0);
			if (err)
				return;
		} else {
			if (roce_lag)
				mlx5_lag_remove_devices(ldev);

			err = mlx5_activate_lag(ldev, &tracker,
						roce_lag ? MLX5_LAG_MODE_ROCE :
							   MLX5_LAG_MODE_SRIOV,
						false);
			if (err) {
				if (roce_lag)
					mlx5_lag_add_devices(ldev);
				return;
			}

			if (roce_lag) {
				struct mlx5_core_dev *dev;

				mlx5_lag_rescan_dev_locked(ldev, dev0, true);
				mlx5_ldev_for_each(i, 0, ldev) {
					if (i == idx)
						continue;
					dev = mlx5_lag_fn(ldev, i)->dev;
					if (mlx5_get_roce_state(dev))
						mlx5_nic_vport_enable_roce(dev);
				}
			}
		}
		if (tracker.tx_type == NETDEV_LAG_TX_TYPE_ACTIVEBACKUP) {
			ndev = mlx5_lag_active_backup_get_netdev(dev0);
			/** Only sriov and roce lag should have tracker->TX_type
			 *  set so no need to check the mode
			 */
			blocking_notifier_call_chain(&dev0->priv.lag_nh,
						     MLX5_DRIVER_EVENT_ACTIVE_BACKUP_LAG_CHANGE_LOWERSTATE,
						     ndev);
			dev_put(ndev);
		}
		if (!shared_fdb)
			mlx5_lag_set_vports_agg_speed(ldev);
	} else if (mlx5_lag_should_modify_lag(ldev, do_bond)) {
		mlx5_modify_lag(ldev, &tracker);
		mlx5_lag_set_vports_agg_speed(ldev);
	} else if (mlx5_lag_should_disable_lag(ldev, do_bond)) {
		mlx5_lag_reset_vports_speed(ldev);
		mlx5_disable_lag(ldev);
	}
}

/* The last mdev to unregister will destroy the workqueue before removing the
 * devcom component, and as all the mdevs use the same devcom component we are
 * guaranteed that the devcom is valid while the calling work is running.
 */
struct mlx5_devcom_comp_dev *mlx5_lag_get_devcom_comp(struct mlx5_lag *ldev)
{
	struct mlx5_devcom_comp_dev *devcom = NULL;
	struct lag_fn *fn;
	u32 filter;
	int i;

	mutex_lock(&ldev->lock);
	filter = ldev->virt_lag ? MLX5_LAG_FILTER_ALL :
		MLX5_LAG_FILTER_PORTS;
	i = mlx5_get_next_lag_func(ldev, 0, filter);
	if (i < ldev->max_fns) {
		fn = mlx5_lag_fn(ldev, i);
		devcom = fn->dev->priv.hca_devcom_comp;
	}
	mutex_unlock(&ldev->lock);
	return devcom;
}

static int mlx5_lag_demux_ft_fg_init(struct mlx5_core_dev *dev,
				     struct mlx5_flow_table_attr *ft_attr,
				     struct lag_fn *fn)
{
#ifdef CONFIG_MLX5_ESWITCH
	struct mlx5_flow_namespace *ns;
	struct mlx5_flow_group *fg;
	int err;

	ns = mlx5_get_flow_namespace(dev, MLX5_FLOW_NAMESPACE_LAG);
	if (!ns)
		return 0;

	fn->lag_demux_ft = mlx5_create_flow_table(ns, ft_attr);
	if (IS_ERR(fn->lag_demux_ft))
		return PTR_ERR(fn->lag_demux_ft);

	fg = mlx5_esw_lag_demux_fg_create(dev->priv.eswitch,
					  fn->lag_demux_ft);
	if (IS_ERR(fg)) {
		err = PTR_ERR(fg);
		mlx5_destroy_flow_table(fn->lag_demux_ft);
		fn->lag_demux_ft = NULL;
		return err;
	}

	fn->lag_demux_fg = fg;
	return 0;
#else
	return -EOPNOTSUPP;
#endif
}

static int mlx5_lag_demux_fw_init(struct mlx5_core_dev *dev,
				  struct mlx5_flow_table_attr *ft_attr,
				  struct lag_fn *fn)
{
	struct mlx5_flow_namespace *ns;
	int err;

	ns = mlx5_get_flow_namespace(dev, MLX5_FLOW_NAMESPACE_LAG);
	if (!ns)
		return 0;

	fn->lag_demux_fg = NULL;
	ft_attr->max_fte = 1;
	fn->lag_demux_ft = mlx5_create_lag_demux_flow_table(ns, ft_attr);
	if (IS_ERR(fn->lag_demux_ft)) {
		err = PTR_ERR(fn->lag_demux_ft);
		fn->lag_demux_ft = NULL;
		return err;
	}

	return 0;
}

int mlx5_lag_demux_init(struct mlx5_core_dev *dev,
			struct mlx5_flow_table_attr *ft_attr)
{
	struct mlx5_lag *ldev;
	struct lag_fn *fn;

	if (!ft_attr)
		return -EINVAL;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return -ENODEV;

	fn = mlx5_lag_fn_by_dev(ldev, dev);
	if (!fn)
		return -ENODEV;

	xa_init(&fn->lag_demux_rules);

	if (mlx5_lag_is_sw_managed(dev))
		return mlx5_lag_demux_ft_fg_init(dev, ft_attr, fn);

	return mlx5_lag_demux_fw_init(dev, ft_attr, fn);
}
EXPORT_SYMBOL(mlx5_lag_demux_init);

void mlx5_lag_demux_cleanup(struct mlx5_core_dev *dev)
{
	struct mlx5_flow_handle *rule;
	struct mlx5_lag *ldev;
	unsigned long vport_num;
	struct lag_fn *fn;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return;

	fn = mlx5_lag_fn_by_dev(ldev, dev);
	if (!fn)
		return;

	xa_for_each(&fn->lag_demux_rules, vport_num, rule)
		mlx5_del_flow_rules(rule);
	xa_destroy(&fn->lag_demux_rules);

	if (fn->lag_demux_fg)
		mlx5_destroy_flow_group(fn->lag_demux_fg);
	if (fn->lag_demux_ft)
		mlx5_destroy_flow_table(fn->lag_demux_ft);
	fn->lag_demux_fg = NULL;
	fn->lag_demux_ft = NULL;
}
EXPORT_SYMBOL(mlx5_lag_demux_cleanup);

static struct lag_fn *mlx5_lag_dev_get_master_fn(struct mlx5_lag *ldev,
						 struct mlx5_core_dev *dev)
{
	u32 filter = mlx5_lag_get_filter(ldev, dev);
	int idx;

	idx = mlx5_lag_get_dev_index_by_seq_filter(ldev, MLX5_LAG_P1, filter);
	if (idx < 0)
		return NULL;

	return mlx5_lag_fn(ldev, idx);
}

int mlx5_lag_demux_rule_add(struct mlx5_core_dev *vport_dev, u16 vport_num,
			    int index)
{
	struct mlx5_flow_handle *rule;
	struct lag_fn *master;
	struct mlx5_lag *ldev;
	int err;

	ldev = mlx5_lag_dev(vport_dev);
	if (!ldev)
		return 0;

	master = mlx5_lag_dev_get_master_fn(ldev, vport_dev);
	if (!master || !master->lag_demux_fg)
		return 0;

	if (xa_load(&master->lag_demux_rules, index))
		return 0;

	rule = mlx5_esw_lag_demux_rule_create(vport_dev->priv.eswitch,
					      vport_num, master->lag_demux_ft);
	if (IS_ERR(rule)) {
		err = PTR_ERR(rule);
		mlx5_core_warn(vport_dev,
			       "Failed to create LAG demux rule for vport %u, err %d\n",
			       vport_num, err);
		return err;
	}

	err = xa_err(xa_store(&master->lag_demux_rules, index, rule,
			      GFP_KERNEL));
	if (err) {
		mlx5_del_flow_rules(rule);
		mlx5_core_warn(vport_dev,
			       "Failed to store LAG demux rule for vport %u, err %d\n",
			       vport_num, err);
	}

	return err;
}
EXPORT_SYMBOL(mlx5_lag_demux_rule_add);

void mlx5_lag_demux_rule_del(struct mlx5_core_dev *dev, int index)
{
	struct mlx5_flow_handle *rule;
	struct lag_fn *master_fn;
	struct mlx5_lag *ldev;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return;

	master_fn = mlx5_lag_dev_get_master_fn(ldev, dev);
	if (!master_fn || !master_fn->lag_demux_fg)
		return;

	rule = xa_erase(&master_fn->lag_demux_rules, index);
	if (rule)
		mlx5_del_flow_rules(rule);
}
EXPORT_SYMBOL(mlx5_lag_demux_rule_del);

static void mlx5_queue_bond_work(struct mlx5_lag *ldev, unsigned long delay)
{
	queue_delayed_work(ldev->wq, &ldev->bond_work, delay);
}

static void mlx5_do_bond_work(struct work_struct *work)
{
	struct delayed_work *delayed_work = to_delayed_work(work);
	struct mlx5_lag *ldev = container_of(delayed_work, struct mlx5_lag,
					     bond_work);
	struct mlx5_devcom_comp_dev *devcom;
	int status;

	devcom = mlx5_lag_get_devcom_comp(ldev);
	if (!devcom)
		return;

	status = mlx5_devcom_comp_trylock(devcom);
	if (!status) {
		mlx5_queue_bond_work(ldev, HZ);
		return;
	}

	mutex_lock(&ldev->lock);
	if (ldev->mode_changes_in_progress) {
		mutex_unlock(&ldev->lock);
		mlx5_devcom_comp_unlock(devcom);
		mlx5_queue_bond_work(ldev, HZ);
		return;
	}

	mlx5_do_bond(ldev);
	mutex_unlock(&ldev->lock);
	mlx5_devcom_comp_unlock(devcom);
}

static int mlx5_handle_changeupper_event(struct mlx5_lag *ldev,
					 struct lag_tracker *tracker,
					 struct netdev_notifier_changeupper_info *info)
{
	struct net_device *upper = info->upper_dev, *ndev_tmp;
	struct netdev_lag_upper_info *lag_upper_info = NULL;
	bool is_bonded, is_in_lag, mode_supported;
	bool has_inactive = 0;
	struct lag_fn *fn;
	struct slave *slave;
	u8 bond_status = 0;
	int num_slaves = 0;
	int changed = 0;
	int i, idx = -1;

	if (!netif_is_lag_master(upper))
		return 0;

	if (info->linking)
		lag_upper_info = info->upper_info;

	/* The event may still be of interest if the slave does not belong to
	 * us, but is enslaved to a master which has one or more of our netdevs
	 * as slaves (e.g., if a new slave is added to a master that bonds two
	 * of our netdevs, we should unbond).
	 */
	rcu_read_lock();
	for_each_netdev_in_bond_rcu(upper, ndev_tmp) {
		mlx5_ldev_for_each(i, 0, ldev) {
			fn = mlx5_lag_fn(ldev, i);
			if (fn->netdev == ndev_tmp) {
				idx++;
				break;
			}
		}
		if (i < ldev->ports) {
			if (netif_is_bond_master(upper)) {
				slave = bond_slave_get_rcu(ndev_tmp);
				if (slave)
					has_inactive |= bond_is_slave_inactive(slave);
			}
			bond_status |= (1 << idx);
		}

		num_slaves++;
	}
	rcu_read_unlock();

	/* None of this lagdev's netdevs are slaves of this master. */
	if (!(bond_status & GENMASK(ldev->ports - 1, 0)))
		return 0;

	if (lag_upper_info) {
		tracker->tx_type = lag_upper_info->tx_type;
		tracker->hash_type = lag_upper_info->hash_type;
	}

	tracker->has_inactive = has_inactive;
	/* Determine bonding status:
	 * A device is considered bonded if both its physical ports are slaves
	 * of the same lag master, and only them.
	 */
	is_in_lag = num_slaves == ldev->ports &&
		bond_status == GENMASK(ldev->ports - 1, 0);

	/* Lag mode must be activebackup or hash. */
	mode_supported = tracker->tx_type == NETDEV_LAG_TX_TYPE_ACTIVEBACKUP ||
			 tracker->tx_type == NETDEV_LAG_TX_TYPE_HASH;

	is_bonded = is_in_lag && mode_supported;
	if (tracker->is_bonded != is_bonded) {
		tracker->is_bonded = is_bonded;
		changed = 1;
	}

	if (!is_in_lag)
		return changed;

	if (!mlx5_lag_is_ready(ldev))
		NL_SET_ERR_MSG_MOD(info->info.extack,
				   "Can't activate LAG offload, PF is configured with more than 64 VFs");
	else if (!mode_supported)
		NL_SET_ERR_MSG_MOD(info->info.extack,
				   "Can't activate LAG offload, TX type isn't supported");

	return changed;
}

static int mlx5_handle_changelowerstate_event(struct mlx5_lag *ldev,
					      struct lag_tracker *tracker,
					      struct net_device *ndev,
					      struct netdev_notifier_changelowerstate_info *info)
{
	struct netdev_lag_lower_state_info *lag_lower_info;
	int idx;

	if (!netif_is_lag_port(ndev))
		return 0;

	idx = mlx5_lag_dev_get_netdev_idx(ldev, ndev);
	if (idx < 0)
		return 0;

	/* This information is used to determine virtual to physical
	 * port mapping.
	 */
	lag_lower_info = info->lower_state_info;
	if (!lag_lower_info)
		return 0;

	tracker->netdev_state[idx] = *lag_lower_info;

	return 1;
}

static int mlx5_handle_changeinfodata_event(struct mlx5_lag *ldev,
					    struct lag_tracker *tracker,
					    struct net_device *ndev)
{
	struct net_device *ndev_tmp;
	struct slave *slave;
	bool has_inactive = 0;
	int idx;

	if (!netif_is_bond_master(ndev))
		return 0;

	rcu_read_lock();
	for_each_netdev_in_bond_rcu(ndev, ndev_tmp) {
		idx = mlx5_lag_dev_get_netdev_idx(ldev, ndev_tmp);
		if (idx < 0)
			continue;

		slave = bond_slave_get_rcu(ndev_tmp);
		if (slave)
			has_inactive |= bond_is_slave_inactive(slave);
	}
	rcu_read_unlock();

	if (tracker->has_inactive == has_inactive)
		return 0;

	tracker->has_inactive = has_inactive;

	return 1;
}

static void mlx5_lag_update_tracker_speed(struct lag_tracker *tracker,
					  struct net_device *ndev)
{
	struct ethtool_link_ksettings lksettings;
	struct net_device *bond_dev;
	int err;

	if (netif_is_lag_master(ndev))
		bond_dev = ndev;
	else
		bond_dev = netdev_master_upper_dev_get(ndev);

	if (!bond_dev) {
		tracker->bond_speed_mbps = SPEED_UNKNOWN;
		return;
	}

	err = __ethtool_get_link_ksettings(bond_dev, &lksettings);
	if (err) {
		netdev_dbg(bond_dev,
			   "Failed to get speed for bond dev %s, err=%d\n",
			   bond_dev->name, err);
		tracker->bond_speed_mbps = SPEED_UNKNOWN;
		return;
	}

	if (lksettings.base.speed == SPEED_UNKNOWN)
		tracker->bond_speed_mbps = 0;
	else
		tracker->bond_speed_mbps = lksettings.base.speed;
}

/* Returns speed in Mbps. */
int mlx5_lag_query_bond_speed(struct mlx5_core_dev *mdev, u32 *speed)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(mdev);
	if (!ldev) {
		ret = -ENODEV;
		goto unlock;
	}

	*speed = ldev->tracker.bond_speed_mbps;

	if (*speed == SPEED_UNKNOWN) {
		mlx5_core_dbg(mdev, "Bond speed is unknown\n");
		ret = -EINVAL;
	}

unlock:
	spin_unlock_irqrestore(&lag_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(mlx5_lag_query_bond_speed);

/* this handler is always registered to netdev events */
static int mlx5_lag_netdev_event(struct notifier_block *this,
				 unsigned long event, void *ptr)
{
	struct net_device *ndev = netdev_notifier_info_to_dev(ptr);
	struct lag_tracker tracker;
	struct mlx5_lag *ldev;
	int changed = 0;

	if (event != NETDEV_CHANGEUPPER &&
	    event != NETDEV_CHANGELOWERSTATE &&
	    event != NETDEV_CHANGEINFODATA)
		return NOTIFY_DONE;

	ldev    = container_of(this, struct mlx5_lag, nb);

	tracker = ldev->tracker;

	switch (event) {
	case NETDEV_CHANGEUPPER:
		changed = mlx5_handle_changeupper_event(ldev, &tracker, ptr);
		break;
	case NETDEV_CHANGELOWERSTATE:
		changed = mlx5_handle_changelowerstate_event(ldev, &tracker,
							     ndev, ptr);
		break;
	case NETDEV_CHANGEINFODATA:
		changed = mlx5_handle_changeinfodata_event(ldev, &tracker, ndev);
		break;
	}

	if (changed)
		mlx5_lag_update_tracker_speed(&tracker, ndev);

	ldev->tracker = tracker;

	if (changed)
		mlx5_queue_bond_work(ldev, 0);

	return NOTIFY_DONE;
}

static void mlx5_ldev_add_netdev(struct mlx5_lag *ldev,
				struct mlx5_core_dev *dev,
				struct net_device *netdev)
{
	struct lag_fn *fn;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&lag_lock, flags);
	/* Find fn entry by matching dev pointer */
	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->dev == dev) {
			fn->netdev = netdev;
			ldev->tracker.netdev_state[i].link_up = 0;
			ldev->tracker.netdev_state[i].tx_enabled = 0;
			break;
		}
	}
	spin_unlock_irqrestore(&lag_lock, flags);
}

static void mlx5_ldev_remove_netdev(struct mlx5_lag *ldev,
				    struct net_device *netdev)
{
	struct lag_fn *fn;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&lag_lock, flags);
	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->netdev == netdev) {
			fn->netdev = NULL;
			break;
		}
	}
	spin_unlock_irqrestore(&lag_lock, flags);
}

int mlx5_ldev_add_mdev(struct mlx5_lag *ldev,
		       struct mlx5_core_dev *dev,
		       u32 group_id)
{
	struct lag_fn *fn;
	u32 idx;
	int err;

	fn = kzalloc_obj(*fn);
	if (!fn)
		return -ENOMEM;

	err = xa_alloc(&ldev->fns, &idx, fn, XA_LIMIT(0, U8_MAX - 1),
		       GFP_KERNEL);
	if (err) {
		kfree(fn);
		return err;
	}

	/* max_fns is the iteration ceiling; grow it, never shrink. */
	if (idx >= ldev->max_fns)
		ldev->max_fns = idx + 1;
	fn->idx = idx;
	fn->dev = dev;
	fn->group_id = group_id;
	dev->priv.lag = ldev;

	if (group_id || ldev->virt_lag)
		return 0;

	xa_set_mark(&ldev->fns, idx, MLX5_LAG_XA_MARK_PORT);

	MLX5_NB_INIT(&fn->port_change_nb,
		     mlx5_lag_mpesw_port_change_event, PORT_CHANGE);
	mlx5_eq_notifier_register(dev, &fn->port_change_nb);

	return 0;
}

void mlx5_ldev_remove_mdev(struct mlx5_lag *ldev,
			   struct mlx5_core_dev *dev)
{
	struct lag_fn *fn;
	int i;

	mlx5_lag_for_each(i, 0, ldev, MLX5_LAG_FILTER_ALL) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->dev == dev)
			break;
	}
	if (i >= ldev->max_fns)
		return;

	if (fn->port_change_nb.nb.notifier_call)
		mlx5_eq_notifier_unregister(dev, &fn->port_change_nb);

	fn->dev = NULL;
	dev->priv.lag = NULL;
	xa_erase(&ldev->fns, fn->idx);
	kfree(fn);
}

/* Must be called with HCA devcom component lock held */
static int __mlx5_lag_dev_add_mdev(struct mlx5_core_dev *dev)
{
	struct mlx5_devcom_comp_dev *pos = NULL;
	struct mlx5_lag *ldev = NULL;
	struct mlx5_core_dev *tmp_dev;
	int err;

	tmp_dev = mlx5_devcom_get_next_peer_data(dev->priv.hca_devcom_comp, &pos);
	if (tmp_dev)
		ldev = mlx5_lag_dev(tmp_dev);

	if (!ldev) {
		ldev = mlx5_lag_dev_alloc(dev);
		if (!ldev) {
			mlx5_core_err(dev, "Failed to alloc lag dev\n");
			return 0;
		}
		err = mlx5_ldev_add_mdev(ldev, dev, 0);
		if (err) {
			mlx5_core_err(dev, "Failed to add mdev to lag dev\n");
			mlx5_ldev_put(ldev);
			return 0;
		}
		return 0;
	}

	mutex_lock(&ldev->lock);
	if (ldev->mode_changes_in_progress) {
		mutex_unlock(&ldev->lock);
		return -EAGAIN;
	}

	if (mlx5_virt_lag_is_supported(dev) && __mlx5_lag_is_active(ldev)) {
		mutex_unlock(&ldev->lock);
		return -EOPNOTSUPP;
	}
	mlx5_ldev_get(ldev);
	err = mlx5_ldev_add_mdev(ldev, dev, 0);
	if (err) {
		mlx5_ldev_put(ldev);
		mutex_unlock(&ldev->lock);
		return err;
	}
	mutex_unlock(&ldev->lock);

	return 0;
}

static void mlx5_lag_unregister_hca_devcom_comp(struct mlx5_core_dev *dev)
{
	mlx5_devcom_unregister_component(dev->priv.hca_devcom_comp);
	dev->priv.hca_devcom_comp = NULL;
}

static int mlx5_lag_register_hca_devcom_comp(struct mlx5_core_dev *dev)
{
	struct mlx5_devcom_match_attr attr = {
		.flags = MLX5_DEVCOM_MATCH_FLAGS_NS,
		.net = mlx5_core_net(dev),
	};
	u8 len __always_unused;

	mlx5_query_nic_sw_system_image_guid(dev, attr.key.buf, &len);

	/* This component is use to sync adding core_dev to lag_dev and to sync
	 * changes of mlx5_adev_devices between LAG layer and other layers.
	 */
	dev->priv.hca_devcom_comp =
		mlx5_devcom_register_component(dev->priv.devc,
					       MLX5_DEVCOM_HCA_PORTS,
					       &attr, mlx5_lag_devcom_event,
					       dev);
	if (!dev->priv.hca_devcom_comp) {
		mlx5_core_err(dev,
			      "Failed to register devcom HCA component.");
		return -EINVAL;
	}

	return 0;
}

void mlx5_lag_remove_mdev(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return;

	/* mdev is being removed, might as well remove debugfs
	 * as early as possible.
	 */
	mlx5_ldev_remove_debugfs(dev->priv.dbg.lag_debugfs);
recheck:
	mutex_lock(&ldev->lock);
	if (ldev->mode_changes_in_progress) {
		mutex_unlock(&ldev->lock);
		msleep(100);
		goto recheck;
	}
	mlx5_ldev_remove_mdev(ldev, dev);
	mutex_unlock(&ldev->lock);
	/* Send devcom event to notify peers that a device is being removed */
	mlx5_devcom_send_event(dev->priv.hca_devcom_comp,
			       LAG_DEVCOM_UNPAIR, LAG_DEVCOM_UNPAIR, dev);
	mlx5_lag_unregister_hca_devcom_comp(dev);
	mlx5_ldev_put(ldev);
}

static bool mlx5_lag_sd_single_port_supported(struct mlx5_core_dev *dev)
{
	return MLX5_CAP_GEN(dev, vport_group_manager) &&
	       MLX5_CAP_GEN(dev, lag_master) &&
	       MLX5_CAP_GEN(dev, num_lag_ports) == 1 &&
	       mlx5_sd_is_supported(dev);
}

void mlx5_lag_add_mdev(struct mlx5_core_dev *dev)
{
	int err;

	if (!mlx5_lag_is_supported(dev) && !mlx5_virt_lag_is_supported(dev) &&
	    !mlx5_lag_sd_single_port_supported(dev))
		return;

	if (mlx5_lag_register_hca_devcom_comp(dev))
		return;

recheck:
	mlx5_devcom_comp_lock(dev->priv.hca_devcom_comp);
	err = __mlx5_lag_dev_add_mdev(dev);
	mlx5_devcom_comp_unlock(dev->priv.hca_devcom_comp);

	if (err == -EOPNOTSUPP) {
		mlx5_lag_unregister_hca_devcom_comp(dev);
		return;
	}
	if (err) {
		msleep(100);
		goto recheck;
	}
	/* Send devcom event to notify peers that a device was added */
	mlx5_devcom_send_event(dev->priv.hca_devcom_comp,
			       LAG_DEVCOM_PAIR, LAG_DEVCOM_UNPAIR, dev);
	mlx5_ldev_add_debugfs(dev);
}

void mlx5_lag_remove_netdev(struct mlx5_core_dev *dev,
			    struct net_device *netdev)
{
	struct mlx5_lag *ldev;
	bool lag_is_active;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return;

	if (ldev->virt_lag)
		return;

	mutex_lock(&ldev->lock);
	mlx5_ldev_remove_netdev(ldev, netdev);
	clear_bit(MLX5_LAG_FLAG_NDEVS_READY, &ldev->state_flags);

	lag_is_active = __mlx5_lag_is_active(ldev);
	mutex_unlock(&ldev->lock);

	if (lag_is_active)
		mlx5_queue_bond_work(ldev, 0);
}

void mlx5_lag_add_netdev(struct mlx5_core_dev *dev,
			 struct net_device *netdev)
{
	struct mlx5_lag *ldev;
	int num = 0;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return;

	if (ldev->virt_lag)
		return;

	mutex_lock(&ldev->lock);
	mlx5_ldev_add_netdev(ldev, dev, netdev);
	num = mlx5_lag_num_netdevs(ldev);
	if (num >= ldev->ports)
		set_bit(MLX5_LAG_FLAG_NDEVS_READY, &ldev->state_flags);
	mutex_unlock(&ldev->lock);
	mlx5_queue_bond_work(ldev, 0);
}

int mlx5_get_pre_lag_func(struct mlx5_lag *ldev, int start_idx, int end_idx,
			  u32 filter)
{
	struct lag_fn *fn;
	int i;

	for (i = start_idx; i >= end_idx; i--) {
		fn = xa_load(&ldev->fns, i);
		if (!fn || !fn->dev)
			continue;
		if (filter == MLX5_LAG_FILTER_PORTS) {
			if (xa_get_mark(&ldev->fns, i, MLX5_LAG_XA_MARK_PORT))
				return i;
		} else if (filter == MLX5_LAG_FILTER_ALL ||
			   filter == fn->group_id) {
			return i;
		}
	}
	return -1;
}

int mlx5_get_next_lag_func(struct mlx5_lag *ldev, int start_idx, u32 filter)
{
	struct lag_fn *fn;
	unsigned long idx;

	if (filter == MLX5_LAG_FILTER_PORTS) {
		xa_for_each_marked_start(&ldev->fns, idx, fn,
					 MLX5_LAG_XA_MARK_PORT, start_idx)
			if (fn->dev)
				return idx;
		return ldev->max_fns;
	}

	xa_for_each_start(&ldev->fns, idx, fn, start_idx) {
		if (!fn->dev)
			continue;
		if (filter == MLX5_LAG_FILTER_ALL ||
		    filter == fn->group_id)
			return idx;
	}
	return ldev->max_fns;
}

bool mlx5_lag_is_roce(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	bool res;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	res  = ldev && __mlx5_lag_is_roce(ldev);
	spin_unlock_irqrestore(&lag_lock, flags);

	return res;
}
EXPORT_SYMBOL(mlx5_lag_is_roce);

bool mlx5_lag_is_active(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	bool res;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	res  = ldev && (__mlx5_lag_is_active(ldev) ||
			__mlx5_lag_is_sd_active(ldev, dev));
	spin_unlock_irqrestore(&lag_lock, flags);

	return res;
}
EXPORT_SYMBOL(mlx5_lag_is_active);

bool mlx5_lag_mode_is_hash(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	bool res = 0;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	if (ldev)
		res = test_bit(MLX5_LAG_MODE_FLAG_HASH_BASED, &ldev->mode_flags);
	spin_unlock_irqrestore(&lag_lock, flags);

	return res;
}
EXPORT_SYMBOL(mlx5_lag_mode_is_hash);

bool mlx5_lag_is_master(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	struct lag_fn *fn;
	bool res = false;
	int idx;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	if (ldev) {
		u32 filter;

		filter = mlx5_lag_get_filter(ldev, dev);
		idx = mlx5_lag_get_dev_index_by_seq_filter(ldev, MLX5_LAG_P1,
							   filter);
		if ((__mlx5_lag_is_active(ldev) ||
		     __mlx5_lag_is_sd_active(ldev, dev)) && idx >= 0) {
			fn = mlx5_lag_fn(ldev, idx);
			res = fn && dev == fn->dev;
		}
	}
	spin_unlock_irqrestore(&lag_lock, flags);

	return res;
}
EXPORT_SYMBOL(mlx5_lag_is_master);

bool mlx5_lag_is_sriov(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	bool res;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	res  = ldev && __mlx5_lag_is_sriov(ldev);
	spin_unlock_irqrestore(&lag_lock, flags);

	return res;
}
EXPORT_SYMBOL(mlx5_lag_is_sriov);

bool mlx5_lag_is_sd(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	bool res;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	res  = ldev && __mlx5_lag_is_sd(ldev, dev);
	spin_unlock_irqrestore(&lag_lock, flags);

	return res;
}

bool mlx5_lag_is_shared_fdb(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	bool res = false;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	if (ldev) {
		res = test_bit(MLX5_LAG_MODE_FLAG_SHARED_FDB,
			       &ldev->mode_flags);
		if (__mlx5_lag_is_sd(ldev, dev) && !__mlx5_lag_is_active(ldev))
			res = __mlx5_lag_is_sd_active(ldev, dev);
	}
	spin_unlock_irqrestore(&lag_lock, flags);

	return res;
}
EXPORT_SYMBOL(mlx5_lag_is_shared_fdb);

void mlx5_lag_disable_change(struct mlx5_core_dev *dev)
{
	struct mlx5_devcom_comp_dev *sd_devcom = mlx5_sd_get_devcom(dev);
	struct mlx5_core_dev *primary = dev;
	struct mlx5_lag *ldev;
	struct lag_fn *fn;
	bool mpesw;
	int i;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return;

	if (sd_devcom) {
		mlx5_devcom_comp_lock(sd_devcom);
		primary = mlx5_sd_get_primary(dev) ?: dev;
		mlx5_devcom_comp_unlock(sd_devcom);
	}
	mlx5_devcom_comp_lock(primary->priv.hca_devcom_comp);
	mpesw = ldev->mode == MLX5_LAG_MODE_MPESW;
	if (mpesw)
		mlx5_mpesw_sd_devcoms_lock(ldev);
	mutex_lock(&ldev->lock);

	ldev->mode_changes_in_progress++;
	if (__mlx5_lag_is_active(ldev)) {
		if (ldev->mode == MLX5_LAG_MODE_MPESW)
			mlx5_lag_disable_mpesw(ldev);
		else
			mlx5_disable_lag(ldev);
	}

	mutex_unlock(&ldev->lock);
	if (mpesw)
		mlx5_mpesw_sd_devcoms_unlock(ldev);
	mlx5_devcom_comp_unlock(primary->priv.hca_devcom_comp);

	if (!sd_devcom)
		return;

	/* Teardown SD shared FDB for this device's group if active */
	mlx5_devcom_comp_lock(sd_devcom);
	mutex_lock(&ldev->lock);
	mlx5_lag_for_each(i, 0, ldev, MLX5_LAG_FILTER_ALL) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->dev == dev && fn->sd_fdb_active) {
			mlx5_lag_shared_fdb_destroy(ldev, fn->group_id);
			break;
		}
	}
	mutex_unlock(&ldev->lock);
	mlx5_devcom_comp_unlock(sd_devcom);
}

void mlx5_lag_enable_change(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return;

	mutex_lock(&ldev->lock);
	ldev->mode_changes_in_progress--;
	mutex_unlock(&ldev->lock);
	mlx5_queue_bond_work(ldev, 0);
}

u8 mlx5_lag_get_slave_port(struct mlx5_core_dev *dev,
			   struct net_device *slave)
{
	struct mlx5_lag *ldev;
	unsigned long flags;
	struct lag_fn *fn;
	u8 port = 0;
	int i;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	if (!(ldev && __mlx5_lag_is_roce(ldev)))
		goto unlock;

	mlx5_ldev_for_each(i, 0, ldev) {
		fn = mlx5_lag_fn(ldev, i);
		if (fn->netdev == slave) {
			port = i;
			break;
		}
	}

	port = ldev->v2p_map[port * ldev->buckets];

unlock:
	spin_unlock_irqrestore(&lag_lock, flags);
	return port;
}
EXPORT_SYMBOL(mlx5_lag_get_slave_port);

u8 mlx5_lag_get_num_ports(struct mlx5_core_dev *dev)
{
	struct mlx5_lag *ldev;

	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		return 0;

	return max_t(u8, ldev->ports, 1);
}
EXPORT_SYMBOL(mlx5_lag_get_num_ports);

struct mlx5_core_dev *mlx5_lag_get_next_peer_mdev(struct mlx5_core_dev *dev, int *i)
{
	struct mlx5_core_dev *peer_dev = NULL;
	struct mlx5_lag *ldev;
	unsigned long flags;
	struct lag_fn *fn;
	int idx;

	spin_lock_irqsave(&lag_lock, flags);
	ldev = mlx5_lag_dev(dev);
	if (!ldev)
		goto unlock;

	if (*i == ldev->max_fns)
		goto unlock;
	mlx5_lag_for_each(idx, *i, ldev, mlx5_lag_get_filter(ldev, dev)) {
		fn = mlx5_lag_fn(ldev, idx);
		if (fn->dev != dev)
			break;
	}

	if (idx == ldev->max_fns) {
		*i = idx;
		goto unlock;
	}
	*i = idx + 1;

	fn = mlx5_lag_fn(ldev, idx);
	peer_dev = fn->dev;

unlock:
	spin_unlock_irqrestore(&lag_lock, flags);
	return peer_dev;
}
EXPORT_SYMBOL(mlx5_lag_get_next_peer_mdev);

int mlx5_lag_query_cong_counters(struct mlx5_core_dev *dev,
				 u64 *values,
				 int num_counters,
				 size_t *offsets)
{
	int outlen = MLX5_ST_SZ_BYTES(query_cong_statistics_out);
	struct mlx5_core_dev **mdev;
	int ret = 0, i, j, idx = 0;
	struct mlx5_lag *ldev;
	unsigned long flags;
	struct lag_fn *fn;
	int num_ports;
	void *out;

	out = kvzalloc(outlen, GFP_KERNEL);
	if (!out)
		return -ENOMEM;

	ldev = mlx5_lag_dev(dev);
	num_ports = ldev ? max_t(int, ldev->ports, 1) : 1;
	mdev = kcalloc(num_ports, sizeof(mdev[0]), GFP_KERNEL);
	if (!mdev) {
		ret = -ENOMEM;
		goto free_out;
	}

	memset(values, 0, sizeof(*values) * num_counters);

	spin_lock_irqsave(&lag_lock, flags);
	if (ldev && __mlx5_lag_is_active(ldev) && !ldev->virt_lag) {
		mlx5_ldev_for_each(i, 0, ldev) {
			fn = mlx5_lag_fn(ldev, i);
			mdev[idx++] = fn->dev;
		}
	} else {
		mdev[idx++] = dev;
	}
	spin_unlock_irqrestore(&lag_lock, flags);

	for (i = 0; i < idx; ++i) {
		u32 in[MLX5_ST_SZ_DW(query_cong_statistics_in)] = {};

		MLX5_SET(query_cong_statistics_in, in, opcode,
			 MLX5_CMD_OP_QUERY_CONG_STATISTICS);
		ret = mlx5_cmd_exec_inout(mdev[i], query_cong_statistics, in,
					  out);
		if (ret)
			goto free_mdev;

		for (j = 0; j < num_counters; ++j)
			values[j] += be64_to_cpup((__be64 *)(out + offsets[j]));
	}

free_mdev:
	kfree(mdev);
free_out:
	kvfree(out);
	return ret;
}
EXPORT_SYMBOL(mlx5_lag_query_cong_counters);
