// SPDX-License-Identifier: MIT

// Copyright 2026 Advanced Micro Devices, Inc.

#include "reg_helper.h"
#include "core_types.h"
#include "dcn42_pg_cntl.h"
#include "dccg.h"
#include "resource.h"

#define TO_DCN_PG_CNTL(pg_cntl)\
	container_of(pg_cntl, struct dcn_pg_cntl, base)

#define REG(reg) \
	(pg_cntl_dcn->regs->reg)

#undef FN
#define FN(reg_name, field_name) \
	pg_cntl_dcn->pg_cntl_shift->field_name, pg_cntl_dcn->pg_cntl_mask->field_name

#define CTX \
	pg_cntl_dcn->base.ctx
#define DC_LOGGER \
	pg_cntl->ctx->logger

/*
 * ONO PG Workoaround: Saved FGCG repeaters states captured before powering up an ONO
 * domain so it can be restored once the domain is powered up.
 */
struct dcn42_global_fgcg_rep_state {
	uint32_t dmu_rep_fgcg;
	uint32_t dccg_global_ono_rep_fgcg;
	uint32_t az_rep_fgcg;
};

/* Save and disable FGCG repeaters before powering up the ONO domain. */
static void pg_cntl42_save_and_disable_global_fgcg_rep(struct pg_cntl *pg_cntl,
		struct dcn42_global_fgcg_rep_state *state)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);

	REG_GET(DMU_CLK_CNTL, LONO_FGCG_REP_DIS, &state->dmu_rep_fgcg);
	if (pg_cntl->ctx->dc->res_pool->dccg->funcs->dccg_get_global_fgcg_status)
		state->dccg_global_ono_rep_fgcg = pg_cntl->ctx->dc->res_pool->dccg->funcs->dccg_get_global_fgcg_status(pg_cntl->ctx->dc->res_pool->dccg);
	REG_GET(AZ_CLOCK_CNTL, AZ_GLOBAL_FGCG_REP_DIS, &state->az_rep_fgcg);

	REG_UPDATE(DMU_CLK_CNTL, LONO_FGCG_REP_DIS, 1);
	if (pg_cntl->ctx->dc->res_pool->dccg->funcs->dccg_enable_global_fgcg)
			pg_cntl->ctx->dc->res_pool->dccg->funcs->dccg_enable_global_fgcg(pg_cntl->ctx->dc->res_pool->dccg, false);
	REG_UPDATE(AZ_CLOCK_CNTL, AZ_GLOBAL_FGCG_REP_DIS, 1);
}

/* Restore FGCG repeaters after the ONO domains are powered up. */
static void pg_cntl42_restore_global_fgcg_rep(struct pg_cntl *pg_cntl,
		struct dcn42_global_fgcg_rep_state *state)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);

	REG_UPDATE(DMU_CLK_CNTL, LONO_FGCG_REP_DIS, state->dmu_rep_fgcg);
	if (pg_cntl->ctx->dc->res_pool->dccg->funcs->dccg_enable_global_fgcg)
			pg_cntl->ctx->dc->res_pool->dccg->funcs->dccg_enable_global_fgcg(pg_cntl->ctx->dc->res_pool->dccg, state->dccg_global_ono_rep_fgcg);
	REG_UPDATE(AZ_CLOCK_CNTL, AZ_GLOBAL_FGCG_REP_DIS, state->az_rep_fgcg);
}

/*
 * Return true if a PG request must be issued to move a domain currently in
 * @status to the requested power state. While idle optimizations are allowed,
 * IPS owns power gating so power down is deferred to it. Power up is still
 * requested because the caller is about to program the block.
 */
static bool pg_cntl42_need_pg_request(struct pg_cntl *pg_cntl, const char *block,
		unsigned int inst, bool power_on, enum dcn42_pgfsm_pwr_status status)
{
	if (power_on) {
		if (status == DCN42_PGFSM_PWR_STATUS_ON)
			return false;

		if (pg_cntl->ctx->dc->idle_optimizations_allowed)
			DC_LOG_WARNING("%s %u: power up requested while idle optimizations are allowed, PGFSM_PWR_STATUS=%d\n",
					block, inst, status);

		return true;
	}

	if (pg_cntl->ctx->dc->idle_optimizations_allowed)
		return false;

	return status != DCN42_PGFSM_PWR_STATUS_OFF;
}

