// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * nct6683 - Driver for the hardware monitoring functionality of
 *	     Nuvoton NCT6683D/NCT6686D/NCT6687D eSIO
 *
 * Copyright (C) 2013  Guenter Roeck <linux@roeck-us.net>
 *
 * Derived from nct6775 driver
 * Copyright (C) 2012, 2013  Guenter Roeck <linux@roeck-us.net>
 *
 * Supports the following chips:
 *
 * Chip        #vin    #fan    #pwm    #temp  chip ID
 * nct6683d     21(1)   16      8       32(1) 0xc730
 * nct6686d     21(1)   16      8       32(1) 0xd440
 * nct6687d     21(1)   16      8       32(1) 0xd590
 *
 * Notes:
 *	(1) Total number of vin and temp inputs is 32.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

enum kinds { nct6683, nct6686, nct6687 };

static bool force;
module_param(force, bool, 0);
MODULE_PARM_DESC(force, "Set to one to enable support for unknown vendors");

static const char * const nct6683_device_names[] = {
	"nct6683",
	"nct6686",
	"nct6687",
};

static const char * const nct6683_chip_names[] = {
	"NCT6683D",
	"NCT6686D",
	"NCT6687D",
};

#define DRVNAME "nct6683"

/*
 * Super-I/O constants and functions
 */

#define NCT6683_LD_ACPI		0x0a
#define NCT6683_LD_HWM		0x0b
#define NCT6683_LD_VID		0x0d

#define SIO_REG_LDSEL		0x07	/* Logical device select */
#define SIO_REG_DEVID		0x20	/* Device ID (2 bytes) */
#define SIO_REG_ENABLE		0x30	/* Logical device enable */
#define SIO_REG_ADDR		0x60	/* Logical device address (2 bytes) */

#define SIO_NCT6681_ID		0xb270	/* for later */
#define SIO_NCT6683_ID		0xc730
#define SIO_NCT6686_ID		0xd440
#define SIO_NCT6687_ID		0xd590
#define SIO_ID_MASK		0xFFF0

static inline void
superio_outb(int ioreg, int reg, int val)
{
	outb(reg, ioreg);
	outb(val, ioreg + 1);
}

static inline int
superio_inb(int ioreg, int reg)
{
	outb(reg, ioreg);
	return inb(ioreg + 1);
}

static inline void
superio_select(int ioreg, int ld)
{
	outb(SIO_REG_LDSEL, ioreg);
	outb(ld, ioreg + 1);
}

static inline int
superio_enter(int ioreg)
{
	/*
	 * Try to reserve <ioreg> and <ioreg + 1> for exclusive access.
	 */
	if (!request_muxed_region(ioreg, 2, DRVNAME))
		return -EBUSY;

	outb(0x87, ioreg);
	outb(0x87, ioreg);

	return 0;
}

static inline void
superio_exit(int ioreg)
{
	outb(0xaa, ioreg);
	outb(0x02, ioreg);
	outb(0x02, ioreg + 1);
	release_region(ioreg, 2);
}

/*
 * ISA constants
 */

#define IOREGION_ALIGNMENT	(~7)
#define IOREGION_OFFSET		4	/* Use EC port 1 */
#define IOREGION_LENGTH		4

#define EC_PAGE_REG		0
#define EC_INDEX_REG		1
#define EC_DATA_REG		2
#define EC_EVENT_REG		3

/* Common and NCT6683 specific data */

#define NCT6683_NUM_REG_MON		32
#define NCT6683_NUM_REG_FAN		16
#define NCT6683_NUM_REG_PWM		8

#define NCT6683_REG_MON(x)		(0x100 + (x) * 2)
#define NCT6683_REG_FAN_RPM(x)		(0x140 + (x) * 2)
#define NCT6683_REG_PWM(x)		(0x160 + (x))
#define NCT6683_REG_PWM_WRITE(x)	(0xa28 + (x))

#define NCT6683_REG_MON_STS(x)		(0x174 + (x))
#define NCT6683_REG_IDLE(x)		(0x178 + (x))

#define NCT6683_REG_FAN_STS(x)		(0x17c + (x))
#define NCT6683_REG_FAN_ERRSTS		0x17e
#define NCT6683_REG_FAN_INITSTS		0x17f

#define NCT6683_HWM_CFG			0x180

#define NCT6683_REG_MON_CFG(x)		(0x1a0 + (x))
#define NCT6683_REG_FANIN_CFG(x)	(0x1c0 + (x))
#define NCT6683_REG_FANOUT_CFG(x)	(0x1d0 + (x))

#define NCT6683_REG_INTEL_TEMP_MAX(x)	(0x901 + (x) * 16)
#define NCT6683_REG_INTEL_TEMP_CRIT(x)	(0x90d + (x) * 16)

#define NCT6683_REG_TEMP_HYST(x)	(0x330 + (x))		/* 8 bit */
#define NCT6683_REG_TEMP_MAX(x)		(0x350 + (x))		/* 8 bit */
#define NCT6683_REG_MON_HIGH(x)		(0x370 + (x) * 2)	/* 8 bit */
#define NCT6683_REG_MON_LOW(x)		(0x371 + (x) * 2)	/* 8 bit */

#define NCT6683_REG_FAN_MIN(x)		(0x3b8 + (x) * 2)	/* 16 bit */

#define NCT6683_REG_FAN_MODE		0xa00	/* channels 0-7 */
#define NCT6683_REG_FAN_CFG_CTRL	0xa01
#define NCT6683_FAN_CFG_REQ		0x80
#define NCT6683_FAN_CFG_DONE		0x40

#define NCT6687DR_REG_FAN_MODE_SYS	0x80f	/* channels 8-15 */
#define NCT6687DR_REG_PWM_SYS(x)	(0xe00 + (x) - 10)	/* channels 10-15 */
#define NCT6687DR_REG_PWM_CMD_SYS(x)	(0x260 + (x) - 10)	/* channels 10-15 */

#define NCT6687DR_FAN_CTRL_MASK		(BIT(0) | BIT(1) | GENMASK(15, 10))

/* Fan curves of NCT6687D-R, with a temperature and an output per point */
#define NCT6687DR_CURVE_POINTS		7
#define NCT6687DR_REG_CURVE_TEMP(x, p)	(0xb00 + (x) * 0x18 + (p))
#define NCT6687DR_REG_CURVE_OUT_HI(x, p) (0xb07 + (x) * 0x18 + (p) * 2)
#define NCT6687DR_REG_CURVE_OUT_LO(x, p) (0xb08 + (x) * 0x18 + (p) * 2)
#define NCT6687DR_REG_CURVE_SRC(x)	(0x910 + (x) * 4)	/* 32 bit */
/* Monitoring channels which can be selected as the source of a fan curve */
#define NCT6687DR_CURVE_SRC_CHANNELS	8
#define NCT6687DR_REG_CURVE_MODE(x)	(0xa08 + (x))		/* channels 0-7 */
#define NCT6687DR_REG_CURVE_MODE_SYS(x)	(0x240 + (x) - 10)	/* channels 10-15 */
#define NCT6687DR_CURVE_MODE_PWM	0x40
#define NCT6687DR_CURVE_TEMP_MAX	127	/* degrees Celsius */

/* Step up and step down times of the fan curves, in tenths of a second */
#define NCT6687DR_REG_STEP_UP(x)	(0x81a + (x))		/* channels 0-9 */
#define NCT6687DR_REG_STEP_DOWN(x)	(0x824 + (x))		/* channels 0-9 */
#define NCT6687DR_REG_STEP_UP_SYS(x)	(0xe7e + (x) - 10)	/* channels 10-15 */
#define NCT6687DR_REG_STEP_DOWN_SYS(x)	(0xe84 + (x) - 10)	/* channels 10-15 */

#define NCT6687DR_REG_FAN_ENGINE_STS	0xcf8
#define NCT6687DR_FAN_ENGINE_PHASE	BIT(3)
#define NCT6687DR_FAN_ENGINE_INVALID	BIT(4)
#define NCT6687DR_FAN_ENGINE_CHECK_DONE	BIT(5)
#define NCT6687DR_FAN_ENGINE_LOCK	BIT(6)

#define NCT6683_REG_CUSTOMER_ID		0x602
#define NCT6683_CUSTOMER_ID_INTEL	0x805
#define NCT6683_CUSTOMER_ID_MITAC	0xa0e
#define NCT6683_CUSTOMER_ID_MSI		0x201
#define NCT6683_CUSTOMER_ID_MSI2	0x200
#define NCT6683_CUSTOMER_ID_MSI3	0x207
#define NCT6683_CUSTOMER_ID_MSI4	0x20d
#define NCT6683_CUSTOMER_ID_AMD		0x162b
#define NCT6683_CUSTOMER_ID_ASROCK	0xe2c
#define NCT6683_CUSTOMER_ID_ASROCK2	0xe1b
#define NCT6683_CUSTOMER_ID_ASROCK3	0x1631
#define NCT6683_CUSTOMER_ID_ASROCK4	0x163e
#define NCT6683_CUSTOMER_ID_ASROCK5	0x1621
#define NCT6683_CUSTOMER_ID_ASROCK6	0x1633
#define NCT6683_CUSTOMER_ID_ASROCK7	0x163d
#define NCT6683_CUSTOMER_ID_ASROCK8	0x164a
#define NCT6683_CUSTOMER_ID_ASROCK9	0x165f
#define NCT6683_CUSTOMER_ID_ASROCK10	0x161f

#define NCT6683_REG_BUILD_YEAR		0x604
#define NCT6683_REG_BUILD_MONTH		0x605
#define NCT6683_REG_BUILD_DAY		0x606
#define NCT6683_REG_SERIAL		0x607
#define NCT6683_REG_VERSION_HI		0x608
#define NCT6683_REG_VERSION_LO		0x609

#define NCT6683_REG_CR_CASEOPEN		0xe8
#define NCT6683_CR_CASEOPEN_MASK	(1 << 7)

#define NCT6683_REG_CR_BEEP		0xe0
#define NCT6683_CR_BEEP_MASK		(1 << 6)

