/* SPDX-License-Identifier: GPL-2.0+ */
/* Realtek SMI interface driver defines
 *
 * Copyright (C) 2017 Linus Walleij <linus.walleij@linaro.org>
 * Copyright (C) 2009-2010 Gabor Juhos <juhosg@openwrt.org>
 */

#ifndef _REALTEK_H
#define _REALTEK_H

#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/gpio/consumer.h>
#include <net/dsa.h>
#include <linux/reset.h>

#define REALTEK_HW_STOP_DELAY		25	/* msecs */
#define REALTEK_HW_START_DELAY		100	/* msecs */

struct phylink_mac_ops;
struct realtek_ops;

struct rtl8366_mib_counter {
	unsigned int	base;
	unsigned int	offset;
	unsigned int	length;
	const char	*name;
};

struct realtek_fdb_entry {
	u8 mac_addr[ETH_ALEN];
	u16 vid;
	bool is_static;
};

struct realtek_priv {
	struct device		*dev;
	struct reset_control    *reset_ctl;
	struct gpio_desc	*reset;
	struct gpio_desc	*mdc;
	struct gpio_desc	*mdio;
	struct regmap		*map;
	struct regmap		*map_nolock;
	struct mutex		map_lock;
	/* vlan_lock protects against concurrent Read-Modify-Write operations
	 * on the global VLAN 4K and VLANMC tables, such as when adding or
	 * deleting port VLAN memberships and PVID configurations.
	 */
	struct mutex		vlan_lock;
	/* l2_lock is used to prevent concurrent modifications of L2 table
	 * entries while another function is reading it. l2_(add,del)_mc
	 * is an example that first read current table entry and then
	 * create/update it. l2_(add|del)_uc uses a single table op and,
	 * internally, it might not need this lock. However, altering FDB
	 * may still collide, as well as l2_flush, with fdb_dump iterating
	 * over FDB.
	 */
	struct mutex		l2_lock;
	struct mii_bus		*user_mii_bus;
	struct mii_bus		*bus;
	int			mdio_addr;

	const struct realtek_variant *variant;

	spinlock_t		lock; /* Locks around command writes */
	struct dsa_switch	ds;
	struct irq_domain	*irqdomain;
	bool			leds_disabled;

	unsigned int		cpu_port;
	unsigned int		num_ports;
	unsigned int		num_mib_counters;
	struct rtl8366_mib_counter *mib_counters;

	const struct realtek_ops *ops;
	int			(*write_reg_noack)(void *ctx, u32 addr, u32 data);

	void			*chip_data; /* Per-chip extra variant data */
};

/* apptrust selector slots: the index into the trust[] array of the
 * qos_get/set_apptrust callbacks, in precedence order (highest first)
 */
enum rtl83xx_apptrust_slot {
	RTL83XX_APPTRUST_DSCP,
	RTL83XX_APPTRUST_PCP,
	RTL83XX_APPTRUST_COUNT,
};

/*
 * struct realtek_ops - vtable for the per-SMI-chiptype operations
 * @detect: detects the chiptype
 */