/*
 * Check the PGFSM status read back after a PG request. Returns true if the
 * domain is powered on so callers track the real HW state, not the request.
 */
static bool pg_cntl42_check_pg_result(struct pg_cntl *pg_cntl, const char *block,
		unsigned int inst, bool power_on, enum dcn42_pgfsm_pwr_status status)
{
	enum dcn42_pgfsm_pwr_status expected = power_on ?
			DCN42_PGFSM_PWR_STATUS_ON : DCN42_PGFSM_PWR_STATUS_OFF;

	if (status != expected)
		DC_LOG_ERROR("%s %u: failed to power %s, PGFSM_PWR_STATUS=%d\n",
				block, inst, power_on ? "on" : "off", status);

	return status == DCN42_PGFSM_PWR_STATUS_ON;
}

static enum dcn42_pgfsm_pwr_status pg_cntl42_dsc_pwr_status(struct pg_cntl *pg_cntl,
		unsigned int dsc_inst)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t pwr_status = DCN42_PGFSM_PWR_STATUS_ON;

	switch (dsc_inst) {
	case 0: /* DSC0 */
		REG_GET(DOMAIN16_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, &pwr_status);
		break;
	case 1: /* DSC1 */
		REG_GET(DOMAIN17_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, &pwr_status);
		break;
	case 2: /* DSC2 */
		REG_GET(DOMAIN18_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, &pwr_status);
		break;
	case 3: /* DSC3 */
		REG_GET(DOMAIN19_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, &pwr_status);
		break;
	default:
		BREAK_TO_DEBUGGER();
		break;
	}

	return (enum dcn42_pgfsm_pwr_status)pwr_status;
}

static bool pg_cntl42_dsc_pg_status(struct pg_cntl *pg_cntl, unsigned int dsc_inst)
{
	return pg_cntl42_dsc_pwr_status(pg_cntl, dsc_inst) == DCN42_PGFSM_PWR_STATUS_ON;
}

void pg_cntl42_dsc_pg_control(struct pg_cntl *pg_cntl, unsigned int dsc_inst, bool power_on)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t power_gate = power_on ? 0 : 1;
	uint32_t pwr_status = power_on ? DCN42_PGFSM_PWR_STATUS_ON : DCN42_PGFSM_PWR_STATUS_OFF;
	uint32_t org_ip_request_cntl = 0;
	struct dcn42_global_fgcg_rep_state fgcg_rep_state = {0};
	bool block_pg_disabled = pg_cntl->ctx->dc->debug.ignore_pg || pg_cntl->ctx->dc->debug.disable_dsc_power_gate;
	bool block_enabled;

	if (block_pg_disabled && !power_on)
		return;

	if (!pg_cntl42_need_pg_request(pg_cntl, "DSC", dsc_inst, power_on,
			pg_cntl42_dsc_pwr_status(pg_cntl, dsc_inst)))
		return;

	REG_GET(DC_IP_REQUEST_CNTL, IP_REQUEST_EN, &org_ip_request_cntl);
	if (org_ip_request_cntl == 0)
		REG_SET(DC_IP_REQUEST_CNTL, 0, IP_REQUEST_EN, 1);

	if (power_on)
		pg_cntl42_save_and_disable_global_fgcg_rep(pg_cntl, &fgcg_rep_state);

	switch (dsc_inst) {
	case 0: /* DSC0 */
		REG_UPDATE(DOMAIN16_PG_CONFIG,
				DOMAIN_POWER_GATE, power_gate);

		REG_WAIT(DOMAIN16_PG_STATUS,
				DOMAIN_PGFSM_PWR_STATUS, pwr_status,
				1, 10000);
		break;
	case 1: /* DSC1 */
		REG_UPDATE(DOMAIN17_PG_CONFIG,
				DOMAIN_POWER_GATE, power_gate);

		REG_WAIT(DOMAIN17_PG_STATUS,
				DOMAIN_PGFSM_PWR_STATUS, pwr_status,
				1, 10000);
		break;
	case 2: /* DSC2 */
		REG_UPDATE(DOMAIN18_PG_CONFIG,
				DOMAIN_POWER_GATE, power_gate);

		REG_WAIT(DOMAIN18_PG_STATUS,
				DOMAIN_PGFSM_PWR_STATUS, pwr_status,
				1, 10000);
		break;
	case 3: /* DSC3 */
		REG_UPDATE(DOMAIN19_PG_CONFIG,
				DOMAIN_POWER_GATE, power_gate);

		REG_WAIT(DOMAIN19_PG_STATUS,
				DOMAIN_PGFSM_PWR_STATUS, pwr_status,
				1, 10000);
		break;
	default:
		BREAK_TO_DEBUGGER();
		break;
	}

	if (power_on)
		pg_cntl42_restore_global_fgcg_rep(pg_cntl, &fgcg_rep_state);

	block_enabled = pg_cntl42_check_pg_result(pg_cntl, "DSC", dsc_inst, power_on,
			pg_cntl42_dsc_pwr_status(pg_cntl, dsc_inst));

	if (dsc_inst < MAX_PIPES)
		pg_cntl->pg_pipe_res_enable[PG_DSC][dsc_inst] = block_enabled;
}

