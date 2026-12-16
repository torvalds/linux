// SPDX-License-Identifier: GPL-2.0-only
/*
 * amd-acp70-acpi-match.c - tables and support for ACP 7.0 & ACP7.1
 * ACPI enumeration.
 *
 * Copyright 2025 Advanced Micro Devices, Inc.
 */

#include <sound/soc-acpi.h>
#include "soc-acpi-amd-sdca-quirks.h"
#include "../mach-config.h"

static const struct snd_soc_acpi_endpoint single_endpoint = {
	.num = 0,
	.aggregated = 0,
	.group_position = 0,
	.group_id = 0
};

static const struct snd_soc_acpi_endpoint spk_l_endpoint = {
	.num = 0,
	.aggregated = 1,
	.group_position = 0,
	.group_id = 1
};

static const struct snd_soc_acpi_endpoint spk_r_endpoint = {
	.num = 0,
	.aggregated = 1,
	.group_position = 1,
	.group_id = 1
};

static const struct snd_soc_acpi_endpoint spk_2_endpoint = {
	.num = 0,
	.aggregated = 1,
	.group_position = 2,
	.group_id = 1
};

static const struct snd_soc_acpi_endpoint spk_3_endpoint = {
	.num = 0,
	.aggregated = 1,
	.group_position = 3,
	.group_id = 1
};

