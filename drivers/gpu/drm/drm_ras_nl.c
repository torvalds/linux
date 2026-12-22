// SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR BSD-3-Clause)
/* Do not edit directly, auto-generated from: */
/*	Documentation/netlink/specs/drm_ras.yaml */
/* YNL-GEN kernel source */
/* To regenerate run: tools/net/ynl/ynl-regen.sh */

#include <net/netlink.h>
#include <net/genetlink.h>

#include "drm_ras_nl.h"

#include <uapi/drm/drm_ras.h>

/* DRM_RAS_CMD_GET_ERROR_COUNTER - do */
static const struct nla_policy drm_ras_get_error_counter_do_nl_policy[DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_ID + 1] = {
	[DRM_RAS_A_ERROR_COUNTER_ATTRS_NODE_ID] = { .type = NLA_U32, },
	[DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_ID] = { .type = NLA_U32, },
};

/* DRM_RAS_CMD_GET_ERROR_COUNTER - dump */
static const struct nla_policy drm_ras_get_error_counter_dump_nl_policy[DRM_RAS_A_ERROR_COUNTER_ATTRS_NODE_ID + 1] = {
	[DRM_RAS_A_ERROR_COUNTER_ATTRS_NODE_ID] = { .type = NLA_U32, },
};

/* DRM_RAS_CMD_SET_ERROR_THRESHOLD - do */
static const struct nla_policy drm_ras_set_error_threshold_nl_policy[DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_THRESHOLD + 1] = {
	[DRM_RAS_A_ERROR_COUNTER_ATTRS_NODE_ID] = { .type = NLA_U32, },
	[DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_ID] = { .type = NLA_U32, },
	[DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_THRESHOLD] = { .type = NLA_U32, },
};

/* DRM_RAS_CMD_TELEMETRY_GET - do */
static const struct nla_policy drm_ras_telemetry_get_nl_policy[DRM_RAS_A_TELEMETRY_ATTRS_FIELD + 1] = {
	[DRM_RAS_A_TELEMETRY_ATTRS_NODE_ID] = { .type = NLA_U32, },
	[DRM_RAS_A_TELEMETRY_ATTRS_FIELD] = { .type = NLA_UINT, },
};

/* DRM_RAS_CMD_TELEMETRY_SET - do */
static const struct nla_policy drm_ras_telemetry_set_nl_policy[DRM_RAS_A_TELEMETRY_ATTRS_VALUE + 1] = {
	[DRM_RAS_A_TELEMETRY_ATTRS_NODE_ID] = { .type = NLA_U32, },
	[DRM_RAS_A_TELEMETRY_ATTRS_FIELD] = { .type = NLA_UINT, },
	[DRM_RAS_A_TELEMETRY_ATTRS_VALUE] = { .type = NLA_SINT, },
};

/* DRM_RAS_CMD_TELEMETRY_LIST_FIELDS - dump */
static const struct nla_policy drm_ras_telemetry_list_fields_nl_policy[DRM_RAS_A_TELEMETRY_ATTRS_NODE_ID + 1] = {
	[DRM_RAS_A_TELEMETRY_ATTRS_NODE_ID] = { .type = NLA_U32, },
};

/* DRM_RAS_CMD_GET_RETIRED_PAGES - dump */
static const struct nla_policy drm_ras_get_retired_pages_nl_policy[DRM_RAS_A_RETIRED_PAGE_ATTRS_NODE_ID + 1] = {
	[DRM_RAS_A_RETIRED_PAGE_ATTRS_NODE_ID] = { .type = NLA_U32, },
};

/* DRM_RAS_CMD_GET_RETIRED_PAGES_INFO - do */
static const struct nla_policy drm_ras_get_retired_pages_info_nl_policy[DRM_RAS_A_RETIRED_PAGE_ATTRS_NODE_ID + 1] = {
	[DRM_RAS_A_RETIRED_PAGE_ATTRS_NODE_ID] = { .type = NLA_U32, },
};