static enum dcn42_pgfsm_pwr_status pg_cntl42_hubp_dpp_pwr_status(struct pg_cntl *pg_cntl,
		unsigned int hubp_dpp_inst)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t pwr_status = DCN42_PGFSM_PWR_STATUS_ON;

	switch (hubp_dpp_inst) {
	case 0:
		/* DPP0 & HUBP0 */
		REG_GET(DOMAIN0_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, &pwr_status);
		break;
	case 1:
		/* DPP1 & HUBP1 */
		REG_GET(DOMAIN1_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, &pwr_status);
		break;
	case 2:
		/* DPP2 & HUBP2 */
		REG_GET(DOMAIN2_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, &pwr_status);
		break;
	case 3:
		/* DPP3 & HUBP3 */
		REG_GET(DOMAIN3_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, &pwr_status);
		break;
	default:
		BREAK_TO_DEBUGGER();
		break;
	}

	return (enum dcn42_pgfsm_pwr_status)pwr_status;
}

static bool pg_cntl42_hubp_dpp_pg_status(struct pg_cntl *pg_cntl, unsigned int hubp_dpp_inst)
{
	return pg_cntl42_hubp_dpp_pwr_status(pg_cntl, hubp_dpp_inst) == DCN42_PGFSM_PWR_STATUS_ON;
}