static const struct snd_soc_acpi_endpoint jack_amp_g1_dmic_endpoints[] = {
	/* Jack Endpoint */
	{
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	/* Amp Endpoint, work as spk_l_endpoint */
	{
		.num = 1,
		.aggregated = 1,
		.group_position = 0,
		.group_id = 1,
	},
	/* DMIC Endpoint */
	{
		.num = 2,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

static const struct snd_soc_acpi_endpoint jack_dmic_endpoints[] = {
	/* Jack Endpoint */
	{
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	/* DMIC Endpoint */
	{
		/*
		 * rt721 endpoint #2 maps to AIF3 (internal DMIC capture).
		 * Endpoint #1 is AIF2 amp path and is handled by external amps
		 * on this platform.
		 */
		.num = 2,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

static const struct snd_soc_acpi_adr_device rt712_vb_1_group1_adr[] = {
	{
		.adr = 0x000130025D071201ull,
		.num_endpoints = ARRAY_SIZE(jack_amp_g1_dmic_endpoints),
		.endpoints = jack_amp_g1_dmic_endpoints,
		.name_prefix = "rt712"
	}
};

static const struct snd_soc_acpi_adr_device rt711_rt1316_group_adr[] = {
	{
		.adr = 0x000030025D071101ull,
		.num_endpoints = 1,
		.endpoints = &single_endpoint,
		.name_prefix = "rt711"
	},
	{
		.adr = 0x000030025D131601ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "rt1316-1"
	},
	{
		.adr = 0x000032025D131601ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "rt1316-2"
	},
};

static const struct snd_soc_acpi_adr_device rt714_adr[] = {
	{
		.adr = 0x130025d071401ull,
		.num_endpoints = 1,
		.endpoints = &single_endpoint,
		.name_prefix = "rt714"
	}
};

static const struct snd_soc_acpi_link_adr acp70_4_in_1_sdca[] = {
	{	.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt711_rt1316_group_adr),
		.adr_d = rt711_rt1316_group_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt714_adr),
		.adr_d = rt714_adr,
	},
	{}
};

static const struct snd_soc_acpi_endpoint rt722_endpoints[] = {
	{
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{
		.num = 1,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{
		.num = 2,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

static const struct snd_soc_acpi_adr_device rt722_0_single_adr[] = {
	{
		.adr = 0x000030025d072201ull,
		.num_endpoints = ARRAY_SIZE(rt722_endpoints),
		.endpoints = rt722_endpoints,
		.name_prefix = "rt722"
	}
};

static const struct snd_soc_acpi_adr_device rt1320_1_single_adr[] = {
	{
		.adr = 0x000130025D132001ull,
		.num_endpoints = 1,
		.endpoints = &single_endpoint,
		.name_prefix = "rt1320-1"
	}
};

static const struct snd_soc_acpi_endpoint cs42l43_endpoints[] = {
	{ /* Jack Playback Endpoint */
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{ /* DMIC Capture Endpoint */
		.num = 1,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{ /* Jack Capture Endpoint */
		.num = 2,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{ /* Speaker Playback Endpoint */
		.num = 3,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

static const struct snd_soc_acpi_adr_device cs35l56x4_l1u3210_adr[] = {
	{
		.adr = 0x00013301FA355601ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "AMP1"
	},
	{
		.adr = 0x00013201FA355601ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "AMP2"
	},
	{
		.adr = 0x00013101FA355601ull,
		.num_endpoints = 1,
		.endpoints = &spk_2_endpoint,
		.name_prefix = "AMP3"
	},
	{
		.adr = 0x00013001FA355601ull,
		.num_endpoints = 1,
		.endpoints = &spk_3_endpoint,
		.name_prefix = "AMP4"
	},
};

static const struct snd_soc_acpi_adr_device cs35l63x2_l0u01_adr[] = {
	{
		.adr = 0x00003001FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "AMP1"
	},
	{
		.adr = 0x00003101FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "AMP2"
	},
};

static const struct snd_soc_acpi_adr_device cs35l63x2_l1u01_adr[] = {
	{
		.adr = 0x00013001FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "AMP1"
	},
	{
		.adr = 0x00013101FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "AMP2"
	},
};

static const struct snd_soc_acpi_adr_device cs35l63x2_l1u13_adr[] = {
	{
		.adr = 0x00013101FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "AMP1"
	},
	{
		.adr = 0x00013301FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "AMP2"
	},
};

static const struct snd_soc_acpi_adr_device cs35l63x4_l0u0246_adr[] = {
	{
		.adr = 0x00003001FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "AMP1"
	},
	{
		.adr = 0x00003201FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "AMP2"
	},
	{
		.adr = 0x00003401FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_2_endpoint,
		.name_prefix = "AMP3"
	},
	{
		.adr = 0x00003601FA356301ull,
		.num_endpoints = 1,
		.endpoints = &spk_3_endpoint,
		.name_prefix = "AMP4"
	},
};

static const struct snd_soc_acpi_adr_device cs42l43_l0u0_adr[] = {
	{
		.adr = 0x00003001FA424301ull,
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints),
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l43"
	}
};

static const struct snd_soc_acpi_adr_device cs42l43_l0u1_adr[] = {
	{
		.adr = 0x00003101FA424301ull,
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints),
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l43"
	}
};

static const struct snd_soc_acpi_adr_device cs42l43b_l0u1_adr[] = {
	{
		.adr = 0x00003101FA2A3B01ull,
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints),
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l43"
	}
};

static const struct snd_soc_acpi_adr_device cs42l43b_l0u1_cs35l57x2_l0u01_adr[] = {
	{
		.adr = 0x00003101FA2A3B01ull,
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints),
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l43"
	},
	{
		.adr = 0x00003001FA355701ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "AMP1"
	},
	{
		.adr = 0x00003101FA355701ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "AMP2"
	},
};

static const struct snd_soc_acpi_adr_device cs42l43_l1u0_cs35l56x4_l1u0123_adr[] = {
	{
		.adr = 0x00013001FA424301ull,
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints),
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l43"
	},
	{
		.adr = 0x00013001FA355601ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "AMP1"
	},
	{
		.adr = 0x00013101FA355601ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "AMP2"
	},
	{
		.adr = 0x00013201FA355601ull,
		.num_endpoints = 1,
		.endpoints = &spk_2_endpoint,
		.name_prefix = "AMP3"
	},
	{
		.adr = 0x00013301FA355601ull,
		.num_endpoints = 1,
		.endpoints = &spk_3_endpoint,
		.name_prefix = "AMP4"
	},
};

static const struct snd_soc_acpi_adr_device cs42l45_l0u0_adr[] = {
	{
		.adr = 0x00003001FA424501ull,
		/* Re-use endpoints, but cs42l45 has no speaker */
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints) - 1,
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l45"
	}
};

static const struct snd_soc_acpi_adr_device cs42l45_l1u0_adr[] = {
	{
		.adr = 0x00013001FA424501ull,
		/* Re-use endpoints, but cs42l45 has no speaker */
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints) - 1,
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l45"
	}
};

static const struct snd_soc_acpi_link_adr acp70_cs35l56x4_l1u3210[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs35l56x4_l1u3210_adr),
		.adr_d = cs35l56x4_l1u3210_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs35l63x4_l0u0246[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs35l63x4_l0u0246_adr),
		.adr_d = cs35l63x4_l0u0246_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l43_l0u1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs42l43_l0u1_adr),
		.adr_d = cs42l43_l0u1_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l43b_l0u1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs42l43b_l0u1_adr),
		.adr_d = cs42l43b_l0u1_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l43_l0u0_cs35l56x4_l1u3210[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs42l43_l0u0_adr),
		.adr_d = cs42l43_l0u0_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs35l56x4_l1u3210_adr),
		.adr_d = cs35l56x4_l1u3210_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l43b_l0u1_cs35l57x2_l0u01[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs42l43b_l0u1_cs35l57x2_l0u01_adr),
		.adr_d = cs42l43b_l0u1_cs35l57x2_l0u01_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l43_l1u0_cs35l56x4_l1u0123[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs42l43_l1u0_cs35l56x4_l1u0123_adr),
		.adr_d = cs42l43_l1u0_cs35l56x4_l1u0123_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l45_l0u0[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs42l45_l0u0_adr),
		.adr_d = cs42l45_l0u0_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l45_l0u0_cs35l63x2_l1u01[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs42l45_l0u0_adr),
		.adr_d = cs42l45_l0u0_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs35l63x2_l1u01_adr),
		.adr_d = cs35l63x2_l1u01_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l45_l0u0_cs35l63x2_l1u13[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs42l45_l0u0_adr),
		.adr_d = cs42l45_l0u0_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs35l63x2_l1u13_adr),
		.adr_d = cs35l63x2_l1u13_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l45_l1u0[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs42l45_l1u0_adr),
		.adr_d = cs42l45_l1u0_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l45_l1u0_cs35l63x2_l0u01[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs42l45_l1u0_adr),
		.adr_d = cs42l45_l1u0_adr,
	},
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs35l63x2_l0u01_adr),
		.adr_d = cs35l63x2_l0u01_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_cs42l45_l1u0_cs35l63x4_l0u0246[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs42l45_l1u0_adr),
		.adr_d = cs42l45_l1u0_adr,
	},
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs35l63x4_l0u0246_adr),
		.adr_d = cs35l63x4_l0u0246_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_alc712_vb_l1[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt712_vb_1_group1_adr),
		.adr_d = rt712_vb_1_group1_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_rt722_only[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt722_0_single_adr),
		.adr_d = rt722_0_single_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_rt722_l0_rt1320_l1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt722_0_single_adr),
		.adr_d = rt722_0_single_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt1320_1_single_adr),
		.adr_d = rt1320_1_single_adr,
	},
	{}
};