struct realtek_ops {
	int	(*detect)(struct realtek_priv *priv);
	int	(*reset_chip)(struct realtek_priv *priv);
	int	(*setup)(struct realtek_priv *priv);
	int	(*get_mib_counter)(struct realtek_priv *priv,
				   int port,
				   struct rtl8366_mib_counter *mib,
				   u64 *mibvalue);
	int	(*enable_port)(struct realtek_priv *priv, int port, bool enable);
	int	(*port_add_isolation)(struct realtek_priv *priv, int port,
				      u32 mask);
	int	(*port_remove_isolation)(struct realtek_priv *priv, int port,
					 u32 mask);
	int	(*port_set_efid)(struct realtek_priv *priv, int port, u32 efid);
	int	(*port_set_learning)(struct realtek_priv *priv, int port,
				     bool enable);
	int	(*port_set_ucast_flood)(struct realtek_priv *priv, int port,
					bool enable);
	int	(*port_set_mcast_flood)(struct realtek_priv *priv, int port,
					bool enable);
	int	(*port_set_bcast_flood)(struct realtek_priv *priv, int port,
					bool enable);
	int	(*l2_add_uc)(struct realtek_priv *priv, int port,
			     const unsigned char addr[ETH_ALEN],
			     u16 efid, u16 vid);
	int	(*l2_del_uc)(struct realtek_priv *priv, int port,
			     const unsigned char addr[ETH_ALEN],
			     u16 efid, u16 vid);
	int	(*l2_get_next_uc)(struct realtek_priv *priv, u16 *addr,
				  int port, struct realtek_fdb_entry *entry);
	int	(*l2_add_mc)(struct realtek_priv *priv, int port,
			     const unsigned char addr[ETH_ALEN], u16 vid);
	int	(*l2_del_mc)(struct realtek_priv *priv, int port,
			     const unsigned char addr[ETH_ALEN], u16 vid);
	int	(*l2_flush)(struct realtek_priv *priv, int port, u16 vid);
	int	(*phy_read)(struct realtek_priv *priv, int phy, int regnum);
	int	(*phy_write)(struct realtek_priv *priv, int phy, int regnum,
			     u16 val);
	int	(*phy_read_c45)(struct realtek_priv *priv, int phy, int devad,
				int regnum);
	int	(*phy_write_c45)(struct realtek_priv *priv, int phy, int devad,
				 int regnum, u16 val);

	/* QoS/DCB backend callbacks for rtl83xx-qos.c. An iprio is an internal
	 * priority holding an enum ieee8021q_traffic_type value, not an 802.1p
	 * priority. A *_prio getter returns an iprio or a negative errno.
	 */
	int	(*qos_get_port_prio)(struct realtek_priv *priv, int port);
	/* Set the priority of @port to @iprio, and make @untag_pcp the PCP
	 * given to untagged frames on @port. @untag_pcp is an 802.1p
	 * priority, not an iprio.
	 */
	int	(*qos_set_port_prio)(struct realtek_priv *priv, int port,
				     u8 iprio, u8 untag_pcp);
	int	(*qos_set_pcp_prio)(struct realtek_priv *priv, u8 pcp,
				    u8 iprio);
	int	(*qos_get_dscp_prio)(struct realtek_priv *priv, u8 dscp);
	int	(*qos_set_dscp_prio)(struct realtek_priv *priv, u8 dscp,
				     u8 iprio);
	/* @trust is indexed by enum rtl83xx_apptrust_slot and has @n entries.
	 * The trust scope (per port or switch-wide) differs between chips.
	 */
	int	(*qos_set_apptrust)(struct realtek_priv *priv, int port,
				    const bool *trust, unsigned int n);
	int	(*qos_get_apptrust)(struct realtek_priv *priv, int port,
				    bool *trust, unsigned int n);
};

struct realtek_variant {
	const struct dsa_switch_ops *ds_ops;
	const struct realtek_ops *ops;
	const struct phylink_mac_ops *phylink_mac_ops;
	unsigned int clk_delay;
	u8 cmd_read;
	u8 cmd_write;
	size_t chip_data_sz;
	/* Regulator supplies to enable at probe, or NULL */
	const char *const *supplies;
	int num_supplies;
};

/* RTL8366 library helpers */
void rtl8366_get_strings(struct dsa_switch *ds, int port, u32 stringset,
			 uint8_t *data);
int rtl8366_get_sset_count(struct dsa_switch *ds, int port, int sset);
void rtl8366_get_ethtool_stats(struct dsa_switch *ds, int port, uint64_t *data);

extern const struct realtek_variant rtl8366rb_variant;
extern const struct realtek_variant rtl8365mb_variant;

#endif /*  _REALTEK_H */