void pg_cntl42_hubp_dpp_pg_control(struct pg_cntl *pg_cntl, unsigned int hubp_dpp_inst, bool power_on)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t power_gate = power_on ? 0 : 1;
	uint32_t pwr_status = power_on ? DCN42_PGFSM_PWR_STATUS_ON : DCN42_PGFSM_PWR_STATUS_OFF;
	uint32_t org_ip_request_cntl;
	struct dcn42_global_fgcg_rep_state fgcg_rep_state = {0};
	bool block_pg_disabled = pg_cntl->ctx->dc->debug.ignore_pg ||
			pg_cntl->ctx->dc->debug.disable_hubp_power_gate ||
			pg_cntl->ctx->dc->debug.disable_dpp_power_gate;
	bool block_enabled;

	if (block_pg_disabled && !power_on)
		return;

	if (!pg_cntl42_need_pg_request(pg_cntl, "HUBP DPP", hubp_dpp_inst, power_on,
			pg_cntl42_hubp_dpp_pwr_status(pg_cntl, hubp_dpp_inst)))
		return;

	REG_GET(DC_IP_REQUEST_CNTL, IP_REQUEST_EN, &org_ip_request_cntl);
	if (org_ip_request_cntl == 0)
		REG_SET(DC_IP_REQUEST_CNTL, 0, IP_REQUEST_EN, 1);

	if (power_on)
		pg_cntl42_save_and_disable_global_fgcg_rep(pg_cntl, &fgcg_rep_state);

	switch (hubp_dpp_inst) {
	case 0:
		/* DPP0 & HUBP0 */
		REG_UPDATE(DOMAIN0_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
		REG_WAIT(DOMAIN0_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 10000);
		break;
	case 1:
		/* DPP1 & HUBP1 */
		REG_UPDATE(DOMAIN1_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
		REG_WAIT(DOMAIN1_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 10000);
		break;
	case 2:
		/* DPP2 & HUBP2 */
		REG_UPDATE(DOMAIN2_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
		REG_WAIT(DOMAIN2_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 10000);
		break;
	case 3:
		/* DPP3 & HUBP3 */
		REG_UPDATE(DOMAIN3_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
		REG_WAIT(DOMAIN3_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 10000);
		break;
	default:
		BREAK_TO_DEBUGGER();
		break;
	}

	if (power_on)
		pg_cntl42_restore_global_fgcg_rep(pg_cntl, &fgcg_rep_state);

	block_enabled = pg_cntl42_check_pg_result(pg_cntl, "HUBP DPP", hubp_dpp_inst, power_on,
			pg_cntl42_hubp_dpp_pwr_status(pg_cntl, hubp_dpp_inst));

	DC_LOG_DEBUG("HUBP DPP instance %d, power %s", hubp_dpp_inst,
		block_enabled ? "ON" : "OFF");

	if (hubp_dpp_inst < MAX_PIPES) {
		pg_cntl->pg_pipe_res_enable[PG_HUBP][hubp_dpp_inst] = block_enabled;
		pg_cntl->pg_pipe_res_enable[PG_DPP][hubp_dpp_inst] = block_enabled;
	}
}

static enum dcn42_pgfsm_pwr_status pg_cntl42_hpo_pwr_status(struct pg_cntl *pg_cntl)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t pwr_status = DCN42_PGFSM_PWR_STATUS_ON;

	REG_GET(DOMAIN25_PG_STATUS,
			DOMAIN_PGFSM_PWR_STATUS, &pwr_status);

	return (enum dcn42_pgfsm_pwr_status)pwr_status;
}

void pg_cntl42_hpo_pg_control(struct pg_cntl *pg_cntl, bool power_on)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t power_gate = power_on ? 0 : 1;
	uint32_t pwr_status = power_on ? DCN42_PGFSM_PWR_STATUS_ON : DCN42_PGFSM_PWR_STATUS_OFF;
	uint32_t org_ip_request_cntl;
	uint32_t power_forceon;
	struct dcn42_global_fgcg_rep_state fgcg_rep_state = {0};

	bool block_pg_disabled = pg_cntl->ctx->dc->debug.ignore_pg ||
			pg_cntl->ctx->dc->debug.disable_hpo_power_gate;

	if (block_pg_disabled && !power_on)
		return;

	if (!pg_cntl42_need_pg_request(pg_cntl, "HPO", 0, power_on,
			pg_cntl42_hpo_pwr_status(pg_cntl)))
		return;

	REG_GET(DOMAIN25_PG_CONFIG, DOMAIN_POWER_FORCEON, &power_forceon);
	if (power_forceon)
		return;

	REG_GET(DC_IP_REQUEST_CNTL, IP_REQUEST_EN, &org_ip_request_cntl);
	if (org_ip_request_cntl == 0)
		REG_SET(DC_IP_REQUEST_CNTL, 0, IP_REQUEST_EN, 1);
	if (power_on)
		pg_cntl42_save_and_disable_global_fgcg_rep(pg_cntl, &fgcg_rep_state);

	REG_UPDATE(DOMAIN25_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
	REG_WAIT(DOMAIN25_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 1000);

	if (power_on)
		pg_cntl42_restore_global_fgcg_rep(pg_cntl, &fgcg_rep_state);

	pg_cntl->pg_res_enable[PG_HPO] = pg_cntl42_check_pg_result(pg_cntl, "HPO", 0, power_on,
			pg_cntl42_hpo_pwr_status(pg_cntl));
}

static enum dcn42_pgfsm_pwr_status pg_cntl42_io_clk_pwr_status(struct pg_cntl *pg_cntl)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t pwr_status = DCN42_PGFSM_PWR_STATUS_ON;

	REG_GET(DOMAIN22_PG_STATUS,
		DOMAIN_PGFSM_PWR_STATUS, &pwr_status);

	return (enum dcn42_pgfsm_pwr_status)pwr_status;
}

void pg_cntl42_io_clk_pg_control(struct pg_cntl *pg_cntl, bool power_on)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t power_gate = power_on ? 0 : 1;
	uint32_t pwr_status = power_on ? DCN42_PGFSM_PWR_STATUS_ON : DCN42_PGFSM_PWR_STATUS_OFF;
	uint32_t org_ip_request_cntl;
	uint32_t power_forceon;
	bool block_enabled;

	bool block_pg_disabled = pg_cntl->ctx->dc->debug.ignore_pg ||
			pg_cntl->ctx->dc->debug.disable_io_clk_power_gate;

	if (block_pg_disabled && !power_on)
		return;

	if (!pg_cntl42_need_pg_request(pg_cntl, "DCCG DCIO DCOH", 0, power_on,
			pg_cntl42_io_clk_pwr_status(pg_cntl)))
		return;

	REG_GET(DOMAIN22_PG_CONFIG, DOMAIN_POWER_FORCEON, &power_forceon);
	if (power_forceon)
		return;

	if (!power_on) {
		if (!pg_cntl->pg_res_enable[PG_DCCG] || !pg_cntl->pg_res_enable[PG_DCIO] || !pg_cntl->pg_res_enable[PG_DCOH])
			return;
	}
	REG_GET(DC_IP_REQUEST_CNTL, IP_REQUEST_EN, &org_ip_request_cntl);
	if (org_ip_request_cntl == 0)
		REG_SET(DC_IP_REQUEST_CNTL, 0, IP_REQUEST_EN, 1);

	/* DCCG, DCOH, DCIO */
	REG_UPDATE(DOMAIN22_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
	REG_WAIT(DOMAIN22_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 1000);

	block_enabled = pg_cntl42_check_pg_result(pg_cntl, "DCCG DCIO DCOH", 0, power_on,
			pg_cntl42_io_clk_pwr_status(pg_cntl));

	pg_cntl->pg_res_enable[PG_DCCG] = block_enabled;
	pg_cntl->pg_res_enable[PG_DCOH] = block_enabled;
	pg_cntl->pg_res_enable[PG_DCIO] = block_enabled;
}

static enum dcn42_pgfsm_pwr_status pg_cntl42_plane_otg_pwr_status(struct pg_cntl *pg_cntl)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t pwr_status = DCN42_PGFSM_PWR_STATUS_ON;

	REG_GET(DOMAIN24_PG_STATUS,
		DOMAIN_PGFSM_PWR_STATUS, &pwr_status);

	return (enum dcn42_pgfsm_pwr_status)pwr_status;
}

