// SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause)
// Copyright(c) 2021 Intel Corporation.

/*
 * Soundwire DMI quirks
 */

#include <linux/device.h>
#include <linux/dmi.h>
#include <linux/soundwire/sdw.h>
#include "bus.h"

struct adr_remap {
	u64 adr;
	u64 remapped_adr;
};

static const struct adr_remap global_ghost_adr[] = {
	{
		0x000000D010010500ull,
		0x0000000000000000ull
	},
	{}
};

/*
 * Some TigerLake devices based on an initial Intel BIOS do not expose
 * the correct _ADR in the DSDT.
 * Remap the bad _ADR values to the ones reported by hardware
 */
static const struct adr_remap intel_tgl_bios[] = {
	{
		0x000010025D070100ull,
		0x000020025D071100ull
	},
	{
		0x000110025d070100ull,
		0x000120025D130800ull
	},
	{}
};

/*
 * The initial version of the Dell SKU 0A3E did not expose the devices
 * on the correct links.
 */
static const struct adr_remap dell_sku_0A3E[] = {
	/* rt715 on link0 */
	{
		0x00020025d071100ull,
		0x00021025d071500ull
	},
	/* rt711 on link1 */
	{
		0x000120025d130800ull,
		0x000120025d071100ull,
	},
	/* rt1308 on link2 */
	{
		0x000220025d071500ull,
		0x000220025d130800ull
	},
	{}
};

/*
 * The HP Omen 16-k0005TX does not expose the correct version of RT711 on link0
 * and does not expose a RT1316 on link3
 */
static const struct adr_remap hp_omen_16[] = {
	/* rt711-sdca on link0 */
	{
		0x000020025d071100ull,
		0x000030025d071101ull
	},
	/* rt1316-sdca on link3 */
	{
		0x000120025d071100ull,
		0x000330025d131601ull
	},
	{}
};

/*
 * Intel NUC M15 LAPRC510 and LAPRC710
 */
static const struct adr_remap intel_rooks_county[] = {
	/* rt711-sdca on link0 */
	{
		0x000020025d071100ull,
		0x000030025d071101ull
	},
	/* rt1316-sdca on link2 */
	{
		0x000120025d071100ull,
		0x000230025d131601ull
	},
	{}
};

/*
 * Many platforms have ghost realtek devices in the ACPI that don't physically
 * exist, remove those devices.
 */
static const struct adr_remap ghost_realtek[] = {
	/* rt722 on link3 */
	{
		0x000330025d072201ull,
		0x0000000000000000ull
	},
	{}
};

/*
 * The Microsoft Surface Pro 11 (Intel) describes its single physical RT1320
 * amplifier twice on link 0, as two _ADR entries differing only in SDCA class
 * id and sharing the same unique id. Only the class 1 entry enumerates; the
 * class 0 entry is a ghost.
 *
 * Matched on the product SKU rather than the product name: a later batch of the
 * same model could carry a different RT1320 version, which would change the
 * _ADR. Keying on the SKU keeps this remap to the hardware it was verified on.
 */
static const struct adr_remap microsoft_sp11_intel[] = {
	/* ghost rt1320 on link0 */
	{
		0x000030025d132000ull,
		0x0000000000000000ull
	},
	{}
};

static const struct adr_remap ghost_rt711[] = {
	/* rt711 on link0 */
	{
		0x000030025d071101ull,
		0x0000000000000000ull
	},
	{}
};

/*
 * The Microsoft Surface Laptop 7th Edition with Intel describes its single
 * physical RT1320 amplifier twice on link 0, as two _ADR entries differing
 * only in SDCA class id and sharing the same unique id. Only the class 1
 * entry enumerates; the class 0 entry is a ghost. Mirrors the upstream
 * Surface Pro 11 (Intel) entry (commit d32e04c05234), keyed on this model's
 * product SKU.
 */
static const struct adr_remap microsoft_sl7_intel[] = {
	/* ghost rt1320 on link0 */
	{
		0x000030025d132000ull,
		0x0000000000000000ull
	},
	{}
};