static const char *const nct6683_mon_label[] = {
	NULL,	/* disabled */
	"Local",
	"Diode 0 (curr)",
	"Diode 1 (curr)",
	"Diode 2 (curr)",
	"Diode 0 (volt)",
	"Diode 1 (volt)",
	"Diode 2 (volt)",
	"Thermistor 14",
	"Thermistor 15",
	"Thermistor 16",
	"Thermistor 0",
	"Thermistor 1",
	"Thermistor 2",
	"Thermistor 3",
	"Thermistor 4",
	"Thermistor 5",		/* 0x10 */
	"Thermistor 6",
	"Thermistor 7",
	"Thermistor 8",
	"Thermistor 9",
	"Thermistor 10",
	"Thermistor 11",
	"Thermistor 12",
	"Thermistor 13",
	NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	"PECI 0.0",		/* 0x20 */
	"PECI 1.0",
	"PECI 2.0",
	"PECI 3.0",
	"PECI 0.1",
	"PECI 1.1",
	"PECI 2.1",
	"PECI 3.1",
	"PECI DIMM 0",
	"PECI DIMM 1",
	"PECI DIMM 2",
	"PECI DIMM 3",
	NULL, NULL, NULL, NULL,
	"PCH CPU",		/* 0x30 */
	"PCH CHIP",
	"PCH CHIP CPU MAX",
	"PCH MCH",
	"PCH DIMM 0",
	"PCH DIMM 1",
	"PCH DIMM 2",
	"PCH DIMM 3",
	"SMBus 0",
	"SMBus 1",
	"SMBus 2",
	"SMBus 3",
	"SMBus 4",
	"SMBus 5",
	"DIMM 0",
	"DIMM 1",
	"DIMM 2",		/* 0x40 */
	"DIMM 3",
	"AMD TSI Addr 90h",
	"AMD TSI Addr 92h",
	"AMD TSI Addr 94h",
	"AMD TSI Addr 96h",
	"AMD TSI Addr 98h",
	"AMD TSI Addr 9ah",
	"AMD TSI Addr 9ch",
	"AMD TSI Addr 9dh",
	NULL, NULL, NULL, NULL, NULL, NULL,
	"Virtual 0",		/* 0x50 */
	"Virtual 1",
	"Virtual 2",
	"Virtual 3",
	"Virtual 4",
	"Virtual 5",
	"Virtual 6",
	"Virtual 7",
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	"VCC",			/* 0x60 voltage sensors */
	"VSB",
	"AVSB",
	"VTT",
	"VBAT",
	"VREF",
	"VIN0",
	"VIN1",
	"VIN2",
	"VIN3",
	"VIN4",
	"VIN5",
	"VIN6",
	"VIN7",
	"VIN8",
	"VIN9",
	"VIN10",
	"VIN11",
	"VIN12",
	"VIN13",
	"VIN14",
	"VIN15",
	"VIN16",
};

#define NUM_MON_LABELS		ARRAY_SIZE(nct6683_mon_label)
#define MON_VOLTAGE_START	0x60

/* ------------------------------------------------------- */

/* Fan curve of NCT6687D-R: temperatures in degrees Celsius, duty cycles */
struct nct6687dr_curve {
	u8 temp[NCT6687DR_CURVE_POINTS];
	u8 pwm[NCT6687DR_CURVE_POINTS];
};

struct nct6683_data {
	int addr;		/* IO base of EC space */
	int sioreg;		/* SIO register */
	enum kinds kind;
	u16 customer_id;

	struct device *hwmon_dev;
	const struct attribute_group *groups[6];

	int temp_num;			/* number of temperature attributes */
	u8 temp_index[NCT6683_NUM_REG_MON];
	u8 temp_src[NCT6683_NUM_REG_MON];

	u8 in_num;			/* number of voltage attributes */
	u8 in_index[NCT6683_NUM_REG_MON];
	u8 in_src[NCT6683_NUM_REG_MON];

	struct mutex update_lock;	/* used to protect sensor updates */
	bool valid;			/* true if following fields are valid */
	u64 last_updated;		/* In jiffies */

	/* Voltage attribute values */
	u8 in[3][NCT6683_NUM_REG_MON];	/* [0]=in, [1]=in_max, [2]=in_min */

	/* Temperature attribute values */
	s16 temp_in[NCT6683_NUM_REG_MON];
	s8 temp[4][NCT6683_NUM_REG_MON];/* [0]=min, [1]=max, [2]=hyst,
					 * [3]=crit
					 */

	/* Fan attribute values */
	unsigned int rpm[NCT6683_NUM_REG_FAN];
	u16 fan_min[NCT6683_NUM_REG_FAN];
	u8 fanin_cfg[NCT6683_NUM_REG_FAN];
	u8 fanout_cfg[NCT6683_NUM_REG_FAN];
	u16 have_fan;			/* some fan inputs can be disabled */

	u16 have_pwm;
	u8 pwm[NCT6683_NUM_REG_FAN];	/* indexed by fan channel */

	u16 have_fan_ctrl;		/* channels supporting fan control */
	u16 have_curve;			/* channels with a duty cycle curve */
	u16 curve_writable;		/* channels with a writable curve */
	u16 src_writable;		/* channels with a writable curve source */

	/* Remember extra register values over suspend/resume */
	u8 hwm_cfg;

	/* Manual fan control set through sysfs, restored on resume */
	u16 pwm_manual;			/* channels set to manual mode */
	u8 pwm_cmd[NCT6683_NUM_REG_FAN];	/* their duty cycle */

	/* Fan curves set through sysfs, restored on resume */
	u16 curve_set;
	struct nct6687dr_curve curve[NCT6683_NUM_REG_FAN];

	/* Temperature sources of fan curves set through sysfs, as above */
	u16 src_set;
	u32 src[NCT6683_NUM_REG_FAN];
};

struct nct6683_sio_data {
	int sioreg;
	enum kinds kind;
};

struct sensor_device_template {
	struct device_attribute dev_attr;
	union {
		struct {
			u8 nr;
			u8 index;
		} s;
		int index;
	} u;
	bool s2;	/* true if both index and nr are used */
};

struct sensor_device_attr_u {
	union {
		struct sensor_device_attribute a1;
		struct sensor_device_attribute_2 a2;
	} u;
	char name[32];
};

#define __TEMPLATE_ATTR(_template, _mode, _show, _store) {	\
	.attr = {.name = _template, .mode = _mode },		\
	.show	= _show,					\
	.store	= _store,					\
}

#define SENSOR_DEVICE_TEMPLATE(_template, _mode, _show, _store, _index)	\
	{ .dev_attr = __TEMPLATE_ATTR(_template, _mode, _show, _store),	\
	  .u.index = _index,						\
	  .s2 = false }

#define SENSOR_DEVICE_TEMPLATE_2(_template, _mode, _show, _store,	\
				 _nr, _index)				\
	{ .dev_attr = __TEMPLATE_ATTR(_template, _mode, _show, _store),	\
	  .u.s.index = _index,						\
	  .u.s.nr = _nr,						\
	  .s2 = true }

#define SENSOR_TEMPLATE(_name, _template, _mode, _show, _store, _index)	\
static struct sensor_device_template sensor_dev_template_##_name	\
	= SENSOR_DEVICE_TEMPLATE(_template, _mode, _show, _store,	\
				 _index)

#define SENSOR_TEMPLATE_2(_name, _template, _mode, _show, _store,	\
			  _nr, _index)					\
static struct sensor_device_template sensor_dev_template_##_name	\
	= SENSOR_DEVICE_TEMPLATE_2(_template, _mode, _show, _store,	\
				 _nr, _index)

struct sensor_template_group {
	struct sensor_device_template **templates;
	umode_t (*is_visible)(struct kobject *, struct attribute *, int);
	int base;
};

static struct attribute_group *
nct6683_create_attr_group(struct device *dev,
			  const struct sensor_template_group *tg,
			  int repeat)
{
	struct sensor_device_attribute_2 *a2;
	struct sensor_device_attribute *a;
	struct sensor_device_template **t;
	struct sensor_device_attr_u *su;
	struct attribute_group *group;
	struct attribute **attrs;
	int i, count;

	if (repeat <= 0)
		return ERR_PTR(-EINVAL);

	t = tg->templates;
	for (count = 0; *t; t++, count++)
		;

	if (count == 0)
		return ERR_PTR(-EINVAL);

	group = devm_kzalloc_obj(dev, *group);
	if (group == NULL)
		return ERR_PTR(-ENOMEM);

	attrs = devm_kzalloc_objs(dev, *attrs, repeat * count + 1);
	if (attrs == NULL)
		return ERR_PTR(-ENOMEM);

	su = devm_kzalloc(dev, array3_size(repeat, count, sizeof(*su)),
			  GFP_KERNEL);
	if (su == NULL)
		return ERR_PTR(-ENOMEM);

	group->attrs = attrs;
	group->is_visible = tg->is_visible;

	for (i = 0; i < repeat; i++) {
		t = tg->templates;
		while (*t) {
			snprintf(su->name, sizeof(su->name),
				 (*t)->dev_attr.attr.name, tg->base + i);
			if ((*t)->s2) {
				a2 = &su->u.a2;
				sysfs_attr_init(&a2->dev_attr.attr);
				a2->dev_attr.attr.name = su->name;
				a2->nr = (*t)->u.s.nr + i;
				a2->index = (*t)->u.s.index;
				a2->dev_attr.attr.mode =
				  (*t)->dev_attr.attr.mode;
				a2->dev_attr.show = (*t)->dev_attr.show;
				a2->dev_attr.store = (*t)->dev_attr.store;
				*attrs = &a2->dev_attr.attr;
			} else {
				a = &su->u.a1;
				sysfs_attr_init(&a->dev_attr.attr);
				a->dev_attr.attr.name = su->name;
				a->index = (*t)->u.index + i;
				a->dev_attr.attr.mode =
				  (*t)->dev_attr.attr.mode;
				a->dev_attr.show = (*t)->dev_attr.show;
				a->dev_attr.store = (*t)->dev_attr.store;
				*attrs = &a->dev_attr.attr;
			}
			attrs++;
			su++;
			t++;
		}
	}

	return group;
}

/* LSB is 16 mV */
static inline long in_from_reg(u8 reg)
{
	return reg * 16;
}

static u16 nct6683_read(struct nct6683_data *data, u16 reg)
{
	int res;

	outb_p(0xff, data->addr + EC_PAGE_REG);		/* unlock */
	outb_p(reg >> 8, data->addr + EC_PAGE_REG);
	outb_p(reg & 0xff, data->addr + EC_INDEX_REG);
	res = inb_p(data->addr + EC_DATA_REG);
	return res;
}