void pg_cntl42_mpcc_pg_control(struct pg_cntl *pg_cntl,
	unsigned int mpcc_inst, bool power_on)
{
	if (pg_cntl->ctx->dc->idle_optimizations_allowed)
		return;

	if (mpcc_inst < MAX_PIPES)
		pg_cntl->pg_pipe_res_enable[PG_MPCC][mpcc_inst] = power_on;
}

void pg_cntl42_opp_pg_control(struct pg_cntl *pg_cntl,
	unsigned int opp_inst, bool power_on)
{
	if (pg_cntl->ctx->dc->idle_optimizations_allowed)
		return;

	if (opp_inst < MAX_PIPES)
		pg_cntl->pg_pipe_res_enable[PG_OPP][opp_inst] = power_on;
}

void pg_cntl42_optc_pg_control(struct pg_cntl *pg_cntl,
	unsigned int optc_inst, bool power_on)
{
	// Defer the ONO domain power up/down to plane_otg_pg_control
	if (pg_cntl->ctx->dc->idle_optimizations_allowed)
		return;

	if (optc_inst < MAX_PIPES)
		pg_cntl->pg_pipe_res_enable[PG_OPTC][optc_inst] = power_on;
}
static enum dcn42_pgfsm_pwr_status pg_cntl42_mem_pwr_status(struct pg_cntl *pg_cntl)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t pwr_status = DCN42_PGFSM_PWR_STATUS_ON;

	REG_GET(DOMAIN23_PG_STATUS,
		DOMAIN_PGFSM_PWR_STATUS, &pwr_status);

	return (enum dcn42_pgfsm_pwr_status)pwr_status;
}

