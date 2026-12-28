// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2025-2026, ITE. All Rights Reserved
 *
 */
#include <linux/auxiliary_bus.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>
#include <linux/usb/typec_retimer.h>

#include <drm/bridge/aux-bridge.h>

#include "ucsi.h"

#define ITEPD_UCSI_VERSION_REG	0x80
#define ITEPD_UCSI_CCI_REG	0x84
#define ITEPD_UCSI_MSG_IN_REG	0x88
#define ITEPD_UCSI_CONTROL_REG	0x98

#define ITEPD_VENDOR_WC_INT	0xbc
#define ITEPD_VENDOR_INT	0xbd
#define ITEPD_ALERT_VDM_EVENT	BIT(0)
#define ITEPD_ALERT_UCSI_EVENT	BIT(1)

#define ITEPD_MSG_IN_MAX_LEN	0x28

#define ITEPD_EVENT_NONE	0
#define ITEPD_EVENT_UCSI	1
#define ITEPD_EVENT_VDM		2
#define ITEPD_EVENT_OTHER	3

#define ITEPD_CONSTAT_ORIENTATION_OFFSET	86

#define ITEPD_CAM_CS_INDEX(_i_)			((u64)(_i_) << 24)
#define ITEPD_CAM_CS_LEN			10
#define ITEPD_CAM_CS_STATUS_OFFSET		1
#define ITEPD_CAM_CS_CONF_OFFSET		6

#define ITEPD_CAM_NONE				0xff

#define ITEPD_ATTENTION_VDO_LEN			11
#define ITEPD_ATTENTION_NUM_VDOS_OFFSET		2
#define ITEPD_ATTENTION_NUM_VDOS_MASK		GENMASK(2, 0)
#define ITEPD_ATTENTION_VDO_OFFSET		7

/* CCI connector number is 7 bits, 1-based */
#define ITEPD_MAX_CONNECTORS			127

struct itepd;

struct itepd_port {
	struct itepd *itepd;
	unsigned int index;
	struct typec_mux *typec_mux;
	struct typec_retimer *typec_retimer;
	struct auxiliary_device *bridge;
	struct typec_mux_state state;
	struct typec_altmode dp_alt;
	unsigned long mode;
	bool hpd_state;
};

struct itepd {
	struct i2c_client *client;
	struct ucsi *ucsi;
	struct mutex i2c_lock;		/* Serializes I2C accesses */
	struct mutex event_lock;	/* Serializes event processing (IRQ vs poll) */
	struct mutex received_lock;	/* Protects cci and msg_in */
	u8 msg_in[ITEPD_MSG_IN_MAX_LEN];
	u32 cci;

	struct itepd_port *ports;
	unsigned int num_ports;
};

static u8 ucsi_itepd_get_len(u32 cci)
{
	if (cci & UCSI_CCI_COMMAND_COMPLETE)
		return UCSI_CCI_LENGTH(cci);
	return 0;
}

static int itepd_read_reg(struct itepd *itepd, u8 reg, void *data, u32 len)
{
	struct i2c_client *client = itepd->client;
	struct i2c_msg msg[2] = {
		{
			.addr	= client->addr,
			.flags	= 0,
			.len	= 1,
			.buf	= &reg,
		},
		{
			.addr	= client->addr,
			.flags	= I2C_M_RD,
			.len	= len,
			.buf	= data,
		}

	};
	int ret;

	mutex_lock(&itepd->i2c_lock);
	ret = i2c_transfer(client->adapter, msg, ARRAY_SIZE(msg));
	mutex_unlock(&itepd->i2c_lock);
	if (ret < 0) {
		dev_err_ratelimited(&client->dev, "reg 0x%02x read failed: %d\n",
				    reg, ret);
		return ret;
	}

	return ret == ARRAY_SIZE(msg) ? 0 : -EIO;
}