static u16 nct6683_read16(struct nct6683_data *data, u16 reg)
{
	return (nct6683_read(data, reg) << 8) | nct6683_read(data, reg + 1);
}

static void nct6683_write(struct nct6683_data *data, u16 reg, u16 value)
{
	outb_p(0xff, data->addr + EC_PAGE_REG);		/* unlock */
	outb_p(reg >> 8, data->addr + EC_PAGE_REG);
	outb_p(reg & 0xff, data->addr + EC_INDEX_REG);
	outb_p(value & 0xff, data->addr + EC_DATA_REG);
}

static int get_in_reg(struct nct6683_data *data, int nr, int index)
{
	int ch = data->in_index[index];
	int reg = -EINVAL;

	switch (nr) {
	case 0:
		reg = NCT6683_REG_MON(ch);
		break;
	case 1:
		if (data->customer_id != NCT6683_CUSTOMER_ID_INTEL)
			reg = NCT6683_REG_MON_LOW(ch);
		break;
	case 2:
		if (data->customer_id != NCT6683_CUSTOMER_ID_INTEL)
			reg = NCT6683_REG_MON_HIGH(ch);
		break;
	default:
		break;
	}
	return reg;
}

static int get_temp_reg(struct nct6683_data *data, int nr, int index)
{
	int ch = data->temp_index[index];
	int reg = -EINVAL;

	switch (data->customer_id) {
	case NCT6683_CUSTOMER_ID_INTEL:
		switch (nr) {
		default:
		case 1:	/* max */
			reg = NCT6683_REG_INTEL_TEMP_MAX(ch);
			break;
		case 3:	/* crit */
			reg = NCT6683_REG_INTEL_TEMP_CRIT(ch);
			break;
		}
		break;
	case NCT6683_CUSTOMER_ID_MITAC:
	default:
		switch (nr) {
		default:
		case 0:	/* min */
			reg = NCT6683_REG_MON_LOW(ch);
			break;
		case 1:	/* max */
			reg = NCT6683_REG_TEMP_MAX(ch);
			break;
		case 2:	/* hyst */
			reg = NCT6683_REG_TEMP_HYST(ch);
			break;
		case 3:	/* crit */
			reg = NCT6683_REG_MON_HIGH(ch);
			break;
		}
		break;
	}
	return reg;
}

/* Channels 8-15 are only used on NCT6687D-R */
static u16 nct6683_pwm_reg(int ch)
{
	return ch < 8 ? NCT6683_REG_PWM(ch) : NCT6687DR_REG_PWM_SYS(ch);
}

static void nct6683_update_pwm(struct device *dev)
{
	struct nct6683_data *data = dev_get_drvdata(dev);
	int i;

	for (i = 0; i < ARRAY_SIZE(data->pwm); i++) {
		if (!(data->have_pwm & (1 << i)))
			continue;
		data->pwm[i] = nct6683_read(data, nct6683_pwm_reg(i));
	}
}

static struct nct6683_data *nct6683_update_device(struct device *dev)
{
	struct nct6683_data *data = dev_get_drvdata(dev);
	int i, j;

	mutex_lock(&data->update_lock);

	if (time_after64(get_jiffies_64(), data->last_updated + HZ) ||
	    !data->valid) {
		/* Measured voltages and limits */
		for (i = 0; i < data->in_num; i++) {
			for (j = 0; j < 3; j++) {
				int reg = get_in_reg(data, j, i);

				if (reg >= 0)
					data->in[j][i] =
						nct6683_read(data, reg);
			}
		}

		/* Measured temperatures and limits */
		for (i = 0; i < data->temp_num; i++) {
			u8 ch = data->temp_index[i];

			data->temp_in[i] = nct6683_read16(data,
							  NCT6683_REG_MON(ch));
			for (j = 0; j < 4; j++) {
				int reg = get_temp_reg(data, j, i);

				if (reg >= 0)
					data->temp[j][i] =
						nct6683_read(data, reg);
			}
		}

		/* Measured fan speeds and limits */
		for (i = 0; i < ARRAY_SIZE(data->rpm); i++) {
			if (!(data->have_fan & (1 << i)))
				continue;

			data->rpm[i] = nct6683_read16(data,
						NCT6683_REG_FAN_RPM(i));
			data->fan_min[i] = nct6683_read16(data,
						NCT6683_REG_FAN_MIN(i));
		}

		nct6683_update_pwm(dev);

		data->last_updated = get_jiffies_64();
		data->valid = true;
	}

	mutex_unlock(&data->update_lock);
	return data;
}

/*
 * Sysfs callback functions
 */
static ssize_t
show_in_label(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = nct6683_update_device(dev);
	int nr = sattr->index;

	return sprintf(buf, "%s\n", nct6683_mon_label[data->in_src[nr]]);
}

static ssize_t
show_in_reg(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct nct6683_data *data = nct6683_update_device(dev);
	int index = sattr->index;
	int nr = sattr->nr;

	return sprintf(buf, "%ld\n",
		       in_from_reg(data->in[index][nr]));
}

static umode_t nct6683_in_is_visible(struct kobject *kobj,
				     struct attribute *attr, int index)
{
	struct device *dev = kobj_to_dev(kobj);
	struct nct6683_data *data = dev_get_drvdata(dev);
	int nr = index % 4;	/* attribute */

	/*
	 * Voltage limits exist for Intel boards,
	 * but register location and encoding is unknown
	 */
	if ((nr == 2 || nr == 3) &&
	    data->customer_id == NCT6683_CUSTOMER_ID_INTEL)
		return 0;

	return attr->mode;
}

SENSOR_TEMPLATE(in_label, "in%d_label", S_IRUGO, show_in_label, NULL, 0);
SENSOR_TEMPLATE_2(in_input, "in%d_input", S_IRUGO, show_in_reg, NULL, 0, 0);
SENSOR_TEMPLATE_2(in_min, "in%d_min", S_IRUGO, show_in_reg, NULL, 0, 1);
SENSOR_TEMPLATE_2(in_max, "in%d_max", S_IRUGO, show_in_reg, NULL, 0, 2);

static struct sensor_device_template *nct6683_attributes_in_template[] = {
	&sensor_dev_template_in_label,
	&sensor_dev_template_in_input,
	&sensor_dev_template_in_min,
	&sensor_dev_template_in_max,
	NULL
};

static const struct sensor_template_group nct6683_in_template_group = {
	.templates = nct6683_attributes_in_template,
	.is_visible = nct6683_in_is_visible,
};

static ssize_t
show_fan(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = nct6683_update_device(dev);

	return sprintf(buf, "%d\n", data->rpm[sattr->index]);
}

static ssize_t
show_fan_min(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct nct6683_data *data = nct6683_update_device(dev);
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	int nr = sattr->index;

	return sprintf(buf, "%d\n", data->fan_min[nr]);
}

static ssize_t
show_fan_pulses(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = nct6683_update_device(dev);

	return sprintf(buf, "%d\n",
		       ((data->fanin_cfg[sattr->index] >> 5) & 0x03) + 1);
}

static umode_t nct6683_fan_is_visible(struct kobject *kobj,
				      struct attribute *attr, int index)
{
	struct device *dev = kobj_to_dev(kobj);
	struct nct6683_data *data = dev_get_drvdata(dev);
	int fan = index / 3;	/* fan index */
	int nr = index % 3;	/* attribute index */

	if (!(data->have_fan & (1 << fan)))
		return 0;

	/*
	 * Intel may have minimum fan speed limits,
	 * but register location and encoding are unknown.
	 */
	if (nr == 2 && data->customer_id == NCT6683_CUSTOMER_ID_INTEL)
		return 0;

	return attr->mode;
}

SENSOR_TEMPLATE(fan_input, "fan%d_input", S_IRUGO, show_fan, NULL, 0);
SENSOR_TEMPLATE(fan_pulses, "fan%d_pulses", S_IRUGO, show_fan_pulses, NULL, 0);
SENSOR_TEMPLATE(fan_min, "fan%d_min", S_IRUGO, show_fan_min, NULL, 0);

/*
 * nct6683_fan_is_visible uses the index into the following array
 * to determine if attributes should be created or not.
 * Any change in order or content must be matched.
 */
static struct sensor_device_template *nct6683_attributes_fan_template[] = {
	&sensor_dev_template_fan_input,
	&sensor_dev_template_fan_pulses,
	&sensor_dev_template_fan_min,
	NULL
};

static const struct sensor_template_group nct6683_fan_template_group = {
	.templates = nct6683_attributes_fan_template,
	.is_visible = nct6683_fan_is_visible,
	.base = 1,
};

static ssize_t
show_temp_label(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = nct6683_update_device(dev);
	int nr = sattr->index;

	return sprintf(buf, "%s\n", nct6683_mon_label[data->temp_src[nr]]);
}

static ssize_t
show_temp8(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct nct6683_data *data = nct6683_update_device(dev);
	int index = sattr->index;
	int nr = sattr->nr;

	return sprintf(buf, "%d\n", data->temp[index][nr] * 1000);
}

static ssize_t
show_temp_hyst(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = nct6683_update_device(dev);
	int nr = sattr->index;
	int temp = data->temp[1][nr] - data->temp[2][nr];

	return sprintf(buf, "%d\n", temp * 1000);
}

static ssize_t
show_temp16(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = nct6683_update_device(dev);
	int index = sattr->index;

	return sprintf(buf, "%d\n", (data->temp_in[index] / 128) * 500);
}

/*
 * Temperature sensor type is determined by temperature source
 * and can not be modified.
 * 0x02..0x07: Thermal diode
 * 0x08..0x18: Thermistor
 * 0x20..0x2b: Intel PECI
 * 0x42..0x49: AMD TSI
 * Others are unspecified (not visible)
 */

static int get_temp_type(u8 src)
{
	if (src >= 0x02 && src <= 0x07)
		return 3;	/* thermal diode */
	else if (src >= 0x08 && src <= 0x18)
		return 4;	/* thermistor */
	else if (src >= 0x20 && src <= 0x2b)
		return 6;	/* PECI */
	else if (src >= 0x42 && src <= 0x49)
		return 5;

	return 0;
}

static ssize_t
show_temp_type(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct nct6683_data *data = nct6683_update_device(dev);
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	int nr = sattr->index;
	return sprintf(buf, "%d\n", get_temp_type(data->temp_src[nr]));
}