void pg_cntl42_mem_pg_control(struct pg_cntl *pg_cntl, bool power_on)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t power_gate = power_on ? 0 : 1;
	uint32_t pwr_status = power_on ? DCN42_PGFSM_PWR_STATUS_ON : DCN42_PGFSM_PWR_STATUS_OFF;
	uint32_t org_ip_request_cntl;
	uint32_t power_forceon;
	bool block_enabled;

	bool block_pg_disabled = pg_cntl->ctx->dc->debug.ignore_pg ||
			pg_cntl->ctx->dc->debug.disable_mem_power_gate;

	if (block_pg_disabled && !power_on)
		return;

	if (!pg_cntl42_need_pg_request(pg_cntl, "DCHUBBUB DCHVM", 0, power_on,
			pg_cntl42_mem_pwr_status(pg_cntl)))
		return;
	REG_GET(DOMAIN23_PG_CONFIG, DOMAIN_POWER_FORCEON, &power_forceon);
	if (power_forceon)
		return;

	if (!power_on) {
		if (!pg_cntl->pg_res_enable[PG_DCHUBBUB] || !pg_cntl->pg_res_enable[PG_DCHVM])
			return;
	}
	REG_GET(DC_IP_REQUEST_CNTL, IP_REQUEST_EN, &org_ip_request_cntl);
	if (org_ip_request_cntl == 0)
		REG_SET(DC_IP_REQUEST_CNTL, 0, IP_REQUEST_EN, 1);

	/* DCHUBBUB, DCHUBBUBMEMn, DCHVM */
	REG_UPDATE(DOMAIN23_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
	REG_WAIT(DOMAIN23_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 1000);

	block_enabled = pg_cntl42_check_pg_result(pg_cntl, "DCHUBBUB DCHVM", 0, power_on,
			pg_cntl42_mem_pwr_status(pg_cntl));

	pg_cntl->pg_res_enable[PG_DCHUBBUB] = block_enabled;
	pg_cntl->pg_res_enable[PG_DCHVM] = block_enabled;
}
static enum dcn42_pgfsm_pwr_status pg_cntl42_dio_pwr_status(struct pg_cntl *pg_cntl)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t pwr_status = DCN42_PGFSM_PWR_STATUS_ON;

	REG_GET(DOMAIN26_PG_STATUS,
		DOMAIN_PGFSM_PWR_STATUS, &pwr_status);

	return (enum dcn42_pgfsm_pwr_status)pwr_status;
}

void pg_cntl42_dio_pg_control(struct pg_cntl *pg_cntl, bool power_on)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t power_gate = power_on ? 0 : 1;
	uint32_t pwr_status = power_on ? DCN42_PGFSM_PWR_STATUS_ON : DCN42_PGFSM_PWR_STATUS_OFF;
	uint32_t org_ip_request_cntl;
	struct dcn42_global_fgcg_rep_state fgcg_rep_state = {0};

	bool block_pg_disabled = pg_cntl->ctx->dc->debug.ignore_pg ||
			pg_cntl->ctx->dc->debug.disable_dio_power_gate;

	if (block_pg_disabled && !power_on)
		return;

	if (!pg_cntl42_need_pg_request(pg_cntl, "DIO", 0, power_on,
			pg_cntl42_dio_pwr_status(pg_cntl)))
		return;

	REG_GET(DC_IP_REQUEST_CNTL, IP_REQUEST_EN, &org_ip_request_cntl);
	if (org_ip_request_cntl == 0)
		REG_SET(DC_IP_REQUEST_CNTL, 0, IP_REQUEST_EN, 1);
	if (power_on)
		pg_cntl42_save_and_disable_global_fgcg_rep(pg_cntl, &fgcg_rep_state);

	/* DIO */
	REG_UPDATE(DOMAIN26_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
	REG_WAIT(DOMAIN26_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 1000);

	if (power_on)
		pg_cntl42_restore_global_fgcg_rep(pg_cntl, &fgcg_rep_state);

	pg_cntl->pg_res_enable[PG_DIO] = pg_cntl42_check_pg_result(pg_cntl, "DIO", 0, power_on,
			pg_cntl42_dio_pwr_status(pg_cntl));

}