static int itepd_write_reg(struct itepd *itepd, u8 reg, const void *data, u32 len)
{
	struct i2c_client *client = itepd->client;
	u8 buf[sizeof(u64) + 1];
	struct i2c_msg msg[1] = {
		{
			.addr	= client->addr,
			.flags	= 0,
			.len	= len + 1,
			.buf	= buf,
		}
	};
	int ret;

	if (len > sizeof(buf) - 1)
		return -EINVAL;

	buf[0] = reg;
	memcpy(&buf[1], data, len);

	mutex_lock(&itepd->i2c_lock);
	ret = i2c_transfer(client->adapter, msg, 1);
	mutex_unlock(&itepd->i2c_lock);
	if (ret < 0) {
		dev_err_ratelimited(&client->dev, "reg 0x%02x write failed: %d\n",
				    reg, ret);
		return ret;
	}

	return ret == 1 ? 0 : -EIO;
}

static int itepd_process_event(struct itepd *itepd, u32 *cci)
{
	u8 msg_in[ITEPD_MSG_IN_MAX_LEN] = {};
	__le32 le_cci;
	u8 raw, event, ack;
	u8 len = 0;
	int err = 0;
	int ret;

	guard(mutex)(&itepd->event_lock);

	ret = itepd_read_reg(itepd, ITEPD_VENDOR_INT, &raw, sizeof(raw));
	if (ret)
		return ret;

	if (!raw) {
		mutex_lock(&itepd->received_lock);
		*cci = itepd->cci;
		mutex_unlock(&itepd->received_lock);
		return ITEPD_EVENT_NONE;
	}

	event = raw & (ITEPD_ALERT_VDM_EVENT | ITEPD_ALERT_UCSI_EVENT);

	if (event & ITEPD_ALERT_UCSI_EVENT) {
		err = itepd_read_reg(itepd, ITEPD_UCSI_CCI_REG, &le_cci,
				     sizeof(le_cci));
		if (!err) {
			*cci = le32_to_cpu(le_cci);
			len = min_t(u8, ucsi_itepd_get_len(*cci),
				    sizeof(msg_in));
			if (len)
				err = itepd_read_reg(itepd,
						     ITEPD_UCSI_MSG_IN_REG,
						     msg_in, len);
		}
	}

	ack = raw;
	ret = itepd_write_reg(itepd, ITEPD_VENDOR_WC_INT, &ack, sizeof(ack));
	if (ret)
		return ret;

	if (err)
		return err;

	if (event & ITEPD_ALERT_UCSI_EVENT) {
		mutex_lock(&itepd->received_lock);
		itepd->cci = *cci;
		memset(itepd->msg_in, 0, sizeof(itepd->msg_in));
		memcpy(itepd->msg_in, msg_in, len);
		mutex_unlock(&itepd->received_lock);
		return ITEPD_EVENT_UCSI;
	}

	mutex_lock(&itepd->received_lock);
	*cci = itepd->cci;
	mutex_unlock(&itepd->received_lock);

	return event & ITEPD_ALERT_VDM_EVENT ? ITEPD_EVENT_VDM :
					       ITEPD_EVENT_OTHER;
}

static int ucsi_itepd_read_version(struct ucsi *ucsi, u16 *version)
{
	struct itepd *itepd = ucsi_get_drvdata(ucsi);
	__le16 le_version;
	int ret;

	ret = itepd_read_reg(itepd, ITEPD_UCSI_VERSION_REG, &le_version,
			     sizeof(le_version));
	if (ret)
		return ret;

	*version = le16_to_cpu(le_version);

	return 0;
}

static int ucsi_itepd_read_cci(struct ucsi *ucsi, u32 *cci)
{
	struct itepd *itepd = ucsi_get_drvdata(ucsi);

	guard(mutex)(&itepd->received_lock);
	*cci = itepd->cci;

	return 0;
}

static int ucsi_itepd_poll_cci(struct ucsi *ucsi, u32 *cci)
{
	struct itepd *itepd = ucsi_get_drvdata(ucsi);
	int ret;

	ret = itepd_process_event(itepd, cci);
	return ret < 0 ? ret : 0;
}

static int ucsi_itepd_read_message_in(struct ucsi *ucsi, void *val, size_t val_len)
{
	struct itepd *itepd = ucsi_get_drvdata(ucsi);

	guard(mutex)(&itepd->received_lock);
	memcpy(val, itepd->msg_in, min(val_len, sizeof(itepd->msg_in)));

	return 0;
}