static umode_t nct6683_temp_is_visible(struct kobject *kobj,
				       struct attribute *attr, int index)
{
	struct device *dev = kobj_to_dev(kobj);
	struct nct6683_data *data = dev_get_drvdata(dev);
	int temp = index / 7;	/* temp index */
	int nr = index % 7;	/* attribute index */

	/*
	 * Intel does not have low temperature limits or temperature hysteresis
	 * registers, or at least register location and encoding is unknown.
	 */
	if ((nr == 2 || nr == 4) &&
	    data->customer_id == NCT6683_CUSTOMER_ID_INTEL)
		return 0;

	if (nr == 6 && get_temp_type(data->temp_src[temp]) == 0)
		return 0;				/* type */

	return attr->mode;
}

SENSOR_TEMPLATE(temp_input, "temp%d_input", S_IRUGO, show_temp16, NULL, 0);
SENSOR_TEMPLATE(temp_label, "temp%d_label", S_IRUGO, show_temp_label, NULL, 0);
SENSOR_TEMPLATE_2(temp_min, "temp%d_min", S_IRUGO, show_temp8, NULL, 0, 0);
SENSOR_TEMPLATE_2(temp_max, "temp%d_max", S_IRUGO, show_temp8, NULL, 0, 1);
SENSOR_TEMPLATE(temp_max_hyst, "temp%d_max_hyst", S_IRUGO, show_temp_hyst, NULL,
		0);
SENSOR_TEMPLATE_2(temp_crit, "temp%d_crit", S_IRUGO, show_temp8, NULL, 0, 3);
SENSOR_TEMPLATE(temp_type, "temp%d_type", S_IRUGO, show_temp_type, NULL, 0);

/*
 * nct6683_temp_is_visible uses the index into the following array
 * to determine if attributes should be created or not.
 * Any change in order or content must be matched.
 */
static struct sensor_device_template *nct6683_attributes_temp_template[] = {
	&sensor_dev_template_temp_input,
	&sensor_dev_template_temp_label,
	&sensor_dev_template_temp_min,		/* 2 */
	&sensor_dev_template_temp_max,		/* 3 */
	&sensor_dev_template_temp_max_hyst,	/* 4 */
	&sensor_dev_template_temp_crit,		/* 5 */
	&sensor_dev_template_temp_type,		/* 6 */
	NULL
};

static const struct sensor_template_group nct6683_temp_template_group = {
	.templates = nct6683_attributes_temp_template,
	.is_visible = nct6683_temp_is_visible,
	.base = 1,
};

static u16 nct6683_mode_reg(int ch)
{
	return ch < 8 ? NCT6683_REG_FAN_MODE : NCT6687DR_REG_FAN_MODE_SYS;
}

static u16 nct6683_cmd_reg(int ch)
{
	return ch < 8 ? NCT6683_REG_PWM_WRITE(ch) : NCT6687DR_REG_PWM_CMD_SYS(ch);
}

static u16 nct6687dr_curve_mode_reg(int ch)
{
	return ch < 8 ? NCT6687DR_REG_CURVE_MODE(ch) :
			NCT6687DR_REG_CURVE_MODE_SYS(ch);
}

static bool nct6683_pwm_manual(struct nct6683_data *data, int ch)
{
	return nct6683_read(data, nct6683_mode_reg(ch)) & BIT(ch % 8);
}

static bool nct6683_fan_cfg_idle(struct nct6683_data *data)
{
	return !(nct6683_read(data, NCT6687DR_REG_FAN_ENGINE_STS) &
		 NCT6687DR_FAN_ENGINE_PHASE) &&
	       !(nct6683_read(data, NCT6683_REG_FAN_CFG_CTRL) &
		 NCT6683_FAN_CFG_REQ);
}

static bool nct6687dr_fan_cfg_accessible(u16 sts)
{
	return (sts & (NCT6687DR_FAN_ENGINE_PHASE | NCT6687DR_FAN_ENGINE_LOCK)) ==
		NCT6687DR_FAN_ENGINE_PHASE;
}

static int nct6687dr_fan_cfg_start(struct nct6683_data *data)
{
	bool idle;
	u16 sts;
	int err;

	sts = nct6683_read(data, NCT6687DR_REG_FAN_ENGINE_STS);
	if (nct6687dr_fan_cfg_accessible(sts))
		return 0;

	/* Wait for a pending request or configuration phase to complete */
	err = read_poll_timeout(nct6683_fan_cfg_idle, idle, idle,
				USEC_PER_MSEC, USEC_PER_SEC, false, data);
	if (err)
		return err;

	nct6683_write(data, NCT6683_REG_FAN_CFG_CTRL,
		      nct6683_read(data, NCT6683_REG_FAN_CFG_CTRL) |
		      NCT6683_FAN_CFG_REQ);

	return read_poll_timeout(nct6683_read, sts,
				 nct6687dr_fan_cfg_accessible(sts),
				 USEC_PER_MSEC, USEC_PER_SEC, true,
				 data, NCT6687DR_REG_FAN_ENGINE_STS);
}

static int nct6687dr_fan_cfg_finish(struct nct6683_data *data)
{
	u16 sts;
	int err;

	sts = nct6683_read(data, NCT6687DR_REG_FAN_ENGINE_STS);
	if (!nct6687dr_fan_cfg_accessible(sts))
		return -EAGAIN;

	nct6683_write(data, NCT6683_REG_FAN_CFG_CTRL,
		      nct6683_read(data, NCT6683_REG_FAN_CFG_CTRL) |
		      NCT6683_FAN_CFG_DONE);

	/* The registers are locked again once the configuration is checked */
	err = read_poll_timeout(nct6683_read, sts,
				(sts & NCT6687DR_FAN_ENGINE_LOCK) &&
				(sts & NCT6687DR_FAN_ENGINE_CHECK_DONE),
				USEC_PER_MSEC, USEC_PER_SEC, true,
				data, NCT6687DR_REG_FAN_ENGINE_STS);
	if (err)
		return err;

	return (sts & NCT6687DR_FAN_ENGINE_INVALID) ? -EAGAIN : 0;
}

/*
 * Change fan configuration registers in a configuration phase. fn() is
 * called once per attempt, with the phase open.
 */
static int
nct6687dr_fan_cfg_transaction(struct nct6683_data *data,
			      void (*fn)(struct nct6683_data *data, void *ctx),
			      void *ctx)
{
	int attempt, err;

	for (attempt = 0; attempt < 3; attempt++) {
		err = nct6687dr_fan_cfg_start(data);
		if (err)
			return err;

		fn(data, ctx);

		/* Retry if the configuration phase was lost or rejected */
		err = nct6687dr_fan_cfg_finish(data);
		if (err != -EAGAIN)
			return err;
	}

	return -EIO;
}

struct nct6683_fan_ctrl {
	int ch;
	bool manual;
	int cmd;
};

static void nct6683_fan_ctrl_write(struct nct6683_data *data, void *ctx)
{
	const struct nct6683_fan_ctrl *fc = ctx;
	u16 mode_reg = nct6683_mode_reg(fc->ch);
	u8 mask = BIT(fc->ch % 8);
	u8 mode;

	mode = nct6683_read(data, mode_reg);
	if (fc->cmd >= 0)
		nct6683_write(data, nct6683_cmd_reg(fc->ch), fc->cmd);
	nct6683_write(data, mode_reg,
		      fc->manual ? mode | mask : mode & ~mask);
}

/*
 * Select manual or automatic mode for a fan channel and, if cmd is not
 * negative, set its duty cycle for manual mode.
 */
static int nct6683_fan_ctrl_update(struct nct6683_data *data, int ch,
				   bool manual, int cmd)
{
	struct nct6683_fan_ctrl fc = {
		.ch = ch,
		.manual = manual,
		.cmd = cmd,
	};

	return nct6687dr_fan_cfg_transaction(data, nct6683_fan_ctrl_write, &fc);
}

static int nct6683_set_pwm(struct nct6683_data *data, int ch, u8 val)
{
	int err;

	mutex_lock(&data->update_lock);
	/* The duty cycle can only be set in manual mode */
	if (nct6683_pwm_manual(data, ch))
		err = nct6683_fan_ctrl_update(data, ch, true, val);
	else
		err = -EBUSY;
	if (!err) {
		data->pwm[ch] = val;
		data->pwm_manual |= BIT(ch);
		data->pwm_cmd[ch] = val;
	}
	mutex_unlock(&data->update_lock);

	return err;
}

static ssize_t
show_pwm(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct nct6683_data *data = nct6683_update_device(dev);
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	int index = sattr->index;

	return sprintf(buf, "%d\n", data->pwm[index]);
}

static ssize_t
store_pwm(struct device *dev, struct device_attribute *attr, const char *buf,
	  size_t count)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = dev_get_drvdata(dev);
	int index = sattr->index;
	unsigned long val;
	int err;

	if (kstrtoul(buf, 10, &val) || val > 255)
		return -EINVAL;

	if (data->have_fan_ctrl & BIT(index)) {
		err = nct6683_set_pwm(data, index, val);
		return err ? err : count;
	}

	mutex_lock(&data->update_lock);
	nct6683_write(data, NCT6683_REG_FAN_CFG_CTRL, NCT6683_FAN_CFG_REQ);
	usleep_range(1000, 2000);
	nct6683_write(data, NCT6683_REG_PWM_WRITE(index), val);
	nct6683_write(data, NCT6683_REG_FAN_CFG_CTRL, NCT6683_FAN_CFG_DONE);
	mutex_unlock(&data->update_lock);

	return count;
}

SENSOR_TEMPLATE(pwm, "pwm%d", S_IRUGO, show_pwm, store_pwm, 0);

static ssize_t
show_pwm_enable(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = dev_get_drvdata(dev);
	bool manual;

	mutex_lock(&data->update_lock);
	manual = nct6683_pwm_manual(data, sattr->index);
	mutex_unlock(&data->update_lock);

	return sysfs_emit(buf, "%d\n", manual ? 1 : 2);
}