void pg_cntl42_plane_otg_pg_control(struct pg_cntl *pg_cntl, bool power_on)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(pg_cntl);
	uint32_t power_gate = power_on ? 0 : 1;
	uint32_t pwr_status = power_on ? DCN42_PGFSM_PWR_STATUS_ON : DCN42_PGFSM_PWR_STATUS_OFF;
	uint32_t org_ip_request_cntl;
	unsigned int i;
	bool all_mpcc_disabled = true, all_opp_disabled = true;
	bool all_optc_disabled = true, all_stream_disabled = true;
	bool block_enabled;

	bool block_pg_disabled = pg_cntl->ctx->dc->debug.ignore_pg ||
			pg_cntl->ctx->dc->debug.disable_optc_power_gate;

	if (block_pg_disabled && !power_on)
		return;

	if (!pg_cntl42_need_pg_request(pg_cntl, "MPC OPP OPTC", 0, power_on,
			pg_cntl42_plane_otg_pwr_status(pg_cntl)))
		return;

	for (i = 0; i < pg_cntl->ctx->dc->res_pool->pipe_count; i++) {
		struct pipe_ctx *pipe_ctx = &pg_cntl->ctx->dc->current_state->res_ctx.pipe_ctx[i];

		if (pipe_ctx) {
			if (pipe_ctx->stream)
				all_stream_disabled = false;
		}

		if (pg_cntl->pg_pipe_res_enable[PG_MPCC][i])
			all_mpcc_disabled = false;

		if (pg_cntl->pg_pipe_res_enable[PG_OPP][i])
			all_opp_disabled = false;

		if (pg_cntl->pg_pipe_res_enable[PG_OPTC][i])
			all_optc_disabled = false;
	}

	if (!power_on) {
		if (!all_mpcc_disabled || !all_opp_disabled || !all_optc_disabled
			|| !all_stream_disabled)
			return;
	}

	REG_GET(DC_IP_REQUEST_CNTL, IP_REQUEST_EN, &org_ip_request_cntl);
	if (org_ip_request_cntl == 0)
		REG_SET(DC_IP_REQUEST_CNTL, 0, IP_REQUEST_EN, 1);

	/* MPC, OPP, OPTC, DWB */
	REG_UPDATE(DOMAIN24_PG_CONFIG, DOMAIN_POWER_GATE, power_gate);
	REG_WAIT(DOMAIN24_PG_STATUS, DOMAIN_PGFSM_PWR_STATUS, pwr_status, 1, 1000);

	block_enabled = pg_cntl42_check_pg_result(pg_cntl, "MPC OPP OPTC", 0, power_on,
			pg_cntl42_plane_otg_pwr_status(pg_cntl));

	for (i = 0; i < pg_cntl->ctx->dc->res_pool->pipe_count; i++) {
		pg_cntl->pg_pipe_res_enable[PG_MPCC][i] = block_enabled;
		pg_cntl->pg_pipe_res_enable[PG_OPP][i] = block_enabled;
		pg_cntl->pg_pipe_res_enable[PG_OPTC][i] = block_enabled;
	}
}