static int ucsi_itepd_async_control(struct ucsi *ucsi, u64 command)
{
	struct itepd *itepd = ucsi_get_drvdata(ucsi);
	__le64 le_cmd;

	switch (UCSI_COMMAND(command)) {
	case UCSI_PPM_RESET:
		mutex_lock(&itepd->received_lock);
		itepd->cci = 0;
		mutex_unlock(&itepd->received_lock);
		break;
	case UCSI_SET_NOTIFICATION_ENABLE:
		command |= UCSI_ENABLE_NTFY_ATTENTION;
		break;
	default:
		break;
	}

	le_cmd = cpu_to_le64(command);

	return itepd_write_reg(itepd, ITEPD_UCSI_CONTROL_REG, &le_cmd,
			       sizeof(le_cmd));
}

static void itepd_port_set_state(struct itepd_port *port, unsigned long mode,
				 struct typec_displayport_data *dp_data)
{
	struct device *dev = &port->itepd->client->dev;
	struct typec_retimer_state retimer_state = {};
	int ret;

	if (!dp_data && mode == port->mode)
		return;

	port->dp_alt.active = !!dp_data;

	port->state.alt = dp_data ? &port->dp_alt : NULL;
	port->state.mode = mode;
	port->state.data = dp_data;

	retimer_state.alt = port->state.alt;
	retimer_state.mode = mode;
	retimer_state.data = dp_data;

	ret = typec_retimer_set(port->typec_retimer, &retimer_state);
	if (ret)
		dev_err(dev, "port%u: failed to set retimer to mode %lu: %d\n",
			port->index, mode, ret);

	ret = typec_mux_set(port->typec_mux, &port->state);
	if (ret)
		dev_err(dev, "port%u: failed to set mux to mode %lu: %d\n",
			port->index, mode, ret);

	port->mode = mode;

	port->state.data = NULL;
}

static void itepd_port_notify_hpd(struct itepd_port *port, bool hpd_state,
				  bool hpd_irq)
{
	if (!port->bridge)
		return;

	if (hpd_state == port->hpd_state && !hpd_irq)
		return;

	port->hpd_state = hpd_state;

	drm_aux_hpd_bridge_notify(&port->bridge->dev,
				  hpd_state ? connector_status_connected :
					      connector_status_disconnected);
}

static void itepd_set_orientation(struct ucsi_connector *con)
{
	if (con->ucsi->version >= UCSI_VERSION_2_0)
		return;

	if (!UCSI_CONSTAT(con, CONNECTED)) {
		typec_set_orientation(con->port, TYPEC_ORIENTATION_NONE);
		return;
	}

	if (bitmap_read(con->status, ITEPD_CONSTAT_ORIENTATION_OFFSET, 1) ==
	    UCSI_CONSTAT_ORIENTATION_REVERSE)
		typec_set_orientation(con->port, TYPEC_ORIENTATION_REVERSE);
	else
		typec_set_orientation(con->port, TYPEC_ORIENTATION_NORMAL);
}

static int itepd_get_dp_cam(struct itepd *itepd, struct ucsi_connector *con)
{
	struct ucsi_altmode alt[2] = {};
	u64 cmd;
	u8 cam;
	int ret;

	cmd = UCSI_GET_CURRENT_CAM | UCSI_CONNECTOR_NUMBER(con->num);
	ret = ucsi_send_command(itepd->ucsi, cmd, &cam, sizeof(cam));
	if (ret < 0)
		return ret;

	if (cam == ITEPD_CAM_NONE)
		return -ENODEV;

	cmd = UCSI_GET_ALTERNATE_MODES;
	cmd |= UCSI_GET_ALTMODE_RECIPIENT(UCSI_RECIPIENT_CON);
	cmd |= UCSI_GET_ALTMODE_CONNECTOR_NUMBER(con->num);
	cmd |= UCSI_GET_ALTMODE_OFFSET(cam);
	ret = ucsi_send_command(itepd->ucsi, cmd, alt, sizeof(alt));
	if (ret < 0) {
		dev_dbg(&itepd->client->dev, "con%d: cannot verify CAM %u: %d\n",
			con->num, cam, ret);
		return cam;
	}

	if (alt[0].svid != USB_TYPEC_DP_SID)
		return -ENODEV;

	return cam;
}