static ssize_t
store_pwm_enable(struct device *dev, struct device_attribute *attr,
		 const char *buf, size_t count)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = dev_get_drvdata(dev);
	int index = sattr->index;
	unsigned long val;
	int cmd, err = 0;
	bool manual;

	if (kstrtoul(buf, 10, &val) || (val != 1 && val != 2))
		return -EINVAL;

	manual = val == 1;

	mutex_lock(&data->update_lock);
	/*
	 * Keep the current duty cycle when switching to manual mode. If the
	 * fan is already in manual mode with a duty cycle to restore, keep
	 * that one: the fan output may not have reached it yet.
	 */
	cmd = manual ? nct6683_read(data, nct6683_pwm_reg(index)) : -1;
	if (nct6683_pwm_manual(data, index) != manual)
		err = nct6683_fan_ctrl_update(data, index, manual, cmd);
	else if (manual && (data->pwm_manual & BIT(index)))
		cmd = data->pwm_cmd[index];
	if (!err) {
		if (manual) {
			data->pwm_manual |= BIT(index);
			data->pwm_cmd[index] = cmd;
		} else {
			data->pwm_manual &= ~BIT(index);
		}
	}
	mutex_unlock(&data->update_lock);

	return err ? err : count;
}

SENSOR_TEMPLATE(pwm_enable, "pwm%d_enable", 0444, show_pwm_enable,
		store_pwm_enable, 0);

/*
 * Read a fan curve of NCT6687D-R. Only curves which set a duty cycle are
 * supported: their mode register is 0x40 and the high byte of each output
 * is zero, so that the low byte holds the duty cycle.
 */
static bool nct6687dr_curve_read(struct nct6683_data *data, int ch,
				 struct nct6687dr_curve *curve)
{
	int p;

	if (nct6683_read(data, nct6687dr_curve_mode_reg(ch)) !=
	    NCT6687DR_CURVE_MODE_PWM)
		return false;

	for (p = 0; p < NCT6687DR_CURVE_POINTS; p++) {
		if (nct6683_read(data, NCT6687DR_REG_CURVE_OUT_HI(ch, p)))
			return false;
		curve->temp[p] = nct6683_read(data,
					      NCT6687DR_REG_CURVE_TEMP(ch, p));
		curve->pwm[p] = nct6683_read(data,
					     NCT6687DR_REG_CURVE_OUT_LO(ch, p));
	}

	return true;
}

/*
 * Only curves with non-decreasing temperatures up to the limit and
 * non-decreasing duty cycles are written. The EC does not take a curve
 * whose duty cycles decrease.
 */
static bool nct6687dr_curve_valid(const struct nct6687dr_curve *curve)
{
	int p;

	for (p = 0; p < NCT6687DR_CURVE_POINTS; p++) {
		if (curve->temp[p] > NCT6687DR_CURVE_TEMP_MAX)
			return false;
		if (p && (curve->temp[p] < curve->temp[p - 1] ||
			  curve->pwm[p] < curve->pwm[p - 1]))
			return false;
	}

	return true;
}

/* Clamp a new value of point p to the values of the adjacent points */
static u8 nct6687dr_curve_clamp(const u8 *val, int p, int v, int max)
{
	int lo = p ? val[p - 1] : 0;
	int hi = p < NCT6687DR_CURVE_POINTS - 1 ? val[p + 1] : max;

	return clamp(v, lo, hi);
}

struct nct6687dr_curve_ctx {
	int ch;
	const struct nct6687dr_curve *curve;
};

static void nct6687dr_curve_write(struct nct6683_data *data, void *ctx)
{
	const struct nct6687dr_curve_ctx *cc = ctx;
	int ch = cc->ch;
	int p;

	for (p = 0; p < NCT6687DR_CURVE_POINTS; p++)
		nct6683_write(data, NCT6687DR_REG_CURVE_TEMP(ch, p),
			      cc->curve->temp[p]);
	for (p = 0; p < NCT6687DR_CURVE_POINTS; p++) {
		nct6683_write(data, NCT6687DR_REG_CURVE_OUT_HI(ch, p), 0);
		nct6683_write(data, NCT6687DR_REG_CURVE_OUT_LO(ch, p),
			      cc->curve->pwm[p]);
	}
	nct6683_write(data, nct6687dr_curve_mode_reg(ch),
		      NCT6687DR_CURVE_MODE_PWM);
}

/* Write a fan curve and check that the EC has taken it */
static int nct6687dr_curve_apply(struct nct6683_data *data, int ch,
				 const struct nct6687dr_curve *curve)
{
	struct nct6687dr_curve_ctx cc = { .ch = ch, .curve = curve };
	struct nct6687dr_curve check;
	int err;

	err = nct6687dr_fan_cfg_transaction(data, nct6687dr_curve_write, &cc);
	if (err)
		return err;

	if (!nct6687dr_curve_read(data, ch, &check) ||
	    memcmp(&check, curve, sizeof(check)))
		return -EIO;

	return 0;
}

/*
 * Set the temperature (in degrees Celsius) or the duty cycle of one point
 * of a fan curve, if not negative. The whole curve is written, and the
 * previous one is restored if that fails while the EC responds.
 */
static int nct6687dr_curve_set_point(struct device *dev, int ch, int p,
				     int temp, int pwm)
{
	struct nct6683_data *data = dev_get_drvdata(dev);
	struct nct6687dr_curve old, curve;
	int err;

	mutex_lock(&data->update_lock);

	/* Do not touch a curve which is no longer supported */
	if (!nct6687dr_curve_read(data, ch, &old) ||
	    !nct6687dr_curve_valid(&old)) {
		err = -EBUSY;
		goto unlock;
	}

	/* Keep the temperatures and the duty cycles non-decreasing */
	curve = old;
	if (temp >= 0)
		curve.temp[p] = nct6687dr_curve_clamp(curve.temp, p, temp,
						      NCT6687DR_CURVE_TEMP_MAX);
	if (pwm >= 0)
		curve.pwm[p] = nct6687dr_curve_clamp(curve.pwm, p, pwm, 255);

	err = nct6687dr_curve_apply(data, ch, &curve);
	if (err) {
		/* The EC does not respond, so do not try the old curve */
		if (err == -ETIMEDOUT)
			goto unlock;
		if (nct6687dr_curve_apply(data, ch, &old))
			dev_err(dev, "Fan curve of pwm%d in unknown state\n",
				ch + 1);
		goto unlock;
	}

	data->curve_set |= BIT(ch);
	data->curve[ch] = curve;
unlock:
	mutex_unlock(&data->update_lock);
	return err;
}

/* Fan curves, read from the EC on each access */
static ssize_t
show_pwm_auto_point_temp(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct nct6683_data *data = dev_get_drvdata(dev);
	u16 reg = NCT6687DR_REG_CURVE_TEMP(sattr->nr, sattr->index);
	int val;

	mutex_lock(&data->update_lock);
	val = nct6683_read(data, reg);
	mutex_unlock(&data->update_lock);

	return sysfs_emit(buf, "%d\n", val * 1000);
}

static ssize_t
show_pwm_auto_point_pwm(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct nct6683_data *data = dev_get_drvdata(dev);
	u16 reg = NCT6687DR_REG_CURVE_OUT_LO(sattr->nr, sattr->index);
	int val;

	mutex_lock(&data->update_lock);
	val = nct6683_read(data, reg);
	mutex_unlock(&data->update_lock);

	return sysfs_emit(buf, "%d\n", val);
}

static ssize_t
store_pwm_auto_point_temp(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	long val;
	int err;

	err = kstrtol(buf, 10, &val);
	if (err)
		return err;

	val = clamp_val(val, 0, NCT6687DR_CURVE_TEMP_MAX * 1000);
	err = nct6687dr_curve_set_point(dev, sattr->nr, sattr->index,
					DIV_ROUND_CLOSEST(val, 1000), -1);

	return err ? err : count;
}

static ssize_t
store_pwm_auto_point_pwm(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	unsigned long val;
	int err;

	err = kstrtoul(buf, 10, &val);
	if (err)
		return err;

	err = nct6687dr_curve_set_point(dev, sattr->nr, sattr->index, -1,
					min_t(unsigned long, val, 255));

	return err ? err : count;
}

/* Read the temperature source of a fan curve */
static u32 nct6687dr_src_read(struct nct6683_data *data, int ch)
{
	u16 reg = NCT6687DR_REG_CURVE_SRC(ch);

	return (u32)nct6683_read16(data, reg) << 16 |
	       nct6683_read16(data, reg + 2);
}

static ssize_t
show_pwm_auto_channels_temp(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = dev_get_drvdata(dev);
	u32 src, channels = 0;
	int i;

	mutex_lock(&data->update_lock);
	src = nct6687dr_src_read(data, sattr->index);
	mutex_unlock(&data->update_lock);

	/* Bit n of the source register selects monitoring channel n */
	for (i = 0; i < data->temp_num; i++) {
		if (src & BIT(data->temp_index[i])) {
			channels |= BIT(i);
			src &= ~BIT(data->temp_index[i]);
		}
	}

	/* Temperature sources which are not reported cannot be mapped */
	if (src)
		return -ENODATA;

	return sysfs_emit(buf, "%u\n", channels);
}

/*
 * Return the index of the temperature attribute which a temperature source
 * selects, or -1 if it does not select exactly one temperature attribute of
 * the monitoring channels which can be selected.
 */
static int nct6687dr_src_temp(struct nct6683_data *data, u32 src)
{
	int i;

	for (i = 0; i < data->temp_num; i++) {
		if (data->temp_index[i] < NCT6687DR_CURVE_SRC_CHANNELS &&
		    src == BIT(data->temp_index[i]))
			return i;
	}

	return -1;
}

struct nct6687dr_src_ctx {
	int ch;
	u32 src;
};

static void nct6687dr_src_write(struct nct6683_data *data, void *ctx)
{
	const struct nct6687dr_src_ctx *sc = ctx;
	u16 reg = NCT6687DR_REG_CURVE_SRC(sc->ch);

	nct6683_write(data, reg, sc->src >> 24);
	nct6683_write(data, reg + 1, sc->src >> 16);
	nct6683_write(data, reg + 2, sc->src >> 8);
	nct6683_write(data, reg + 3, sc->src);
}

/* Write a temperature source and check that the EC has taken it */
static int nct6687dr_src_apply(struct nct6683_data *data, int ch, u32 src)
{
	struct nct6687dr_src_ctx sc = { .ch = ch, .src = src };
	int err;

	err = nct6687dr_fan_cfg_transaction(data, nct6687dr_src_write, &sc);
	if (err)
		return err;

	return nct6687dr_src_read(data, ch) == src ? 0 : -EIO;
}

/*
 * Select the temperature used by a fan curve. The previous temperature
 * source is restored if that fails while the EC responds.
 */