static const struct snd_soc_acpi_endpoint rt713_jack_dmic_endpoints[] = {
	/* Jack Endpoint (AIF1) */
	{
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	/* DMIC Endpoint (AIF3, SmartMic function) */
	{
		.num = 1,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

static const struct snd_soc_acpi_adr_device rt713_vb_0_single_adr[] = {
	{
		.adr = 0x000030025D071301ull,
		.num_endpoints = ARRAY_SIZE(rt713_jack_dmic_endpoints),
		.endpoints = rt713_jack_dmic_endpoints,
		.name_prefix = "rt713"
	}
};

static const struct snd_soc_acpi_adr_device rt713_0_single_adr[] = {
	{
		.adr = 0x000030025D071301ull,
		.num_endpoints = 1,
		.endpoints = &single_endpoint,
		.name_prefix = "rt713"
	}
};

static const struct snd_soc_acpi_adr_device rt1320_1_u1_single_adr[] = {
	{
		.adr = 0x000131025D132001ull,
		.num_endpoints = 1,
		.endpoints = &single_endpoint,
		.name_prefix = "rt1320-1"
	}
};

static const struct snd_soc_acpi_link_adr acp70_rt713_vb_l0_rt1320_l1u1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt713_vb_0_single_adr),
		.adr_d = rt713_vb_0_single_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt1320_1_u1_single_adr),
		.adr_d = rt1320_1_u1_single_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_rt713_l0_rt1320_l1u1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt713_0_single_adr),
		.adr_d = rt713_0_single_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt1320_1_u1_single_adr),
		.adr_d = rt1320_1_u1_single_adr,
	},
	{}
};

static const struct snd_soc_acpi_adr_device tas2783_2_adr[] = {
	{
		/* left */
		.adr = 0x00003c0102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "tas2783-1",
	},
	{
		/* right */
		.adr = 0x00003d0102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "tas2783-2",
	},
	{
		/* left */
		.adr = 0x0000390102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "tas2783-3",
	},
	{
		/* right */
		.adr = 0x00003a0102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "tas2783-4",
	},
};

static const struct snd_soc_acpi_link_adr acp70_tas2783_2[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(tas2783_2_adr),
		.adr_d = tas2783_2_adr,
	},
	{}
};

static const struct snd_soc_acpi_adr_device rt1320_0_single_adr[] = {
	{
		.adr = 0x000030025D132001ull,
		.num_endpoints = 1,
		.endpoints = &single_endpoint,
		.name_prefix = "rt1320-1"
	}
};