/* Ops table for drm_ras */
static const struct genl_split_ops drm_ras_nl_ops[] = {
	{
		.cmd	= DRM_RAS_CMD_LIST_NODES,
		.dumpit	= drm_ras_nl_list_nodes_dumpit,
		.flags	= GENL_CMD_CAP_DUMP,
	},
	{
		.cmd		= DRM_RAS_CMD_GET_ERROR_COUNTER,
		.doit		= drm_ras_nl_get_error_counter_doit,
		.policy		= drm_ras_get_error_counter_do_nl_policy,
		.maxattr	= DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_ID,
		.flags		= GENL_ADMIN_PERM | GENL_CMD_CAP_DO,
	},
	{
		.cmd		= DRM_RAS_CMD_GET_ERROR_COUNTER,
		.dumpit		= drm_ras_nl_get_error_counter_dumpit,
		.policy		= drm_ras_get_error_counter_dump_nl_policy,
		.maxattr	= DRM_RAS_A_ERROR_COUNTER_ATTRS_NODE_ID,
		.flags		= GENL_ADMIN_PERM | GENL_CMD_CAP_DUMP,
	},
	{
		.cmd		= DRM_RAS_CMD_CLEAR_ERROR_COUNTER,
		.doit		= drm_ras_nl_clear_error_counter_doit,
		.policy		= drm_ras_get_error_counter_do_nl_policy,
		.maxattr	= DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_ID,
		.flags		= GENL_ADMIN_PERM | GENL_CMD_CAP_DO,
	},
	{
		.cmd		= DRM_RAS_CMD_GET_ERROR_THRESHOLD,
		.doit		= drm_ras_nl_get_error_threshold_doit,
		.policy		= drm_ras_get_error_counter_do_nl_policy,
		.maxattr	= DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_ID,
		.flags		= GENL_ADMIN_PERM | GENL_CMD_CAP_DO,
	},
	{
		.cmd		= DRM_RAS_CMD_SET_ERROR_THRESHOLD,
		.doit		= drm_ras_nl_set_error_threshold_doit,
		.policy		= drm_ras_set_error_threshold_nl_policy,
		.maxattr	= DRM_RAS_A_ERROR_COUNTER_ATTRS_ERROR_THRESHOLD,
		.flags		= GENL_ADMIN_PERM | GENL_CMD_CAP_DO,
	},
	{
		.cmd		= DRM_RAS_CMD_TELEMETRY_GET,
		.pre_doit	= drm_ras_nl_pre_telemetry,
		.doit		= drm_ras_nl_telemetry_get_doit,
		.post_doit	= drm_ras_nl_post_telemetry,
		.policy		= drm_ras_telemetry_get_nl_policy,
		.maxattr	= DRM_RAS_A_TELEMETRY_ATTRS_FIELD,
		.flags		= GENL_CMD_CAP_DO,
	},
	{
		.cmd		= DRM_RAS_CMD_TELEMETRY_SET,
		.pre_doit	= drm_ras_nl_pre_telemetry,
		.doit		= drm_ras_nl_telemetry_set_doit,
		.post_doit	= drm_ras_nl_post_telemetry,
		.policy		= drm_ras_telemetry_set_nl_policy,
		.maxattr	= DRM_RAS_A_TELEMETRY_ATTRS_VALUE,
		.flags		= GENL_ADMIN_PERM | GENL_CMD_CAP_DO,
	},
	{
		.cmd		= DRM_RAS_CMD_TELEMETRY_LIST_FIELDS,
		.dumpit		= drm_ras_nl_telemetry_list_fields_dumpit,
		.policy		= drm_ras_telemetry_list_fields_nl_policy,
		.maxattr	= DRM_RAS_A_TELEMETRY_ATTRS_NODE_ID,
		.flags		= GENL_CMD_CAP_DUMP,
	},
	{
		.cmd		= DRM_RAS_CMD_GET_RETIRED_PAGES,
		.start		= drm_ras_nl_pre_retired_pages,
		.dumpit		= drm_ras_nl_get_retired_pages_dumpit,
		.done		= drm_ras_nl_post_retired_pages,
		.policy		= drm_ras_get_retired_pages_nl_policy,
		.maxattr	= DRM_RAS_A_RETIRED_PAGE_ATTRS_NODE_ID,
		.flags		= GENL_ADMIN_PERM | GENL_CMD_CAP_DUMP,
	},
	{
		.cmd		= DRM_RAS_CMD_GET_RETIRED_PAGES_INFO,
		.doit		= drm_ras_nl_get_retired_pages_info_doit,
		.policy		= drm_ras_get_retired_pages_info_nl_policy,
		.maxattr	= DRM_RAS_A_RETIRED_PAGE_ATTRS_NODE_ID,
		.flags		= GENL_ADMIN_PERM | GENL_CMD_CAP_DO,
	},
};

static const struct genl_multicast_group drm_ras_nl_mcgrps[] = {
	[DRM_RAS_NLGRP_ERROR_REPORT] = { "error-report", },
};

struct genl_family drm_ras_nl_family __ro_after_init = {
	.name		= DRM_RAS_FAMILY_NAME,
	.version	= DRM_RAS_FAMILY_VERSION,
	.netnsok	= true,
	.parallel_ops	= true,
	.module		= THIS_MODULE,
	.split_ops	= drm_ras_nl_ops,
	.n_split_ops	= ARRAY_SIZE(drm_ras_nl_ops),
	.mcgrps		= drm_ras_nl_mcgrps,
	.n_mcgrps	= ARRAY_SIZE(drm_ras_nl_mcgrps),
};