static ssize_t
store_pwm_auto_channels_temp(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct sensor_device_attribute *sattr = to_sensor_dev_attr(attr);
	struct nct6683_data *data = dev_get_drvdata(dev);
	int ch = sattr->index;
	unsigned long val;
	u32 old, src;
	int err;

	err = kstrtoul(buf, 10, &val);
	if (err)
		return err;

	/* Exactly one temperature which can be selected */
	if (!is_power_of_2(val) || __ffs(val) >= data->temp_num)
		return -EINVAL;
	src = BIT(data->temp_index[__ffs(val)]);
	if (nct6687dr_src_temp(data, src) < 0)
		return -EINVAL;

	mutex_lock(&data->update_lock);

	/* Do not touch a source which could not be selected again */
	old = nct6687dr_src_read(data, ch);
	if (nct6687dr_src_temp(data, old) < 0) {
		err = -EBUSY;
		goto unlock;
	}

	err = nct6687dr_src_apply(data, ch, src);
	if (err) {
		/* The EC does not respond, so do not try the old source */
		if (err == -ETIMEDOUT)
			goto unlock;
		if (nct6687dr_src_apply(data, ch, old))
			dev_err(dev, "Temperature source of pwm%d in unknown state\n",
				ch + 1);
		goto unlock;
	}

	data->src_set |= BIT(ch);
	data->src[ch] = src;
unlock:
	mutex_unlock(&data->update_lock);

	return err ? err : count;
}

/* Step times of the fan curves, read from the EC on each access */
static ssize_t
show_pwm_step_time(struct device *dev, struct device_attribute *attr,
		   char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct nct6683_data *data = dev_get_drvdata(dev);
	int ch = sattr->nr;
	u16 reg;
	int val;

	if (sattr->index)	/* step down */
		reg = ch < 10 ? NCT6687DR_REG_STEP_DOWN(ch) :
				NCT6687DR_REG_STEP_DOWN_SYS(ch);
	else
		reg = ch < 10 ? NCT6687DR_REG_STEP_UP(ch) :
				NCT6687DR_REG_STEP_UP_SYS(ch);

	mutex_lock(&data->update_lock);
	val = nct6683_read(data, reg);
	mutex_unlock(&data->update_lock);

	return sysfs_emit(buf, "%d\n", val * 100);
}

SENSOR_TEMPLATE(pwm_auto_channels_temp, "pwm%d_auto_channels_temp", 0644,
		show_pwm_auto_channels_temp, store_pwm_auto_channels_temp, 0);
SENSOR_TEMPLATE_2(pwm_auto_point1_temp, "pwm%d_auto_point1_temp", 0644,
		  show_pwm_auto_point_temp, store_pwm_auto_point_temp, 0, 0);
SENSOR_TEMPLATE_2(pwm_auto_point1_pwm, "pwm%d_auto_point1_pwm", 0644,
		  show_pwm_auto_point_pwm, store_pwm_auto_point_pwm, 0, 0);
SENSOR_TEMPLATE_2(pwm_auto_point2_temp, "pwm%d_auto_point2_temp", 0644,
		  show_pwm_auto_point_temp, store_pwm_auto_point_temp, 0, 1);
SENSOR_TEMPLATE_2(pwm_auto_point2_pwm, "pwm%d_auto_point2_pwm", 0644,
		  show_pwm_auto_point_pwm, store_pwm_auto_point_pwm, 0, 1);
SENSOR_TEMPLATE_2(pwm_auto_point3_temp, "pwm%d_auto_point3_temp", 0644,
		  show_pwm_auto_point_temp, store_pwm_auto_point_temp, 0, 2);
SENSOR_TEMPLATE_2(pwm_auto_point3_pwm, "pwm%d_auto_point3_pwm", 0644,
		  show_pwm_auto_point_pwm, store_pwm_auto_point_pwm, 0, 2);
SENSOR_TEMPLATE_2(pwm_auto_point4_temp, "pwm%d_auto_point4_temp", 0644,
		  show_pwm_auto_point_temp, store_pwm_auto_point_temp, 0, 3);
SENSOR_TEMPLATE_2(pwm_auto_point4_pwm, "pwm%d_auto_point4_pwm", 0644,
		  show_pwm_auto_point_pwm, store_pwm_auto_point_pwm, 0, 3);
SENSOR_TEMPLATE_2(pwm_auto_point5_temp, "pwm%d_auto_point5_temp", 0644,
		  show_pwm_auto_point_temp, store_pwm_auto_point_temp, 0, 4);
SENSOR_TEMPLATE_2(pwm_auto_point5_pwm, "pwm%d_auto_point5_pwm", 0644,
		  show_pwm_auto_point_pwm, store_pwm_auto_point_pwm, 0, 4);
SENSOR_TEMPLATE_2(pwm_auto_point6_temp, "pwm%d_auto_point6_temp", 0644,
		  show_pwm_auto_point_temp, store_pwm_auto_point_temp, 0, 5);
SENSOR_TEMPLATE_2(pwm_auto_point6_pwm, "pwm%d_auto_point6_pwm", 0644,
		  show_pwm_auto_point_pwm, store_pwm_auto_point_pwm, 0, 5);
SENSOR_TEMPLATE_2(pwm_auto_point7_temp, "pwm%d_auto_point7_temp", 0644,
		  show_pwm_auto_point_temp, store_pwm_auto_point_temp, 0, 6);
SENSOR_TEMPLATE_2(pwm_auto_point7_pwm, "pwm%d_auto_point7_pwm", 0644,
		  show_pwm_auto_point_pwm, store_pwm_auto_point_pwm, 0, 6);
SENSOR_TEMPLATE_2(pwm_step_up_time, "pwm%d_step_up_time", 0444,
		  show_pwm_step_time, NULL, 0, 0);
SENSOR_TEMPLATE_2(pwm_step_down_time, "pwm%d_step_down_time", 0444,
		  show_pwm_step_time, NULL, 0, 1);

/*
 * pwm, pwm_enable, pwm_auto_channels_temp, the fan curve points and the
 * step times
 */
#define NCT6683_PWM_TEMPLATES	(5 + 2 * NCT6687DR_CURVE_POINTS)

static umode_t nct6683_pwm_is_visible(struct kobject *kobj,
				      struct attribute *attr, int index)
{
	struct device *dev = kobj_to_dev(kobj);
	struct nct6683_data *data = dev_get_drvdata(dev);
	int pwm = index / NCT6683_PWM_TEMPLATES;	/* pwm index */
	int nr = index % NCT6683_PWM_TEMPLATES;		/* attribute index */

	if (!(data->have_pwm & (1 << pwm)))
		return 0;

	if (nr >= 2) {	/* fan curve */
		if (!(data->have_curve & BIT(pwm)))
			return 0;
		if (nr == 2)	/* pwm_auto_channels_temp */
			return (data->src_writable & BIT(pwm)) ? attr->mode : 0444;
		return (data->curve_writable & BIT(pwm)) ? attr->mode : 0444;
	}

	if (data->have_fan_ctrl & BIT(pwm))
		return attr->mode | 0200;

	if (nr == 1)	/* pwm_enable */
		return 0;

	if (data->customer_id == NCT6683_CUSTOMER_ID_MITAC)
		return attr->mode | S_IWUSR;

	return attr->mode;
}

/*
 * nct6683_pwm_is_visible uses the index into the following array
 * to determine if attributes should be created or not.
 * Any change in order or content must be matched.
 */
static struct sensor_device_template *nct6683_attributes_pwm_template[] = {
	&sensor_dev_template_pwm,
	&sensor_dev_template_pwm_enable,
	&sensor_dev_template_pwm_auto_channels_temp,	/* 2 */
	&sensor_dev_template_pwm_auto_point1_temp,
	&sensor_dev_template_pwm_auto_point1_pwm,
	&sensor_dev_template_pwm_auto_point2_temp,
	&sensor_dev_template_pwm_auto_point2_pwm,
	&sensor_dev_template_pwm_auto_point3_temp,
	&sensor_dev_template_pwm_auto_point3_pwm,
	&sensor_dev_template_pwm_auto_point4_temp,
	&sensor_dev_template_pwm_auto_point4_pwm,
	&sensor_dev_template_pwm_auto_point5_temp,
	&sensor_dev_template_pwm_auto_point5_pwm,
	&sensor_dev_template_pwm_auto_point6_temp,
	&sensor_dev_template_pwm_auto_point6_pwm,
	&sensor_dev_template_pwm_auto_point7_temp,
	&sensor_dev_template_pwm_auto_point7_pwm,
	&sensor_dev_template_pwm_step_up_time,
	&sensor_dev_template_pwm_step_down_time,
	NULL
};

static const struct sensor_template_group nct6683_pwm_template_group = {
	.templates = nct6683_attributes_pwm_template,
	.is_visible = nct6683_pwm_is_visible,
	.base = 1,
};

static ssize_t
beep_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct nct6683_data *data = dev_get_drvdata(dev);
	int ret;
	u8 reg;

	mutex_lock(&data->update_lock);

	ret = superio_enter(data->sioreg);
	if (ret)
		goto error;
	superio_select(data->sioreg, NCT6683_LD_HWM);
	reg = superio_inb(data->sioreg, NCT6683_REG_CR_BEEP);
	superio_exit(data->sioreg);

	mutex_unlock(&data->update_lock);

	return sprintf(buf, "%u\n", !!(reg & NCT6683_CR_BEEP_MASK));

error:
	mutex_unlock(&data->update_lock);
	return ret;
}

static ssize_t
beep_enable_store(struct device *dev, struct device_attribute *attr,
		  const char *buf, size_t count)
{
	struct nct6683_data *data = dev_get_drvdata(dev);
	unsigned long val;
	u8 reg;
	int ret;

	if (kstrtoul(buf, 10, &val) || (val != 0 && val != 1))
		return -EINVAL;

	mutex_lock(&data->update_lock);

	ret = superio_enter(data->sioreg);
	if (ret) {
		count = ret;
		goto error;
	}

	superio_select(data->sioreg, NCT6683_LD_HWM);
	reg = superio_inb(data->sioreg, NCT6683_REG_CR_BEEP);
	if (val)
		reg |= NCT6683_CR_BEEP_MASK;
	else
		reg &= ~NCT6683_CR_BEEP_MASK;
	superio_outb(data->sioreg, NCT6683_REG_CR_BEEP, reg);
	superio_exit(data->sioreg);
error:
	mutex_unlock(&data->update_lock);
	return count;
}

