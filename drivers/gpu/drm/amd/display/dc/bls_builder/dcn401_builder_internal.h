/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026 Advanced Micro Devices, Inc.
 */

#pragma once

#include "bls_builder/bls_builder.h"
#include "bls_builder/bls_builder_private_types.h"

/*
 * Shared by the dcn401 non-seamless commit and seamless update builders:
 * the support checks both make, and the step walkers that turn a step
 * table into BLS entries.
 */

/*
 * The support check allows up to four ODM slices with one DPP pipe each, or
 * up to two ODM slices with one MPC bottom pipe each.
 */
#define DCN401_MAX_OPP_HEADS 4
#define DCN401_MAX_DPP_PIPES DCN401_MAX_OPP_HEADS

void dcn401_commit_check_failed(const struct dc *dc, const char *msg);

/*
 * Each check_<name> helper takes the same arguments. CHECK_CONDITION logs
 * the reason and returns. current_state or new_state is NULL when the
 * helper looks at only one of them.
 */
#define CHECK_CONDITION(name, msg) \
	do { \
		if (!check_##name(dc, current_state, new_state)) { \
			dcn401_commit_check_failed(dc, msg); \
			return BLS_BUILD_ERROR_UNSUPPORTED_STATE_UPDATE; \
		} \
	} while (0)

#define CHECK_RESOURCE(name, msg) \
	do { \
		if (!check_##name(dc, current_state, new_state)) { \
			dcn401_commit_check_failed(dc, msg); \
			return BLS_BUILD_ERROR_RESOURCE_MAPPING; \
		} \
	} while (0)

/* As CHECK_UPDATE, for a helper that reads the update flags. */
#define CHECK_UPDATE_FLAGS(name, msg) \
	do { \
		if (!check_##name(update_flags, current_state, new_state, i)) { \
			dcn401_commit_check_failed(dc, msg); \
			return BLS_BUILD_ERROR_UNSUPPORTED_STATE_UPDATE; \
		} \
	} while (0)

/* Each check_<name> stream helper takes the state and a stream index. */
#define CHECK_STREAM_CONDITION(name, msg) \
	do { \
		if (!check_##name(dc, state, i)) { \
			dcn401_commit_check_failed(dc, msg); \
			return BLS_BUILD_ERROR_UNSUPPORTED_STATE_UPDATE; \
		} \
	} while (0)

#define CHECK_STREAM_RESOURCE(name, msg) \
	do { \
		if (!check_##name(dc, state, i)) { \
			dcn401_commit_check_failed(dc, msg); \
			return BLS_BUILD_ERROR_RESOURCE_MAPPING; \
		} \
	} while (0)

static inline const struct dc_state *dcn401_checked_state(
		const struct dc_state *current_state,
		const struct dc_state *new_state)
{
	return current_state ? current_state : new_state;
}

/* The one OTG master of stream in state, or NULL when it has none or more. */
const struct pipe_ctx *dcn401_otg_master(const struct dc_state *state,
		const struct dc_stream_state *stream);
/* The index of stream in state, or -1. */
int dcn401_stream_index(const struct dc_state *state,
		const struct dc_stream_state *stream);
bool dcn401_pipe_on_stream(const struct pipe_ctx *pipe,
		const struct dc_stream_state *stream);
/* stream has the same OPP heads in both states. */
bool dcn401_same_opp_heads(const struct dc_state *current_state,
		const struct dc_state *new_state,
		const struct dc_stream_state *stream);


/*
 * stream is in both states on the same pipes, each with the same plane
 * and blocks.
 */
bool dcn401_stream_unchanged(const struct dc_state *current_state,
		const struct dc_state *new_state,
		const struct dc_stream_state *stream);
/*
 * The pipe shows a plane on the same HUBP, DPP and OPP. The plane may be a
 * new dc_plane_state; the update reprograms its contents.
 */
/*
 * What the seamless update needs of stream i of new_state, apart from the
 * other streams.
 */