void pg_cntl42_init_pg_status(struct pg_cntl *pg_cntl)
{
	unsigned int i = 0;
	bool block_enabled;

	pg_cntl->pg_res_enable[PG_HPO] =
			pg_cntl42_hpo_pwr_status(pg_cntl) == DCN42_PGFSM_PWR_STATUS_ON;

	block_enabled = pg_cntl42_io_clk_pwr_status(pg_cntl) == DCN42_PGFSM_PWR_STATUS_ON;
	pg_cntl->pg_res_enable[PG_DCCG] = block_enabled;
	pg_cntl->pg_res_enable[PG_DCIO] = block_enabled;
	pg_cntl->pg_res_enable[PG_DCOH] = block_enabled;

	block_enabled = pg_cntl42_dio_pwr_status(pg_cntl) == DCN42_PGFSM_PWR_STATUS_ON;
	pg_cntl->pg_res_enable[PG_DIO] = block_enabled;

	block_enabled = pg_cntl42_mem_pwr_status(pg_cntl) == DCN42_PGFSM_PWR_STATUS_ON;
	pg_cntl->pg_res_enable[PG_DCHUBBUB] = block_enabled;
	pg_cntl->pg_res_enable[PG_DCHVM] = block_enabled;

	for (i = 0; i < pg_cntl->ctx->dc->res_pool->pipe_count; i++) {
		block_enabled = pg_cntl42_hubp_dpp_pg_status(pg_cntl, i);
		pg_cntl->pg_pipe_res_enable[PG_HUBP][i] = block_enabled;
		pg_cntl->pg_pipe_res_enable[PG_DPP][i] = block_enabled;
	}

	/* DSC count can be lower than pipe count (e.g. DCN42B has 4 pipes, 3 DSCs) */
	for (i = 0; i < (unsigned int)pg_cntl->ctx->dc->res_pool->res_cap->num_dsc; i++) {
		block_enabled = pg_cntl42_dsc_pg_status(pg_cntl, i);
		pg_cntl->pg_pipe_res_enable[PG_DSC][i] = block_enabled;
	}

	block_enabled = pg_cntl42_plane_otg_pwr_status(pg_cntl) == DCN42_PGFSM_PWR_STATUS_ON;
	for (i = 0; i < pg_cntl->ctx->dc->res_pool->pipe_count; i++) {
		pg_cntl->pg_pipe_res_enable[PG_MPCC][i] = block_enabled;
		pg_cntl->pg_pipe_res_enable[PG_OPP][i] = block_enabled;
		pg_cntl->pg_pipe_res_enable[PG_OPTC][i] = block_enabled;
	}
}

static const struct pg_cntl_funcs pg_cntl42_funcs = {
	.init_pg_status = pg_cntl42_init_pg_status,
	.dsc_pg_control = pg_cntl42_dsc_pg_control,
	.hubp_dpp_pg_control = pg_cntl42_hubp_dpp_pg_control,
	.hpo_pg_control = pg_cntl42_hpo_pg_control,
	.io_clk_pg_control = pg_cntl42_io_clk_pg_control,
	.plane_otg_pg_control = pg_cntl42_plane_otg_pg_control,
	.mpcc_pg_control = pg_cntl42_mpcc_pg_control,
	.opp_pg_control = pg_cntl42_opp_pg_control,
	.optc_pg_control = pg_cntl42_optc_pg_control,
	.mem_pg_control = pg_cntl42_mem_pg_control,
	.dio_pg_control = pg_cntl42_dio_pg_control
};

struct pg_cntl *pg_cntl42_create(
	struct dc_context *ctx,
	const struct pg_cntl_registers *regs,
	const struct pg_cntl_shift *pg_cntl_shift,
	const struct pg_cntl_mask *pg_cntl_mask)
{
	struct dcn_pg_cntl *pg_cntl_dcn = kzalloc_obj(*pg_cntl_dcn);
	struct pg_cntl *base;

	if (pg_cntl_dcn == NULL) {
		BREAK_TO_DEBUGGER();
		return NULL;
	}

	base = &pg_cntl_dcn->base;
	base->ctx = ctx;
	base->funcs = &pg_cntl42_funcs;
	base->inst = 0;

	pg_cntl_dcn->regs = regs;
	pg_cntl_dcn->pg_cntl_shift = pg_cntl_shift;
	pg_cntl_dcn->pg_cntl_mask = pg_cntl_mask;

	memset(base->pg_pipe_res_enable, 0, PG_HW_PIPE_RESOURCES_NUM_ELEMENT * MAX_PIPES * sizeof(bool));
	memset(base->pg_res_enable, 0, PG_HW_RESOURCES_NUM_ELEMENT * sizeof(bool));

	return &pg_cntl_dcn->base;
}

void dcn42_pg_cntl_destroy(struct pg_cntl **pg_cntl)
{
	struct dcn_pg_cntl *pg_cntl_dcn = TO_DCN_PG_CNTL(*pg_cntl);

	kfree(pg_cntl_dcn);
	*pg_cntl = NULL;
}