/* Case open detection */

static ssize_t
intrusion0_alarm_show(struct device *dev, struct device_attribute *attr,
		      char *buf)
{
	struct nct6683_data *data = dev_get_drvdata(dev);
	int ret;
	u8 reg;

	mutex_lock(&data->update_lock);

	ret = superio_enter(data->sioreg);
	if (ret)
		goto error;
	superio_select(data->sioreg, NCT6683_LD_ACPI);
	reg = superio_inb(data->sioreg, NCT6683_REG_CR_CASEOPEN);
	superio_exit(data->sioreg);

	mutex_unlock(&data->update_lock);

	return sprintf(buf, "%u\n", !(reg & NCT6683_CR_CASEOPEN_MASK));

error:
	mutex_unlock(&data->update_lock);
	return ret;
}

static ssize_t
intrusion0_alarm_store(struct device *dev, struct device_attribute *attr,
		       const char *buf, size_t count)
{
	struct nct6683_data *data = dev_get_drvdata(dev);
	unsigned long val;
	u8 reg;
	int ret;

	if (kstrtoul(buf, 10, &val) || val != 0)
		return -EINVAL;

	mutex_lock(&data->update_lock);

	/*
	 * Use CR registers to clear caseopen status.
	 * Caseopen is activ low, clear by writing 1 into the register.
	 */

	ret = superio_enter(data->sioreg);
	if (ret) {
		count = ret;
		goto error;
	}

	superio_select(data->sioreg, NCT6683_LD_ACPI);
	reg = superio_inb(data->sioreg, NCT6683_REG_CR_CASEOPEN);
	reg |= NCT6683_CR_CASEOPEN_MASK;
	superio_outb(data->sioreg, NCT6683_REG_CR_CASEOPEN, reg);
	reg &= ~NCT6683_CR_CASEOPEN_MASK;
	superio_outb(data->sioreg, NCT6683_REG_CR_CASEOPEN, reg);
	superio_exit(data->sioreg);

	data->valid = false;	/* Force cache refresh */
error:
	mutex_unlock(&data->update_lock);
	return count;
}

static DEVICE_ATTR_RW(intrusion0_alarm);
static DEVICE_ATTR_RW(beep_enable);

static struct attribute *nct6683_attributes_other[] = {
	&dev_attr_intrusion0_alarm.attr,
	&dev_attr_beep_enable.attr,
	NULL
};

static const struct attribute_group nct6683_group_other = {
	.attrs = nct6683_attributes_other,
};

/* Get the monitoring functions started */
static inline void nct6683_init_device(struct nct6683_data *data)
{
	u8 tmp;

	/* Start hardware monitoring if needed */
	tmp = nct6683_read(data, NCT6683_HWM_CFG);
	if (!(tmp & 0x80))
		nct6683_write(data, NCT6683_HWM_CFG, tmp | 0x80);
}

/*
 * MSI boards with an NCT6687D (not -R) control fans 1-8 through the same
 * mode, duty cycle and configuration phase registers as the CPU and pump
 * fans of the NCT6687D-R.
 */
static bool nct6687_msi_fan_ctrl(struct nct6683_data *data)
{
	if (data->kind != nct6687)
		return false;

	switch (data->customer_id) {
	case NCT6683_CUSTOMER_ID_MSI:
	case NCT6683_CUSTOMER_ID_MSI2:
	case NCT6683_CUSTOMER_ID_MSI3:
		return true;
	default:
		return false;
	}
}

/*
 * There are a total of 24 fan inputs. Each can be configured as input
 * or as output. A maximum of 16 inputs and 8 outputs is configurable.
 */
static void
nct6683_setup_fans(struct nct6683_data *data)
{
	int i;
	u8 reg;

	for (i = 0; i < NCT6683_NUM_REG_FAN; i++) {
		reg = nct6683_read(data, NCT6683_REG_FANIN_CFG(i));
		if (reg & 0x80)
			data->have_fan |= 1 << i;
		data->fanin_cfg[i] = reg;
	}
	for (i = 0; i < NCT6683_NUM_REG_PWM; i++) {
		reg = nct6683_read(data, NCT6683_REG_FANOUT_CFG(i));
		if (reg & 0x80)
			data->have_pwm |= 1 << i;
		data->fanout_cfg[i] = reg;
	}

	if (data->kind == nct6687 &&
	    data->customer_id == NCT6683_CUSTOMER_ID_MSI4) {
		/*
		 * The system fan channels (10-15) have no fan output
		 * configuration register, so check their fan input instead.
		 */
		data->have_fan_ctrl = NCT6687DR_FAN_CTRL_MASK &
			(data->have_pwm | (data->have_fan & GENMASK(15, 8)));
		data->have_pwm |= data->have_fan_ctrl;

		/* Only report fan curves which set a duty cycle */
		for (i = 0; i < NCT6683_NUM_REG_FAN; i++) {
			struct nct6687dr_curve curve;

			if (!(data->have_fan_ctrl & BIT(i)) ||
			    !nct6687dr_curve_read(data, i, &curve))
				continue;
			data->have_curve |= BIT(i);
			if (nct6687dr_curve_valid(&curve))
				data->curve_writable |= BIT(i);
		}
	}

	if (data->customer_id == NCT6683_CUSTOMER_ID_ASROCK8 ||
	    data->customer_id == NCT6683_CUSTOMER_ID_AMD ||
	    nct6687_msi_fan_ctrl(data))
		data->have_fan_ctrl = data->have_pwm & GENMASK(7, 0);
}

/*
 * Translation from monitoring register to temperature and voltage attributes
 * ==========================================================================
 *
 * There are a total of 32 monitoring registers. Each can be assigned to either
 * a temperature or voltage monitoring source.
 * NCT6683_REG_MON_CFG(x) defines assignment for each monitoring source.
 *
 * Temperature and voltage attribute mapping is determined by walking through
 * the NCT6683_REG_MON_CFG registers. If the assigned source is
 * a temperature, temp_index[n] is set to the monitor register index, and
 * temp_src[n] is set to the temperature source. If the assigned source is
 * a voltage, the respective values are stored in in_index[] and in_src[],
 * respectively.
 */

static void nct6683_setup_sensors(struct nct6683_data *data)
{
	u8 reg;
	int i;

	data->temp_num = 0;
	data->in_num = 0;
	for (i = 0; i < NCT6683_NUM_REG_MON; i++) {
		reg = nct6683_read(data, NCT6683_REG_MON_CFG(i)) & 0x7f;
		/* Ignore invalid assignments */
		if (reg >= NUM_MON_LABELS)
			continue;
		/* Skip if disabled or reserved */
		if (nct6683_mon_label[reg] == NULL)
			continue;
		if (reg < MON_VOLTAGE_START) {
			data->temp_index[data->temp_num] = i;
			data->temp_src[data->temp_num] = reg;
			data->temp_num++;
		} else {
			data->in_index[data->in_num] = i;
			data->in_src[data->in_num] = reg;
			data->in_num++;
		}
	}
}

/*
 * The temperature source of a fan curve is writable if it selects one
 * temperature which can be selected. This needs the temperature attributes.
 */
static void nct6687dr_setup_src(struct nct6683_data *data)
{
	unsigned long curves = data->have_curve;
	int ch;

	for_each_set_bit(ch, &curves, NCT6683_NUM_REG_FAN) {
		if (nct6687dr_src_temp(data, nct6687dr_src_read(data, ch)) >= 0)
			data->src_writable |= BIT(ch);
	}
}

/*
 * Hand the fans the driver switched to manual mode back to the EC, so that
 * they do not stay at a fixed duty cycle once nobody is left to adjust it.
 */
static void nct6683_restore_fan_control(void *_dev)
{
	struct device *dev = _dev;
	struct nct6683_data *data = dev_get_drvdata(dev);
	unsigned long manual;
	int ch, err;

	mutex_lock(&data->update_lock);
	manual = data->pwm_manual;
	for_each_set_bit(ch, &manual, NCT6683_NUM_REG_FAN) {
		err = nct6683_fan_ctrl_update(data, ch, false, -1);
		if (err) {
			dev_warn(dev, "Failed to restore automatic mode of pwm%d: %d\n",
				 ch + 1, err);
			/* The EC does not respond, skip the remaining channels */
			if (err == -ETIMEDOUT)
				break;
		}
	}
	mutex_unlock(&data->update_lock);
}