static int itepd_get_attention_status(struct itepd *itepd,
				      struct ucsi_connector *con, u32 *status)
{
	u8 data[ITEPD_ATTENTION_VDO_LEN] = {};
	u64 cmd;
	int ret;

	cmd = UCSI_GET_ATTENTION_VDO | UCSI_CONNECTOR_NUMBER(con->num);
	ret = ucsi_send_command(itepd->ucsi, cmd, data, sizeof(data));
	if (ret < 0)
		return ret;

	if (!(data[ITEPD_ATTENTION_NUM_VDOS_OFFSET] &
	      ITEPD_ATTENTION_NUM_VDOS_MASK))
		return -ENODATA;

	*status = get_unaligned_le32(data + ITEPD_ATTENTION_VDO_OFFSET);

	return 0;
}

static void itepd_handle_dp_altmode(struct itepd *itepd,
				    struct itepd_port *port,
				    struct ucsi_connector *con)
{
	struct typec_displayport_data dp_data = {};
	u8 data[ITEPD_CAM_CS_LEN] = {};
	unsigned long mode;
	u32 status;
	u8 pin_assign;
	u64 cmd;
	int cam;
	int ret;

	cam = itepd_get_dp_cam(itepd, con);
	if (cam < 0) {
		/* Partner is in some other alternate mode, keep USB alive */
		itepd_port_set_state(port, TYPEC_STATE_USB, NULL);
		itepd_port_notify_hpd(port, false, false);
		return;
	}

	cmd = UCSI_GET_CAM_CS | UCSI_CONNECTOR_NUMBER(con->num) |
	      ITEPD_CAM_CS_INDEX(cam);
	ret = ucsi_send_command(itepd->ucsi, cmd, data, sizeof(data));
	if (ret < 0) {
		dev_err(&itepd->client->dev, "con%d: GET_CAM_CS failed: %d\n",
			con->num, ret);
		return;
	}

	dp_data.status = get_unaligned_le32(data + ITEPD_CAM_CS_STATUS_OFFSET);
	dp_data.conf = get_unaligned_le32(data + ITEPD_CAM_CS_CONF_OFFSET);

	pin_assign = DP_CONF_GET_PIN_ASSIGN(dp_data.conf);
	if (pin_assign &&
	    __ffs(pin_assign) <= TYPEC_DP_STATE_E - TYPEC_STATE_MODAL)
		mode = TYPEC_MODAL_STATE(__ffs(pin_assign));
	else
		mode = TYPEC_STATE_SAFE;

	itepd_port_set_state(port, mode, &dp_data);

	if (!itepd_get_attention_status(itepd, con, &status))
		dp_data.status = status;

	itepd_port_notify_hpd(port, !!(dp_data.status & DP_STATUS_HPD_STATE),
			      !!(dp_data.status & DP_STATUS_IRQ_HPD));
}

static struct itepd_port *itepd_get_port(struct ucsi_connector *con)
{
	struct itepd *itepd = ucsi_get_drvdata(con->ucsi);
	struct itepd_port *port;

	if (con->num < 1 || con->num > itepd->num_ports)
		return NULL;

	port = &itepd->ports[con->num - 1];

	/* Not described in DT */
	if (!port->itepd)
		return NULL;

	return port;
}

static void ucsi_itepd_update_connector(struct ucsi_connector *con)
{
	if (!itepd_get_port(con))
		return;

	con->typec_cap.orientation_aware = true;
}

static void ucsi_itepd_connector_status(struct ucsi_connector *con)
{
	struct itepd *itepd = ucsi_get_drvdata(con->ucsi);
	struct itepd_port *port;

	port = itepd_get_port(con);
	if (!port)
		return;

	itepd_set_orientation(con);

	if (!UCSI_CONSTAT(con, CONNECTED)) {
		itepd_port_set_state(port, TYPEC_STATE_SAFE, NULL);
		itepd_port_notify_hpd(port, false, false);
		return;
	}

	if (!UCSI_CONSTAT(con, PARTNER_FLAG_ALT_MODE)) {
		itepd_port_set_state(port, TYPEC_STATE_USB, NULL);
		itepd_port_notify_hpd(port, false, false);
		return;
	}

	itepd_handle_dp_altmode(itepd, port, con);
}