static const struct snd_soc_acpi_adr_device rt722_1_single_adr[] = {
	{
		.adr = 0x000130025d072201ull,
		.num_endpoints = ARRAY_SIZE(rt722_endpoints),
		.endpoints = rt722_endpoints,
		.name_prefix = "rt722"
	}
};

static const struct snd_soc_acpi_link_adr acp70_rt1320_l0_rt722_l1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt1320_0_single_adr),
		.adr_d = rt1320_0_single_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt722_1_single_adr),
		.adr_d = rt722_1_single_adr,
	},
	{}
};

static const struct snd_soc_acpi_adr_device rt721_l1u0_tas2783x2_l1u8b_adr[] = {
	{
		.adr = 0x000130025D072101ull,
		/*
		 * On this platform speakers are provided by two TAS2783 amps.
		 * Keep rt721 as UAJ + DMIC only.
		 */
		.num_endpoints = ARRAY_SIZE(jack_dmic_endpoints),
		.endpoints = jack_dmic_endpoints,
		.name_prefix = "rt721",
	},
	{
		.adr = 0x0001380102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "tas2783-1",
	},
	{
		.adr = 0x00013B0102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "tas2783-2",
	},
};

static const struct snd_soc_acpi_link_adr acp70_rt721_l1u0_tas2783x2_l1u8b[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt721_l1u0_tas2783x2_l1u8b_adr),
		.adr_d = rt721_l1u0_tas2783x2_l1u8b_adr,
	},
	{}
};

static const struct snd_soc_acpi_adr_device rt712_vb_l1u0_adr[] = {
	{
		.adr = 0x000130025D071201ull,
		/*
		 * On this platform speakers are provided by two TAS2783 amps,
		 * so the AIF2 amp path is left unused: jack + DMIC only.
		 */
		.num_endpoints = ARRAY_SIZE(jack_dmic_endpoints),
		.endpoints = jack_dmic_endpoints,
		.name_prefix = "rt712"
	}
};

/*
 * Unique ID 0xC drives the left speaker and 0x9 the right one. The order of the
 * entries matters as much as the endpoints: asoc_sdw_parse_sdw_endpoints()
 * appends them to the dailink in array order and sdw_compute_slave_ports()
 * hands out payload block offsets in that same order, so the first entry is the
 * one that receives channel 0.
 */
static const struct snd_soc_acpi_adr_device tas2783x2_l0u9c_adr[] = {
	{
		.adr = 0x00003C0102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "tas2783-1",
	},
	{
		.adr = 0x0000390102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "tas2783-2",
	},
};

/* HP OmniBook X Flip 14-kc0xxx (board 8EA1) */
static const struct snd_soc_acpi_link_adr acp70_tas2783x2_l0u9c_rt712_vb_l1u0[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(tas2783x2_l0u9c_adr),
		.adr_d = tas2783x2_l0u9c_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt712_vb_l1u0_adr),
		.adr_d = rt712_vb_l1u0_adr,
	},
	{}
};

static const struct snd_soc_acpi_adr_device tas2783x2_l0u8b_adr[] = {
	{
		.adr = 0x0000380102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_l_endpoint,
		.name_prefix = "tas2783-1",
	},
	{
		.adr = 0x00003B0102000001ull,
		.num_endpoints = 1,
		.endpoints = &spk_r_endpoint,
		.name_prefix = "tas2783-2",
	},
};

static const struct snd_soc_acpi_adr_device rt721_l1u0_jack_dmic_adr[] = {
	{
		.adr = 0x000130025D072101ull,
		.num_endpoints = ARRAY_SIZE(jack_dmic_endpoints),
		.endpoints = jack_dmic_endpoints,
		.name_prefix = "rt721",
	}
};

/* ASUS ROG Xbox Ally X20 (RC74XA) */
static const struct snd_soc_acpi_link_adr acp70_tas2783x2_l0u8b_rt721_l1u0[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(tas2783x2_l0u8b_adr),
		.adr_d = tas2783x2_l0u8b_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt721_l1u0_jack_dmic_adr),
		.adr_d = rt721_l1u0_jack_dmic_adr,
	},
	{}
};

