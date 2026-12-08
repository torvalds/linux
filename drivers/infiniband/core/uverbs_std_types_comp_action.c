// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * Copyright Amazon.com, Inc. or its affiliates. All rights reserved.
 */

#include <rdma/uverbs_std_types.h>
#include "rdma_core.h"
#include "uverbs.h"
#include "restrack.h"

static int uverbs_free_comp_action(struct ib_uobject *uobject, enum rdma_remove_reason why,
				   struct uverbs_attr_bundle *attrs)
{
	struct ib_comp_action *ca = uobject->object;
	int ret;

	if (atomic_read(&ca->usecnt))
		return -EBUSY;

	rdma_restrack_begin_del(&ca->res);
	ret = ca->device->ops.destroy_comp_action(ca);
	if (ret) {
		rdma_restrack_abort_del(&ca->res);
		return ret;
	}

	rdma_restrack_commit_del(&ca->res);
	if (ca->pd)
		atomic_dec(&ca->pd->usecnt);
	kfree(ca);
	return 0;
}

static int UVERBS_HANDLER(UVERBS_METHOD_COMP_CNTR_CREATE)(struct uverbs_attr_bundle *attrs)
{
	struct ib_uobject *uobj = uverbs_attr_get_uobject(attrs,
							  UVERBS_ATTR_COMP_CNTR_CREATE_HANDLE);
	struct ib_device *ib_dev = attrs->context->device;
	struct ib_comp_action *ca;
	int ret;

	if (!ib_dev->ops.create_comp_cntr ||
	    !ib_dev->ops.destroy_comp_action ||
	    !ib_dev->ops.qp_attach_comp_action)
		return -EOPNOTSUPP;

	ca = rdma_zalloc_drv_obj(ib_dev, ib_comp_action);
	if (!ca)
		return -ENOMEM;

	ca->device = ib_dev;
	ca->uobject = uobj;
	ca->type = IB_COMP_ACTION_TYPE_CNTR;

	rdma_restrack_new(&ca->res, RDMA_RESTRACK_COMP_CNTR);
	rdma_restrack_set_name(&ca->res, NULL);

	ret = ib_dev->ops.create_comp_cntr(ca, attrs);
	if (ret)
		goto err_free;

	uobj->object = ca;
	rdma_restrack_add(&ca->res);
	uverbs_finalize_uobj_create(attrs, UVERBS_ATTR_COMP_CNTR_CREATE_HANDLE);
	return 0;

err_free:
	rdma_restrack_put(&ca->res);
	kfree(ca);
	return ret;
}

static int UVERBS_HANDLER(UVERBS_METHOD_COMP_MEM_ACTION_CREATE)(struct uverbs_attr_bundle *attrs)
{
	struct ib_uobject *uobj =
		uverbs_attr_get_uobject(attrs, UVERBS_ATTR_COMP_MEM_ACTION_CREATE_HANDLE);
	struct ib_device *ib_dev = attrs->context->device;
	struct ib_comp_mem_action_attr attr = {};
	struct ib_comp_action *ca;
	int ret;

	if (!ib_dev->ops.create_comp_mem_action)
		return -EOPNOTSUPP;

	ret = uverbs_get_const(&attr.modify_type, attrs,
			       UVERBS_ATTR_COMP_MEM_ACTION_CREATE_MODIFY_TYPE);
	if (ret)
		return ret;

	ret = uverbs_copy_from(&attr.modify_size, attrs,
			       UVERBS_ATTR_COMP_MEM_ACTION_CREATE_MODIFY_SIZE);
	if (ret)
		return ret;

	if (attr.modify_size != 1 && attr.modify_size != 2 && attr.modify_size != 4)
		return -EINVAL;

	ca = rdma_zalloc_drv_obj(ib_dev, ib_comp_action);
	if (!ca)
		return -ENOMEM;

	ca->device = ib_dev;
	ca->uobject = uobj;
	ca->type = IB_COMP_ACTION_TYPE_MEM;

	rdma_restrack_new(&ca->res, RDMA_RESTRACK_COMP_MEM_ACTION);
	rdma_restrack_set_name(&ca->res, NULL);

	ret = ib_dev->ops.create_comp_mem_action(ca, &attr, attrs);
	if (ret)
		goto err_free;

	uobj->object = ca;
	rdma_restrack_add(&ca->res);
	uverbs_finalize_uobj_create(attrs, UVERBS_ATTR_COMP_MEM_ACTION_CREATE_HANDLE);
	return 0;

err_free:
	rdma_restrack_put(&ca->res);
	kfree(ca);
	return ret;
}