static const struct ucsi_operations ucsi_itepd_ops = {
	.read_version		= ucsi_itepd_read_version,
	.read_cci		= ucsi_itepd_read_cci,
	.poll_cci		= ucsi_itepd_poll_cci,
	.read_message_in	= ucsi_itepd_read_message_in,
	.sync_control		= ucsi_sync_control_common,
	.async_control		= ucsi_itepd_async_control,
	.update_connector	= ucsi_itepd_update_connector,
	.connector_status	= ucsi_itepd_connector_status,
};

static irqreturn_t itepd_irq_process(struct itepd *itepd)
{
	u32 cci;
	int ret;

	ret = itepd_process_event(itepd, &cci);
	if (ret == ITEPD_EVENT_NONE)
		return IRQ_NONE;

	if (ret < 0)
		return IRQ_HANDLED;

	if (ret == ITEPD_EVENT_UCSI)
		ucsi_notify_common(itepd->ucsi, cci);

	if (ret == ITEPD_EVENT_VDM)
		dev_dbg(&itepd->client->dev, "VDM event\n");

	return IRQ_HANDLED;
}

static irqreturn_t itepd_irq_thread_fn(int irq, void *data)
{
	struct itepd *itepd = data;

	return itepd_irq_process(itepd);
}

static void itepd_put_mux(void *data)
{
	typec_mux_put(data);
}

static void itepd_put_retimer(void *data)
{
	typec_retimer_put(data);
}

static int itepd_ports_init(struct itepd *itepd)
{
	struct device *dev = &itepd->client->dev;
	struct itepd_port *port;
	unsigned int num_ports = 0;
	u32 reg;
	int ret;

	/* Size the port array by the highest connector number in DT */
	device_for_each_child_node_scoped(dev, fwnode) {
		ret = fwnode_property_read_u32(fwnode, "reg", &reg);
		if (ret < 0)
			return dev_err_probe(dev, ret,
					     "%pfwP: missing reg property\n",
					     fwnode);

		if (reg >= ITEPD_MAX_CONNECTORS)
			return dev_err_probe(dev, -EINVAL,
					     "%pfwP: invalid reg %u\n",
					     fwnode, reg);

		num_ports = max(num_ports, reg + 1);
	}

	if (!num_ports)
		return 0;

	itepd->ports = devm_kcalloc(dev, num_ports, sizeof(*itepd->ports),
				    GFP_KERNEL);
	if (!itepd->ports)
		return -ENOMEM;

	itepd->num_ports = num_ports;

	device_for_each_child_node_scoped(dev, fwnode) {
		/* Already validated above */
		fwnode_property_read_u32(fwnode, "reg", &reg);

		port = &itepd->ports[reg];
		if (port->itepd)
			return dev_err_probe(dev, -EINVAL,
					     "%pfwP: duplicate reg %u\n",
					     fwnode, reg);

		port->itepd = itepd;
		port->index = reg;
		port->mode = TYPEC_STATE_SAFE;
		port->state.mode = TYPEC_STATE_SAFE;
		port->dp_alt.svid = USB_TYPEC_DP_SID;
		port->dp_alt.mode = USB_TYPEC_DP_MODE;

		port->typec_mux = fwnode_typec_mux_get(fwnode);
		if (IS_ERR(port->typec_mux))
			return dev_err_probe(dev, PTR_ERR(port->typec_mux),
					     "port%u: failed to get mode-switch\n",
					     reg);

		if (port->typec_mux) {
			ret = devm_add_action_or_reset(dev, itepd_put_mux,
						       port->typec_mux);
			if (ret)
				return ret;
		}

		port->typec_retimer = fwnode_typec_retimer_get(fwnode);
		if (IS_ERR(port->typec_retimer))
			return dev_err_probe(dev, PTR_ERR(port->typec_retimer),
					     "port%u: failed to get retimer-switch\n",
					     reg);

		if (port->typec_retimer) {
			ret = devm_add_action_or_reset(dev, itepd_put_retimer,
						       port->typec_retimer);
			if (ret)
				return ret;
		}

		if (is_of_node(fwnode)) {
			struct device_node *np = to_of_node(fwnode);

			port->bridge = devm_drm_dp_hpd_bridge_alloc(dev, np);
			if (IS_ERR(port->bridge))
				return dev_err_probe(dev, PTR_ERR(port->bridge),
						     "port%u: failed to allocate HPD bridge\n",
						     reg);
		}
	}

	return 0;
}