static const struct dmi_system_id adr_remap_quirk_table[] = {
	/* TGL devices */
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HP"),
			DMI_MATCH(DMI_PRODUCT_NAME, "HP Spectre x360 Conv"),
		},
		.driver_data = (void *)intel_tgl_bios,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HP"),
			DMI_MATCH(DMI_BOARD_NAME, "8709"),
		},
		.driver_data = (void *)intel_tgl_bios,
	},
	{
		/* quirk used for NUC15 'Bishop County' LAPBC510 and LAPBC710 skews */
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Intel(R) Client Systems"),
			DMI_MATCH(DMI_PRODUCT_NAME, "LAPBC"),
		},
		.driver_data = (void *)intel_tgl_bios,
	},
	{
		/* quirk used for NUC15 LAPBC710 skew */
		.matches = {
			DMI_MATCH(DMI_BOARD_VENDOR, "Intel Corporation"),
			DMI_MATCH(DMI_BOARD_NAME, "LAPBC710"),
		},
		.driver_data = (void *)intel_tgl_bios,
	},
	{
		/*
		 * quirk used for Avell B.ON (OEM rebrand of NUC15 'Bishop County'
		 * LAPBC510 and LAPBC710)
		 */
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Avell High Performance"),
			DMI_MATCH(DMI_PRODUCT_NAME, "B.ON"),
		},
		.driver_data = (void *)intel_tgl_bios,
	},
	{
		/* quirk used for NUC15 'Rooks County' LAPRC510 and LAPRC710 skews */
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Intel(R) Client Systems"),
			DMI_MATCH(DMI_PRODUCT_NAME, "LAPRC"),
		},
		.driver_data = (void *)intel_rooks_county,
	},
	{
		/* quirk used for NUC15 LAPRC710 skew */
		.matches = {
			DMI_MATCH(DMI_BOARD_VENDOR, "Intel Corporation"),
			DMI_MATCH(DMI_BOARD_NAME, "LAPRC710"),
		},
		.driver_data = (void *)intel_rooks_county,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Dell Inc"),
			DMI_EXACT_MATCH(DMI_PRODUCT_SKU, "0A3E")
		},
		.driver_data = (void *)dell_sku_0A3E,
	},
	/* ADL devices */
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HP"),
			DMI_MATCH(DMI_PRODUCT_NAME, "OMEN by HP Gaming Laptop 16"),
		},
		.driver_data = (void *)hp_omen_16,
	},
	{
		/* HP OMEN Gaming Laptop 16-k0001sa */
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HP"),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "8A4D"),
		},
		.driver_data = (void *)hp_omen_16,
	},
	/* PTL devices */
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "ASUS"),
			DMI_MATCH(DMI_BOARD_NAME, "B9406CAA"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "ASUS"),
			DMI_MATCH(DMI_BOARD_NAME, "GX651AR"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "ASUS"),
			DMI_MATCH(DMI_BOARD_NAME, "GX651AX"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "ASUS"),
			DMI_MATCH(DMI_BOARD_NAME, "UX5406AA"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "ASUS"),
			DMI_MATCH(DMI_BOARD_NAME, "UX8407AA"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Micro-Star International Co., Ltd."),
			DMI_MATCH(DMI_PRODUCT_NAME, "Modern 16S AI+ G3MG"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_MATCH(DMI_PRODUCT_NAME, "83SN"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_MATCH(DMI_PRODUCT_NAME, "83QM"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_MATCH(DMI_PRODUCT_NAME, "83QK"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_MATCH(DMI_PRODUCT_NAME, "83SF"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_MATCH(DMI_PRODUCT_NAME, "83U9"),
		},
		.driver_data = (void *)ghost_realtek,
	},
	/* LNL devices */
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Microsoft Corporation"),
			DMI_EXACT_MATCH(DMI_PRODUCT_SKU,
					"Surface_Pro_11th_Edition_With_Intel_For_Business_2103")
		},
		.driver_data = (void *)microsoft_sp11_intel,
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_MATCH(DMI_PRODUCT_NAME, "83R0"),
		},
		.driver_data = (void *)ghost_rt711,
	},
	/* LNL devices */
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Microsoft Corporation"),
			DMI_EXACT_MATCH(DMI_PRODUCT_SKU,
					"Surface_Laptop_7th_Edition_With_Intel_For_Business_2108")
		},
		.driver_data = (void *)microsoft_sl7_intel,
	},
	{}
};

u64 sdw_dmi_override_adr(struct sdw_bus *bus, u64 addr)
{
	const struct dmi_system_id *dmi_id;
	int i;

	/* check if any address remap quirk applies */
	dmi_id = dmi_first_match(adr_remap_quirk_table);
	if (dmi_id) {
		struct adr_remap *map;

		for (map = dmi_id->driver_data; map->adr; map++) {
			if (map->adr == addr) {
				dev_dbg(bus->dev, "remapped _ADR 0x%llx as 0x%llx\n",
					addr, map->remapped_adr);
				addr = map->remapped_adr;
				goto out;
			}
		}
	}

	/* remap the ghost ADRs */
	for (i = 0; i < ARRAY_SIZE(global_ghost_adr); i++) {
		if (global_ghost_adr[i].adr == addr) {
			dev_dbg(bus->dev, "remapped _ADR 0x%llx as 0x%llx\n",
				addr, global_ghost_adr[i].remapped_adr);
			addr = global_ghost_adr[i].remapped_adr;
			break;
		}
	}
out:
	return addr;
}