static int UVERBS_HANDLER(UVERBS_METHOD_COMP_CNTR_MODIFY)(struct uverbs_attr_bundle *attrs)
{
	struct ib_comp_action *ca = uverbs_attr_get_obj(attrs, UVERBS_ATTR_COMP_CNTR_MODIFY_HANDLE);
	enum ib_comp_cntr_modify_op op;
	enum ib_comp_cntr_entry entry;
	u64 value;
	int ret;

	if (!ca->device->ops.modify_comp_cntr)
		return -EOPNOTSUPP;

	if (ca->type != IB_COMP_ACTION_TYPE_CNTR)
		return -EINVAL;

	ret = uverbs_get_const(&entry, attrs, UVERBS_ATTR_COMP_CNTR_MODIFY_ENTRY);
	if (ret)
		return ret;

	ret = uverbs_get_const(&op, attrs, UVERBS_ATTR_COMP_CNTR_MODIFY_OP);
	if (ret)
		return ret;

	ret = uverbs_copy_from(&value, attrs, UVERBS_ATTR_COMP_CNTR_MODIFY_VALUE);
	if (ret)
		return ret;

	return ca->device->ops.modify_comp_cntr(ca, entry, op, value);
}

static int UVERBS_HANDLER(UVERBS_METHOD_COMP_CNTR_READ)(struct uverbs_attr_bundle *attrs)
{
	struct ib_comp_action *ca = uverbs_attr_get_obj(attrs, UVERBS_ATTR_COMP_CNTR_READ_HANDLE);
	enum ib_comp_cntr_entry entry;
	u64 value = 0;
	int ret;

	if (!ca->device->ops.read_comp_cntr)
		return -EOPNOTSUPP;

	if (ca->type != IB_COMP_ACTION_TYPE_CNTR)
		return -EINVAL;

	ret = uverbs_get_const(&entry, attrs, UVERBS_ATTR_COMP_CNTR_READ_ENTRY);
	if (ret)
		return ret;

	ret = ca->device->ops.read_comp_cntr(ca, entry, &value);
	if (ret)
		return ret;

	return uverbs_copy_to(attrs, UVERBS_ATTR_COMP_CNTR_READ_RESP_VALUE, &value, sizeof(value));
}

