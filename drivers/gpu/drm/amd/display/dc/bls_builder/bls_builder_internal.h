/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026 Advanced Micro Devices, Inc.
 */

#pragma once

#include "bls_builder/bls_builder.h"

const struct bls_builder *dcn401_initialization_builder(void);
const struct bls_builder *dcn401_legacy_initialization_builder(void);
const struct bls_builder *dcn401_accelerated_mode_query_builder(void);
const struct bls_builder *dcn401_non_seamless_commit_builder(void);
const struct bls_builder *dcn401_seamless_update_builder(void);