static int itepd_bridges_add(struct itepd *itepd)
{
	struct device *dev = &itepd->client->dev;
	unsigned int i;
	int ret;

	for (i = 0; i < itepd->num_ports; i++) {
		if (!itepd->ports[i].bridge)
			continue;

		ret = devm_drm_dp_hpd_bridge_add(dev, itepd->ports[i].bridge);
		if (ret)
			return dev_err_probe(dev, ret,
					     "port%u: failed to add HPD bridge\n",
					     i);
	}

	return 0;
}

static int itepd_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct itepd *itepd;
	u32 cci;
	int ret;

	if (client->irq <= 0)
		return dev_err_probe(dev, -ENODEV, "no IRQ provided\n");

	itepd = devm_kzalloc(dev, sizeof(*itepd), GFP_KERNEL);
	if (!itepd)
		return -ENOMEM;

	itepd->client = client;
	mutex_init(&itepd->i2c_lock);
	mutex_init(&itepd->event_lock);
	mutex_init(&itepd->received_lock);
	i2c_set_clientdata(client, itepd);

	ret = itepd_ports_init(itepd);
	if (ret)
		return ret;

	ret = itepd_bridges_add(itepd);
	if (ret)
		return ret;

	itepd->ucsi = ucsi_create(dev, &ucsi_itepd_ops);
	if (IS_ERR(itepd->ucsi))
		return dev_err_probe(dev, PTR_ERR(itepd->ucsi),
				     "ucsi_create failed\n");

	ucsi_set_drvdata(itepd->ucsi, itepd);

	ret = request_threaded_irq(client->irq, NULL, itepd_irq_thread_fn,
				   IRQF_ONESHOT, dev_name(dev), itepd);
	if (ret) {
		dev_err_probe(dev, ret, "request_threaded_irq failed\n");
		goto out_ucsi_destroy;
	}

	ret = itepd_process_event(itepd, &cci);
	if (ret < 0)
		dev_warn(dev, "initial event processing failed: %d\n", ret);

	ret = ucsi_register(itepd->ucsi);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register UCSI\n");
		goto out_free_irq;
	}

	return 0;

out_free_irq:
	free_irq(client->irq, itepd);
out_ucsi_destroy:
	ucsi_destroy(itepd->ucsi);
	return ret;
}

static void itepd_remove(struct i2c_client *client)
{
	struct itepd *itepd = i2c_get_clientdata(client);

	ucsi_unregister(itepd->ucsi);
	free_irq(client->irq, itepd);
	ucsi_destroy(itepd->ucsi);
}

static const struct of_device_id itepd_of_match_table[] = {
	{ .compatible = "ite,it8851" },
	{}
};
MODULE_DEVICE_TABLE(of, itepd_of_match_table);

static const struct i2c_device_id itepd_id_table[] = {
	{ "ucsi_itepd", 0 },
	{}
};
MODULE_DEVICE_TABLE(i2c, itepd_id_table);

static struct i2c_driver itepd_driver = {
	.driver = {
		.name = "ucsi_itepd",
		.of_match_table = itepd_of_match_table,
	},
	.probe = itepd_probe,
	.remove = itepd_remove,
	.id_table = itepd_id_table,
};
module_i2c_driver(itepd_driver);

MODULE_AUTHOR("Jeson Yang <jeson.yang@ite.com.tw>");
MODULE_DESCRIPTION("UCSI driver for ITE IT885x/IT527x Type-C PD controllers");
MODULE_LICENSE("GPL");