static int UVERBS_HANDLER(UVERBS_METHOD_COMP_ACTION_WR_TRIGGER_ENABLE)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_comp_action *ca =
		uverbs_attr_get_obj(attrs, UVERBS_ATTR_COMP_ACTION_WR_TRIGGER_ENABLE_HANDLE);
	struct ib_pd *pd =
		uverbs_attr_get_obj(attrs, UVERBS_ATTR_COMP_ACTION_WR_TRIGGER_ENABLE_PD_HANDLE);
	int ret;

	if (!ca->device->ops.comp_action_wr_trigger_enable)
		return -EOPNOTSUPP;

	if (ca->pd)
		return -EBUSY;

	ret = ca->device->ops.comp_action_wr_trigger_enable(ca, pd, attrs);
	if (ret)
		return ret;

	ca->pd = pd;
	atomic_inc(&pd->usecnt);

	return uverbs_copy_to(attrs, UVERBS_ATTR_COMP_ACTION_WR_TRIGGER_ENABLE_RESP_TRIGGER_ID,
			      &ca->trigger_id, sizeof(ca->trigger_id));
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_COMP_CNTR_CREATE,
	UVERBS_ATTR_IDR(UVERBS_ATTR_COMP_CNTR_CREATE_HANDLE,
			UVERBS_OBJECT_COMP_ACTION,
			UVERBS_ACCESS_NEW,
			UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD_DESTROY(
	UVERBS_METHOD_COMP_ACTION_DESTROY,
	UVERBS_ATTR_IDR(UVERBS_ATTR_COMP_ACTION_DESTROY_HANDLE,
			UVERBS_OBJECT_COMP_ACTION,
			UVERBS_ACCESS_DESTROY,
			UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_COMP_CNTR_MODIFY,
	UVERBS_ATTR_IDR(UVERBS_ATTR_COMP_CNTR_MODIFY_HANDLE,
			UVERBS_OBJECT_COMP_ACTION,
			UVERBS_ACCESS_WRITE,
			UA_MANDATORY),
	UVERBS_ATTR_CONST_IN(UVERBS_ATTR_COMP_CNTR_MODIFY_ENTRY,
			     enum ib_uverbs_comp_cntr_entry,
			     UA_MANDATORY),
	UVERBS_ATTR_CONST_IN(UVERBS_ATTR_COMP_CNTR_MODIFY_OP,
			     enum ib_uverbs_comp_cntr_modify_op,
			     UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_COMP_CNTR_MODIFY_VALUE,
			   UVERBS_ATTR_TYPE(u64),
			   UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_COMP_CNTR_READ,
	UVERBS_ATTR_IDR(UVERBS_ATTR_COMP_CNTR_READ_HANDLE,
			UVERBS_OBJECT_COMP_ACTION,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_CONST_IN(UVERBS_ATTR_COMP_CNTR_READ_ENTRY,
			     enum ib_uverbs_comp_cntr_entry,
			     UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_COMP_CNTR_READ_RESP_VALUE,
			    UVERBS_ATTR_TYPE(u64),
			    UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_COMP_ACTION_WR_TRIGGER_ENABLE,
	UVERBS_ATTR_IDR(UVERBS_ATTR_COMP_ACTION_WR_TRIGGER_ENABLE_HANDLE,
			UVERBS_OBJECT_COMP_ACTION,
			UVERBS_ACCESS_WRITE,
			UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_COMP_ACTION_WR_TRIGGER_ENABLE_PD_HANDLE,
			UVERBS_OBJECT_PD,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_COMP_ACTION_WR_TRIGGER_ENABLE_RESP_TRIGGER_ID,
			    UVERBS_ATTR_TYPE(u32),
			    UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_COMP_MEM_ACTION_CREATE,
	UVERBS_ATTR_IDR(UVERBS_ATTR_COMP_MEM_ACTION_CREATE_HANDLE,
			UVERBS_OBJECT_COMP_ACTION,
			UVERBS_ACCESS_NEW,
			UA_MANDATORY),
	UVERBS_ATTR_UMEM(UVERBS_ATTR_COMP_MEM_ACTION_CREATE_BUF_UMEM,
			 UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_COMP_MEM_ACTION_CREATE_MODIFY_SIZE,
			   UVERBS_ATTR_TYPE(u32),
			   UA_MANDATORY),
	UVERBS_ATTR_CONST_IN(UVERBS_ATTR_COMP_MEM_ACTION_CREATE_MODIFY_TYPE,
			     enum ib_uverbs_comp_mem_action_modify_type,
			     UA_MANDATORY));

DECLARE_UVERBS_NAMED_OBJECT(
	UVERBS_OBJECT_COMP_ACTION,
	UVERBS_TYPE_ALLOC_IDR(uverbs_free_comp_action),
	&UVERBS_METHOD(UVERBS_METHOD_COMP_CNTR_CREATE),
	&UVERBS_METHOD(UVERBS_METHOD_COMP_ACTION_DESTROY),
	&UVERBS_METHOD(UVERBS_METHOD_COMP_CNTR_MODIFY),
	&UVERBS_METHOD(UVERBS_METHOD_COMP_CNTR_READ),
	&UVERBS_METHOD(UVERBS_METHOD_COMP_ACTION_WR_TRIGGER_ENABLE),
	&UVERBS_METHOD(UVERBS_METHOD_COMP_MEM_ACTION_CREATE));

const struct uapi_definition uverbs_def_obj_comp_action[] = {
	UAPI_DEF_CHAIN_OBJ_TREE_NAMED(UVERBS_OBJECT_COMP_ACTION,
				      UAPI_DEF_OBJ_NEEDS_FN(destroy_comp_action)),
	{}
};