enum bls_builder_result dcn401_check_stream_update(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state, unsigned int i);

/* What both builders need of the dc, before either state. */
enum bls_builder_result dcn401_check_dc_support(const struct dc *dc);
/* What both builders need of each stream of a state, apart from its planes. */
enum bls_builder_result dcn401_check_stream_support(const struct dc *dc,
		const struct dc_state *current_state,
		const struct dc_state *new_state);

/*
 * pipe is NULL only for the bandwidth and p-state steps. The walkers
 * expand only stream when it is set, else each stream that is not
 * unchanged.
 */
struct dcn401_commit_step_args {
	struct dc *dc;
	struct dc_state *current_state;
	struct dc_state *new_state;
	const struct dc_stream_state *stream;
	struct pipe_ctx *pipe;
	const struct dc_state_update_flags *update_flags;
	/* stream is in both states on the same pipes, planes and blocks. */
	bool stream_unchanged;
	/* update_flags: a pipe of stream changes its blocks, plane or DET. */
	bool hardware_remapped;
	/* update_flags: a stream change or a non-address plane change. */
	bool pipe_configs_changed;
	/* The new state OTG master that pipe resets its timing to, or NULL. */
	const struct pipe_ctx *timing_sync_source;
};

/*
 * A sub-sequence names the state its steps read and how they expand: once,
 * or once per OTG master, OPP head (ODM slice) or DPP pipe of each stream
 * of that state, the OTG master first. A builder lists its sub-sequences
 * in emission order. A sequence longer than DC2_BLS_MAX_STEPS keeps its
 * count and only the first entries; Core rejects it.
 *
 * A per-DPP-pipe sub-sequence can hold a group of named stages instead of
 * steps. Each pipe then emits every stage before the next pipe starts.
 */
#define DCN401_CURRENT_STATE			(1u << 0)
#define DCN401_NEW_STATE			(1u << 1)
#define DCN401_PER_STREAM_PER_OTG_MASTER	(1u << 2)
#define DCN401_PER_STREAM_PER_OPP_HEAD		(1u << 3)
#define DCN401_PER_STREAM_PER_DPP_PIPE		(1u << 4)

struct dcn401_stage {
	const struct dcn401_commit_step *steps;
	unsigned int count;
};

struct dcn401_sub_sequence {
	uint32_t flags;
	const struct dcn401_commit_step *steps;
	unsigned int count;
	const struct dcn401_stage *stages;
	unsigned int stage_count;
};

/* The support check found an OTG master for each stream it expands. */
void dcn401_add_sub_sequences(struct block_sequence_state *sequence,
		const struct dcn401_commit_step_args *state_args,
		const struct dcn401_sub_sequence *subs, unsigned int count);
#define DCN401_ADD_SUB_SEQUENCES(sequence, args, subs) \
	dcn401_add_sub_sequences(sequence, args, subs, ARRAY_SIZE(subs))

#define DCN401_DISCONNECT_STEPS 2
#define DCN401_POWER_DOWN_STEPS 12
/*
 * Per current DPP pipe that leaves the stream: the MPCC and DET disconnect
 * under the lock, and disable_plane after it.
 */
extern const struct dcn401_commit_step
		dcn401_disconnect[DCN401_DISCONNECT_STEPS];
extern const struct dcn401_commit_step
		dcn401_power_down[DCN401_POWER_DOWN_STEPS];

/* The seamless update's front end for args->stream, between the waits. */
void dcn401_add_stream_update(struct block_sequence_state *sequence,
		const struct dcn401_commit_step_args *args);

/*
 * Points the step arguments at the states and the sequence at
 * head_sequence, both empty. The entries point into the states; the build
 * writes neither.
 */
void dcn401_init_and_unpack_params(
		struct bls_builder_declarative_params *params,
		struct dcn401_commit_step_args *state_args,
		struct block_sequence_state *head);