static const struct snd_soc_acpi_endpoint rt721_endpoints[] = {
	{ /* Jack Playback/Capture Endpoint (AIF1) */
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{ /* Speaker Amplifier Endpoint (AIF2, internal amp) */
		.num = 1,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{ /* DMIC Capture Endpoint (AIF3) */
		.num = 2,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

static const struct snd_soc_acpi_adr_device rt721_1_single_adr[] = {
	{
		.adr = 0x000130025D072101ull,
		.num_endpoints = ARRAY_SIZE(rt721_endpoints),
		.endpoints = rt721_endpoints,
		.name_prefix = "rt721"
	}
};

static const struct snd_soc_acpi_link_adr acp70_rt721_only[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt721_1_single_adr),
		.adr_d = rt721_1_single_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr acp70_tas2783a_l0_rt712_vb_l1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(tas2783_2_adr),
		.adr_d = tas2783_2_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt712_vb_1_group1_adr),
		.adr_d = rt712_vb_1_group1_adr,
	},
	{}
};

static const struct snd_soc_acpi_endpoint es9356_endpoints[] = {
	{ .num = 0 }, /* Jack playback */
	{ .num = 1 }, /* DMIC capture */
	{ .num = 2 }, /* Jack capture */
	{ .num = 3 }, /* Speaker playback */
};

static const struct snd_soc_acpi_adr_device es9356_0_adr[] = {
	{
		.adr = 0x00003004b3935601ull,
		.num_endpoints = ARRAY_SIZE(es9356_endpoints),
		.endpoints = es9356_endpoints,
		.name_prefix = "es9356",
	},
};

static const struct snd_soc_acpi_link_adr acp70_es9356_only[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(es9356_0_adr),
		.adr_d = es9356_0_adr,
	},
	{}
};

struct snd_soc_acpi_mach snd_soc_acpi_amd_acp70_sdw_machines[] = {
	{
		.link_mask = BIT(0),
		.links = acp70_es9356_only,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_tas2783a_l0_rt712_vb_l1,
		.machine_check = snd_soc_acpi_amd_sdca_is_device_rt712_vb,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0),
		.links = acp70_tas2783_2,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_tas2783x2_l0u9c_rt712_vb_l1u0,
		.machine_check = snd_soc_acpi_amd_sdca_is_device_rt712_vb,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_rt1320_l0_rt722_l1,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_rt722_l0_rt1320_l1,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_rt713_vb_l0_rt1320_l1u1,
		.machine_check = snd_soc_acpi_amd_sdca_is_device_rt712_vb,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_rt713_l0_rt1320_l1u1,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_4_in_1_sdca,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_cs42l43_l0u0_cs35l56x4_l1u3210,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_cs42l45_l1u0_cs35l63x4_l0u0246,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_cs42l45_l0u0_cs35l63x2_l1u01,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_cs42l45_l0u0_cs35l63x2_l1u13,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_cs42l45_l1u0_cs35l63x2_l0u01,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0),
		.links = acp70_cs42l43b_l0u1_cs35l57x2_l0u01,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(1),
		.links = acp70_cs42l43_l1u0_cs35l56x4_l1u0123,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(1),
		.links = acp70_cs35l56x4_l1u3210,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0),
		.links = acp70_cs35l63x4_l0u0246,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0),
		.links = acp70_rt722_only,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0),
		.links = acp70_cs42l43_l0u1,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0),
		.links = acp70_cs42l43b_l0u1,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0),
		.links = acp70_cs42l45_l0u0,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(1),
		.links = acp70_cs42l45_l1u0,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(1),
		.links = acp70_alc712_vb_l1,
		.machine_check = snd_soc_acpi_amd_sdca_is_device_rt712_vb,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(1),
		.links = acp70_rt721_l1u0_tas2783x2_l1u8b,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links = acp70_tas2783x2_l0u8b_rt721_l1u0,
		.drv_name = "amd_sdw",
	},
	{
		.link_mask = BIT(1),
		.links = acp70_rt721_only,
		.drv_name = "amd_sdw",
	},
	{},
};
EXPORT_SYMBOL(snd_soc_acpi_amd_acp70_sdw_machines);

struct snd_soc_acpi_mach snd_soc_acpi_amd_acp70_sof_sdw_machines[] = {
	{
		.link_mask = BIT(0),
		.links = acp70_rt722_only,
		.drv_name = "amd_sof_sdw",
		.sof_tplg_filename = "sof-acp_7_0-rt722-l0.tplg",
		.fw_filename = "sof-acp_7_0.ri",
	},
	{},
};
EXPORT_SYMBOL(snd_soc_acpi_amd_acp70_sof_sdw_machines);

MODULE_DESCRIPTION("AMD ACP7.0 & ACP7.1 tables and support for ACPI enumeration");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Vijendar.Mukunda@amd.com");
#if IS_ENABLED(CONFIG_SND_SOC_ACPI_AMD_SDCA_QUIRKS)
MODULE_IMPORT_NS("SND_SOC_SDCA");
#endif