static int nct6683_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct nct6683_sio_data *sio_data = dev->platform_data;
	struct attribute_group *group;
	struct nct6683_data *data;
	struct device *hwmon_dev;
	struct resource *res;
	int groups = 0;
	int err;
	char build[16];

	res = platform_get_resource(pdev, IORESOURCE_IO, 0);
	if (!devm_request_region(dev, res->start, IOREGION_LENGTH, DRVNAME))
		return -EBUSY;

	data = devm_kzalloc_obj(dev, struct nct6683_data);
	if (!data)
		return -ENOMEM;

	data->kind = sio_data->kind;
	data->sioreg = sio_data->sioreg;
	data->addr = res->start;
	mutex_init(&data->update_lock);
	platform_set_drvdata(pdev, data);

	data->customer_id = nct6683_read16(data, NCT6683_REG_CUSTOMER_ID);

	/* By default only instantiate driver if the customer ID is known */
	switch (data->customer_id) {
	case NCT6683_CUSTOMER_ID_INTEL:
	case NCT6683_CUSTOMER_ID_MITAC:
	case NCT6683_CUSTOMER_ID_MSI:
	case NCT6683_CUSTOMER_ID_MSI2:
	case NCT6683_CUSTOMER_ID_MSI3:
	case NCT6683_CUSTOMER_ID_MSI4:
	case NCT6683_CUSTOMER_ID_AMD:
	case NCT6683_CUSTOMER_ID_ASROCK:
	case NCT6683_CUSTOMER_ID_ASROCK2:
	case NCT6683_CUSTOMER_ID_ASROCK3:
	case NCT6683_CUSTOMER_ID_ASROCK4:
	case NCT6683_CUSTOMER_ID_ASROCK5:
	case NCT6683_CUSTOMER_ID_ASROCK6:
	case NCT6683_CUSTOMER_ID_ASROCK7:
	case NCT6683_CUSTOMER_ID_ASROCK8:
	case NCT6683_CUSTOMER_ID_ASROCK9:
	case NCT6683_CUSTOMER_ID_ASROCK10:
		break;
	default:
		if (!force)
			return -ENODEV;
		dev_warn(dev, "Enabling support for unknown customer ID 0x%04x\n", data->customer_id);
		break;
	}

	nct6683_init_device(data);
	nct6683_setup_fans(data);
	nct6683_setup_sensors(data);
	nct6687dr_setup_src(data);

	/* Register sysfs hooks */

	if (data->have_pwm) {
		group = nct6683_create_attr_group(dev,
						  &nct6683_pwm_template_group,
						  fls(data->have_pwm));
		if (IS_ERR(group))
			return PTR_ERR(group);
		data->groups[groups++] = group;
	}

	if (data->in_num) {
		group = nct6683_create_attr_group(dev,
						  &nct6683_in_template_group,
						  data->in_num);
		if (IS_ERR(group))
			return PTR_ERR(group);
		data->groups[groups++] = group;
	}

	if (data->have_fan) {
		group = nct6683_create_attr_group(dev,
						  &nct6683_fan_template_group,
						  fls(data->have_fan));
		if (IS_ERR(group))
			return PTR_ERR(group);
		data->groups[groups++] = group;
	}

	if (data->temp_num) {
		group = nct6683_create_attr_group(dev,
						  &nct6683_temp_template_group,
						  data->temp_num);
		if (IS_ERR(group))
			return PTR_ERR(group);
		data->groups[groups++] = group;
	}
	data->groups[groups++] = &nct6683_group_other;

	if (data->customer_id == NCT6683_CUSTOMER_ID_INTEL)
		scnprintf(build, sizeof(build), "%02x/%02x/%02x",
			  nct6683_read(data, NCT6683_REG_BUILD_MONTH),
			  nct6683_read(data, NCT6683_REG_BUILD_DAY),
			  nct6683_read(data, NCT6683_REG_BUILD_YEAR));
	else
		scnprintf(build, sizeof(build), "%02d/%02d/%02d",
			  nct6683_read(data, NCT6683_REG_BUILD_MONTH),
			  nct6683_read(data, NCT6683_REG_BUILD_DAY),
			  nct6683_read(data, NCT6683_REG_BUILD_YEAR));

	dev_info(dev, "%s EC firmware version %d.%d build %s\n",
		 nct6683_chip_names[data->kind],
		 nct6683_read(data, NCT6683_REG_VERSION_HI),
		 nct6683_read(data, NCT6683_REG_VERSION_LO),
		 build);

	if (data->have_fan_ctrl) {
		err = devm_add_action_or_reset(dev, nct6683_restore_fan_control,
					       dev);
		if (err)
			return err;
	}

	hwmon_dev = devm_hwmon_device_register_with_groups(dev,
			nct6683_device_names[data->kind], data, data->groups);
	return PTR_ERR_OR_ZERO(hwmon_dev);
}

static int nct6683_suspend(struct device *dev)
{
	struct nct6683_data *data = nct6683_update_device(dev);

	mutex_lock(&data->update_lock);
	data->hwm_cfg = nct6683_read(data, NCT6683_HWM_CFG);
	mutex_unlock(&data->update_lock);

	return 0;
}

static int nct6683_resume(struct device *dev)
{
	struct nct6683_data *data = dev_get_drvdata(dev);
	struct nct6687dr_curve curve;
	unsigned long manual, set;
	int ch, err;

	mutex_lock(&data->update_lock);

	nct6683_write(data, NCT6683_HWM_CFG, data->hwm_cfg);

	/* The BIOS may restore its own fan curves, so restore ours first */
	set = data->curve_set;
	for_each_set_bit(ch, &set, NCT6683_NUM_REG_FAN) {
		if (nct6687dr_curve_read(data, ch, &curve) &&
		    !memcmp(&curve, &data->curve[ch], sizeof(curve)))
			continue;
		err = nct6687dr_curve_apply(data, ch, &data->curve[ch]);
		if (err) {
			dev_warn(dev, "Failed to restore fan curve of pwm%d: %d\n",
				 ch + 1, err);
			/* The EC does not respond, skip everything else */
			if (err == -ETIMEDOUT)
				goto out;
		}
	}

	/* Then the temperature sources of the curves */
	set = data->src_set;
	for_each_set_bit(ch, &set, NCT6683_NUM_REG_FAN) {
		if (nct6687dr_src_read(data, ch) == data->src[ch])
			continue;
		err = nct6687dr_src_apply(data, ch, data->src[ch]);
		if (err) {
			dev_warn(dev, "Failed to restore temperature source of pwm%d: %d\n",
				 ch + 1, err);
			/* The EC does not respond, skip everything else */
			if (err == -ETIMEDOUT)
				goto out;
		}
	}

	/* The BIOS may switch the fans back to automatic mode */
	manual = data->pwm_manual;
	for_each_set_bit(ch, &manual, NCT6683_NUM_REG_FAN) {
		if (nct6683_pwm_manual(data, ch))
			continue;
		err = nct6683_fan_ctrl_update(data, ch, true, data->pwm_cmd[ch]);
		if (err) {
			dev_warn(dev, "Failed to restore manual mode of pwm%d: %d\n",
				 ch + 1, err);
			/* The EC does not respond, skip the remaining channels */
			if (err == -ETIMEDOUT)
				break;
		}
	}

out:
	/* Force re-reading all values */
	data->valid = false;
	mutex_unlock(&data->update_lock);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(nct6683_dev_pm_ops, nct6683_suspend, nct6683_resume);

static struct platform_driver nct6683_driver = {
	.driver = {
		.name	= DRVNAME,
		.pm	= pm_sleep_ptr(&nct6683_dev_pm_ops),
	},
	.probe		= nct6683_probe,
};

static int __init nct6683_find(int sioaddr, struct nct6683_sio_data *sio_data)
{
	int addr;
	u16 val;
	int err;

	err = superio_enter(sioaddr);
	if (err)
		return err;

	val = (superio_inb(sioaddr, SIO_REG_DEVID) << 8)
	       | superio_inb(sioaddr, SIO_REG_DEVID + 1);

	switch (val & SIO_ID_MASK) {
	case SIO_NCT6683_ID:
		sio_data->kind = nct6683;
		break;
	case SIO_NCT6686_ID:
		sio_data->kind = nct6686;
		break;
	case SIO_NCT6687_ID:
		sio_data->kind = nct6687;
		break;
	default:
		if (val != 0xffff)
			pr_debug("unsupported chip ID: 0x%04x\n", val);
		goto fail;
	}

	/* We have a known chip, find the HWM I/O address */
	superio_select(sioaddr, NCT6683_LD_HWM);
	val = (superio_inb(sioaddr, SIO_REG_ADDR) << 8)
	    | superio_inb(sioaddr, SIO_REG_ADDR + 1);
	addr = val & IOREGION_ALIGNMENT;
	if (addr == 0) {
		pr_err("EC base I/O port unconfigured\n");
		goto fail;
	}

	/* Activate logical device if needed */
	val = superio_inb(sioaddr, SIO_REG_ENABLE);
	if (!(val & 0x01)) {
		pr_warn("Forcibly enabling EC access. Data may be unusable.\n");
		superio_outb(sioaddr, SIO_REG_ENABLE, val | 0x01);
	}

	superio_exit(sioaddr);
	pr_info("Found %s or compatible chip at %#x:%#x\n",
		nct6683_chip_names[sio_data->kind], sioaddr, addr);
	sio_data->sioreg = sioaddr;

	return addr;

fail:
	superio_exit(sioaddr);
	return -ENODEV;
}

/*
 * when Super-I/O functions move to a separate file, the Super-I/O
 * bus will manage the lifetime of the device and this module will only keep
 * track of the nct6683 driver. But since we use platform_device_alloc(), we
 * must keep track of the device
 */
static struct platform_device *pdev[2];

static int __init sensors_nct6683_init(void)
{
	struct nct6683_sio_data sio_data;
	int sioaddr[2] = { 0x2e, 0x4e };
	struct resource res;
	bool found = false;
	int address;
	int i, err;

	err = platform_driver_register(&nct6683_driver);
	if (err)
		return err;

	/*
	 * initialize sio_data->kind and sio_data->sioreg.
	 *
	 * when Super-I/O functions move to a separate file, the Super-I/O
	 * driver will probe 0x2e and 0x4e and auto-detect the presence of a
	 * nct6683 hardware monitor, and call probe()
	 */
	for (i = 0; i < ARRAY_SIZE(pdev); i++) {
		address = nct6683_find(sioaddr[i], &sio_data);
		if (address <= 0)
			continue;

		found = true;

		pdev[i] = platform_device_alloc(DRVNAME, address);
		if (!pdev[i]) {
			err = -ENOMEM;
			goto exit_device_unregister;
		}

		err = platform_device_add_data(pdev[i], &sio_data,
					       sizeof(struct nct6683_sio_data));
		if (err)
			goto exit_device_put;

		memset(&res, 0, sizeof(res));
		res.name = DRVNAME;
		res.start = address + IOREGION_OFFSET;
		res.end = address + IOREGION_OFFSET + IOREGION_LENGTH - 1;
		res.flags = IORESOURCE_IO;

		err = acpi_check_resource_conflict(&res);
		if (err) {
			platform_device_put(pdev[i]);
			pdev[i] = NULL;
			continue;
		}

		err = platform_device_add_resources(pdev[i], &res, 1);
		if (err)
			goto exit_device_put;

		/* platform_device_add calls probe() */
		err = platform_device_add(pdev[i]);
		if (err)
			goto exit_device_put;
	}
	if (!found) {
		err = -ENODEV;
		goto exit_unregister;
	}

	return 0;

exit_device_put:
	platform_device_put(pdev[i]);
exit_device_unregister:
	while (--i >= 0) {
		if (pdev[i])
			platform_device_unregister(pdev[i]);
	}
exit_unregister:
	platform_driver_unregister(&nct6683_driver);
	return err;
}

static void __exit sensors_nct6683_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(pdev); i++) {
		if (pdev[i])
			platform_device_unregister(pdev[i]);
	}
	platform_driver_unregister(&nct6683_driver);
}

MODULE_AUTHOR("Guenter Roeck <linux@roeck-us.net>");
MODULE_DESCRIPTION("NCT6683D driver");
MODULE_LICENSE("GPL");

module_init(sensors_nct6683_init);
module_exit(sensors_nct6683_exit);
